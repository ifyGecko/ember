/*
 * chardev_backends.c - Host backends for uam_chardev (uam/host.h): null,
 * fixed buffer, script, stdio (optionally raw, or output only), pty, TCP/Unix
 * server sockets. Each is a brick of the world (uam/backend.h), its type named
 * after its constructor; the world frees the instance after the type's destroy
 * op.
 */
#define _XOPEN_SOURCE 700  /* posix_openpt, grantpt, unlockpt, ptsname */
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <termios.h>
#include <unistd.h>

#include "uam/host.h"

static void set_nonblock(int fd)
{
    int fl = fcntl(fd, F_GETFL);
    if (fl >= 0)
        fcntl(fd, F_SETFL, fl | O_NONBLOCK);
}

/* Write everything (output fds may be non-blocking); give up on hard errors. */
static size_t write_all(int fd, const void *buf, size_t len)
{
    const uint8_t *p = buf;
    size_t done = 0;
    while (done < len) {
        ssize_t n = write(fd, p + done, len - done);
        if (n > 0)
            done += (size_t)n;
        else if (n < 0 && (errno == EINTR || errno == EAGAIN))
            continue;
        else
            break;
    }
    return len;
}

/* ---- null ---------------------------------------------------------------- */

static size_t null_write(uam_chardev *cd, const void *buf, size_t len)
{
    (void)cd; (void)buf;
    return len;
}

static const uam_chardev_ops null_ops = {
    .backend = { .brick = { .kind = UAM_KIND_BACKEND, .type = "chardev-null" } },
    .write = null_write,
};

uam_chardev *uam_chardev_null_create(uam_world *w, const char *name)
{
    return uam_chardev_new(w, name, sizeof(uam_chardev), &null_ops);
}

/* ---- buffer: FILE * output, fixed input (a script of steps) --------------- */

typedef struct buf_step {
    bool      expect;
    uint8_t  *data;
    size_t    len;
    uint32_t *fail;   /* EXPECT: KMP failure table (fail[i]: border of data[0..i]) */
} buf_step;

typedef struct buf_cd {
    uam_chardev cd;
    FILE       *out;
    buf_step   *steps;
    size_t      n_steps, cur;
    size_t      off;      /* SEND: bytes queued; EXPECT: pattern bytes matched */
    uint64_t    digest;   /* of the steps: whose place a snapshot holds */
} buf_cd;

/* Queue SEND steps until one waits for ring room or an EXPECT is reached,
 * stamped now: when the frontend takes from the buffer, or inside the guest
 * write that matched an EXPECT. The step only advances after uam_stream_input
 * returns, so a frontend that writes output from its receive handler finds the
 * current step a SEND and matches nothing. */
static void buf_run(buf_cd *b)
{
    while (b->cur < b->n_steps) {
        buf_step *st = &b->steps[b->cur];
        if (st->expect) {
            if (st->len)
                return;
        } else {
            if (b->off < st->len)
                b->off += uam_stream_input(&b->cd.backend, uam_backend_now(&b->cd.backend),
                                           st->data + b->off, st->len - b->off);
            if (b->off < st->len)
                return;   /* the ring is full: go on when the frontend takes some */
        }
        b->cur++;
        b->off = 0;
    }
}

/* Look for the current EXPECT step's pattern in guest output. */
static void buf_match(buf_cd *b, const uint8_t *p, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        if (b->cur >= b->n_steps || !b->steps[b->cur].expect)
            return;   /* done, or a SEND still waiting for ring room */
        const buf_step *st = &b->steps[b->cur];
        size_t k = b->off;
        while (k && st->data[k] != p[i])
            k = st->fail[k - 1];
        if (st->data[k] == p[i])
            k++;
        b->off = k;
        if (k == st->len) {
            b->cur++;
            b->off = 0;
            buf_run(b);
        }
    }
}

static size_t buf_write(uam_chardev *cd, const void *buf, size_t len)
{
    buf_cd *b = UAM_CONTAINER_OF(cd, buf_cd, cd);
    if (b->out) {
        fwrite(buf, 1, len, b->out);
        if (memchr(buf, '\n', len))
            fflush(b->out);
    }
    buf_match(b, buf, len);
    return len;
}

