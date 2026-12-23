#include <string.h>

#include <psperror.h>
#include <pspiofilemgr.h>
#include <pspkernel.h>
#include <pspsdk.h>
#include <pspsysevent.h>
#include <pspthreadman_kernel.h>

#include <adrenaline_log.h>
#include <isoctrl.h>
#include <systemctrl_se.h>

#include "../bits/iso_common.h"
#include "malloc.h"
#include "mediaman.h"
#include "umd9660.h"
#include "umdman.h"
#ifdef ADRENALINE_CHD
#include <libchd.h>
#endif

void sceUmdSetDriveStatus(int status);

int g_game_group = 0;

static SceUID g_umd_sema = -1;
static int g_discsize = 0x7FFFFFFF;
static UmdFD g_descriptors[MAX_DESCRIPTORS];
static u8 *g_umdpvd = NULL;

static u8 g_umd_seek = 0;
static u8 g_umd_speed = 0;
static u8 g_umd_delay_strat = UMD_DELAY_STRAT_PER_FD;
static u32 g_cur_offset = 0;
static u32 g_last_read_offset = 0;

static u32 g_head_pos = 0;

#define N_GAME_GROUP1 4
#define N_GAME_GROUP2 1
#define N_GAME_GROUP3 9

static char *g_game_group1[N_GAME_GROUP1] = {
    "ULES-00124", "ULUS-10019", "ULJM-05024", "ULAS-42009" // Coded Arms
};

static char *g_game_group2[N_GAME_GROUP2] = {
    "TERTURADOR" // NPUG-80086 (flow PSN)
};

// DJ MAX
static const char *g_game_group3[N_GAME_GROUP3] = {
    "ULKS-46116", "ULKS-46189", "ULJM-06034", "ULKS-46190", "ULKS-46191",
    "ULKS-46240", "ULKS-46236", "ULUS-10538", "ULJM-05836",
};

#define LOCK()                                      \
    if (sceKernelWaitSema(g_umd_sema, 1, NULL) < 0) \
        return -1;

#define UNLOCK()                                \
    if (sceKernelSignalSema(g_umd_sema, 1) < 0) \
        return -1;

