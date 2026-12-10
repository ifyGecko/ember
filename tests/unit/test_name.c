/*
 * test_name.c - Names in the tools (uam/name.h): a brick, a line end and a port end
 * found by [MACHINE/]BRICK[:END]; what is not found named, with what there is listed;
 * a bare name ambiguous in a world of two machines; an end that is both a line and a port;
 * the machine prefix checked; hart= and space= taken off a comma list by the one helper,
 * and resolved with their defaults on a machine of two harts in two spaces.
 */
#include <stdio.h>
#include <string.h>

#include "test_machine.h"
#include "uam/dev/uart16550.h"
#include "uam/isa/mips32.h"
#include "uam/isa/riscv.h"
#include "uam/name.h"

static int n_checks, n_failed;

#define CHECK(cond, ...) do {                                              \
        n_checks++;                                                        \
        if (!(cond)) {                                                     \
            n_failed++;                                                    \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);           \
            fprintf(stderr, __VA_ARGS__);                                  \
            fputc('\n', stderr);                                           \
        }                                                                  \
    } while (0)

/* One machine: bricks, ends, the machine prefix, the world's own bricks. */
static void test_one_machine(void)
{
    uam_machine *m = tm_new(&uam_isa_rv32);
    uam_world *w = uam_machine_world(m);
    uam_device *uart = uam_uart16550_create(m, "uart0", NULL);
    uam_brick *resets = uam_machine_resets(m);
    uam_brick *runner = uam_world_add_turn_runner(w, "turns");
    CHECK(m && uart && resets && runner, "a machine with a UART and its reset brick");
    uam_name_ref r;
    char err[400];

    CHECK(uam_name_resolve(w, NULL, "uart0", UAM_NAME_BRICK, &r, err, sizeof(err)) == UAM_OK
          && r.brick == &uart->brick && r.machine == m && !r.line && !r.port, "uart0: %s", err);
    CHECK(uam_name_resolve(w, NULL, "main/uart0", UAM_NAME_BRICK, &r, err, sizeof(err)) == UAM_OK
          && r.brick == &uart->brick, "main/uart0: %s", err);
    CHECK(uam_name_resolve(NULL, m, "hart0", UAM_NAME_BRICK, &r, err, sizeof(err)) == UAM_OK
          && r.brick == uam_hart_brick(uam_machine_hart(m, 0)), "hart0 in m: %s", err);
    CHECK(uam_name_resolve(w, NULL, "/turns", UAM_NAME_BRICK, &r, err, sizeof(err)) == UAM_OK
          && r.brick == runner && !r.machine, "/turns, a brick of the world: %s", err);

    /* Found, not found, with what there is. */
    CHECK(uam_name_resolve(w, NULL, "uart9", UAM_NAME_BRICK, &r, err, sizeof(err)) != UAM_OK
          && strstr(err, "no brick \"uart9\" in machine main")
          && strstr(err, "(bricks: hart0 ") && strstr(err, " uart0"), "uart9: %s", err);
    CHECK(uam_name_resolve(w, NULL, "other/uart0", UAM_NAME_BRICK, &r, err, sizeof(err)) != UAM_OK
          && strstr(err, "no machine \"other\" (machines: main)"), "other/uart0: %s", err);
    CHECK(uam_name_resolve(w, NULL, "/nosuch", UAM_NAME_BRICK, &r, err, sizeof(err)) != UAM_OK
          && strstr(err, "/nosuch") && strstr(err, "/turns"), "/nosuch: %s", err);

    /* Ends: a line, a port, an end that is both, one that is neither. */
    CHECK(uam_name_resolve(w, NULL, "uart0:irq", UAM_NAME_LINE, &r, err, sizeof(err)) == UAM_OK
          && r.line && uam_line_brick(r.line) == &uart->brick && !r.port, "uart0:irq: %s", err);
    CHECK(uam_name_resolve(w, NULL, "reset:system", UAM_NAME_LINE, &r, err, sizeof(err)) == UAM_OK
          && r.line && !r.port, "reset:system as a line: %s", err);
    CHECK(uam_name_resolve(w, NULL, "main/reset:system", UAM_NAME_PORT, &r, err, sizeof(err))
          == UAM_OK && r.port && !r.line, "main/reset:system as a port: %s", err);
    CHECK(uam_name_resolve(w, NULL, "reset:system", UAM_NAME_LINE | UAM_NAME_PORT, &r, err,
                           sizeof(err)) != UAM_OK && strstr(err, "both a line end and a port end"),
          "reset:system, either: %s", err);
    CHECK(uam_name_resolve(w, NULL, "uart0:tx", UAM_NAME_LINE | UAM_NAME_PORT, &r, err,
                           sizeof(err)) != UAM_OK && strstr(err, "uart0 has no line or port \"tx\"")
          && strstr(err, "lines: irq"), "uart0:tx: %s", err);
    CHECK(uam_name_resolve(w, NULL, "uart0:irq", UAM_NAME_BRICK, &r, err, sizeof(err)) != UAM_OK
          && strstr(err, "a brick is wanted"), "an end where a brick is wanted: %s", err);
    CHECK(uam_name_resolve(w, NULL, "uart0", UAM_NAME_LINE, &r, err, sizeof(err)) != UAM_OK
          && strstr(err, "BRICK:END"), "a brick where an end is wanted: %s", err);

    /* hart= and space= of the right kind only. */
    CHECK(uam_name_hart(m, "hart0", err, sizeof(err)) == uam_machine_hart(m, 0)
          && uam_name_hart(m, "main/hart0", err, sizeof(err)) == uam_machine_hart(m, 0),
          "hart0, main/hart0");
    CHECK(!uam_name_hart(m, "uart0", err, sizeof(err))
          && strstr(err, "hart=uart0: uart0 of main is a device, not a hart (harts: hart0)"),
          "a device is no hart: %s", err);
    CHECK(!uam_name_space(m, "bus9", err, sizeof(err))
          && strstr(err, "space=bus9: no brick \"bus9\" in machine main (spaces: bus)"),
          "space=bus9: %s", err);
    CHECK(!uam_name_hart(m, "x/hart0", err, sizeof(err)) && strstr(err, "no machine \"x\""),
          "hart=x/hart0: %s", err);
    tm_free(m);
}