static void buf_poll(uam_chardev *cd)
{
    buf_run(UAM_CONTAINER_OF(cd, buf_cd, cd));
}

static void buf_destroy(uam_brick *brick)
{
    buf_cd *b = (buf_cd *)(void *)brick;
    if (b->out)
        fflush(b->out);
    if (b->cur < b->n_steps && b->steps[b->cur].expect) {
        size_t left = 0;
        for (size_t i = b->cur; i < b->n_steps; i++)
            if (!b->steps[i].expect)
                left += b->steps[i].len;
        const buf_step *st = &b->steps[b->cur];
        uam_log(UAM_LOG_WARN, "chardev", "console input: %zu byte(s) never sent, waiting for "
                "'%.*s' (step %zu of %zu)", left, (int)st->len, (const char *)st->data,
                b->cur + 1, b->n_steps);
    }
    for (size_t i = 0; i < b->n_steps; i++) {
        free(b->steps[i].data);
        free(b->steps[i].fail);
    }
    free(b->steps);
}

/* The place of a script that has begun and not ended (uam/backend.h): the step it is on and
 * how much of it is queued or matched, with the steps' digest, so that it is put back only
 * into the same script. One at its start or at its end holds nothing a snapshot keeps: a run
 * restoring that snapshot starts its own script from its start. */
static bool buf_midway(const uam_backend *be)
{
    const buf_cd *b = (const buf_cd *)(const void *)be;
    return b->cur < b->n_steps && (b->cur || b->off);
}

static void buf_save_place(const uam_backend *be, uam_state_writer *w)
{
    const buf_cd *b = (const buf_cd *)(const void *)be;
    uam_state_put_u64(w, b->digest);
    uam_state_put_u32(w, (uint32_t)b->cur);
    uam_state_put_u64(w, b->off);
}

static bool buf_restore_place(uam_backend *be, uam_state_reader *r, bool apply, char *why,
                              size_t n)
{
    buf_cd *b = (buf_cd *)(void *)be;
    uint64_t digest = uam_state_get_u64(r);
    uint32_t cur = uam_state_get_u32(r);
    uint64_t off = uam_state_get_u64(r);
    if (!uam_state_ok(r))
        return true;   /* the reader names what is wrong */
    if (digest != b->digest || cur >= b->n_steps || off > b->steps[cur].len) {
        snprintf(why, n, "the snapshot is at step %u of another script", cur + 1);
        return false;
    }
    if (apply) {
        b->cur = cur;
        b->off = (size_t)off;
    }
    return true;
}

/* A scripted stream's digest (uam/backend.h): its steps'. */
static uint64_t buf_digest(const uam_backend *be)
{
    return ((const buf_cd *)(const void *)be)->digest;
}

/* A buffer and a script are one backend: a buffer is a script of one SEND. */
static const uam_chardev_ops script_ops = {
    .backend = { .brick = { .kind = UAM_KIND_BACKEND, .type = "chardev-script",
                            .destroy = buf_destroy },
                 .midway = buf_midway, .save_place = buf_save_place,
                 .restore_place = buf_restore_place, .digest = buf_digest },
    .write = buf_write, .poll = buf_poll,
};
static const uam_chardev_ops buffer_ops = {
    .backend = { .brick = { .kind = UAM_KIND_BACKEND, .type = "chardev-buffer",
                            .destroy = buf_destroy },
                 .midway = buf_midway, .save_place = buf_save_place,
                 .restore_place = buf_restore_place, .digest = buf_digest },
    .write = buf_write, .poll = buf_poll,
};

/* FNV-1a over the steps: their count, and each one's kind, length and bytes. */
static uint64_t steps_digest(const buf_step *steps, size_t n)
{
    uint64_t h = UINT64_C(0xcbf29ce484222325);
#define MIX(v) (h = (h ^ (uint64_t)(v)) * UINT64_C(0x100000001b3))
    MIX(n);
    for (size_t i = 0; i < n; i++) {
        MIX(steps[i].expect);
        MIX(steps[i].len);
        for (size_t k = 0; k < steps[i].len; k++)
            MIX(steps[i].data[k]);
    }
#undef MIX
    return h;
}

