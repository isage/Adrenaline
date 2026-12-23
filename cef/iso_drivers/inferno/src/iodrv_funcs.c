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
#include <pspiofilemgr_kernel.h>
#include <pspkernel.h>
#include <pspreg.h>
#include <psprtc.h>
#include <pspsysmem.h>
#include <pspthreadman_kernel.h>
#include <pspumd.h>
#include <psputilsforkernel.h>

#include <cfwmacros.h>
#include <isoctrl.h>
#include <systemctrl.h>
#include <systemctrl_se.h>

#include <adrenaline_log.h>

#include "inferno.h"
#ifdef ADRENALINE_CHD
#include <libchd.h>
#endif

/*
    UMD access RAW routine

    lba_param[0] = 0 , unknown
    lba_param[1] = cmd,3 = ctrl-area , 0 = data-read
    lba_param[2] = top of LBA
    lba_param[3] = total LBA size
    lba_param[4] = total byte size
    lba_param[5] = byte size of center LBA
    lba_param[6] = byte size of start  LBA
    lba_param[7] = byte size of last   LBA
 */
struct LbaParams {
    int unknown1; // 0
    int cmd; // 4
    int lba_top; // 8
    int lba_size; // 12
    int byte_size_total;  // 16
    int byte_size_centre; // 20
    int byte_size_start; // 24
    int byte_size_last;  // 28
};

struct IsoOpenSlot {
    int enabled;
    u32 offset;
    u32 last_read_byte_pos;
};

struct IoIoctlSeekCmd {
    SceOff offset;
    u32 unk;
    u32 whence;
};

SceUID g_umd9660_sema_id = -1;
SceUID g_mount_thid = -1;

static struct IsoOpenSlot g_open_slot[MAX_FILES_NR];

void *g_sector_buf = NULL;

// it's the serial of Coded arms
static const char *g_umd_ids[] = {
    "ULES-00124",
    "ULUS-10019",
    "ULJM-05024",
    "ULAS-42009",
};

static const char *g_djmax_umd_ids[] = {
    "ULKS-46116", "ULKS-46189", "ULJM-06034", "ULKS-46190", "ULKS-46191",
    "ULKS-46240", "ULKS-46236", "ULUS-10538", "ULJM-05836",
};

static u32 g_head_pos = 0;
int g_game_fix_type = 0;

int isoReadPrimaryVolumeDescriptor() {
    if (g_sector_buf == NULL) {
        return SCE_ENOMEM;
    }

    IoReadArg read_arg = {
        .offset = 0x8000,
        .address = g_sector_buf,
        .size = ISO_SECTOR_SIZE,
    };

    int stack_size = 0x2000;
#ifdef ADRENALINE_CHD
    if (chd_is_path(g_iso_fn)) {
        stack_size = 0x4000;
    }
#endif
    int ret = sceKernelExtendKernelStack(stack_size, (void *)iso_read, &read_arg);
    if (ret != ISO_SECTOR_SIZE) {
        logmsg("[ERROR]: %s: Failed to read Primary Volume Descriptor: 0x%08X\n", __func__, ret);
        return (ret < 0) ? ret : SCE_EIO;
    }

    u8 *pvd = (u8 *)g_sector_buf;
    g_game_fix_type = 0;

    for (int i = 0; i < NELEMS(g_umd_ids); ++i) {
        if (memcmp(pvd + 0x00000373, g_umd_ids[i], 10) == 0) {
            g_game_fix_type = 1;
            return 0;
        }
    }

    for (int i = 0; i < NELEMS(g_djmax_umd_ids); ++i) {
        if (memcmp(pvd + 0x00000373, g_djmax_umd_ids[i], 10) == 0) {
            g_game_fix_type = 3;
            return 0;
        }
    }

    // NPUG-80086: FLOW -Life Could be Simple-
    if (memcmp(pvd + 0x00000373, "NPUG-80086", 10) == 0) {
        g_game_fix_type = 2;
    }

    return 0;
}

void isoResetReadPos(void) {
    g_head_pos = 0;
    g_cur_offset = 0;
    g_last_read_offset = 0;
}

int inferno_mount(SceSize args, void *arg) {
    int retries = 0;

    while (0 == g_iso_opened && retries < 16) {
        if (sceKernelWaitSema(g_umd9660_sema_id, 1, 0) >= 0) {
            if (0 == g_iso_opened) {
                iso_open();
            }
            sceKernelSignalSema(g_umd9660_sema_id, 1);
        }
        if (0 == g_iso_opened) {
            retries++;
            sceKernelDelayThread(20000);
        }
    }

    if (!g_iso_opened) {
        sceKernelExitDeleteThread(0);
        return 0;
    }

    isoReadPrimaryVolumeDescriptor();

    sceUmdSetDriveStatus(PSP_UMD_PRESENT | PSP_UMD_INITED);
    sceKernelExitDeleteThread(0);
    return 0;
}