/* Two machines: a bare name is ambiguous, a prefixed one is found, a selector takes its own
 * machine's harts only. */
static void test_two_machines(void)
{
    uam_world *w = uam_world_new();
    uam_machine *a = uam_machine_new(w, "a"), *b = uam_machine_new(w, "b");
    CHECK(a && b && uam_machine_add_hart(a, "hart0", &uam_isa_rv32)
          && uam_machine_add_hart(b, "hart0", &uam_isa_mips32)
          && uam_uart16550_create(a, "uart0", NULL) && uam_uart16550_create(b, "uart0", NULL)
          && uam_uart16550_create(b, "uart1", NULL), "two machines, a uart0 in each");
    uam_name_ref r;
    char err[400];
    CHECK(uam_name_resolve(w, NULL, "uart0", UAM_NAME_BRICK, &r, err, sizeof(err)) != UAM_OK
          && strstr(err, "several machines (machines: a b)") && strstr(err, "MACHINE/uart0")
          && strstr(err, "it is in a and b"), "uart0 is ambiguous: %s", err);
    CHECK(uam_name_resolve(w, NULL, "uart1", UAM_NAME_BRICK, &r, err, sizeof(err)) != UAM_OK
          && strstr(err, "it is in b)"), "uart1 needs its machine too: %s", err);
    CHECK(uam_name_resolve(w, NULL, "b/uart0", UAM_NAME_BRICK, &r, err, sizeof(err)) == UAM_OK
          && r.machine == b, "b/uart0: %s", err);
    CHECK(uam_name_resolve(w, a, "uart0", UAM_NAME_BRICK, &r, err, sizeof(err)) == UAM_OK
          && r.machine == a, "uart0 read in a: %s", err);
    CHECK(uam_name_hart(a, "a/hart0", err, sizeof(err)) == uam_machine_hart(a, 0)
          && !uam_name_hart(a, "b/hart0", err, sizeof(err))
          && strstr(err, "a hart of machine b, where one of a is wanted"), "b/hart0 for a: %s", err);
    uam_world_free(w);
}