static uam_chardev *script_new(uam_world *w, const char *name, const uam_chardev_ops *ops,
                               FILE *out, const uam_chardev_step *steps, size_t n)
{
    buf_cd *b = uam_chardev_new(w, name, sizeof(*b), ops);
    if (!b)
        return NULL;
    b->out = out;
    if (n && !(b->steps = calloc(n, sizeof(*b->steps))))
        goto fail;
    for (size_t i = 0; i < n; i++) {
        buf_step *st = &b->steps[b->n_steps++];
        st->expect = steps[i].kind == UAM_CHARDEV_EXPECT;
        st->len = steps[i].data ? steps[i].len : 0;
        if (!st->len)
            continue;
        if (!(st->data = malloc(st->len)))
            goto fail;
        memcpy(st->data, steps[i].data, st->len);
        if (!st->expect)
            continue;
        if (!(st->fail = malloc(st->len * sizeof(*st->fail))))
            goto fail;
        st->fail[0] = 0;
        for (size_t j = 1, k = 0; j < st->len; j++) {
            while (k && st->data[j] != st->data[k])
                k = st->fail[k - 1];
            if (st->data[j] == st->data[k])
                k++;
            st->fail[j] = (uint32_t)k;
        }
    }
    b->digest = steps_digest(b->steps, b->n_steps);
    buf_run(b);
    return &b->cd;
fail:
    b->cur = b->n_steps;   /* nothing waiting: no warning */
    uam_backend_close(&b->cd.backend);
    return NULL;
}

uam_chardev *uam_chardev_script_create(uam_world *w, const char *name, FILE *out,
                                       const uam_chardev_step *steps, size_t n)
{
    return script_new(w, name, &script_ops, out, steps, n);
}

uam_chardev *uam_chardev_buffer_create(uam_world *w, const char *name, FILE *out,
                                       const void *input, size_t len)
{
    const uam_chardev_step send = { UAM_CHARDEV_SEND, input, len };
    return script_new(w, name, &buffer_ops, out, &send, input && len ? 1 : 0);
}

/* ---- file descriptors: stdio, pty, sockets -------------------------------- */

typedef enum { FD_STDIO, FD_PTY, FD_SERVER } fd_kind;

typedef struct fd_cd {
    uam_chardev    cd;
    fd_kind        kind;
    int            in_fd, out_fd;   /* -1 when closed / not connected */
    int            listen_fd;       /* FD_SERVER */
    int            keep_fd;         /* FD_PTY: slave kept open so the master never sees EIO */
    bool           raw, escape;     /* stdio raw mode; Ctrl-A seen */
    bool           restore_tty;
    struct termios saved_tty;
    int            saved_fl;        /* FD_STDIO: stdin's flags (shared with the shell) */
    /* FD_STDIO raw: uam_chardev_stdio_set_escape / uam_chardev_stdio_divert */
    uam_chardev_escape esc;
    bool           has_esc, diverted;
    uint8_t       *held;            /* guest output while diverted */
    size_t         held_len, held_dropped;
} fd_cd;

/* Guest output kept while the terminal is diverted; beyond this it is counted, not kept. */
#define HELD_MAX (1u << 20)

static fd_cd *to_fd(uam_chardev *cd) { return UAM_CONTAINER_OF(cd, fd_cd, cd); }
static const uam_chardev_ops stdio_ops, pty_ops, socket_ops;

static size_t fd_write(uam_chardev *cd, const void *buf, size_t len)
{
    fd_cd *f = to_fd(cd);
    if (f->diverted) {
        size_t keep = HELD_MAX - f->held_len < len ? HELD_MAX - f->held_len : len;
        if (keep && !f->held && !(f->held = malloc(HELD_MAX)))
            keep = 0;
        if (keep)
            memcpy(f->held + f->held_len, buf, keep);
        f->held_len += keep;
        f->held_dropped += len - keep;
        return len;
    }
    if (f->out_fd >= 0)
        write_all(f->out_fd, buf, len);
    return len;
}

