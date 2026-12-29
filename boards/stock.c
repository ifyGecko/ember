/*
 * stock.c - Registration of the stock boards (uam/boards.h).
 */
#include <stdio.h>
#include <string.h>

#include "uam/boards.h"
#include "uam/clock.h"
#include "uam/dev/uart16550.h"
#include "uam/hart.h"
#include "uam/world.h"

void uam_boards_register_stock(void)
{
    uam_board_register(&uam_board_rv32_ref);
    uam_board_register(&uam_board_mips_ref);
    uam_board_register(&uam_board_mipsel_ref);
    uam_board_register(&uam_board_arm_ref);
    uam_board_register(&uam_board_armeb_ref);
    uam_board_register(&uam_board_x86_64_ref);
    uam_board_register(&uam_board_ppc_ref);
    uam_board_register(&uam_board_ppc64_ref);
    uam_board_register(&uam_board_avr_ref);
    uam_board_register(&uam_board_avr32_ref);
    uam_board_register(&uam_board_pic_ref);
    uam_board_register(&uam_board_mcs51_ref);
    uam_board_register(&uam_board_pic32_ref);
    uam_board_register(&uam_board_m6502_ref);
    uam_board_register(&uam_board_z80_ref);
    uam_board_register(&uam_board_xtensa_ref);
    uam_board_register(&uam_board_xtensaeb_ref);
    uam_board_register(&uam_board_spu_ref);
}

static uam_status uart_input(void *ctx, uam_machine *m, const uint8_t *data, size_t len)
{
    (void)m;
    uam_uart16550_feed(ctx, data, len);   /* the excess is dropped, as on a real line */
    return UAM_OK;
}

uam_status uam_board_add_uart_input(uam_machine *m, const char *name, uam_device *uart)
{
    return uam_machine_add_input(m, name, uart_input, uart);
}

uam_status uam_board_open_disk(uam_machine *m, const uam_board_config *cfg, const char *key,
                               uint32_t sector_size, uam_blockdev **out)
{
    *out = NULL;
    const char *path = uam_board_config_option(cfg, key);
    if (!path)
        return UAM_OK;
    char mkey[64];
    snprintf(mkey, sizeof(mkey), "%s-mode", key);
    const char *mode = uam_board_config_option(cfg, mkey);
    unsigned flags = 0;   /* volatile */
    if (mode && strcmp(mode, "ro") == 0) {
        flags = UAM_BLK_READONLY;
    } else if (mode && strcmp(mode, "rw") == 0) {
        flags = UAM_BLK_WRITE_THROUGH;
    } else if (mode && strcmp(mode, "volatile") != 0) {
        uam_log(UAM_LOG_ERROR, "board", "%s=%s: volatile, rw or ro", mkey, mode);
        return UAM_ERR_INVALID;
    }
    *out = uam_blockdev_open_file(uam_machine_world(m), key, path, sector_size, flags);
    return *out ? UAM_OK : UAM_ERR_INVALID;
}

uam_status uam_board_clock_option(uam_machine *m, const uam_board_config *cfg)
{
    const char *v = uam_board_config_option(cfg, "clock");
    if (!v || !strcmp(v, "insn"))
        return UAM_OK;
    if (strcmp(v, "unit")) {
        uam_log(UAM_LOG_ERROR, "board", "clock=%s: insn or unit", v);
        return UAM_ERR_INVALID;
    }
    for (unsigned i = 0; i < uam_machine_nharts(m); i++) {
        uam_hart *h = uam_machine_hart(m, i);
        char name[96];
        snprintf(name, sizeof(name), "%s.clock", uam_brick_name(uam_hart_brick(h)));
        uam_clock *c = uam_cycle_clock(m, name, uam_machine_clock(m), 1, 1);
        uam_status st = c ? uam_hart_set_clock(h, c) : UAM_ERR_INVALID;
        if (st == UAM_OK)
            st = uam_hart_set_unit_cost(h, true);
        if (st != UAM_OK)
            return st;
    }
    return UAM_OK;
}
