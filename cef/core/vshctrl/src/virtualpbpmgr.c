/*
    Adrenaline
    Copyright (C) 2016-2018, TheFloW
    Copyright (C) 2024-2025, isage
    Copyright (C) 2025, GrayJack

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

#include <stdio.h>
#include <string.h>

#include <pspiofilemgr.h>
#include <pspiofilemgr_kernel.h>
#include <pspthreadman.h>

#include <pspextratypes.h>
#include <systemctrl.h>
#include <systemctrl_se.h>

#include <adrenaline_log.h>

#ifdef ADRENALINE_CHD
#include <libchd.h>
#endif

#include "isofs_driver/isofs_driver.h"
#include "isofs_driver/umd9660_driver.h"
#include "virtualpbpmgr.h"

#include "virtualsfo.h"

#define MAX_FILES 128

static VirtualPbp *g_vpbps;
static InternalState *g_states;
static SceUID g_vpsema = -1;
static int g_index;

#ifdef ADRENALINE_CHD
#define CHD_XMB_CACHE_MAGIC   0x43484458u /* 'CHDX' */
#define CHD_XMB_CACHE_VERSION 1u
#define CHD_XMB_ASSET_COUNT   5
#define CHD_XMB_COPY_BUF_SIZE 4096

enum {
    CHD_XMB_ASSET_ICON0 = 0,
    CHD_XMB_ASSET_ICON1 = 1,
    CHD_XMB_ASSET_PIC0  = 2,
    CHD_XMB_ASSET_PIC1  = 3,
    CHD_XMB_ASSET_SND0  = 4,
};

static const u32 g_chd_xmb_asset_max[CHD_XMB_ASSET_COUNT] = {
    256 * 1024,  /* ICON0.PNG */
    1024 * 1024, /* ICON1.PMF */
    512 * 1024,  /* PIC0.PNG */
    512 * 1024,  /* PIC1.PNG */
    1024 * 1024, /* SND0.AT3 */
};

typedef struct {
    u32 magic;
    u32 version;
    ScePspDateTime mtime;
    u32 path_hash;
    u32 path_len;
    u32 orig_size[CHD_XMB_ASSET_COUNT];
    u32 cached_offset[CHD_XMB_ASSET_COUNT];
    u32 cached_size[CHD_XMB_ASSET_COUNT];
} ChdXmbCacheHeader;

static u32 chd_xmb_hash_path(const char *path) {
    u32 h = 2166136261u;
    while (*path) {
        h ^= (u8)*path++;
        h *= 16777619u;
    }
    return h;
}

static void chd_xmb_cache_ensure_dir(const char *isofile) {
    if (strncmp(isofile, "ef0:", 4) == 0) {
        sceIoMkdir("ef0:/PSP", 0777);
        sceIoMkdir("ef0:/PSP/SYSTEM", 0777);
        sceIoMkdir("ef0:/PSP/SYSTEM/chdcache", 0777);
    } else {
        sceIoMkdir("ms0:/PSP", 0777);
        sceIoMkdir("ms0:/PSP/SYSTEM", 0777);
        sceIoMkdir("ms0:/PSP/SYSTEM/chdcache", 0777);
    }
}

static void chd_xmb_cache_path(const char *isofile, char *out, size_t out_sz) {
    const char *base = (strncmp(isofile, "ef0:", 4) == 0)
                           ? "ef0:/PSP/SYSTEM/chdcache"
                           : "ms0:/PSP/SYSTEM/chdcache";
    snprintf(out, out_sz, "%s/%08X.bin", base, (unsigned int)chd_xmb_hash_path(isofile));
}

void virtualpbp_remove_chd_cache(const char *isofile) {
    if (!isofile || !chd_is_path(isofile)) {
        return;
    }

    char cache_path[80];
    chd_xmb_cache_path(isofile, cache_path, sizeof(cache_path));
    sceIoRemove(cache_path);
}