static int fd_fd(uam_chardev *cd)
{
    fd_cd *f = to_fd(cd);
    if (f->kind == FD_SERVER && f->in_fd < 0)
        return f->listen_fd;    /* wait for a client */
    return f->in_fd;
}

/* stdio raw mode: Ctrl-A x quits, Ctrl-A Ctrl-A sends Ctrl-A, Ctrl-A KEY (an owner's
 * escape) diverts the terminal to the owner and back. Diverted, typed bytes go to the
 * owner, not the guest. */
static void stdio_filter(fd_cd *f, const uint8_t *p, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        uint8_t c = p[i];
        if (f->escape) {
            f->escape = false;
            if (c == 'x' || c == 'X') {
                uam_chardev_quit(&f->cd);
                continue;
            }
            if (f->has_esc && (c | 0x20) == (f->esc.key | 0x20)) {
                bool on = !f->diverted;
                uam_chardev_stdio_divert(&f->cd, on);
                if (on ? f->esc.enter : f->esc.leave)
                    (on ? f->esc.enter : f->esc.leave)(f->esc.ctx);
                continue;
            }
            if (c != 0x01)
                continue;
        } else if (c == 0x01) {
            f->escape = true;
            continue;
        }
        if (f->diverted) {
            if (f->esc.input)
                f->esc.input(f->esc.ctx, &c, 1);
        } else {
            uam_stream_input(&f->cd.backend, uam_backend_now(&f->cd.backend), &c, 1);
        }
    }
}

bool uam_chardev_stdio_set_escape(uam_chardev *cd, const uam_chardev_escape *e)
{
    if (!cd || cd->ops != &stdio_ops)
        return false;
    fd_cd *f = to_fd(cd);
    if (f->kind != FD_STDIO || !f->raw)
        return false;
    f->has_esc = e != NULL;
    if (e)
        f->esc = *e;
    return true;
}

bool uam_chardev_stdio_diverted(uam_chardev *cd)
{
    return cd && cd->ops == &stdio_ops && to_fd(cd)->diverted;
}

void uam_chardev_stdio_divert(uam_chardev *cd, bool on)
{
    if (!cd || cd->ops != &stdio_ops)
        return;
    fd_cd *f = to_fd(cd);
    if (f->kind != FD_STDIO || f->diverted == on)
        return;
    f->diverted = on;
    if (on || f->out_fd < 0)
        return;
    if (f->held_len)
        write_all(f->out_fd, f->held, f->held_len);
    if (f->held_dropped) {
        char note[96];
        int k = snprintf(note, sizeof(note), "\r\n[%zu bytes of guest output not kept]\r\n",
                         f->held_dropped);
        write_all(f->out_fd, note, (size_t)k);
    }
    f->held_len = f->held_dropped = 0;
}

static void fd_poll(uam_chardev *cd)
{
    fd_cd *f = to_fd(cd);
    if (f->kind == FD_SERVER && f->in_fd < 0) {
        int c = accept(f->listen_fd, NULL, NULL);
        if (c >= 0) {
            set_nonblock(c);
            f->in_fd = f->out_fd = c;
            uam_log(UAM_LOG_INFO, "chardev", "client connected");
        }
        return;
    }
    if (f->in_fd < 0)
        return;
    size_t room = uam_chardev_room(cd);
    uint8_t buf[512];
    while (room) {
        ssize_t n = read(f->in_fd, buf, room < sizeof(buf) ? room : sizeof(buf));
        if (n > 0) {
            if (f->kind == FD_STDIO && f->raw)
                stdio_filter(f, buf, (size_t)n);
            else
                uam_stream_input(&cd->backend, uam_backend_now(&cd->backend), buf, (size_t)n);
            room = uam_chardev_room(cd);   /* 0 once a recorder keeps it (record.h) */
            continue;
        }
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            return;
        if (n < 0 && errno == EIO && f->kind == FD_PTY)
            return;  /* no client on the slave side */
        /* EOF or hard error */
        if (f->kind == FD_SERVER) {
            close(f->in_fd);
            f->in_fd = f->out_fd = -1;
            uam_log(UAM_LOG_INFO, "chardev", "client disconnected");
        } else {
            f->in_fd = -1;  /* input ended; output continues */
        }
        return;
    }
}