/* The selectors taken off a comma list. */
static void test_take(void)
{
    uam_name_sel s;
    char err[200];
    char l1[] = "pc=0x10,hart=hart1, space = bus2 ,stop";
    CHECK(uam_name_take(l1, UAM_SEL_HART | UAM_SEL_SPACE, &s, err, sizeof(err))
          && !strcmp(l1, "pc=0x10,stop") && !strcmp(s.hart, "hart1") && !strcmp(s.space, "bus2"),
          "both taken: '%s' '%s' '%s' %s", l1, s.hart, s.space, err);
    char l2[] = "0x1000+16:w,name=x";
    CHECK(uam_name_take(l2, UAM_SEL_SPACE, &s, err, sizeof(err)) && !strcmp(l2, "0x1000+16:w,name=x")
          && !s.hart[0] && !s.space[0], "none: the list unchanged");
    char l3[] = "hart=main/hart0";
    CHECK(uam_name_take(l3, UAM_SEL_HART, &s, err, sizeof(err)) && !l3[0]
          && !strcmp(s.hart, "main/hart0"), "only a selector: nothing left");
    char l4[] = "blocks,space=bus";
    CHECK(!uam_name_take(l4, UAM_SEL_HART, &s, err, sizeof(err)) && strstr(err, "not space="),
          "a selector the option does not take: %s", err);
    char l5[] = "0x10,hart=a,hart=b";
    CHECK(!uam_name_take(l5, UAM_SEL_HART, &s, err, sizeof(err)) && strstr(err, "given twice"),
          "twice: %s", err);
    char l6[] = "0x10,hart=";
    CHECK(!uam_name_take(l6, UAM_SEL_HART, &s, err, sizeof(err)) && strstr(err, "no name"),
          "empty: %s", err);
    char l7[] = "0x10,harts=2,hartx=1";
    CHECK(uam_name_take(l7, UAM_SEL_HART, &s, err, sizeof(err)) && !strcmp(l7, "0x10,harts=2,hartx=1")
          && !s.hart[0], "other keys that start alike are kept");
}

/* hart= and space= resolved, with their defaults, on a machine whose second hart executes
 * in a space of its own. */
static void test_select(void)
{
    uam_machine *m = tm_new(&uam_isa_rv32);
    uam_hart *h1 = m ? uam_machine_add_hart(m, "dsp", &uam_isa_rv32) : NULL;
    uam_space *s2 = m ? uam_space_new(m, "local") : NULL;
    uam_space *s3 = m ? uam_space_new(m, "dma") : NULL;
    CHECK(h1 && s2 && s3 && uam_hart_set_space(h1, s2) == UAM_OK, "two harts in two spaces");
    uam_hart *h0 = uam_machine_hart(m, 0);
    uam_name_sel s = { 0 };
    uam_name_where wh;
    char err[300];
    CHECK(uam_name_select(m, &s, &wh, err, sizeof(err)) && !wh.hart
          && wh.space == uam_machine_space(m) && wh.xlate == h0, "none: every hart, the first space");
    strcpy(s.hart, "dsp");
    CHECK(uam_name_select(m, &s, &wh, err, sizeof(err)) && wh.hart == h1 && wh.space == s2
          && wh.xlate == h1, "hart=dsp: its space, through it: %s", err);
    s = (uam_name_sel){ 0 };
    strcpy(s.space, "local");
    CHECK(uam_name_select(m, &s, &wh, err, sizeof(err)) && !wh.hart && wh.space == s2
          && wh.xlate == h1, "space=local: through the hart that executes there: %s", err);
    strcpy(s.space, "dma");
    CHECK(uam_name_select(m, &s, &wh, err, sizeof(err)) && wh.space == s3 && !wh.xlate,
          "space=dma: no hart translates: %s", err);
    strcpy(s.hart, "hart0");
    strcpy(s.space, "local");
    CHECK(!uam_name_select(m, &s, &wh, err, sizeof(err))
          && strstr(err, "hart=hart0, space=local: hart0 executes in bus"), "unlike: %s", err);
    tm_free(m);
}

int main(void)
{
    test_one_machine();
    test_two_machines();
    test_take();
    test_select();
    printf("test_name: %d checks, %d failed\n", n_checks, n_failed);
    return n_failed ? 1 : 0;
}