static int IoInit(PspIoDrvArg *arg) {
    void *p;
    if (g_sector_buf == NULL) {
        p = oe_malloc(ISO_SECTOR_SIZE);

        if (p == NULL) {
            return -1;
        }

        g_sector_buf = p;
    }

    if (g_umd9660_sema_id < 0) {
        g_umd9660_sema_id = sceKernelCreateSema("EcsUmd9660DeviceFile", 0, 1, 1, 0);

        if (g_umd9660_sema_id < 0) {
            return g_umd9660_sema_id;
        }
    }

    memset(g_open_slot, 0, sizeof(g_open_slot));

    SceUID thid = sceKernelCreateThread("infernoMount", &inferno_mount, 0x18, 0x1000, 0, NULL);

    if (thid < 0) {
        return thid;
    }

    g_mount_thid = thid;
    sceKernelStartThread(thid, 0, NULL);

    return 0;
}

static int IoExit(PspIoDrvArg *arg) {
    SceUInt timeout = 500000;

    sceKernelWaitSema(g_umd9660_sema_id, 1, &timeout);
    iso_close();
    SAFE_FREE(g_sector_buf);
    sceKernelDeleteSema(g_umd9660_sema_id);
    g_umd9660_sema_id = -1;
    g_mount_thid = -1;

    return 0;
}

static int IoOpen(PspIoDrvFileArg *arg, char *file, int flags, SceMode mode) {
    int ret = sceKernelWaitSema(g_umd9660_sema_id, 1, NULL);

    if (ret < 0) {
        return -1;
    }

    int i = 0;
    do {
        i++;
        ret = iso_is_alive() ? 0 : -1;

        if (ret >= 0) {
            i = 0;
            break;
        } else {
            iso_open();
        }
    } while (i < 16);

    if (i == 16) {
        sceKernelSignalSema(g_umd9660_sema_id, 1);
        ret = SCE_ENODEV;
        goto exit;
    }

    for (i = 0; i < NELEMS(g_open_slot); ++i) {
        if (!g_open_slot[i].enabled) {
            break;
        }
    }

    if (i == NELEMS(g_open_slot)) {
        ret = sceKernelSignalSema(g_umd9660_sema_id, 1);

        if (ret < 0) {
            return -1;
        }

        return SCE_EMFILE;
    }

    arg->arg = (void *)i;
    g_open_slot[i].enabled = 1;
    g_open_slot[i].offset = 0;
    g_open_slot[i].last_read_byte_pos = g_head_pos;

    ret = sceKernelSignalSema(g_umd9660_sema_id, 1);

    if (ret < 0) {
        return -1;
    }

    ret = 0;

exit:
    return ret;
}

static int IoClose(PspIoDrvFileArg *arg) {
    int ret = sceKernelWaitSema(g_umd9660_sema_id, 1, 0);

    if (ret < 0) {
        return -1;
    }

    int offset = (int)arg->arg;

    int retv;
    if (!g_open_slot[offset].enabled) {
        retv = SCE_EINVAL;
    } else {
        g_open_slot[offset].enabled = 0;
        retv = 0;
    }

    ret = sceKernelSignalSema(g_umd9660_sema_id, 1);

    if (ret < 0) {
        return -1;
    }

    return retv;
}