/* Precondition: isofs_init() or isofs_fastinit() is active for pbp->isofile. */
static int chd_xmb_cache_build(const VirtualPbp *pbp) {
    if (!pbp || !chd_is_path(pbp->isofile)) {
        return -1;
    }

    int lbas[CHD_XMB_ASSET_COUNT] = {
        pbp->i0png_lba, pbp->i1pmf_lba, pbp->p0png_lba, pbp->p1png_lba, pbp->s0at3_lba
    };
    int sizes[CHD_XMB_ASSET_COUNT] = {
        pbp->i0png_size, pbp->i1pmf_size, pbp->p0png_size, pbp->p1png_size, pbp->s0at3_size
    };

    u8 *buf = (u8 *)oe_malloc(CHD_XMB_COPY_BUF_SIZE);
    if (!buf) {
        return -1;
    }

    char cache_path[80];
    chd_xmb_cache_ensure_dir(pbp->isofile);
    chd_xmb_cache_path(pbp->isofile, cache_path, sizeof(cache_path));

    SceUID cfd = sceIoOpen(cache_path, PSP_O_WRONLY | PSP_O_CREAT | PSP_O_TRUNC, 0777);
    if (cfd < 0) {
        oe_free(buf);
        return -1;
    }

    ChdXmbCacheHeader hdr;
    memset(&hdr, 0, sizeof(hdr));
    /* Write placeholder header (magic == 0) so interrupted writes are rejected. */
    if (sceIoWrite(cfd, &hdr, sizeof(hdr)) != (int)sizeof(hdr)) {
        sceIoClose(cfd);
        sceIoRemove(cache_path);
        oe_free(buf);
        return -1;
    }

    hdr.version = CHD_XMB_CACHE_VERSION;
    memcpy(&hdr.mtime, &pbp->mtime, sizeof(ScePspDateTime));
    hdr.path_hash = chd_xmb_hash_path(pbp->isofile);
    hdr.path_len = (u32)strlen(pbp->isofile);

    u32 cur_off = (u32)sizeof(hdr);
    for (int k = 0; k < CHD_XMB_ASSET_COUNT; k++) {
        hdr.orig_size[k] = (sizes[k] > 0) ? (u32)sizes[k] : 0;

        if (sizes[k] <= 0 || lbas[k] < 0 || (u32)sizes[k] > g_chd_xmb_asset_max[k]) {
            continue;
        }

        char lbn_path[40];
        snprintf(lbn_path, sizeof(lbn_path), "/sce_lbn0x%x_size0x%x", lbas[k], sizes[k]);

        SceUID fp = isofs_open(lbn_path, PSP_O_RDONLY, 0);
        if (fp < 0) {
            sceIoClose(cfd);
            sceIoRemove(cache_path);
            oe_free(buf);
            return -1;
        }

        int rem = sizes[k];
        while (rem > 0) {
            int chunk = (rem > CHD_XMB_COPY_BUF_SIZE) ? CHD_XMB_COPY_BUF_SIZE : rem;
            int got = isofs_read_exact(fp, buf, (u32)chunk);
            if (got != chunk || sceIoWrite(cfd, buf, chunk) != chunk) {
                isofs_close(fp);
                sceIoClose(cfd);
                sceIoRemove(cache_path);
                oe_free(buf);
                return -1;
            }
            rem -= chunk;
        }

        isofs_close(fp);
        hdr.cached_offset[k] = cur_off;
        hdr.cached_size[k] = (u32)sizes[k];
        cur_off += (u32)sizes[k];
    }

    /* Commit header atomically with magic once all payloads are written. */
    hdr.magic = CHD_XMB_CACHE_MAGIC;
    if (sceIoLseek32(cfd, 0, PSP_SEEK_SET) != 0
        || sceIoWrite(cfd, &hdr, sizeof(hdr)) != (int)sizeof(hdr)) {
        sceIoClose(cfd);
        sceIoRemove(cache_path);
        oe_free(buf);
        return -1;
    }

    sceIoClose(cfd);
    oe_free(buf);
    logmsg3("[INFO]: %s: cached XMB assets for `%s` (%u bytes)\n", __func__, pbp->isofile, cur_off);
    return 0;
}

