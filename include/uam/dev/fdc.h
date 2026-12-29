/*
 * uam/dev/fdc.h - An 82077AA-compatible floppy disk controller (PC AT mode)
 * with up to two drives, data moved through an 8237 DMA channel (or by PIO
 * through the FIFO when software selects non-DMA mode).
 *
 * Views, mapped by the board:
 *   uam_fdc_regs(dev)  6 bytes: status A/B (read as 0xFF), digital output,
 *                      tape drive, main status (read) / data rate select
 *                      (write), data FIFO                    PC: 0x3F0-0x3F5
 *   uam_fdc_dir(dev)   1 byte: digital input (disk change) / configuration
 *                      control                                PC: 0x3F7
 * (0x3F6 belongs to the IDE controller on a PC.) The interrupt line is the
 * controller's INT (PC: IRQ 6), gated by DOR bit 3.
 *
 * Commands: SPECIFY, SENSE DRIVE STATUS, RECALIBRATE, SENSE INTERRUPT STATUS,
 * SEEK, READ DATA, WRITE DATA (with multi-track), READ ID, FORMAT TRACK,
 * VERSION, CONFIGURE, LOCK, DUMPREG, PERPENDICULAR MODE; anything else is an
 * invalid command (ST0 0x80). Media geometry comes from the image size (160 KB
 * to 2.88 MB formats); seeks and rotation take no time. A disk is write-protected where its
 * store is read-only.
 *
 * Disks (uam/media.h): what a drive may ever hold is declared before sealing, and put in and
 * taken out by uam_media_request in the run or uam_media_change from outside it, on the drive
 * uam_fdc_drive gives. Its name is NAME.a or NAME.b, for uam-run's --medium, the monitor's
 * `medium` and a log. At a change the drive's disk-change flag goes up, until a seek or a
 * recalibration with a disk in; a transfer through the FIFO from that drive ends abnormally
 * (ST1 missing address mark). A snapshot holds which disk is in and what was written to each;
 * of a drive with one disk, in it, what was written alone.
 *
 * Line ends (uam/wire.h): output "irq", the controller's INT.
 * Port ends (uam/port.h): needs "dma", required, of the type "i8237-dma"
 * (uam/dev/i8237.h): the DMA channel its transfers go through (PC: "dma:ch2").
 */
#ifndef UAM_DEV_FDC_H
#define UAM_DEV_FDC_H

#include "uam/blockdev.h"
#include "uam/device.h"
#include "uam/machine.h"
#include "uam/media.h"
#include "uam/signal.h"

/* A controller in m; NULL with the reason logged. */
uam_device *uam_fdc_create(uam_machine *m, const char *name);
uam_device *uam_fdc_regs(uam_device *fdc);   /* the device itself */
uam_device *uam_fdc_dir(uam_device *fdc);
/* A disk drive 0 or 1 may hold, a store with sectors of 512 bytes, before sealing; `initial`: it
 * is in at power-on. As uam_media_declare; UAM_ERR_INVALID, logged, too: no such drive, a size
 * no format has. */
uam_status  uam_fdc_declare(uam_device *fdc, unsigned drive, uam_blockdev *bd, bool initial);
/* Drive 0 ("a") or 1 ("b"); NULL: no such drive. */
uam_media  *uam_fdc_drive(uam_device *fdc, unsigned drive);

#endif /* UAM_DEV_FDC_H */
