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

#ifndef GE_DEBUG_H
#define GE_DEBUG_H

#include "ge_internal.h"

/*
 * Remote-controlled draw recorder, built only with -DGE_DEBUG_DRAWS=1.
 *
 * ux0:data/gxm_ge_cmd.txt is polled once a second and acted on when its text changes:
 *   on...    enable 960x544
 *   off...   disable it
 *   trace... let the console draw while the parser follows (use with edram)
 *   dump...  record every draw of the next frame with its full register state
 *   skin...  record the state changes between skinned draws over the next 60 frames
 *   partial off / partial on...  draw small 2D passes with full-size scenes, or not
 *   rtt...    log the next 16 draws into render targets to the boot log
 *   cut A B           with trace: empty draws A to B-1 before the console gets to them
 *                     (with trace the console leaves those out too)
 *   skip OP VALUE     (hex) do not draw while GE register OP holds VALUE; "skip 0 0" ends it
 *   save N / load N   save or load state N (add a second number to repeat a command)
 *   edram... save the real eDRAM to the same file as vfb (960x544 must have been on once)
 *   gpu...   time the next 24 scenes on the GPU alone, one after the other
 *   lists... log the next 40 display lists
 *   peek ADDR         (hex) log 64 words of PSP memory
 *   mem...   log the largest block every memory pool can still give
 *   menu...  open the Adrenaline menu, as the PS button does
 *   lag...   time the next left stick movement from the pad to the screen
 *   vfb...   save every framebuffer and render target to ux0:data/gxm_ge_vfb.bin
 *   ramcopy off / ramcopy on...  write screen areas copied to PSP RAM there, or keep them on the GPU
 *   exit...  close the game
 *
 * ux0:data/gxm_ge_script.txt is read once per launch: lines of "SECONDS COMMAND".
 */
#ifndef GE_DEBUG_DRAWS
#define GE_DEBUG_DRAWS  0
#endif

#if GE_DEBUG_DRAWS

extern int g_ge_debug_recording;
extern void * volatile g_ge_debug_end_from; /* who asked Core 2 to end the scene */
extern int g_ge_debug_no_partial;
extern int g_ge_debug_no_ram_copy;
extern uint32_t g_ge_debug_skip_op;
extern uint32_t g_ge_debug_skip_val;
extern uint32_t g_ge_debug_cut_from;
extern uint32_t g_ge_debug_cut_to;

void geDebugPoll(GxmGeCtx *c);
void geDebugGpuScene(const GxmGeCtx *c, int ended);
void geDebugGpuSplit(const GeState *ge, uint32_t pass, int two_pass, int overlay);
void geDebugList(uint32_t start, uint32_t end, uint32_t stall, uint32_t why, uint32_t cmds, uint32_t draws);
void geDebugLagList(GxmGeCtx *c);
void geDebugLagPresent(uint32_t seq);
void geDebugLagDisplay(uint32_t ready_seq, int handed_over);
void geDebugRecordPrim(GxmGeCtx *c, uint32_t arg);
void geDebugRttDraw(GxmGeCtx *c, const GeVfb *vfb, const GeVertex *v, const uint16_t *idx,
                    uint32_t count, int rc, const float vp[6], const uint32_t clip[5],
                    const float uv_so[4], uint32_t fvar, uint32_t pass);

#define GE_DEBUG_SKIPPING()     __builtin_expect(g_ge_debug_skip_op != 0U, 0)
#define GE_DEBUG_SKIP(regs) \
    (GE_DEBUG_SKIPPING() && ((regs)[g_ge_debug_skip_op] & 0xFFFFFFU) == g_ge_debug_skip_val)
#define GE_DEBUG_NO_PARTIAL     (g_ge_debug_no_partial != 0)
#define GE_DEBUG_NO_RAM_COPY    (g_ge_debug_no_ram_copy != 0)
/* What Core 3 is doing, for the sampling profiler ("prof") */
enum { GE_MARK_IDLE, GE_MARK_PACKET, GE_MARK_L1, GE_MARK_TEX, GE_MARK_SELECT, GE_MARK_BIND, GE_MARK_STATE,
       GE_MARK_VUNI, GE_MARK_DRAW, GE_MARK_AFTER, GE_MARK_WAIT, GE_MARK_END, GE_MARK_COUNT };
extern volatile uint32_t g_ge_debug_mark;
extern volatile uint32_t g_ge_debug_mark2;  /* same for Core 2: 1 = commands, 2 = fast draw, 3 = other draw, ... */
#define GE_DEBUG_MARK2(m)   ((void)(g_ge_debug_mark2 = (m)))
#define GE_DEBUG_MARK(m)    ((void)(g_ge_debug_mark = GE_MARK_##m))
extern uint32_t g_ge_debug_bounces[8];
#define geDebugCountBounce(op)  ((void)(g_ge_debug_bounces[(op) & 7U]++))
void geDebugBounceDone(uint32_t op, uint32_t asked, uint32_t changed, uint64_t us);
#define geDebugEndFrom(c) \
    do { \
        if ((c)->in_scene && g_ge_debug_end_from == NULL) \
            g_ge_debug_end_from = __builtin_return_address(0); \
    } while (0)
#define GE_DEBUG_RECORDING()    __builtin_expect(g_ge_debug_recording != 0, 0)

#else

#define geDebugPoll(c)              ((void)0)
#define geDebugGpuScene(c, ended)   ((void)0)
#define geDebugGpuSplit(ge, pass, two, o)   ((void)0)
#define geDebugList(s, e, st, w, n, d)  ((void)0)
#define geDebugLagList(c)           ((void)0)
#define geDebugLagPresent(seq)      ((void)0)
#define geDebugLagDisplay(seq, h)   ((void)0)
#define geDebugRecordPrim(c, arg)   ((void)0)
#define geDebugEndFrom(c)   ((void)0)
#define GE_DEBUG_MARK(m)    ((void)0)
#define GE_DEBUG_MARK2(m)   ((void)0)
#define geDebugCountBounce(op)  ((void)0)
#define geDebugBounceDone(op, asked, changed, us)   ((void)0)
#define geDebugRttDraw(c, vfb, v, idx, count, rc, vp, clip, uv_so, fvar, pass)  ((void)(rc))
#define GE_DEBUG_SKIPPING()     0
#define GE_DEBUG_SKIP(regs)     0
#define GE_DEBUG_NO_PARTIAL     0
#define GE_DEBUG_NO_RAM_COPY    0
#define GE_DEBUG_RECORDING()        0

#endif

#endif