static void restore_tty(fd_cd *f)
{
    if (f->restore_tty) {
        tcsetattr(STDIN_FILENO, TCSANOW, &f->saved_tty);
        f->restore_tty = false;
    }
}

/* The raw terminal is the process's (it has one stdin): one stdio backend owns it at a
 * time. The owner is claimed with a compare-and-swap, so that two worlds built on two
 * threads cannot both take it, and the exit handler that restores the terminal even if
 * the program ends through exit() is installed once. */
static _Atomic(fd_cd *) g_raw_stdio;
static atomic_flag g_raw_atexit = ATOMIC_FLAG_INIT;

static void restore_tty_atexit(void)
{
    fd_cd *f = atomic_load(&g_raw_stdio);
    if (f) {
        restore_tty(f);
        if (f->saved_fl >= 0)
            fcntl(STDIN_FILENO, F_SETFL, f->saved_fl);
    }
}

static void fd_destroy(uam_brick *brick)
{
    fd_cd *f = (fd_cd *)(void *)brick;
    switch (f->kind) {
    case FD_STDIO:
        restore_tty(f);
        if (f->saved_fl >= 0)
            fcntl(STDIN_FILENO, F_SETFL, f->saved_fl);
        fd_cd *owner = f;
        atomic_compare_exchange_strong(&g_raw_stdio, &owner, NULL);   /* if it was f's */
        free(f->held);
        break;
    case FD_PTY:
        if (f->in_fd >= 0)
            close(f->in_fd);
        if (f->keep_fd >= 0)
            close(f->keep_fd);
        break;
    case FD_SERVER:
        if (f->in_fd >= 0)
            close(f->in_fd);
        if (f->listen_fd >= 0)
            close(f->listen_fd);
        break;
    }
}

/* Live while its input is open: the host feeds it as the machine runs. A server waiting for
 * a client is open (one may connect at any time); stdio opened for output only, or whose
 * input has ended, is not. */
static bool fd_live(const uam_backend *b)
{
    const fd_cd *f = (const fd_cd *)(const void *)b;
    return f->in_fd >= 0 || (f->kind == FD_SERVER && f->listen_fd >= 0);
}

#define FD_OPS(name_, type_)                                                                \
    static const uam_chardev_ops name_ = {                                                \
        .backend = { .brick = { .kind = UAM_KIND_BACKEND, .type = type_,                  \
                                .destroy = fd_destroy },                                  \
                     .live = fd_live },                                                   \
        .write = fd_write, .fd = fd_fd, .poll = fd_poll,                                  \
    }
FD_OPS(stdio_ops, "chardev-stdio");
FD_OPS(pty_ops, "chardev-pty");
FD_OPS(socket_ops, "chardev-socket");

static fd_cd *fd_new(uam_world *w, const char *name, fd_kind kind)
{
    fd_cd *f = uam_chardev_new(w, name, sizeof(*f),
                               kind == FD_STDIO ? &stdio_ops : kind == FD_PTY ? &pty_ops
                                                                              : &socket_ops);
    if (!f)
        return NULL;
    f->kind = kind;
    f->in_fd = f->out_fd = f->listen_fd = f->keep_fd = -1;
    f->saved_fl = -1;
    return f;
}

