/*
    Adrenaline ISO Common
    Copyright (C) 2025, GrayJack
    Copyright (C) 2021, PRO CFW
    Copyright (C) 2008, M33 Team Developers (Dark_Alex, adrahil, Mathieulh)

    This program is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 3 of the License, or
    (at your option) any later version.

    This program is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with this program.  If not, see <http://www.gnu.org/licenses/>.
*/

#include <psperror.h>
#include <pspsysmem_kernel.h>
#include <psptypes.h>
#include <psputilsforkernel.h>

#include <cfwmacros.h>
#include <systemctrl.h>
#include <systemctrl_se.h>

#ifdef __USE_USER_ALLOC
#include <vshctrl.h>
#endif

#include "iso_common.h"
#include <adrenaline_log.h>
#include <string.h>

#ifdef ADRENALINE_CHD
#include <limits.h>
#include <psploadcore.h>
#include <pspmodulemgr.h>
#include <pspsdk.h>
#include <libchd.h>

#define LIBCHD_PRX_PATH "flash0:/kd/libchd.prx"

static chd_data *g_iso_chd = NULL;

static int is_libchd_available(void) {
    return sceKernelFindModuleByName(LIBCHD_MODULE_NAME) != NULL;
}

static int ensure_libchd_available(const char *path) {
    if (is_libchd_available()) {
        return 1;
    }

    u32 k1 = pspSdkSetK1(0);
    SceUID modid = sceKernelLoadModule(LIBCHD_PRX_PATH, 0, NULL);
    if (modid >= 0) {
        int status = 0;
        SceSize arglen = (path != NULL) ? (SceSize)(strlen(path) + 1) : 0;
        int res = sceKernelStartModule(modid, arglen, (void *)path, &status, NULL);
        if (res < 0) {
            logmsg(
                "[ERROR]: %s: sceKernelStartModule(%s) failed: 0x%08X\n",
                __func__, LIBCHD_PRX_PATH, res
            );
            sceKernelUnloadModule(modid);
        }
    } else {
        logmsg(
            "[ERROR]: %s: sceKernelLoadModule(%s) failed: 0x%08X\n",
            __func__, LIBCHD_PRX_PATH, modid
        );
    }
    pspSdkSetK1(k1);

    return is_libchd_available();
}
#endif

// Iso filename
char g_iso_fn[256] = {0};
IoReadArg g_read_arg;
SceUID heapid = -1;
int g_iso_opened = 0;
SceUID g_iso_fd = -1;
int g_total_sectors = -1;

// ISO sector
char *g_sector_buffer = NULL;

// reader functions
static int g_is_compressed = 0;
static int g_max_retries = 16;
static int g_o_flags = 0xF0000 | PSP_O_RDONLY;

static int read_raw_data(void *arg, u8 *addr, u32 size, u32 offset);
static SceUID sceIoOpen_patched(const char *file, int flags, SceMode mode);

// ciso data
static CisoFile g_ciso_file = {
    .read_data = (void *)&read_raw_data,
#ifdef __USE_USER_ALLOC
    .memalign = &user_memalign,
    .free = &user_free,
#else
    .memalign = &oe_memalign,
    .free = &oe_free,
#endif
};

// for libcisoread
int zlib_inflate(void *dst, int dst_len, void *src) {
    return sceKernelDeflateDecompress(dst, dst_len, src, NULL);
}

// Fix non-Latin1 characters in ISO name
//
// Technically, EPI doesn't need this when the drive being used as Memory Stick
// is ExFAT and seems to force work with UTF8, but could be a issue if the drive
// being used is FAT32 (no, I won't format a drive to FAT32 on a VITA just to
// test if the bug happens in such edge case).
//
// That also helps in the case someone want's to use this code for real PSP
// hardware, where it is a known issue.
static SceUID sceIoOpen_patched(const char *file, int flags, SceMode mode) {
    static int (*_sceKernelSetCompiledSdkVersion)(int) = NULL;

    // Save the sdk version of the title and set to 6.60 to enable UTF8 support
    // on `sceIo*` functions.
    u32 sdk_ver = sceKernelGetCompiledSdkVersion();

    if (_sceKernelSetCompiledSdkVersion == NULL) {
        _sceKernelSetCompiledSdkVersion =
            (void *)sctrlHENFindFunction("sceSystemMemoryManager", "SysMemUserForUser", 0x7591C7DB);
    }
    _sceKernelSetCompiledSdkVersion(FW_660);

    SceUID res = sceIoOpen(file, flags, mode);

    // Return to the previous value to avoid savedata issues on titles.
    _sceKernelSetCompiledSdkVersion(sdk_ver);
    return res;
}