/* Returns 1 on hit, 0 if cache is missing/stale/corrupt, -1 if valid cache omits this asset. */
static int chd_xmb_cache_read(const VirtualPbp *pbp, int asset_idx, int base, void *dst, int n) {
    if (!pbp || asset_idx < 0 || asset_idx >= CHD_XMB_ASSET_COUNT || base < 0 || n <= 0) {
        return -1;
    }

    char cache_path[80];
    chd_xmb_cache_path(pbp->isofile, cache_path, sizeof(cache_path));

    SceUID cfd = sceIoOpen(cache_path, PSP_O_RDONLY, 0);
    if (cfd < 0) {
        return 0;
    }

    ChdXmbCacheHeader hdr;
    if (sceIoRead(cfd, &hdr, sizeof(hdr)) != (int)sizeof(hdr)) {
        sceIoClose(cfd);
        return 0;
    }

    if (hdr.magic != CHD_XMB_CACHE_MAGIC || hdr.version != CHD_XMB_CACHE_VERSION
        || hdr.path_hash != chd_xmb_hash_path(pbp->isofile)
        || hdr.path_len != (u32)strlen(pbp->isofile)
        || memcmp(&hdr.mtime, &pbp->mtime, sizeof(ScePspDateTime)) != 0
        || hdr.orig_size[CHD_XMB_ASSET_ICON0] != (u32)((pbp->i0png_size > 0) ? pbp->i0png_size : 0)
        || hdr.orig_size[CHD_XMB_ASSET_ICON1] != (u32)((pbp->i1pmf_size > 0) ? pbp->i1pmf_size : 0)
        || hdr.orig_size[CHD_XMB_ASSET_PIC0] != (u32)((pbp->p0png_size > 0) ? pbp->p0png_size : 0)
        || hdr.orig_size[CHD_XMB_ASSET_PIC1] != (u32)((pbp->p1png_size > 0) ? pbp->p1png_size : 0)
        || hdr.orig_size[CHD_XMB_ASSET_SND0] != (u32)((pbp->s0at3_size > 0) ? pbp->s0at3_size : 0)) {
        sceIoClose(cfd);
        return 0;
    }

    if (hdr.cached_size[asset_idx] == 0 || hdr.cached_offset[asset_idx] < sizeof(hdr)
        || (u32)base + (u32)n > hdr.cached_size[asset_idx]) {
        sceIoClose(cfd);
        return -1;
    }

    u32 file_off = hdr.cached_offset[asset_idx] + (u32)base;
    if (sceIoLseek32(cfd, (int)file_off, PSP_SEEK_SET) != (int)file_off) {
        sceIoClose(cfd);
        return 0;
    }

    u8 *out = (u8 *)dst;
    int rem = n;
    while (rem > 0) {
        int r = sceIoRead(cfd, out, rem);
        if (r <= 0) {
            sceIoClose(cfd);
            return 0;
        }
        out += r;
        rem -= r;
    }

    sceIoClose(cfd);
    return 1;
}
#else
void virtualpbp_remove_chd_cache(const char *isofile) {
    (void)isofile;
}
#endif

// TODO: rewrite using virtualsfo?
void GetSFOInfo(
    char *title, int n, char *discid, int m, char *system_version, int *opnssmp, int *parental,
    char *app_ver, int app_ver_size, char *sfo
) {
    SFOHeader *header = (SFOHeader *)sfo;
    SFODir *entries = (SFODir *)(sfo + 0x14);

    opnssmp[0] = 0;
    *(u32 *)system_version = 0x30302E31;

    for (int i = 0; i < header->nitems; i++) {
        char *fields_str = (char *)(sfo + header->fields_table_offs + entries[i].field_offs);
        char *values_str = (char *)(sfo + header->values_table_offs + entries[i].val_offs);

        if (strcmp(fields_str, "TITLE") == 0) {
            memset(title, 0, n);
            strncpy(title, values_str, n);
        } else if (strcmp(fields_str, "DISC_ID") == 0) {
            memset(discid, 0, m);
            strncpy(discid, values_str, m);
        } else if (strcmp(fields_str, "HRKGMP_VER") == 0) {
            *opnssmp = *(int *)(values_str);
        } else if (strcmp(fields_str, "PSP_SYSTEM_VER") == 0) {
            *(u32 *)system_version = *(u32 *)(values_str);
        } else if (strcmp(fields_str, "PARENTAL_LEVEL") == 0) {
            *parental = *(int *)(values_str);
        } else if (strcmp(fields_str, "APP_VER") == 0) {
            memset(app_ver, 0, app_ver_size);
            strncpy(app_ver, values_str, app_ver_size);
        }
    }
}

int virtualpbp_init() {
    g_vpbps = (VirtualPbp *)oe_malloc(MAX_FILES * sizeof(VirtualPbp));

    if (!g_vpbps) {
        return -1;
    }

    g_states = (InternalState *)oe_malloc(MAX_FILES * sizeof(InternalState));
    if (!g_states) {
        return -1;
    }

    g_vpsema = sceKernelCreateSema("VirtualPBPMgr", 0, 1, 1, NULL);
    if (g_vpsema < 0) {
        return g_vpsema;
    }

    memset(g_vpbps, 0, MAX_FILES * sizeof(VirtualPbp));
    memset(g_states, 0, MAX_FILES * sizeof(InternalState));
    g_index = 0;
    virtual_sfo_init();
    return 0;
}

