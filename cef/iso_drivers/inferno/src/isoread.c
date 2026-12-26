/*
 * This file is part of PRO CFW.

 * PRO CFW is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.

 * PRO CFW is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with PRO CFW. If not, see <http://www.gnu.org/licenses/ .
 */

#include <string.h>

#include <psperror.h>
#include <pspiofilemgr.h>
#include <pspkernel.h>
#include <pspreg.h>
#include <pspsysmem.h>
#include <pspthreadman_kernel.h>
#include <pspumd.h>
#include <psputilsforkernel.h>

#include <cfwmacros.h>
#include <isoctrl.h>
#include <systemctrl.h>
// #include <systemctrl_se.h>
#include <adrenaline_log.h>

#include "../bits/iso_common.h"
#include "inferno.h"
#ifdef ADRENALINE_CHD
#include <libchd.h>
#endif

u8 g_umd_seek = 0;
u8 g_umd_speed = 0;
u8 g_umd_delay_strat = UMD_DELAY_STRAT_PER_FD;
u32 g_cur_offset = 0;
u32 g_last_read_offset = 0;

int (*iso_reader)(IoReadArg *args) = &iso_read;

int _isoReadUmdFileInner(u32 offset, void *ptr, u32 data_len) {
    g_read_arg.offset = offset;
    g_read_arg.address = ptr;
    g_read_arg.size = data_len;

    int stack_size = 0x2000;
#ifdef ADRENALINE_CHD
    if (chd_is_path(g_iso_fn)) {
        stack_size = 0x4000;
    }
#endif
    int ret = sceKernelExtendKernelStack(stack_size, (void *)iso_reader, &g_read_arg);

    if (g_umd_seek && g_umd_delay_strat == UMD_DELAY_STRAT_GLOBAL) {
        // simulate seek time
        u32 diff = 0;
        g_last_read_offset = offset + data_len;
        if (g_cur_offset > g_last_read_offset) {
            diff = g_cur_offset - g_last_read_offset;
        } else {
            diff = g_last_read_offset - g_cur_offset;
        }
        g_cur_offset = g_last_read_offset;
        u32 seek_time = (diff * g_umd_seek) / 1024;
        sceKernelDelayThread(seek_time);
    }
    if (g_umd_speed && g_umd_delay_strat == UMD_DELAY_STRAT_GLOBAL) {
        // simulate read time
        sceKernelDelayThread(data_len * g_umd_speed);
    }

    return ret;
}

int isoReadUmdFile(u32 offset, void *ptr, u32 data_len) {
    int ret = sceKernelWaitSema(g_umd9660_sema_id, 1, 0);

    if (ret < 0) {
        return -1;
    }

    int retv = _isoReadUmdFileInner(offset, ptr, data_len);

    ret = sceKernelSignalSema(g_umd9660_sema_id, 1);

    if (ret < 0) {
        return -1;
    }

    return retv;
}

void infernoSetUmdDelay(int seek, int speed) {
    g_umd_seek = seek;
    g_umd_speed = speed;
}

void isoSetUmdDelay(int seek, int speed, int strategy) {
    infernoSetUmdDelay(seek, speed);
    g_umd_delay_strat = strategy;
}

int isoReopenUmdFile(void) {
    int res = iso_open();
    sceKernelDelayThread(20000);
    return res;
}