static void wait_until_ms0_ready(void) {
    int ret, status = 0;

    if (sceKernelApplicationType() == PSP_INIT_KEYCONFIG_VSH) {
        g_o_flags = PSP_O_RDONLY;
        g_max_retries = 10;
        return; // no wait on VSH
    }

    const char *drvname =
        ((g_iso_fn[0] == 'm' || g_iso_fn[0] == 'M') && (g_iso_fn[1] == 's' || g_iso_fn[1] == 'S'))
            ? "mscmhc0:"
            : "mscmhcemu0:";

    while (1) {
        ret = sceIoDevctl(drvname, 0x02025801, 0, 0, &status, sizeof(status));

        if (ret < 0) {
            sceKernelDelayThread(20000);
            continue;
        }

        if (status == 4) {
            break;
        }

        sceKernelDelayThread(20000);
    }
}

static int reopen_raw_iso_file(void) {
    wait_until_ms0_ready();

    if (g_iso_fd >= 0) {
        sceIoClose(g_iso_fd);
    }

    g_iso_fd = sceIoOpen_patched(g_iso_fn, g_o_flags, 0777);
    if (g_iso_fd < 0) {
        return g_iso_fd;
    }

    g_ciso_file.reader_arg = (void *)g_iso_fd;
    return 0;
}

#ifdef DEBUG
static int io_calls = 0;
#endif

static int read_raw_data(void *arg, u8 *addr, u32 size, u32 offset) {
#ifdef DEBUG
    io_calls++;
#endif

    int ret = SCE_ENODEV;
    for (int i = 0; i < g_max_retries; ++i) {
        SceOff ofs = sceIoLseek(g_iso_fd, offset, PSP_SEEK_SET);
        if (ofs < 0) {
            ret = (int)ofs;
            logmsg(
                "[ERROR]: %s: %s(%d) lseek retry %d error 0x%08X\n", __func__, g_iso_fn, g_iso_fd,
                i, ret
            );
        } else {
            ret = sceIoRead(g_iso_fd, addr, size);
            if (ret >= 0) {
                return ret;
            }

            logmsg("[ERROR] %s: %s read retry %d error 0x%08X\n", __func__, g_iso_fn, i, ret);
        }

        int reopen_res = reopen_raw_iso_file();
        if (reopen_res < 0) {
            logmsg(
                "[ERROR]: %s: %s reopen retry %d error 0x%08X\n", __func__, g_iso_fn, i, reopen_res
            );
        }

#ifdef __READ_RAW_DELAY_THREAD
        sceKernelDelayThread(100000);
#endif // __READ_RAW_DELAY_THREAD
    }

    return ret;
}

#ifndef __ISO_EXTRA__
static
#endif // __ISO_EXTRA__
    int iso_alloc() {
#ifdef __USE_USER_ALLOC
    // allocate iso sector buffer
    if (g_sector_buffer == NULL) {
        g_sector_buffer = user_malloc(ISO_SECTOR_SIZE);
        if (g_sector_buffer == NULL) {
            return -6;
        }
    }
#else
    // lets use our own heap so that kram usage depends on game format (less heap needed for
    // systemcontrol; better memory management)
    if (heapid < 0) {
        heapid = sceKernelCreateHeap(
            PSP_MEMORY_PARTITION_KERNEL, ISO_SECTOR_SIZE + 64, 1, "InfernoHeap"
        );
        if (heapid < 0) {
            return -5;
        }

        // allocate iso sector buffer
        g_sector_buffer = sceKernelAllocHeapMemory(heapid, ISO_SECTOR_SIZE);
        if (g_sector_buffer == NULL) {
            return -6;
        }
    }
#endif // __USE_USER_ALLOC

    return 0;
}

#ifndef __ISO_EXTRA__
static
#endif // __ISO_EXTRA__
    void iso_free() {
#ifdef __USE_USER_ALLOC
    if (g_is_compressed) {
        ciso_close(&g_ciso_file);
    }
    if (g_sector_buffer != NULL) {
        user_free(g_sector_buffer);
    }
#else
    if (g_is_compressed) {
        ciso_close(&g_ciso_file);
    }
    if (heapid >= 0) {
        if (g_sector_buffer != NULL) {
            sceKernelFreeHeapMemory(heapid, g_sector_buffer);
        }
        sceKernelDeleteHeap(heapid);
    }
#endif // __USE_USER_ALLOC
    heapid = -1;
    g_sector_buffer = NULL;
}