static int IoRead(PspIoDrvFileArg *arg, char *data, int len) {
    int ret = sceKernelWaitSema(g_umd9660_sema_id, 1, 0);
    if (ret < 0) {
        ret = -1;
        goto exit;
    }

    int idx = (int)arg->arg;
    int offset = g_open_slot[idx].offset;

    ret = sceKernelSignalSema(g_umd9660_sema_id, 1);
    if (ret < 0) {
        ret = -1;
        goto exit;
    }

    u32 read_len = len;

    if (g_total_sectors < offset + len) {
        read_len = g_total_sectors - offset;
    }

    ret = sceKernelWaitSema(g_umd9660_sema_id, 1, 0);
    if (ret < 0) {
        ret = -1;
        goto exit;
    }

    // per-fd seek delay
    if (g_umd_seek && g_umd_delay_strat == UMD_DELAY_STRAT_PER_FD) {
        u32 read_byte_pos = offset * ISO_SECTOR_SIZE;
        u32 last = g_open_slot[idx].last_read_byte_pos;
        u32 diff = 0;
        if (last > read_byte_pos) {
            diff = last - read_byte_pos;
        } else {
            diff = read_byte_pos - last;
        }
        sceKernelDelayThread((diff * g_umd_seek) / 1024);
    }

    // per-fd speed delay
    if (g_umd_speed && g_umd_delay_strat == UMD_DELAY_STRAT_PER_FD) {
        sceKernelDelayThread(read_len * ISO_SECTOR_SIZE * g_umd_speed);
    }

    int retv = _isoReadUmdFileInner(offset * ISO_SECTOR_SIZE, data, read_len * ISO_SECTOR_SIZE);

    ret = sceKernelSignalSema(g_umd9660_sema_id, 1);
    if (ret < 0) {
        ret = -1;
        goto exit;
    }

    if (retv <= 0) {
        ret = retv;
        goto exit;
    }

    retv = retv / ISO_SECTOR_SIZE;
    ret = sceKernelWaitSema(g_umd9660_sema_id, 1, 0);
    if (ret < 0) {
        ret = -1;
        goto exit;
    }

    g_open_slot[idx].offset += retv;
    g_head_pos = (offset + retv) * ISO_SECTOR_SIZE;
    g_open_slot[idx].last_read_byte_pos = g_head_pos;

    ret = sceKernelSignalSema(g_umd9660_sema_id, 1);
    if (ret < 0) {
        ret = -1;
        goto exit;
    }

    ret = retv;

exit:
    logmsg3("[DEBUG]: %s: len 0x%08X -> 0x%08X\n", __func__, len, ret);
    return ret;
}

static SceOff IoLseek(PspIoDrvFileArg *arg, SceOff ofs, int whence) {
    int ret = sceKernelWaitSema(g_umd9660_sema_id, 1, NULL);

    if (ret < 0) {
        ret = -1;
        goto exit;
    }

    int idx = (int)arg->arg;

    if (whence == PSP_SEEK_SET) {
        g_open_slot[idx].offset = ofs;
    } else if (whence == PSP_SEEK_CUR) {
        g_open_slot[idx].offset += ofs;
    } else if (whence == PSP_SEEK_END) {
        /*
         * Original march33 code, is it buggy?
         * g_open_slot[idx].offset = g_total_sectors - (u32)ofs;
         */
        g_open_slot[idx].offset = g_total_sectors + ofs;
    } else {
        ret = sceKernelSignalSema(g_umd9660_sema_id, 1);

        if (ret < 0) {
            ret = -1;
            goto exit;
        }

        ret = SCE_EINVAL;
        goto exit;
    }

    if (g_total_sectors < g_open_slot[idx].offset) {
        g_open_slot[idx].offset = g_total_sectors;
    }

    ret = sceKernelSignalSema(g_umd9660_sema_id, 1);

    if (ret < 0) {
        ret = -1;
        goto exit;
    }

    ret = g_open_slot[idx].offset;

exit:
    logmsg3("[DEBUG]: %s: ofs=0x%08X, whence=%d -> 0x%08X\n", __func__, (uint)ofs, whence, ret);

    if (ret >= 0 && g_umd_delay_strat == UMD_DELAY_STRAT_GLOBAL) {
        g_cur_offset = ret * ISO_SECTOR_SIZE;
    }

    return ret;
}

static int IoIoctl(
    PspIoDrvFileArg *arg, unsigned int cmd, void *indata, int inlen, void *outdata, int outlen
) {
    int ret;

    int idx = (int)arg->arg;

    if (cmd == 0x01F010DB) {
        ret = 0;
        goto exit;
    } else if (cmd == 0x01D20001) {
        /* added more data len checks */
        if (outdata == NULL || outlen < 4) {
            ret = SCE_EINVAL;
            goto exit;
        }

        /* Read fd current offset */
        ret = sceKernelWaitSema(g_umd9660_sema_id, 1, NULL);

        if (ret < 0) {
            ret = -1;
            goto exit;
        }

        VWRITE32((u32)outdata, g_open_slot[idx].offset);
        ret = sceKernelSignalSema(g_umd9660_sema_id, 1);

        if (ret < 0) {
            ret = -1;
            goto exit;
        }

        ret = 0;
        goto exit;
    } else if (cmd == 0x01F100A6) {
        /* UMD file seek whence */
        struct IoIoctlSeekCmd *seek_cmd;

        if (indata == NULL || inlen < sizeof(struct IoIoctlSeekCmd)) {
            ret = SCE_EINVAL;
            goto exit;
        }

        seek_cmd = (struct IoIoctlSeekCmd *)indata;
        ret = IoLseek(arg, seek_cmd->offset, seek_cmd->whence);

        if (ret >= 0) {
            ret = 0;
        }
        goto exit;
    } else if (cmd == 0x01F30003) {
        u32 len;

        if (indata == NULL || inlen < 4) {
            ret = SCE_EINVAL;
            goto exit;
        }

        len = *(u32 *)indata;

        if (outdata == NULL || outlen < len) {
            ret = SCE_EINVAL;
            goto exit;
        }

        ret = IoRead(arg, outdata, len);

        if (g_game_fix_type == 3) {
            sceKernelDelayThread(55000);
        }

        goto exit;
    }

    logmsg("[ERROR]: %s: Unknown ioctl 0x%08X\n", __func__, cmd);
    ret = SCE_ENOSYS;
exit:
    logmsg3("[DEBUG]: %s: cmd:0x%08X -> 0x%08X\n", __func__, cmd, ret);
    return ret;
}