int isoSwapUmdFile(const char *new_file_path, char *previous, SceSize previous_size) {
    if (new_file_path == NULL || new_file_path[0] == '\0') {
        return SCE_EINVAL;
    }

    u32 k1 = pspSdkSetK1(0);
    char old_path[MAX_ISO_PATH_SIZE] = {0};
    memcpy(old_path, g_iso_fn, MAX_ISO_PATH_SIZE);

    int was_active = (sceUmdGetDriveStat() & PSP_UMD_READY) != 0;

    // 1) Eject: deactivate disc0: and notify listeners that the disc is gone.
    int unassign_res = -1;
    if (was_active) {
        unassign_res = sceUmdDeactivate(1, "disc0:");
    }
    sceUmdSetDriveStatus(PSP_UMD_NOT_PRESENT | PSP_UMD_CHANGED);
    sceKernelDelayThread(300000);

    // Retry unassigning disc0: once XMB/apps have reacted to PSP_UMD_NOT_PRESENT
    // and closed any open handles, so sceIsofs_driver cleanly tears down its mount.
    if (unassign_res < 0 || HasInsertEjectCallback()) {
        sceIoUnassign("disc0:");
    }

    int still_mounted = HasInsertEjectCallback();

    // 2) Tear down old ISO state under the UMD semaphore.
    int locked = (g_umd9660_sema_id >= 0 && sceKernelWaitSema(g_umd9660_sema_id, 1, NULL) >= 0);

    // Close the FD and drop the mounts so no
    // stale ISOFileSystem/ISOBlockSystem survives.
    infernoCacheInvalidate();
    iso_close();

    if (locked) {
        sceKernelSignalSema(g_umd9660_sema_id, 1);
        locked = 0;
    }

    sceKernelDelayThread(100000);

    // 3) Point the driver at the new file, open it, and refresh the cached PVD
    // buffer (`g_sector_buf`) that sceIsofs_driver reads via devctl 0x01E28035.
    locked = (g_umd9660_sema_id >= 0 && sceKernelWaitSema(g_umd9660_sema_id, 1, NULL) >= 0);

    isoSetUmdFile(new_file_path);
    int res = iso_open();
    if (res >= 0) {
        infernoCacheInvalidate();
        isoResetReadPos();
        res = isoReadPrimaryVolumeDescriptor();
    }
    sceKernelDelayThread(20000);

    if (res < 0) {
        // Reset and reopen previous filepath
        iso_close();
        isoSetUmdFile(old_path);
        if (iso_open() >= 0) {
            infernoCacheInvalidate();
            isoResetReadPos();
            isoReadPrimaryVolumeDescriptor();
            if (g_iso_fd >= 0) {
                sceIoLseek32(g_iso_fd, 0, PSP_SEEK_SET);
            }
        }
        if (g_iso_fd >= 0) {
            sceIoLseek32(g_iso_fd, 0, PSP_SEEK_SET);
        }

        if (locked) {
            sceKernelSignalSema(g_umd9660_sema_id, 1);
        }

        if (was_active) {
            if (still_mounted) {
                NotifyInsertEject(1);
            }
            sceUmdActivate(1, "disc0:");
        }
        sceKernelDelayThread(20000);
        sceUmdSetDriveStatus(PSP_UMD_PRESENT | PSP_UMD_INITED | PSP_UMD_READY);
        sceKernelDelayThread(20000);
        logmsg("[ERROR]: %s: Failed to swap UMD file: %s: 0x%08X\n", __func__, new_file_path, res);

        pspSdkSetK1(k1);
        return res;
    }

    infernoSetDiscType(sctrlSEGetDiscType());
    if (g_iso_fd >= 0) {
        sceIoLseek32(g_iso_fd, 0, PSP_SEEK_SET);
    }

    if (locked) {
        sceKernelSignalSema(g_umd9660_sema_id, 1);
    }

    sceKernelDelayThread(20000);
    sceUmdSetDriveStatus(PSP_UMD_PRESENT | PSP_UMD_INITING | PSP_UMD_CHANGED);
    sceKernelDelayThread(200000);

    // If sceIsofs_driver stayed mounted because a handle kept disc0: busy,
    // notify its insert/eject callback so it reloads the PVD and path table.
    if (still_mounted) {
        NotifyInsertEject(1);
    }

    res = sceUmdActivate(1, "disc0:");
    if (res < 0) {
        logmsg("[ERROR]: %s: sceUmdActivate failed: 0x%08X\n", __func__, res);
    }

    sceKernelDelayThread(150000);
    sceUmdSetDriveStatus(PSP_UMD_PRESENT | PSP_UMD_INITED | PSP_UMD_READY | PSP_UMD_CHANGED);
    sceKernelDelayThread(50000);

    // Copy if possible
    if (previous != NULL && previous_size >= MAX_ISO_PATH_SIZE) {
        memcpy(previous, old_path, MAX_ISO_PATH_SIZE);
    }

    pspSdkSetK1(k1);
    logmsg("[INFO]: %s: UMD file swapped from `%s` to `%s`\n", __func__, old_path, new_file_path);
    return 0;
}