int virtualpbp_exit() {
    sceKernelWaitSema(g_vpsema, 1, NULL);
    oe_free(g_vpbps);
    oe_free(g_states);
    sceKernelDeleteSema(g_vpsema);
    g_vpsema = -1;

    return 0;
}

void virtualpbp_lock(void) {
    if (g_vpsema >= 0) {
        sceKernelWaitSema(g_vpsema, 1, NULL);
    }
}

void virtualpbp_unlock(void) {
    if (g_vpsema >= 0) {
        sceKernelSignalSema(g_vpsema, 1);
    }
}

int virtualpbp_reset() {
    sceKernelWaitSema(g_vpsema, 1, NULL);

    memset(g_vpbps, 0, MAX_FILES * sizeof(VirtualPbp));
    memset(g_states, 0, MAX_FILES * sizeof(InternalState));
    g_index = 0;

    sceKernelSignalSema(g_vpsema, 1);
    return 0;
}

void getlba_andsize(PspIoDrvFileArg *arg, const char *file, int *lba, int *size) {
    SceIoStat stat;

    memset(&stat, 0, sizeof(SceIoStat));
    if (isofs_getstat(file, &stat) >= 0) {
        *lba = stat.st_private[0];
        *size = stat.st_size;
    }
}

int virtualpbp_add(char *isofile, ScePspDateTime *mtime, VirtualPbp *res) {
    PspIoDrvFileArg arg;
    int offset;

    sceKernelWaitSema(g_vpsema, 1, NULL);

    if (g_index >= MAX_FILES) {
        sceKernelSignalSema(g_vpsema, 1);
        return -1;
    }

    memset(g_vpbps[g_index].isofile, 0, sizeof(g_vpbps[g_index].isofile));
    strncpy(g_vpbps[g_index].isofile, isofile, sizeof(g_vpbps[g_index].isofile));
    VshCtrlSetUmdFile(isofile);

    memset(&arg, 0, sizeof(arg));
    if (isofs_init() < 0) {
        isofs_exit();
        sceKernelSignalSema(g_vpsema, 1);
        return -1;
    }

    SceUID fd = isofs_open("/PSP_GAME/PARAM.SFO", PSP_O_RDONLY, 0);
    if (fd >= 0) {
        char *buf = (char *)oe_malloc(1024);

        if (buf == NULL) {
            logmsg("[ERROR]: %s: Failed to allocate buffer for SFO\n", __func__);
            isofs_close(fd);
            isofs_exit();
            sceKernelSignalSema(g_vpsema, 1);
            return -1;
        }

        isofs_read(fd, buf, 1024);
        isofs_close(fd);

        GetSFOInfo(
            g_vpbps[g_index].sfotitle, sizeof(g_vpbps[g_index].sfotitle), g_vpbps[g_index].discid,
            sizeof(g_vpbps[g_index].discid), (char *)&(g_vpbps[g_index].system_ver),
            &(g_vpbps[g_index].opnssmp_type), &(g_vpbps[g_index].parental_level),
            g_vpbps[g_index].app_ver, sizeof(g_vpbps[g_index].app_ver), buf
        );

        oe_free(buf);
    } else {
        isofs_exit();
        sceKernelSignalSema(g_vpsema, 1);
        return -1;
    }

    getlba_andsize(
        &arg, "/PSP_GAME/ICON0.PNG", &g_vpbps[g_index].i0png_lba, &g_vpbps[g_index].i0png_size
    );
    getlba_andsize(
        &arg, "/PSP_GAME/ICON1.PMF", &g_vpbps[g_index].i1pmf_lba, &g_vpbps[g_index].i1pmf_size
    );
    getlba_andsize(
        &arg, "/PSP_GAME/PIC0.PNG", &g_vpbps[g_index].p0png_lba, &g_vpbps[g_index].p0png_size
    );
    getlba_andsize(
        &arg, "/PSP_GAME/PIC1.PNG", &g_vpbps[g_index].p1png_lba, &g_vpbps[g_index].p1png_size
    );
    getlba_andsize(
        &arg, "/PSP_GAME/SND0.AT3", &g_vpbps[g_index].s0at3_lba, &g_vpbps[g_index].s0at3_size
    );

    memcpy(&g_vpbps[g_index].mtime, mtime, sizeof(ScePspDateTime));

#ifdef ADRENALINE_CHD
    if (chd_is_path(g_vpbps[g_index].isofile)) {
        chd_xmb_cache_build(&g_vpbps[g_index]);
    }
#endif

    isofs_exit();

#ifdef ADRENALINE_CHD
    if (chd_is_path(g_vpbps[g_index].isofile)) {
        VshCtrlCloseUmdHandle();
    }
#endif

    g_vpbps[g_index].header[0] = 0x50425000;
    g_vpbps[g_index].header[1] = 0x10000;

    offset = 0x28;

    /*vpbps[g_index].header[2] = offset; // SFO
    offset += vpbps[g_index].psfo_size;*/

    g_vpbps[g_index].header[2] = offset;
    offset += virtual_sfo_size();

    g_vpbps[g_index].header[3] = offset; // ICON0.PNG
    offset += g_vpbps[g_index].i0png_size;

    g_vpbps[g_index].header[4] = offset; // ICON1.PMF
    offset += g_vpbps[g_index].i1pmf_size;

    g_vpbps[g_index].header[5] = offset; // PIC0.PNG
    offset += g_vpbps[g_index].p0png_size;

    g_vpbps[g_index].header[6] = offset; // PIC1.PNG
    offset += g_vpbps[g_index].p1png_size;

    g_vpbps[g_index].header[7] = offset; // SND0.AT3
    offset += g_vpbps[g_index].s0at3_size;

    g_vpbps[g_index].header[8] = offset; // DATA.PSP
    g_vpbps[g_index].header[9] = offset; // DATA.PSAR

    g_vpbps[g_index].filesize = offset;

    if (res) {
        memcpy(res, &g_vpbps[g_index], sizeof(VirtualPbp));
    }
    logmsg3("[INFO]: ISO file was added to VirtualPBP list: `%s`\n", g_vpbps[g_index].isofile);

    g_index++;

    sceKernelSignalSema(g_vpsema, 1);
    return 0;
}