static int
umd_devctl_read(PspIoDrvFileArg *arg, void *outdata, int outlen, struct LbaParams *param) {
    u32 byte_size_total = param->byte_size_total;

    if (outlen < byte_size_total) {
        return SCE_ENOBUFS;
    }

    u32 lba_top = param->lba_top;
    u32 byte_size_start = param->byte_size_start;

    u32 offset;
    if (!byte_size_start) {
        offset = lba_top * ISO_SECTOR_SIZE;
    } else if (param->byte_size_centre) {
        offset = lba_top * ISO_SECTOR_SIZE - byte_size_start + ISO_SECTOR_SIZE;
    } else if (!param->byte_size_last) {
        offset = lba_top * ISO_SECTOR_SIZE + byte_size_start;
    } else {
        offset = lba_top * ISO_SECTOR_SIZE - byte_size_start + ISO_SECTOR_SIZE;
    }

    int ret = sceKernelWaitSema(g_umd9660_sema_id, 1, 0);
    if (ret < 0) {
        return -1;
    }

    int idx = arg != NULL ? (int)arg->arg : -1;
    u32 last_read_byte_pos = g_head_pos;

    if (idx >= 0 && idx < MAX_FILES_NR) {
        last_read_byte_pos = g_open_slot[idx].last_read_byte_pos;
    }

    if (g_umd_seek && g_umd_delay_strat == UMD_DELAY_STRAT_PER_FD) {
        u32 diff;
        if (last_read_byte_pos > offset) {
            diff = last_read_byte_pos - offset;
        } else {
            diff = offset - last_read_byte_pos;
        }
        sceKernelDelayThread((diff * g_umd_seek) / 1024);
    }

    if (g_umd_speed && g_umd_delay_strat == UMD_DELAY_STRAT_PER_FD) {
        sceKernelDelayThread(byte_size_total * g_umd_speed);
    }

    ret = _isoReadUmdFileInner(offset, outdata, byte_size_total);

    if (ret > 0 && g_umd_delay_strat == UMD_DELAY_STRAT_PER_FD) {
        u32 new_position = offset + ret;

        g_head_pos = new_position;

        /*
         * Do not change the descriptor's logical offset.
         * Only update its simulated physical read position.
         */
        if (idx >= 0 && idx < MAX_FILES_NR) {
            g_open_slot[idx].last_read_byte_pos = new_position;
        }
    }

    if (sceKernelSignalSema(g_umd9660_sema_id, 1) < 0) {
        return -1;
    }

    return ret;
}