static int _isoReadUmdFileInner(u32 offset, void *ptr, u32 data_len) {
    g_read_arg.offset = offset;
    g_read_arg.address = ptr;
    g_read_arg.size = data_len;

    int stack_size = 0x2000;
#ifdef ADRENALINE_CHD
    if (chd_is_path(g_iso_fn)) {
        stack_size = 0x4000;
    }
#endif
    int ret = sceKernelExtendKernelStack(stack_size, (void *)iso_read, &g_read_arg);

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

// iso_read_with_stack
int isoReadUmdFile(u32 offset, void *buf, u32 outsize) {
    LOCK();

    int res = _isoReadUmdFileInner(offset, buf, outsize);

    UNLOCK();

    return res;
}

void isoSetUmdDelay(int seek, int speed, int strategy) {
    g_umd_seek = seek;
    g_umd_speed = speed;
    g_umd_delay_strat = strategy;
}

int isoReopenUmdFile(void) {
    int res = iso_open();
    sceKernelDelayThread(20000);
    return res;
}

static int umd_read_pvd(void) {
    if (g_umdpvd == NULL) {
        return SCE_ENOMEM;
    }

    IoReadArg read_arg = {
        .offset = 0x10 * SECTOR_SIZE,
        .address = g_umdpvd,
        .size = SECTOR_SIZE,
    };

    int stack_size = 0x2000;
#ifdef ADRENALINE_CHD
    if (chd_is_path(g_iso_fn)) {
        stack_size = 0x4000;
    }
#endif
    int ret = sceKernelExtendKernelStack(stack_size, (void *)iso_read, &read_arg);
    if (ret != SECTOR_SIZE) {
        logmsg("[ERROR]: %s: Failed to read PVD: 0x%08X\n", __func__, ret);
        return (ret < 0) ? ret : SCE_EIO;
    }

    char *gamecode = (char *)g_umdpvd + 0x373;
    g_game_group = 0;

    for (int i = 0; i < N_GAME_GROUP1; i++) {
        if (memcmp(gamecode, g_game_group1[i], 10) == 0) {
            g_game_group = 1;
            return 0;
        }
    }

    for (int i = 0; i < N_GAME_GROUP2; i++) {
        if (memcmp(gamecode, g_game_group2[i], 10) == 0) {
            g_game_group = 2;
            return 0;
        }
    }

    for (int i = 0; i < N_GAME_GROUP3; i++) {
        if (memcmp(gamecode, g_game_group3[i], 10) == 0) {
            g_game_group = 3;
            return 0;
        }
    }

    return 0;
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
    sceKernelDelayThread(150000);

    if (unassign_res < 0 || HasInsertEjectCallback()) {
        sceIoUnassign("disc0:");
    }

    int still_mounted = HasInsertEjectCallback();

    // 2) Tear down old ISO state under the UMD semaphore.
    int locked = (g_umd_sema >= 0 && sceKernelWaitSema(g_umd_sema, 1, NULL) >= 0);

    iso_close();

    if (locked) {
        sceKernelSignalSema(g_umd_sema, 1);
        locked = 0;
    }

    sceKernelDelayThread(50000);

    // 3) Point the driver at the new file, open it, and refresh the cached PVD.
    locked = (g_umd_sema >= 0 && sceKernelWaitSema(g_umd_sema, 1, NULL) >= 0);

    isoSetUmdFile(new_file_path);
    int res = iso_open();
    if (res >= 0) {
        g_head_pos = 0;
        g_cur_offset = 0;
        g_last_read_offset = 0;
        res = umd_read_pvd();
    }

    if (res < 0) {
        // Reset and reopen previous filepath
        iso_close();
        isoSetUmdFile(old_path);
        if (iso_open() >= 0) {
            g_head_pos = 0;
            g_cur_offset = 0;
            g_last_read_offset = 0;
            umd_read_pvd();
            if (g_iso_fd >= 0) {
                sceIoLseek32(g_iso_fd, 0, PSP_SEEK_SET);
            }
        }

        if (locked) {
            sceKernelSignalSema(g_umd_sema, 1);
        }

        if (was_active) {
            if (still_mounted) {
                NotifyInsertEjectCallback(1);
            }
            sceUmdActivate(1, "disc0:");
        }
        sceKernelDelayThread(20000);
        sceUmdSetDriveStatus(PSP_UMD_PRESENT | PSP_UMD_INITED | PSP_UMD_READY);
        logmsg("[ERROR]: %s: Failed to swap UMD file: %s: 0x%08X\n", __func__, new_file_path, res);

        pspSdkSetK1(k1);
        return res;
    }

    if (g_iso_fd >= 0) {
        sceIoLseek32(g_iso_fd, 0, PSP_SEEK_SET);
    }

    if (locked) {
        sceKernelSignalSema(g_umd_sema, 1);
    }

    sceKernelDelayThread(20000);

    if (still_mounted) {
        NotifyInsertEjectCallback(1);
    }

    res = sceUmdActivate(1, "disc0:");
    if (res < 0) {
        logmsg("[ERROR]: %s: sceUmdActivate failed: 0x%08X\n", __func__, res);
    }

    sceKernelDelayThread(20000);
    sceUmdSetDriveStatus(PSP_UMD_PRESENT | PSP_UMD_INITED | PSP_UMD_READY | PSP_UMD_CHANGED);

    // Copy if possible
    if (previous != NULL && previous_size >= MAX_ISO_PATH_SIZE) {
        memcpy(previous, old_path, MAX_ISO_PATH_SIZE);
    }

    logmsg("[INFO]: %s: UMD file swapped from `%s` to `%s`\n", __func__, old_path, new_file_path);
    pspSdkSetK1(k1);
    return 0;
}

static int umd_init(PspIoDrvArg *arg) {
    logmsg4("[INFO]: %s: start.\n", __func__);

    g_umdpvd = (u8 *)oe_malloc(SECTOR_SIZE);

    if (!g_umdpvd) {
        return -1;
    }

    g_umd_sema = sceKernelCreateSema("EcsUmd9660DeviceFile", 0, 1, 1, NULL);

    if (g_umd_sema < 0) {
        return g_umd_sema;
    }

    // No ISO when booting VSH or homebrew, don't wait for one
    while (g_iso_fn[0] != '\0' && !g_iso_opened) {
        logmsg4("[INFO]: %s: Attempting to open iso.\n", __func__);
        iso_open();
        sceKernelDelayThread(20000);
    }

    memset(&g_descriptors, 0, sizeof(g_descriptors));

    if (g_iso_opened) {
        umd_read_pvd();
    }

    logmsg4("[INFO]: %s: end.\n", __func__);
    return 0;
}

static int umd_exit(PspIoDrvArg *arg) {
    logmsg4("[INFO]: %s: start.\n", __func__);
    SceUInt timeout = 500000;

    sceKernelWaitSema(g_umd_sema, 1, &timeout);
    iso_close();

    if (g_umdpvd) {
        oe_free(g_umdpvd);
        g_umdpvd = NULL;
    }

    if (g_umd_sema >= 0) {
        sceKernelDeleteSema(g_umd_sema);
        g_umd_sema = -1;
    }

    logmsg4("[INFO]: %s: end.\n", __func__);
    return 0;
}

// static int umd_mount(PspIoDrvFileArg *arg) {
// 	return 0;
// }

// static int umd_umount(PspIoDrvFileArg *arg) {
// 	return 0;
// }

static int umd_open(PspIoDrvFileArg *arg, char *file, int flags, SceMode mode) {
    int res = 0;
    int i;
    for (i = 0; i < 0x10; i++) {
        if (!iso_is_alive()) {
            iso_open();
        } else {
            break;
        }
    }

    if (i == 0x10) {
        res = SCE_ENODEV;
        goto out;
    }

    LOCK();

    for (i = 0; i < MAX_DESCRIPTORS; i++) {
        if (!g_descriptors[i].busy) {
            break;
        }
    }

    if (i == MAX_DESCRIPTORS) {
        UNLOCK();
        res = SCE_EMFILE;
        goto out;
    }

    arg->arg = (void *)i;
    g_descriptors[i].busy = 1;
    g_descriptors[i].discpointer = 0;
    g_descriptors[i].last_read_byte_pos = g_head_pos;

    UNLOCK();

out:
    logmsg3(
        "[DEBUG]: %s: arg=0x%p, file=%s, flags=0x%08X, mode=0x%08X -> 0x%08X\n", __func__, arg,
        file, flags, mode, res
    );
    return res;
}

static int umd_close(PspIoDrvFileArg *arg) {
    int res = 0;
    int i = (int)arg->arg;

    LOCK();

    if (!g_descriptors[i].busy) {
        res = SCE_EINVAL;
    } else {
        g_descriptors[i].busy = 0;
    }

    UNLOCK();

    logmsg3("[DEBUG]: %s: arg=0x%p -> 0x%08X\n", __func__, arg, res);
    return res;
}

static int umd_read(PspIoDrvFileArg *arg, char *data, int len) {
    int i = (int)arg->arg;

    LOCK();

    int discpointer = g_descriptors[i].discpointer;

    UNLOCK();

    if (discpointer + len > g_discsize) {
        len = g_discsize - discpointer;
    }

    LOCK();

    // per-fd seek delay
    if (g_umd_seek && g_umd_delay_strat == UMD_DELAY_STRAT_PER_FD) {
        u32 read_byte_pos = discpointer * ISO_SECTOR_SIZE;
        u32 last = g_descriptors[i].last_read_byte_pos;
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
        sceKernelDelayThread(len * ISO_SECTOR_SIZE * g_umd_speed);
    }

    int res = _isoReadUmdFileInner(discpointer * SECTOR_SIZE, data, len * SECTOR_SIZE); //***

    if (res > 0) {
        res = res / SECTOR_SIZE;

        g_descriptors[i].discpointer += res;
        g_head_pos = (discpointer + res) * ISO_SECTOR_SIZE;
        g_descriptors[i].last_read_byte_pos = g_head_pos;
    }

    UNLOCK();

    logmsg3(
        "[DEBUG]: %s: arg=0x%p, data=%s, len=0x%08X -> 0x%08X\n", __func__, arg, data, len, res
    );
    return res;
}

static SceOff umd_lseek(PspIoDrvFileArg *arg, SceOff ofs, int whence) {
    int i = (int)arg->arg;

    LOCK();

    if (whence == PSP_SEEK_SET) {
        g_descriptors[i].discpointer = ofs;
    } else if (whence == PSP_SEEK_CUR) {
        g_descriptors[i].discpointer += ofs;
    } else if (whence == PSP_SEEK_END) {
        g_descriptors[i].discpointer = g_discsize + ofs;
    } else {
        UNLOCK();
        return SCE_EINVAL;
    }

    if (g_descriptors[i].discpointer > g_discsize) {
        g_descriptors[i].discpointer = g_discsize;
    }

    int res = g_descriptors[i].discpointer;

    UNLOCK();

    if (res >= 0 && g_umd_delay_strat == UMD_DELAY_STRAT_GLOBAL) {
        g_cur_offset = res;
    }

    logmsg3(
        "[DEBUG]: %s: arg=0x%p, ofs=0x%08llX, whence=0x%08X -> 0x%08X\n", __func__, arg, ofs,
        whence, res
    );
    return res;
}

typedef struct {
    SceOff sk_off;
    SceInt32 sk_reserved;
    SceInt32 sk_whence;
} SceUmdSeekParam;

static int umd_ioctl(
    PspIoDrvFileArg *arg, unsigned int cmd, void *indata, int inlen, void *outdata, int outlen
) {
    u32 *outdata32 = (u32 *)outdata;
    u32 *indata32 = (u32 *)indata;
    int i = (int)arg->arg;

    switch (cmd) {
        case 0x01d20001: // SCE_UMD_GET_FILEPOINTER
            {
                LOCK();

                outdata32[0] = g_descriptors[i].discpointer;

                UNLOCK();
                return 0;
            }

        case 0x01f010db:
            {
                return 0;
            }

        case 0x01f100a6: // SCE_UMD_SEEK_FILE
            {
                if (!indata || inlen < 4) {
                    return SCE_EINVAL;
                }

                SceUmdSeekParam *seekparam = (SceUmdSeekParam *)indata;

                SceOff res = umd_lseek(arg, seekparam->sk_off, seekparam->sk_whence);

                if (res >= 0) {
                    res = 0;
                }

                return (int)res;
            }

        case 0x01f30003: // SCE_UMD_UNCACHED_READ
            {
                if (!indata || inlen < 4) {
                    return SCE_EINVAL;
                }

                if (!outdata || outlen < indata32[0]) {
                    return SCE_EINVAL;
                }

                int res = umd_read(arg, outdata, indata32[0]);

                if (g_game_group == 3) {
                    sceKernelDelayThread(55000);
                }

                return res;
            }
    }

    logmsg("[ERROR]: %s: Unknown ioctl cmd 0x%08X\n", __func__, cmd);
    return SCE_ENOSYS;
}

static int ProcessDevctlRead(PspIoDrvFileArg *arg, void *outdata, int size, u32 *indata) {
    int datasize = indata[4]; // 0x10
    int lba = indata[2]; // 0x08
    int dataoffset = indata[6]; // 0x18

    int offset;

    if (size < datasize) {
        return SCE_ENOBUFS;
    }

    if (dataoffset == 0) {
        offset = lba * ISO_SECTOR_SIZE;
    } else if (indata[5] != 0) {
        offset = (lba * ISO_SECTOR_SIZE) - dataoffset + ISO_SECTOR_SIZE;
    } else if (indata[7] == 0) {
        offset = (lba * ISO_SECTOR_SIZE) + dataoffset;
    } else {
        offset = (lba * ISO_SECTOR_SIZE) - dataoffset + ISO_SECTOR_SIZE;
    }

    LOCK();

    int idx = arg != NULL ? (int)arg->arg : -1;
    u32 last_read_byte_pos = g_head_pos;

    if (idx >= 0 && idx < MAX_FILES_NR) {
        last_read_byte_pos = g_descriptors[idx].last_read_byte_pos;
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
        sceKernelDelayThread(datasize * g_umd_speed);
    }

    int ret = _isoReadUmdFileInner(offset, outdata, datasize);

    if (ret > 0 && g_umd_delay_strat == UMD_DELAY_STRAT_PER_FD) {
        u32 new_position = offset + ret;

        g_head_pos = new_position;

        /*
         * Do not change the descriptor's logical offset.
         * Only update its simulated physical read position.
         */
        if (idx >= 0 && idx < MAX_FILES_NR) {
            g_descriptors[idx].last_read_byte_pos = new_position;
        }
    }

    UNLOCK();

    return ret;
}

static int umd_devctl(
    PspIoDrvFileArg *arg, const char *devname, unsigned int cmd, void *indata, int inlen,
    void *outdata, int outlen
) {
    u32 *outdata32 = (u32 *)outdata;
    int res;

    // Devctl seen in np9660, and not in isofs:
    // 01e18024 -> return 0x80010086
    // 01e000d5 -> return 0x80010086
    // 01e18033 -> return 0x80010086
    // 01e180c1 -> return 0x80010086
    // 01e180d0 -> return 0x80010086
    // 01e180d6 -> return 0x80010086
    // 01f000a6 -> return 0x80010086

    switch (cmd) {
        case 0x01e28035:
            {
                *outdata32 = (u32)g_umdpvd;
                return 0;
            }

        case 0x01e280a9:
            {
                *outdata32 = ISO_SECTOR_SIZE;
                return 0;
            }

        case 0x01e380c0:
        case 0x01f200a1:
        case 0x01f200a2:
            {
                if (!indata || !outdata) {
                    return SCE_EINVAL;
                }

                res = ProcessDevctlRead(arg, outdata, outlen, indata);

                return res;
            }

        case 0x01e18030:
            {
                // region related
                return 1;
            }

        case 0x01e38012:
            {
                if (outlen < 0) {
                    outlen += 3;
                }

                memset(outdata32, 0, outlen);
                outdata32[0] = 0xe0000800;
                outdata32[7] = outdata32[9] = g_discsize;
                outdata32[2] = 0;

                return 0;
            }

        case 0x01e38034:
            {
                if (!indata || !outdata) {
                    return SCE_EINVAL;
                }

                *outdata32 = 0;

                return 0;
            }

        case 0x01f20001: /* get disc type */
            {
                outdata32[1] = 0x10; /* game */
                outdata32[0] = 0xFFFFFFFF;

                return 0;
            }

        case 0x01f00003:
            {
                return 0;
            }

        case 0x01f20002:
            {
                outdata32[0] = g_discsize;
                return 0;
            }

        case 0x01f20003:
            {
                *outdata32 = g_discsize;
                return 0;
            }

        case 0x01e180d3:
        case 0x01e080a8:
            {
                return SCE_ENOSYS;
            }

        case 0x01f100a3:
        case 0x01f100a4:
        case 0x01f010db:
            {
                return 0;
            }
    }

    logmsg("[ERROR]: %s: Unknown devctl cmd 0x%08X\n", __func__, cmd);
    // WriteFile("ms0:/unknown_devctl.bin", &cmd, 4);
    // WriteFile("ms0:/unknown_devctl_indata.bin", indata, inlen);

    return SCE_ENOSYS;
}

int sceUmd9660_driver_C0933C16() {
    return 0;
}

int sceUmd9660_driver_887C3193() {
    return 0;
}

int sceUmd9660_driver_7EB57F56() {
    return 0;
}

void sceUmd9660_driver_3CC9CE54() {}
void sceUmd9660_driver_FE3A8B67() {}

int sceNp9660_driver_B925CA6C() {
    return 0;
}

int sceNp9660_driver_8EF69DC6() {
    return 0;
}

int sceNp9660_driver_7A05EB3C(int *a0) {
    if (NULL != a0) {
        *a0 = 0;
    }
    return 0;
}

PspIoDrvFuncs umd_funcs = {umd_init,   umd_exit, umd_open, umd_close, umd_read, NULL, umd_lseek,
                           umd_ioctl,  NULL,     NULL,     NULL,      NULL,     NULL, NULL,
                           NULL,       NULL,     NULL,     NULL,      NULL,/*umd_mount,*/
                           NULL,/*umd_umount,*/
                           umd_devctl, NULL};

static PspIoDrv g_umd_driver = {"umd", 0x4, 0x800, "UMD9660", &umd_funcs};

int sceKernelSetQTGP3(const u8 *umdid);

static const u8 g_dummy_umd_id[16] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
                                      0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff};