uam_chardev *uam_chardev_stdio_create(uam_world *w, const char *name, unsigned flags)
{
    fd_cd *f = fd_new(w, name, FD_STDIO);
    if (!f)
        return NULL;
    f->out_fd = STDOUT_FILENO;
    if (flags & UAM_STDIO_OUTPUT)
        return &f->cd;               /* stdin is not touched */
    /* A second owner of the raw terminal is refused before stdin is touched. */
    const bool raw = flags & UAM_STDIO_RAW && isatty(STDIN_FILENO);
    fd_cd *none = NULL;
    if (raw && !atomic_compare_exchange_strong(&g_raw_stdio, &none, f)) {
        uam_log(UAM_LOG_ERROR, "chardev", "%s: the terminal is raw for another stdio backend "
                "already; a process has one raw terminal", name);
        uam_backend_close(&f->cd.backend);
        return NULL;
    }
    f->in_fd = STDIN_FILENO;
    f->saved_fl = fcntl(STDIN_FILENO, F_GETFL);
    set_nonblock(STDIN_FILENO);
    if (raw && tcgetattr(STDIN_FILENO, &f->saved_tty) == 0) {
        struct termios t = f->saved_tty;
        cfmakeraw(&t);
        t.c_oflag |= OPOST | ONLCR;   /* keep output readable */
        tcsetattr(STDIN_FILENO, TCSANOW, &t);
        f->restore_tty = true;
        f->raw = true;
        if (!atomic_flag_test_and_set(&g_raw_atexit))
            atexit(restore_tty_atexit);
        uam_log(UAM_LOG_WARN, "chardev", "console in raw mode: Ctrl-A x to quit, Ctrl-A m for the monitor");
    } else if (raw) {
        fd_cd *owner = f;
        atomic_compare_exchange_strong(&g_raw_stdio, &owner, NULL);   /* not a terminal after all */
    }
    return &f->cd;
}

uam_chardev *uam_chardev_pty_create(uam_world *w, const char *name)
{
    int m = posix_openpt(O_RDWR | O_NOCTTY);
    if (m < 0 || grantpt(m) != 0 || unlockpt(m) != 0) {
        if (m >= 0)
            close(m);
        uam_log(UAM_LOG_ERROR, "chardev", "cannot create a pty: %s", strerror(errno));
        return NULL;
    }
    const char *path = ptsname(m);
    int s = path ? open(path, O_RDWR | O_NOCTTY) : -1;
    if (s >= 0) {
        struct termios t;
        if (tcgetattr(s, &t) == 0) {
            cfmakeraw(&t);
            tcsetattr(s, TCSANOW, &t);
        }
    }
    fd_cd *f = fd_new(w, name, FD_PTY);
    if (!f) {
        close(m);
        if (s >= 0)
            close(s);
        return NULL;
    }
    set_nonblock(m);
    f->in_fd = f->out_fd = m;
    f->keep_fd = s;
    uam_log(UAM_LOG_WARN, "chardev", "console on %s", path ? path : "?");
    return &f->cd;
}

uam_chardev *uam_chardev_socket_create(uam_world *w, const char *name, const char *spec)
{
    int fd = -1;
    if (strncmp(spec, "unix:", 5) == 0) {
        struct sockaddr_un a = { .sun_family = AF_UNIX };
        if (strlen(spec + 5) >= sizeof(a.sun_path))
            return NULL;
        strcpy(a.sun_path, spec + 5);
        unlink(a.sun_path);
        fd = socket(AF_UNIX, SOCK_STREAM, 0);
        if (fd < 0 || bind(fd, (struct sockaddr *)&a, sizeof(a)) != 0)
            goto fail;
    } else if (strncmp(spec, "tcp:", 4) == 0) {
        const char *hp = spec + 4, *colon = strrchr(hp, ':');
        char host[256] = "127.0.0.1";
        const char *port = hp;
        if (colon) {
            size_t n = (size_t)(colon - hp);
            if (n >= sizeof(host))
                return NULL;
            memcpy(host, hp, n);
            host[n] = 0;
            port = colon + 1;
        }
        struct addrinfo hints = { .ai_family = AF_UNSPEC, .ai_socktype = SOCK_STREAM,
                                  .ai_flags = AI_PASSIVE }, *res = NULL;
        if (getaddrinfo(host, port, &hints, &res) != 0 || !res)
            return NULL;
        fd = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
        int one = 1;
        if (fd >= 0)
            setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        int rc = fd >= 0 ? bind(fd, res->ai_addr, res->ai_addrlen) : -1;
        freeaddrinfo(res);
        if (rc != 0)
            goto fail;
    } else {
        return NULL;
    }
    if (listen(fd, 1) != 0)
        goto fail;
    set_nonblock(fd);
    fd_cd *f = fd_new(w, name, FD_SERVER);
    if (!f)
        goto fail;
    f->listen_fd = fd;
    uam_log(UAM_LOG_WARN, "chardev", "console: waiting for a client on %s", spec);
    return &f->cd;
fail:
    uam_log(UAM_LOG_ERROR, "chardev", "cannot listen on %s: %s", spec, strerror(errno));
    if (fd >= 0)
        close(fd);
    return NULL;
}