static int IoDevctl(
    PspIoDrvFileArg *arg, const char *devname, unsigned int cmd, void *indata, int inlen,
    void *outdata, int outlen
) {
    int ret;

    if (cmd == 0x01F00003) {
        ret = 0;
        goto exit;
    } else if (cmd == 0x01F010DB) {
        ret = 0;
        goto exit;
    } else if (cmd == 0x01F20001) {
        // get UMD disc type
        VWRITE32((u32)(outdata), -1);
        VWRITE32((u32)(outdata + 4), g_disc_type);

        ret = 0;
        goto exit;
    } else if (cmd == 0x01F100A3) {
        /* missing cmd in march33, seek UMD disc (raw). */
        if (indata == NULL || inlen < 4) {
            ret = SCE_EINVAL;
            goto exit;
        }

        ret = 0;
        goto exit;
    } else if (cmd == 0x01F100A4) {
        u32 lba;
        u32 sector;

        /* missing cmd in march33, prepare UMD data into cache */
        if (indata == NULL || inlen < 16) {
            ret = SCE_EINVAL;
            goto exit;
        }

        lba = ((u32 *)(indata))[1];
        sector = ((u32 *)(indata))[3];
        infernoCacheAdd(lba * ISO_SECTOR_SIZE, sector * ISO_SECTOR_SIZE);
        ret = 0;
        goto exit;
    } else if (cmd == 0x01F300A5) {
        u32 lba;
        u32 sector;

        /* missing cmd in march33, prepare UMD data into cache */
        if (indata == NULL || inlen < 16) {
            ret = SCE_EINVAL;
            goto exit;
        }

        if (outdata == NULL || outlen < 4) {
            ret = SCE_EINVAL;
            goto exit;
        }

        lba = ((u32 *)(indata))[1];
        sector = ((u32 *)(indata))[3];
        infernoCacheAdd(lba * ISO_SECTOR_SIZE, sector * ISO_SECTOR_SIZE);

        VWRITE32((u32)outdata, 1);

        ret = 0;
        goto exit;
    } else if (cmd == 0x01F300A7 || cmd == 0x01F300A8 || cmd == 0x01F300A9) {
        /* missing cmd in march33, cache control */
        if (indata == NULL || inlen < 4) {
            ret = SCE_EINVAL;
            goto exit;
        }

        ret = 0;
        goto exit;
    } else if (cmd == 0x01F20002 || cmd == 0x01F20003) {
        VWRITE32((u32)(outdata), g_total_sectors);

        ret = 0;
        goto exit;
    } else if (cmd == 0x01E18030) {
        ret = 1;
        goto exit;
    } else if (cmd == 0x01E180D3) {
        ret = SCE_ENOSYS;
        goto exit;
    } else if (cmd == 0x01E080A8) {
        ret = SCE_ENOSYS;
        goto exit;
    } else if (cmd == 0x01E28035) {
        /* Added check for outdata */
        if (outdata == NULL || outlen < 4) {
            ret = SCE_EINVAL;
            goto exit;
        }

        VWRITE32((u32)(outdata), (u32)g_sector_buf);

        ret = 0;
        goto exit;
    } else if (cmd == 0x01E280A9) {
        /* Added check for outdata */
        if (outdata == NULL || outlen < 4) {
            ret = SCE_EINVAL;
            goto exit;
        }

        VWRITE32((u32)(outdata), ISO_SECTOR_SIZE);

        ret = 0;
        goto exit;
    } else if (cmd == 0x01E38034) {
        if (indata == NULL || outdata == NULL) {
            ret = SCE_EINVAL;
            goto exit;
        }

        VWRITE32((u32)(outdata), 0);

        ret = 0;
        goto exit;
    } else if (cmd == 0x01E380C0 || cmd == 0X01F200A1 || cmd == 0x01F200A2) {
        /**
         * 0x01E380C0: read sectors general
         * 0x01F200A1: read sectors
         * 0x01F200A2: read sectors dircache
         */
        if (indata == NULL || outdata == NULL) {
            ret = SCE_EINVAL;
            goto exit;
        }

        ret = umd_devctl_read(arg, outdata, outlen, indata);
        goto exit;
    } else if (cmd == 0x01E38012) {
        int outlen2 = outlen;

        // loc_6E0
        if (outlen < 0) {
            outlen2 = outlen + 3;
        }

        memset(outdata, 0, outlen2);
        VWRITE32((u32)outdata, 0xE0000800);
        VWRITE32((u32)(outdata + 8), 0);
        VWRITE32((u32)(outdata + 0x1C), g_total_sectors)
        VWRITE32((u32)(outdata + 0x24), g_total_sectors)

        ret = 0;
        goto exit;
    } else {
        logmsg("[ERROR]: %s: Unknown cmd 0x%08X\n", __func__, cmd);
        ret = SCE_ENOSYS;
    }

exit:
    return ret;
}

static PspIoDrvFuncs g_drv_funcs = {
    .IoInit = &IoInit,
    .IoExit = &IoExit,
    .IoOpen = &IoOpen,
    .IoClose = &IoClose,
    .IoRead = &IoRead,
    .IoWrite = NULL,
    .IoLseek = &IoLseek,
    .IoIoctl = &IoIoctl,
    .IoRemove = NULL,
    .IoMkdir = NULL,
    .IoRmdir = NULL,
    .IoDopen = NULL,
    .IoDclose = NULL,
    .IoDread = NULL,
    .IoGetstat = NULL,
    .IoChstat = NULL,
    .IoRename = NULL,
    .IoChdir = NULL,
    .IoMount = NULL,
    .IoUmount = NULL,
    .IoDevctl = &IoDevctl,
    .IoUnk21 = NULL,
};

PspIoDrv g_iodrv = {
    .name = "umd",
    .dev_type = 4, // block device
    .size = 0x800,
    .name2 = "UMD9660",
    .funcs = &g_drv_funcs,
};