int virtualpbp_fastadd(VirtualPbp *pbp) {
    sceKernelWaitSema(g_vpsema, 1, NULL);

    if (g_index >= MAX_FILES) {
        sceKernelSignalSema(g_vpsema, 1);
        return -1;
    }

    memcpy(&g_vpbps[g_index], pbp, sizeof(VirtualPbp));
    logmsg3("[INFO]: ISO file was added to VirtualPBP list: `%s`\n", g_vpbps[g_index].isofile);

    g_index++;

    sceKernelSignalSema(g_vpsema, 1);
    return 0;
}

int virtualpbp_open(int i) {
    sceKernelWaitSema(g_vpsema, 1, NULL);

    if (i < 0 || i >= g_index || g_states[i].deleted) {
        sceKernelSignalSema(g_vpsema, 1);
        return -1;
    }

    g_vpbps[i].filepointer = 0;

    sceKernelSignalSema(g_vpsema, 1);
    return 0x7000 + i;
}

int virtualpbp_close(SceUID fd) {
    sceKernelWaitSema(g_vpsema, 1, NULL);

    fd = fd - 0x7000;

    if (fd < 0 || fd >= g_index) {
        sceKernelSignalSema(g_vpsema, 1);
        return -1;
    }

    sceKernelSignalSema(g_vpsema, 1);
    return 0;
}

static void virtualpbp_read_asset(
    int fd, int asset_idx, int lba, int asset_size, int base, void *dst, int n, int *isofs_ready
) {
    if (n <= 0) {
        return;
    }

#ifdef ADRENALINE_CHD
    if (chd_is_path(g_vpbps[fd].isofile) && !g_states[fd].chd_cache_failed) {
        int hit = chd_xmb_cache_read(&g_vpbps[fd], asset_idx, base, dst, n);
        if (hit == 1) {
            return;
        }
        if (hit == 0) {
            if (!(*isofs_ready)) {
                VshCtrlSetUmdFile(g_vpbps[fd].isofile);
                if (isofs_fastinit() == 0) {
                    *isofs_ready = 1;
                }
            }
            if (*isofs_ready) {
                int built = chd_xmb_cache_build(&g_vpbps[fd]);
                isofs_exit();
                VshCtrlCloseUmdHandle();
                *isofs_ready = 0;

                if (built == 0 && chd_xmb_cache_read(&g_vpbps[fd], asset_idx, base, dst, n) == 1) {
                    return;
                }
            }
            g_states[fd].chd_cache_failed = 1;
        }
    }
#else
    (void)asset_idx;
#endif

    if (!(*isofs_ready)) {
        VshCtrlSetUmdFile(g_vpbps[fd].isofile);
        if (isofs_fastinit() < 0) {
            return;
        }
        *isofs_ready = 1;
    }

    char filename[40];
    snprintf(filename, sizeof(filename), "/sce_lbn0x%x_size0x%x", lba, asset_size);

    SceUID fp = isofs_open(filename, PSP_O_RDONLY, 0);
    if (fp >= 0) {
        isofs_lseek(fp, base, PSP_SEEK_SET);
        isofs_read(fp, dst, n);
        isofs_close(fp);
    }
}