/* ---- spec parser ---------------------------------------------------------- */

/* Decode \n \r \t \\ \xHH escapes. Returns the decoded length. */
static size_t unescape(const char *s, uint8_t *out)
{
    size_t n = 0;
    while (*s) {
        if (*s == '\\' && s[1]) {
            s++;
            switch (*s) {
            case 'n': out[n++] = '\n'; s++; break;
            case 'r': out[n++] = '\r'; s++; break;
            case 't': out[n++] = '\t'; s++; break;
            case 'x': {
                char hex[3] = { 0 };
                if (s[1] && s[2]) {
                    hex[0] = s[1];
                    hex[1] = s[2];
                    out[n++] = (uint8_t)strtoul(hex, NULL, 16);
                    s += 3;
                } else {
                    s++;
                }
                break;
            }
            default: out[n++] = (uint8_t)*s++; break;
            }
        } else {
            out[n++] = (uint8_t)*s++;
        }
    }
    return n;
}

/* Fixed input `in`, each line of it (through its \n) after `after` when given. */
static uam_chardev *create_input(uam_world *w, const char *name, FILE *out, const uint8_t *in,
                                 size_t len, const char *after)
{
    if (!after)
        return uam_chardev_buffer_create(w, name, out, in, len);
    uint8_t *pat = malloc(strlen(after) + 1);
    size_t lines = 0;
    for (size_t i = 0; i < len; i++)
        lines += in[i] == '\n' || i + 1 == len;
    uam_chardev_step *steps = calloc(2 * lines + 1, sizeof(*steps));
    uam_chardev *cd = NULL;
    if (pat && steps) {
        size_t plen = unescape(after, pat), n = 0;
        for (size_t i = 0; i < len;) {
            const uint8_t *nl = memchr(in + i, '\n', len - i);
            size_t end = nl ? (size_t)(nl - in) + 1 : len;
            steps[n++] = (uam_chardev_step){ UAM_CHARDEV_EXPECT, pat, plen };
            steps[n++] = (uam_chardev_step){ UAM_CHARDEV_SEND, in + i, end - i };
            i = end;
        }
        cd = uam_chardev_script_create(w, name, out, steps, n);
    }
    free(steps);
    free(pat);
    return cd;
}

/* An expect/send script file (uam/host.h). */
static uam_chardev *open_script(uam_world *w, const char *name, FILE *out, const char *path)
{
    FILE *f = fopen(path, "r");
    if (!f) {
        uam_log(UAM_LOG_ERROR, "chardev", "cannot open %s", path);
        return NULL;
    }
    uam_chardev_step *steps = NULL;
    uint8_t **bufs = NULL;
    size_t n = 0, cap = 0, lineno = 0;
    char *line = NULL;
    size_t line_cap = 0;
    ssize_t got;
    bool ok = true;
    while (ok && (got = getline(&line, &line_cap, f)) >= 0) {
        lineno++;
        while (got && (line[got - 1] == '\n' || line[got - 1] == '\r'))
            line[--got] = 0;
        if (!got || line[0] == '#')
            continue;
        uam_chardev_step_kind kind;
        const char *text;
        if (!strncmp(line, "send ", 5) || !strcmp(line, "send")) {
            kind = UAM_CHARDEV_SEND;
            text = line[4] ? line + 5 : "";
        } else if (!strncmp(line, "expect ", 7) || !strcmp(line, "expect")) {
            kind = UAM_CHARDEV_EXPECT;
            text = line[6] ? line + 7 : "";
        } else {
            uam_log(UAM_LOG_ERROR, "chardev", "%s:%zu: expected 'send TEXT' or 'expect TEXT'",
                    path, lineno);
            ok = false;
            break;
        }
        if (n == cap) {
            cap = cap ? 2 * cap : 16;
            uam_chardev_step *ns = realloc(steps, cap * sizeof(*steps));
            uint8_t **nb = ns ? realloc(bufs, cap * sizeof(*bufs)) : NULL;
            if (ns)
                steps = ns;
            if (nb)
                bufs = nb;
            if (!ns || !nb) {
                ok = false;
                break;
            }
        }
        if (!(bufs[n] = malloc(strlen(text) + 1))) {
            ok = false;
            break;
        }
        steps[n] = (uam_chardev_step){ kind, bufs[n], unescape(text, bufs[n]) };
        n++;
    }
    fclose(f);
    free(line);
    uam_chardev *cd = ok ? uam_chardev_script_create(w, name, out, steps, n) : NULL;
    for (size_t i = 0; i < n; i++)
        free(bufs[i]);
    free(bufs);
    free(steps);
    return cd;
}

