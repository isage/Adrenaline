/*
    Adrenaline
    Copyright (C) 2026 shoui520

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

/*
 * Adrenaline Native 960x544 Vita GXM (SGX543) PSP GE Renderer
 * Public interface for Adrenaline userland (menu.c / main.c).
 */

#ifndef GXM_GE_H
#define GXM_GE_H

#include <stdint.h>
#include <psp2/gxm.h>

#include "../../gxm_ge_proto.h"

typedef struct {
    uint32_t mode;
    uint32_t psp_ready;
    uint32_t frames;
    uint32_t lists;
    uint32_t draws;
    uint32_t verts;
    uint32_t rtts;
    uint32_t xstarts;
    uint32_t vfb_count;
    uint32_t tex_uploads;
    uint32_t parse_us;
    uint32_t gxm_us;
} GxmGeStats;

int  gxmGeInit(void);
void gxmGeTerm(void);

void    gxmGeSetMode(uint8_t mode);
uint8_t gxmGeGetMode(void);

/*
 * Returns non-zero when Native 960x544 mode is active and a freshly rendered
 * 960x544 SceGxmTexture is ready for AdrenalineDraw to present 1:1.
 * When zero (CPU/AVC-only frames, XMB boot logos, HOME dialog, or Mode != Native),
 * AdrenalineDraw shows the PSP's own picture as before.
 */
int                   gxmGeHasNativeFrame(void);
uint32_t              gxmGeGetPresentFrameId(void);
const SceGxmTexture  *gxmGeGetPresentTexture(void);

/* Show the newest finished picture without a GPU scene; 0 = not possible, draw it instead */
int                   gxmGeShowPresentDirect(void);
void                  gxmGeGetStats(GxmGeStats *out);

/*
 * SceGxm only allows one open scene (sceGxmBeginScene..sceGxmEndScene) across
 * the entire process. Both
 * AdrenalineDraw (Core 0) and the GE worker (Core 1) serialize scene brackets
 * through this lightweight mutex.
 */
void                  gxmGeSceneLock(void);
int                   gxmGeSceneLockCore0(void);
void                  gxmGeSceneUnlock(void);
void                  gxmGeDumpStateToBuf(char *buf, uint32_t cap);

/* Shrink the frame on screen to w x h pixels (ABGR); returns 0 when there is no native frame */
int                   gxmGeGetThumbnail(uint32_t *dst, uint32_t w, uint32_t h);

/*
 * Save states: park the worker while PSP RAM is copied or replaced, store the blocks next to
 * the RAM (or fill them from the file), then resume with what happened to the RAM.
 */
#define GXM_GE_STATE_BLOCKS 2

enum GxmGeStateResult {
    GXM_GE_STATE_KEPT     = 0,  /* RAM unchanged */
    GXM_GE_STATE_REPLACED = 1,  /* other RAM, blocks not available */
    GXM_GE_STATE_RESTORED = 2,  /* other RAM, blocks filled from the same state */
};

typedef struct {
    void     *data;
    uint32_t  size;
} GxmGeStateBlock;

int                   gxmGeStatePark(int want_gpu);
int                   gxmGeStateGetBlocks(GxmGeStateBlock blocks[GXM_GE_STATE_BLOCKS]);
void                  gxmGeStateResume(int result);

#endif /* GXM_GE_H */