int virtualpbp_read(SceUID fd, void *data, SceSize size) {
    sceKernelWaitSema(g_vpsema, 1, NULL);

    fd = fd - 0x7000;

    if (fd < 0 || fd >= g_index) {
        sceKernelSignalSema(g_vpsema, 1);
        return -1;
    }

    int remaining;
    int n, read, base;
    int isofs_ready = 0;
    void *p;

    remaining = size;
    read = 0;
    p = data;

    while (remaining > 0) {
        if (g_vpbps[fd].filepointer < 0 || g_vpbps[fd].filepointer >= g_vpbps[fd].filesize) {
            break;
        }

        if (g_vpbps[fd].filepointer >= 0 && g_vpbps[fd].filepointer < 0x28) {
            u8 *header = (u8 *)&g_vpbps[fd].header;

            n = 0x28 - g_vpbps[fd].filepointer;
            if (remaining < n) {
                n = remaining;
            }

            memcpy(p, header + g_vpbps[fd].filepointer, n);
            remaining -= n;
            p += n;
            g_vpbps[fd].filepointer += n;
            read += n;
        }

        if (remaining > 0
            && (g_vpbps[fd].filepointer >= g_vpbps[fd].header[2])
            && (g_vpbps[fd].filepointer < g_vpbps[fd].header[3])) {
            sfo_set_string_param("TITLE", g_vpbps[fd].sfotitle);

            if (g_vpbps[fd].discid[0]) {
                sfo_set_string_param("DISC_ID", g_vpbps[fd].discid);
            }

            char *ver_str = g_vpbps[fd].system_ver;
            sfo_set_string_param("PSP_SYSTEM_VER", ver_str);

            int parental = g_vpbps[fd].parental_level;
            if (parental == 0) {
                parental = 1;
            }

            sfo_set_int_param("PARENTAL_LEVEL", parental);

            if (g_vpbps[fd].discid[0]) {
                char pboot_file[128] = {0};
                char pboot_appver[6] = {0};
                snprintf(
                    pboot_file, sizeof(pboot_file), "ms0:PSP/GAME/%s/PBOOT.PBP", g_vpbps[fd].discid
                );
                int res = sctrlGetSfoPARAM(pboot_file, "APP_VER", NULL, NULL, pboot_appver);

                if (res != 0) {
                    if (g_vpbps[fd].app_ver[0] != 0) {
                        sfo_set_string_param("APP_VER", g_vpbps[fd].app_ver);
                    } else {
                        sfo_set_string_param("APP_VER", "01.00");
                    }
                } else {
                    sfo_set_string_param("APP_VER", pboot_appver);
                }

            } else if (g_vpbps[fd].app_ver[0] != 0) {
                sfo_set_string_param("APP_VER", g_vpbps[fd].app_ver);
            } else {
                sfo_set_string_param("APP_VER", "01.00");
            }

            base = g_vpbps[fd].filepointer - g_vpbps[fd].header[2];

            n = virtual_sfo_size() - (base);
            if (remaining < n) {
                n = remaining;
            }

            memcpy(p, virtual_sfo_get() + base, n);
            remaining -= n;
            p += n;
            g_vpbps[fd].filepointer += n;
            read += n;
        }

        if (remaining > 0
            && (g_vpbps[fd].filepointer >= g_vpbps[fd].header[3])
            && (g_vpbps[fd].filepointer < g_vpbps[fd].header[4])) {
            base = g_vpbps[fd].filepointer - g_vpbps[fd].header[3];

            n = g_vpbps[fd].i0png_size - (base);
            if (remaining < n) {
                n = remaining;
            }

            virtualpbp_read_asset(
                fd, 0, g_vpbps[fd].i0png_lba, g_vpbps[fd].i0png_size, base, p, n, &isofs_ready
            );

            remaining -= n;
            p += n;
            g_vpbps[fd].filepointer += n;
            read += n;
        }

        if (remaining > 0
            && (g_vpbps[fd].filepointer >= g_vpbps[fd].header[4])
            && (g_vpbps[fd].filepointer < g_vpbps[fd].header[5])) {
            base = g_vpbps[fd].filepointer - g_vpbps[fd].header[4];

            n = g_vpbps[fd].i1pmf_size - (base);
            if (remaining < n) {
                n = remaining;
            }

            virtualpbp_read_asset(
                fd, 1, g_vpbps[fd].i1pmf_lba, g_vpbps[fd].i1pmf_size, base, p, n, &isofs_ready
            );

            remaining -= n;
            p += n;
            g_vpbps[fd].filepointer += n;
            read += n;
        }

        if (remaining > 0
            && (g_vpbps[fd].filepointer >= g_vpbps[fd].header[5])
            && (g_vpbps[fd].filepointer < g_vpbps[fd].header[6])) {
            base = g_vpbps[fd].filepointer - g_vpbps[fd].header[5];

            n = g_vpbps[fd].p0png_size - (base);
            if (remaining < n) {
                n = remaining;
            }

            virtualpbp_read_asset(
                fd, 2, g_vpbps[fd].p0png_lba, g_vpbps[fd].p0png_size, base, p, n, &isofs_ready
            );

            remaining -= n;
            p += n;
            g_vpbps[fd].filepointer += n;
            read += n;
        }

        if (remaining > 0
            && (g_vpbps[fd].filepointer >= g_vpbps[fd].header[6])
            && (g_vpbps[fd].filepointer < g_vpbps[fd].header[7])) {
            base = g_vpbps[fd].filepointer - g_vpbps[fd].header[6];

            n = g_vpbps[fd].p1png_size - (base);
            if (remaining < n) {
                n = remaining;
            }

            virtualpbp_read_asset(
                fd, 3, g_vpbps[fd].p1png_lba, g_vpbps[fd].p1png_size, base, p, n, &isofs_ready
            );

            remaining -= n;
            p += n;
            g_vpbps[fd].filepointer += n;
            read += n;
        }

        if (remaining > 0
            && (g_vpbps[fd].filepointer >= g_vpbps[fd].header[7])
            && (g_vpbps[fd].filepointer < g_vpbps[fd].header[8])) {
            base = g_vpbps[fd].filepointer - g_vpbps[fd].header[7];

            n = g_vpbps[fd].s0at3_size - (base);
            if (remaining < n) {
                n = remaining;
            }

            virtualpbp_read_asset(
                fd, 4, g_vpbps[fd].s0at3_lba, g_vpbps[fd].s0at3_size, base, p, n, &isofs_ready
            );

            remaining -= n;
            p += n;
            g_vpbps[fd].filepointer += n;
            read += n;
        }

        if (g_vpbps[fd].filepointer >= g_vpbps[fd].filesize) {
            break;
        }
    }

    if (isofs_ready) {
        isofs_exit();
    }

    sceKernelSignalSema(g_vpsema, 1);
    return read;
}