static int SysEventHandler(int ev_id, char *ev_name, void *param, int *result) {
    if (ev_id == 0x400) {
        if (sceKernelWaitSema(g_umd_sema, 1, 0) >= 0) {
            UmdNotifyCallback(0x9);
        }
    } else if (ev_id == 0x400000) {
        if (sceKernelSignalSema(g_umd_sema, 1) >= 0) {
            UmdNotifyCallback(0x32);
        }
    }

    return 0;
}

static PspSysEventHandler g_event_handler = {
    .size = sizeof(PspSysEventHandler),
    .name = "march33SysEvent",
    .type_mask = 0x00FFFF00, // both suspend / resume
    .handler = &SysEventHandler,
};

int InitUmd9660() {
    int res;

    sceKernelRegisterSysEventHandler(&g_event_handler);

    // Get ISO path
    isoSetUmdFile(sctrlSEGetUmdFile());

    logmsg("[INFO]: Start UMDemu File: %s\n", g_iso_fn);

    res = sceIoAddDrv(&g_umd_driver);

    if (res < 0) {
        return res;
    }

    sceKernelSetQTGP3(g_dummy_umd_id);

    return 0;
}

int module_stop(SceSize args, void *argp) {
    sceKernelUnregisterSysEventHandler(&g_event_handler);
    sceIoDelDrv("umd");
    return 0;
}