int iso_open(void) {
    if (g_iso_fn[0] == 0) {
        return SCE_EINVAL;
    }

#ifdef ADRENALINE_CHD
    if (g_iso_chd != NULL) {
        chd_data_close(g_iso_chd);
        g_iso_chd = NULL;
        if (!chd_is_path(g_iso_fn) && is_libchd_available()) {
            chd_data_kernel_shutdown();
        }
    }
#endif

    wait_until_ms0_ready();
    if (g_iso_fd >= 0) {
        sceIoClose(g_iso_fd);
        g_iso_fd = -1;
    }
    g_iso_opened = 0;
    g_is_compressed = 0;

#ifdef ADRENALINE_CHD
    if (chd_is_path(g_iso_fn)) {
        if (!ensure_libchd_available(g_iso_fn)) {
            g_total_sectors = -1;
            return SCE_ENODEV;
        }
        int open_rc = chd_data_open(&g_iso_chd, g_iso_fn);
        uint64_t secs = (open_rc == 0) ? chd_data_sectors(g_iso_chd) : 0;
        if (open_rc != 0 || secs > INT_MAX) {
            if (g_iso_chd != NULL) {
                chd_data_close(g_iso_chd);
                g_iso_chd = NULL;
            }
            g_total_sectors = -1;
            return SCE_ENODEV;
        }
        if (sceKernelApplicationType() != PSP_INIT_KEYCONFIG_VSH) {
            if (sceKernelFindModuleByName("sceNp9660_driver") != NULL) {
                if (chd_data_set_io_cache_budget(g_iso_chd, 64 * 1024) != 0) {
                    chd_data_set_io_cache_budget(g_iso_chd, 32 * 1024);
                }
                if (chd_data_set_decoded_cache_budget(g_iso_chd, 32 * 1024) != 0) {
                    chd_data_set_decoded_cache_budget(g_iso_chd, 16 * 1024);
                }
            } else {
                /* Multi-stream 16 KiB file-block LRU + decoded hunk LRU keeps interleaved
                 * FMV/audio/asset streams and map windows hot without single-window thrashing. */
                if (chd_data_set_io_cache_budget(g_iso_chd, 128 * 1024) != 0) {
                    chd_data_set_io_cache_budget(g_iso_chd, 64 * 1024);
                }
                if (chd_data_set_decoded_cache_budget(g_iso_chd, 64 * 1024) != 0) {
                    chd_data_set_decoded_cache_budget(g_iso_chd, 32 * 1024);
                }
            }
        }
        int alloc_res = iso_alloc();
        if (alloc_res < 0) {
            chd_data_close(g_iso_chd);
            g_iso_chd = NULL;
            g_total_sectors = -1;
            return alloc_res;
        }
        g_total_sectors = (int)secs;
        g_iso_opened = 1;
        return 0;
    }
#endif

    int retries = 0;
    do {
        g_iso_fd = sceIoOpen_patched(g_iso_fn, g_o_flags, 0777);

        if (g_iso_fd < 0) {
            if (++retries >= g_max_retries) {
                return g_iso_fd;
            }

            sceKernelDelayThread(20000);
        }
    } while (g_iso_fd < 0);

    if (g_iso_fd < 0) {
        return g_iso_fd;
    }

    g_ciso_file.reader_arg = (void *)g_iso_fd;

    g_is_compressed = ciso_open(&g_ciso_file);

    if (g_is_compressed < 0) {
        return g_is_compressed;
    }
    // total number of DVD sectors (2K) in the original ISO.
    else if (g_is_compressed > 0) {
        if (g_ciso_file.block_buf == NULL || g_ciso_file.dec_buf == NULL
            || g_ciso_file.idx_cache == NULL || g_ciso_file.idx_cache_num == 0) {
            logmsg("[ERROR]: %s: compressed ISO decoder allocation failed\n", __func__);
            return SCE_ENOMEM;
        }

        g_total_sectors = g_ciso_file.uncompressed_size / ISO_SECTOR_SIZE;

    } else {
        SceOff off = sceIoLseek(g_iso_fd, 0, PSP_SEEK_CUR);
        SceOff total = sceIoLseek(g_iso_fd, 0, PSP_SEEK_END);
        sceIoLseek(g_iso_fd, off, PSP_SEEK_SET);
        g_total_sectors = total / ISO_SECTOR_SIZE;
    }

    int alloc_res = iso_alloc();
    if (alloc_res < 0) {
        return alloc_res;
    }

    g_iso_opened = 1;

    return 0;
}