/* OUT[,in=FILE[,after=PATTERN]] or OUT,script=FILE */
static uam_chardev *open_file_spec(uam_world *w, const char *name, const char *arg)
{
    char *copy = strdup(arg);
    if (!copy)
        return NULL;
    char *after = strstr(copy, ",after=");
    if (after) {
        *after = 0;
        after += 7;
    }
    char *in_path = NULL, *script = NULL, *comma = strstr(copy, ",in=");
    if (comma) {
        *comma = 0;
        in_path = comma + 4;
    } else if ((comma = strstr(copy, ",script="))) {
        *comma = 0;
        script = comma + 8;
    }
    if (after && !in_path) {
        uam_log(UAM_LOG_ERROR, "chardev", "file:%s: after= needs in=FILE", arg);
        free(copy);
        return NULL;
    }
    FILE *out = strcmp(copy, "-") == 0 ? stdout : fopen(copy, "w");
    if (!out) {
        uam_log(UAM_LOG_ERROR, "chardev", "cannot open %s", copy);
        free(copy);
        return NULL;
    }
    uam_chardev *cd = NULL;
    if (script) {
        cd = open_script(w, name, out, script);
    } else {
        uint8_t *in = NULL;
        size_t in_len = 0;
        if (in_path) {
            FILE *fi = fopen(in_path, "rb");
            if (fi) {
                fseek(fi, 0, SEEK_END);
                long sz = ftell(fi);
                rewind(fi);
                in = malloc(sz > 0 ? (size_t)sz : 1);
                if (in && sz > 0)
                    in_len = fread(in, 1, (size_t)sz, fi);
                fclose(fi);
            } else {
                uam_log(UAM_LOG_ERROR, "chardev", "cannot open %s", in_path);
            }
        }
        cd = create_input(w, name, out, in, in_len, after);
        free(in);
    }
    if (!cd && out != stdout)
        fclose(out);
    free(copy);
    return cd;
}

uam_chardev *uam_chardev_open(uam_world *w, const char *name, const char *spec)
{
    if (!strcmp(spec, "null"))
        return uam_chardev_null_create(w, name);
    if (!strcmp(spec, "stdio"))
        return uam_chardev_stdio_create(w, name, 0);
    if (!strcmp(spec, "stdio-raw"))
        return uam_chardev_stdio_create(w, name, UAM_STDIO_RAW);
    if (!strcmp(spec, "stdout"))
        return uam_chardev_stdio_create(w, name, UAM_STDIO_OUTPUT);
    if (!strcmp(spec, "pty"))
        return uam_chardev_pty_create(w, name);
    if (!strncmp(spec, "tcp:", 4) || !strncmp(spec, "unix:", 5))
        return uam_chardev_socket_create(w, name, spec);
    if (!strncmp(spec, "file:", 5))
        return open_file_spec(w, name, spec + 5);
    if (!strncmp(spec, "script:", 7))
        return open_script(w, name, stdout, spec + 7);
    if (!strncmp(spec, "string:", 7)) {
        char *text = strdup(spec + 7);
        uint8_t *buf = text ? malloc(strlen(text) + 1) : NULL;
        uam_chardev *cd = NULL;
        if (buf) {
            char *after = strstr(text, ",after=");
            if (after) {
                *after = 0;
                after += 7;
            }
            cd = create_input(w, name, stdout, buf, unescape(text, buf), after);
        }
        free(buf);
        free(text);
        return cd;
    }
    uam_log(UAM_LOG_ERROR, "chardev", "unknown backend '%s'", spec);
    return NULL;
}
