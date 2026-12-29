/*
 * media_sink.c - What the video and the audio sinks share (media_sink.h): a buffer kept
 * between calls, the fd:N spec's number, and the pipe writer.
 */
#define _POSIX_C_SOURCE 200809L   /* pthread_sigmask, sigtimedwait */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "uam/common.h"

#include "media_sink.h"

void *media_buf_at_least(void **buf, size_t *cap, size_t n)
{
    if (n <= *cap)
        return *buf;
    void *nb = realloc(*buf, n);
    if (!nb)
        return NULL;
    *buf = nb;
    *cap = n;
    return nb;
}

bool media_fd_number(const char *dom, const char *s, int *fd)
{
    char *end = NULL;
    errno = 0;
    long n = strtol(s, &end, 10);
    if (end == s || *end || errno || n < 0 || n > 1 << 20) {
        uam_log(UAM_LOG_ERROR, dom, "fd:N: '%s' is not a descriptor number", s);
        return false;
    }
    *fd = (int)n;
    return true;
}

/* ---- the pipe writer ------------------------------------------------------------------------ */

/* Write what is left of the message begun, as much as the descriptor takes now, SIGPIPE kept
 * from the process: a reader that closed is EPIPE here, and the run goes on. */
static void pipe_push(media_pipe *p)
{
    sigset_t pipe_set, old, pending;
    sigemptyset(&pipe_set);
    sigaddset(&pipe_set, SIGPIPE);
    pthread_sigmask(SIG_BLOCK, &pipe_set, &old);
    sigpending(&pending);
    const bool was_pending = sigismember(&pending, SIGPIPE);
    bool epipe = false;
    while (p->done < p->len) {
        ssize_t n = write(p->fd, p->msg + p->done, p->len - p->done);
        if (n > 0) {
            p->done += (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0 && errno == EPIPE)
            epipe = true;
        if (epipe && p->fifo) {
            /* A FIFO's reader closed: the message begun is given up, and the FIFO is opened
             * again at a later message, for the next reader to start at a header. */
            close(p->fd);
            p->fd = -1;
            p->len = p->done = 0;
            break;
        }
        if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
            p->gone = true;
            uam_log(UAM_LOG_WARN, p->dom, "/%s: %s (every later %s is dropped)",
                    p->name ? p->name : "?", epipe ? "the reader has closed" : strerror(errno),
                    p->unit);
        }
        break;
    }
    if (epipe && !was_pending) {
        const struct timespec zero = { 0, 0 };
        while (sigtimedwait(&pipe_set, NULL, &zero) < 0 && errno == EINTR)
            ;
    }
    pthread_sigmask(SIG_SETMASK, &old, NULL);
}

uint8_t *media_pipe_begin(media_pipe *p, size_t len)
{
    if (p->gone)
        return NULL;
    if (p->done < p->len) {   /* a message begun: finish it first; this one waits for nothing */
        pipe_push(p);
        return NULL;
    }
    if (p->fd < 0) {   /* a FIFO no reader had open */
        p->fd = open(p->fifo, O_WRONLY | O_NONBLOCK | O_CLOEXEC);
        if (p->fd < 0) {
            if (errno != ENXIO) {
                p->gone = true;
                uam_log(UAM_LOG_WARN, p->dom, "/%s: cannot open %s: %s (every later %s is "
                        "dropped)", p->name ? p->name : "?", p->fifo, strerror(errno), p->unit);
            }
            return NULL;
        }
    }
    return media_buf_at_least((void **)&p->msg, &p->cap, len);
}

bool media_pipe_send(media_pipe *p, size_t len)
{
    p->len = len;
    p->done = 0;
    pipe_push(p);
    if (p->done == 0) {   /* no room at all (or no reader any more): dropped whole */
        p->len = 0;
        return false;
    }
    return !p->gone;
}

static int64_t now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

bool media_pipe_send_all(media_pipe *p, size_t len, int timeout_ms)
{
    p->len = len;
    p->done = 0;
    pipe_push(p);
    int64_t since = now_ms();
    while (!p->gone && p->fd >= 0 && p->done < p->len) {
        const int64_t left = since + timeout_ms - now_ms();
        if (left <= 0) {
            p->gone = true;
            uam_log(UAM_LOG_WARN, p->dom, "/%s: the reader took nothing for %d.%d s (every later "
                    "%s is dropped)", p->name ? p->name : "?", timeout_ms / 1000,
                    timeout_ms % 1000 / 100, p->unit);
            break;
        }
        struct pollfd pf = { .fd = p->fd, .events = POLLOUT };
        const size_t before = p->done;
        if (poll(&pf, 1, (int)left) > 0)
            pipe_push(p);
        if (p->done > before)
            since = now_ms();
    }
    return !p->gone && p->done == p->len;
}

void media_pipe_close(media_pipe *p)
{
    /* The rest of a message begun, a second at most, so that the stream ends whole. */
    for (int waited = 0; p->fd >= 0 && !p->gone && p->done < p->len && waited < 1000; ) {
        struct pollfd pf = { .fd = p->fd, .events = POLLOUT };
        if (poll(&pf, 1, 50) == 0)
            waited += 50;
        pipe_push(p);
    }
    if (p->own && p->fd >= 0)
        close(p->fd);
    p->fd = -1;
    free(p->fifo);
    p->fifo = NULL;
    free(p->msg);
    p->msg = NULL;
}

bool media_pipe_open_path(media_pipe *p, const char *dom, const char *unit, const char *path)
{
    *p = (media_pipe){ .dom = dom, .unit = unit, .fd = -1, .own = true };
    if (!path || !*path) {
        uam_log(UAM_LOG_ERROR, dom, "pipe:PATH: the path is empty");
        return false;
    }
    struct stat st;
    if (stat(path, &st) == 0 && S_ISFIFO(st.st_mode)) {
        char *fifo = strdup(path);
        int fd = fifo ? open(path, O_WRONLY | O_NONBLOCK | O_CLOEXEC) : -1;
        if (!fifo || (fd < 0 && errno != ENXIO)) {
            uam_log(UAM_LOG_ERROR, dom, "cannot open %s: %s", path,
                    fifo ? strerror(errno) : "out of memory");
            free(fifo);
            return false;
        }
        p->fd = fd;
        p->fifo = fifo;
        return true;
    }
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_NONBLOCK | O_CLOEXEC, 0644);
    if (fd < 0) {
        uam_log(UAM_LOG_ERROR, dom, "cannot open %s: %s", path, strerror(errno));
        return false;
    }
    p->fd = fd;
    return true;
}

bool media_pipe_open_fd(media_pipe *p, const char *dom, const char *unit, int fd)
{
    *p = (media_pipe){ .dom = dom, .unit = unit, .fd = -1 };
    int fl = fd >= 0 ? fcntl(fd, F_GETFL) : -1;
    if (fl < 0 || (fl & O_ACCMODE) == O_RDONLY) {
        uam_log(UAM_LOG_ERROR, dom, "fd:%d: %s", fd, fl < 0 ? "not an open descriptor"
                : "not open for writing");
        return false;
    }
    fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    p->fd = fd;
    return true;
}