int iso_read(IoReadArg *args) {
    logmsg4(
        "[DEBUG]: %s: begin image=%s mode=%s fd=%d offset=0x%08lX size=0x%08lX buffer=%p\n",
        __func__, g_iso_fn, g_is_compressed ? "compressed" : "raw", g_iso_fd, args->offset,
        args->size, args->address
    );

    int ret;
#ifdef ADRENALINE_CHD
    if (chd_is_path(g_iso_fn)) {
        if (!ensure_libchd_available(g_iso_fn)) {
            return SCE_ENODEV;
        }
        ret = -1;
        for (int i = 0; i < g_max_retries; ++i) {
            if (!g_iso_chd) {
                if (iso_open() < 0 || !g_iso_chd) {
                    sceKernelDelayThread(20000);
                    continue;
                }
            }
            ret = chd_data_read(g_iso_chd, args->offset, args->address, args->size);
            if (ret >= 0) {
                break;
            }
            logmsg("[ERROR]: %s: %s chd read retry %d error %d\n", __func__, g_iso_fn, i, ret);
            if (iso_open() < 0 || !g_iso_chd) {
                sceKernelDelayThread(20000);
            }
        }
        if (ret < 0) {
            ret = SCE_ENODEV;
        }
        logmsg4("[DEBUG]: %s: returned %d (0x%08lX)\n", __func__, ret, (u32)ret);
        return ret;
    }
#endif
    if (g_is_compressed) {
        ret = ciso_read(&g_ciso_file, args->address, args->size, args->offset);
    } else {
        ret = read_raw_data(NULL, args->address, args->size, args->offset);
    }

    logmsg4("[DEBUG]: %s: returned %d (0x%08lX)\n", __func__, ret, (u32)ret);
    return ret;
}

void iso_close() {
#ifdef ADRENALINE_CHD
    if (g_iso_chd != NULL) {
        chd_data_close(g_iso_chd);
        g_iso_chd = NULL;
        if (is_libchd_available()) {
            chd_data_kernel_shutdown();
        }
    }
#endif
    if (g_iso_fd >= 0) {
        sceIoClose(g_iso_fd);
        g_iso_fd = -1;
    }
    g_iso_opened = 0;

    iso_free();

    g_total_sectors = 0;
    g_is_compressed = 0;
    memset(g_iso_fn, 0, sizeof(g_iso_fn));
}

int iso_is_alive(void) {
#ifdef ADRENALINE_CHD
    if (g_iso_chd != NULL) {
        return chd_data_is_alive(g_iso_chd);
    }
#endif
    return (g_iso_fd >= 0 && sceIoLseek32(g_iso_fd, 0, PSP_SEEK_SET) >= 0) ? 1 : 0;
}

#ifdef ADRENALINE_CHD
int iso_is_chd_open(void) {
    return (g_iso_opened && g_iso_chd != NULL) ? 1 : 0;
}
#endif

#ifdef __ISO_EXTRA__
int iso_re_open(void) {
    int retries = g_max_retries;
    int fd = -1;

    sceIoClose(g_iso_fd);

    while (retries-- > 0) {
        fd = sceIoOpen_patched(g_iso_fn, g_o_flags, 0777);

        if (fd >= 0) {
            break;
        }

        sceKernelDelayThread(100000);
    }

    if (fd >= 0) {
        g_iso_fd = fd;
    }

    return fd;
}
#endif // __ISO_EXTRA__

int isoGetTitleId(char title_id[10]) {
    // game ID is always at offset 0x8373 within the ISO
    // lba=16, offset=883
    u32 pos = 16 * ISO_SECTOR_SIZE + 883;
    IoReadArg read_arg = {.address = (u8 *)title_id, .size = 10, .offset = pos};
    int res = iso_read(&read_arg);
    if (res != 10) {
        return 0;
    }

    // remove the dash in the middle: ULUS-01234 -> ULUS01234
    title_id[4] = title_id[5];
    title_id[5] = title_id[6];
    title_id[6] = title_id[7];
    title_id[7] = title_id[8];
    title_id[8] = title_id[9];
    title_id[9] = 0;
    return 1;
}

int isoSetUmdFile(const char *path) {
    if (path != NULL && path[0] != 0) {
        memset(g_iso_fn, 0, sizeof(g_iso_fn));
        strncpy(g_iso_fn, path, sizeof(g_iso_fn) - 1);
        logmsg("[INFO]: %s: ISO file set to %s\n", __func__, g_iso_fn);
        return 0;
    }

    return SCE_EINVAL;
}

int isoGetUmdFile(char *path_buf, size_t path_size) {
    if (path_buf == NULL) {
        logmsg("[ERROR]: %s: `path_buf` is null\n", __func__);
        return SCE_EINVAL;
    }

    int len = strnlen(g_iso_fn, MAX_ISO_PATH_SIZE);
    if (path_size < len) {
        logmsg(
            "[ERROR]: %s: `path_size` is too small to receive the current filename: `%d < %d`\n",
            __func__, path_size, len
        );
        return SCE_EINVAL;
    }

    strncpy(path_buf, g_iso_fn, path_size);
    return 0;
}