int virtualpbp_lseek(SceUID fd, SceOff offset, int whence) {
    sceKernelWaitSema(g_vpsema, 1, NULL);

    fd = fd - 0x7000;

    if (fd < 0 || fd >= g_index) {
        sceKernelSignalSema(g_vpsema, 1);
        return -1;
    }

    if (whence == PSP_SEEK_SET) {
        g_vpbps[fd].filepointer = (int)offset;
    } else if (whence == PSP_SEEK_CUR) {
        g_vpbps[fd].filepointer += (int)offset;
    } else if (g_vpbps[fd].filepointer == PSP_SEEK_END) {
        g_vpbps[fd].filepointer = g_vpbps[fd].filesize - (int)offset;
    } else {
        sceKernelSignalSema(g_vpsema, 1);
        return -1;
    }

    sceKernelSignalSema(g_vpsema, 1);
    return g_vpbps[fd].filepointer;
}

int virtualpbp_getstat(int i, SceIoStat *stat) {
    int res;

    sceKernelWaitSema(g_vpsema, 1, NULL);

    if (i < 0 || i >= g_index || g_states[i].deleted) {
        sceKernelSignalSema(g_vpsema, 1);
        return -1;
    }

    res = sceIoGetstat(g_vpbps[i].isofile, stat);
    stat->st_size = g_vpbps[i].filesize;

    memcpy(&stat->sce_st_mtime, &stat->sce_st_ctime, sizeof(ScePspDateTime));

    sceKernelSignalSema(g_vpsema, 1);
    return res;
}

