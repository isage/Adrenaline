#include <string.h>

#include <psperror.h>
#include <pspiofilemgr.h>

#include <adrenaline_log.h>
#include <systemctrl_se.h>

#include "../bits/iso_common.h"
#include "isofs_driver/umd9660_driver.h"

void VshCtrlSetUmdFile(const char *file) {
    sctrlSESetUmdFile(file);
    iso_close();
    strncpy(g_iso_fn, file, sizeof(g_iso_fn) - 1);
}

int Umd9660ReadSectors(int lba, int nsectors, void *buf) {
    if (g_iso_opened == 0) {
        for (int i = 0; i < 0x10; i++) {
            if (sceIoLseek32(g_iso_fd, 0, PSP_SEEK_CUR) >= 0) {
                break;
            }

            iso_open();
        }

        if (g_iso_opened == 0) {
            return SCE_ENODEV;
        }
    }

    IoReadArg read_arg = {
        .offset = lba * SECTOR_SIZE, .address = buf, .size = SECTOR_SIZE * nsectors
    };

    int read = iso_read(&read_arg);
    logmsg3(
        "[DEBUG]: %s: iso_read returned %d for lba=%d sectors=%d\n", __func__, read, lba,
        nsectors
    );
    if (read < 0) {
        return read;
    }

    if ((read % SECTOR_SIZE) != 0) {
        return SCE_EIO;
    }

    int sectors_read = read / SECTOR_SIZE;
    logmsg3("[DEBUG]: %s: returning %d sectors\n", __func__, sectors_read);
    return sectors_read;
}
