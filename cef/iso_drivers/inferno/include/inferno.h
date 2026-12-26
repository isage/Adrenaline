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

#ifndef INFERNO_H
#define INFERNO_H

#include "../bits/iso_common.h"

#define MAX_FILES_NR 8

#define SAFE_FREE(p)     \
    do {                 \
        if (p != NULL) { \
            oe_free(p);  \
            p = NULL;    \
        }                \
    } while (0)

extern u32 psp_model;
extern u32 psp_fw_version;
extern PspIoDrv g_iodrv;

extern SceUID g_umd_cbid;
extern int g_umd_error_status;
extern int g_drive_status;

extern int g_game_fix_type;
extern SceUID g_drive_status_evf;
extern void *g_sector_buf;
extern SceUID g_umd9660_sema_id;
extern SceUID g_mount_thid;
extern int g_disc_type;
extern u8 g_umd_seek;
extern u8 g_umd_speed;
extern u8 g_umd_delay_strat;
extern u32 g_cur_offset;
extern u32 g_last_read_offset;

extern void sceUmdSetDriveStatus(int status);

extern int power_event_handler(int ev_id, char *ev_name, void *param, int *result);

extern int iso_cache_read(struct IoReadArg *args);

extern int infernoSetDiscType(int type);
extern int infernoCacheInit(int cache_size, int cache_num, int partition);
extern int infernoCacheAdd(u32 pos, int len);
extern void infernoCacheSetPolicy(int policy);
extern void infernoCacheInvalidate(void);

int _isoReadUmdFileInner(u32 offset, void *ptr, u32 data_len);

int HasInsertEjectCallback(void);
void NotifyInsertEject(int u);

void isoResetReadPos(void);
int isoReadPrimaryVolumeDescriptor(void);

#endif