int virtualpbp_chstat(int i, SceIoStat *stat, int bits) {
    sceKernelWaitSema(g_vpsema, 1, NULL);

    if (i < 0 || i >= g_index) {
        sceKernelSignalSema(g_vpsema, 1);
        return -1;
    }

    sceIoChstat(g_vpbps[i].isofile, stat, bits);

    sceKernelSignalSema(g_vpsema, 1);
    return 0;
}

int virtualpbp_remove(int i) {
    sceKernelWaitSema(g_vpsema, 1, NULL);

    if (i < 0 || i >= g_index) {
        sceKernelSignalSema(g_vpsema, 1);
        return -1;
    }

    VshCtrlSetUmdFile("");
    int res = sceIoRemove(g_vpbps[i].isofile);
    if (res >= 0) {
        virtualpbp_remove_chd_cache(g_vpbps[i].isofile);
        g_states[i].deleted = 1;
    }

    sceKernelSignalSema(g_vpsema, 1);
    return 0;
}

int virtualpbp_rmdir(int i) {
    sceKernelWaitSema(g_vpsema, 1, NULL);

    if (i < 0 || i >= g_index || g_states[i].psdirdeleted) {
        sceKernelSignalSema(g_vpsema, 1);
        return -1;
    }

    g_states[i].psdirdeleted = 1;

    sceKernelSignalSema(g_vpsema, 1);
    return 0;
}

int virtualpbp_dread(SceUID fd, SceIoDirent *dir) {
    SceFatMsDirentPrivate *private;

    sceKernelWaitSema(g_vpsema, 1, NULL);

    fd = fd - 0x7000;

    if (fd < 0 || fd >= g_index) {
        sceKernelSignalSema(g_vpsema, 1);
        return -1;
    }

    if (g_states[fd].dread == 2) {
        g_states[fd].dread = 0;
        sceKernelSignalSema(g_vpsema, 1);
        return 0;
    }

    sceIoGetstat(g_vpbps[fd].isofile, &dir->d_stat);
    memcpy(&dir->d_stat.sce_st_mtime, &dir->d_stat.sce_st_ctime, sizeof(ScePspDateTime));
  private
    = (SceFatMsDirentPrivate *)dir->d_private;

    if (g_states[fd].dread == 1) {
        dir->d_stat.st_size = g_vpbps[fd].filesize;
        strcpy(dir->d_name, "EBOOT.PBP");
        if (private) {
            strcpy(private->FileName, "EBOOT.PBP");
            strcpy(private->LongName, "EBOOT.PBP");
        }
    } else {
        dir->d_stat.st_size -= g_vpbps[fd].filesize;
        strcpy(dir->d_name, "IMAGE.ISO");
        if (private) {
            strcpy(private->FileName, "IMAGE.ISO");
            strcpy(private->LongName, "IMAGE.ISO");
        }
    }

    g_states[fd].dread++;
    sceKernelSignalSema(g_vpsema, 1);
    return 1;
}

char *virtualpbp_getfilename(int i) {
    sceKernelWaitSema(g_vpsema, 1, NULL);

    if (i < 0 || i >= g_index) {
        sceKernelSignalSema(g_vpsema, 1);
        return NULL;
    }

    sceKernelSignalSema(g_vpsema, 1);
    return g_vpbps[i].isofile;
}

int virtualpbp_get_isotype(int i) {
    sceKernelWaitSema(g_vpsema, 1, NULL);

    if (i < 0 || i >= g_index) {
        sceKernelSignalSema(g_vpsema, 1);
        return 0;
    }

    sceKernelSignalSema(g_vpsema, 1);
    return g_vpbps[i].opnssmp_type;
}

char *virtualpbp_getdiscid(int i) {
    sceKernelWaitSema(g_vpsema, 1, NULL);

    if (i < 0 || i >= g_index) {
        sceKernelSignalSema(g_vpsema, 1);
        return NULL;
    }

    sceKernelSignalSema(g_vpsema, 1);
    return g_vpbps[i].discid;
}

void virtualpbp_fixisopath(int index, char *path) {
    char *title_id = virtualpbp_getdiscid(index);

    char *tmp = strrchr(path, '/');
    char *filename = tmp + 1;
    *tmp = 0;

    tmp = strrchr(path, '/');
    sprintf(tmp + 1, "%s/%s", title_id, filename);
}
