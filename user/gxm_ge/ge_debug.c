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

#include "ge_debug.h"

#if GE_DEBUG_DRAWS

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <psp2/ctrl.h>
#include <psp2/display.h>
#include <psp2/io/fcntl.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/sysmem.h>

#include "../menu.h"
#include "../states.h"

#define GE_DEBUG_CMD_PATH   "ux0:data/gxm_ge_cmd.txt"
#define GE_DEBUG_SCRIPT_PATH    "ux0:data/gxm_ge_script.txt"
#define GE_DEBUG_OUT_PATH   "ux0:data/gxm_ge_draws.txt"
#define GE_DEBUG_VFB_PATH   "ux0:data/gxm_ge_vfb.bin"
#define GE_DEBUG_BUF_SIZE   (1024U * 1024U)
#define GE_DEBUG_SKIN_FRAMES    60U

enum {
    DBG_ALL,    /* every draw of one frame */
    DBG_SKIN,   /* skinned draws only, for GE_DEBUG_SKIN_FRAMES frames */
    DBG_MESH    /* wait for a large textured 2D mesh, then record the next frame */
};

#define GE_DEBUG_MESH_VERTS     1000U

int g_ge_debug_recording  = 0;
void * volatile g_ge_debug_end_from;
volatile uint32_t g_ge_debug_mark;
volatile uint32_t g_ge_debug_mark2;
uint32_t g_ge_debug_bounces[8];
int g_ge_debug_no_partial = 0;
int             g_ge_debug_no_ram_copy;

uint32_t g_ge_debug_skip_op  = 0U;
uint32_t g_ge_debug_skip_val = 0U;
uint32_t g_ge_debug_cut_from = 0U;
uint32_t g_ge_debug_cut_to   = 0U;

static char     *s_buf;
static uint32_t  s_len;
static uint32_t  s_draw;
static uint32_t  s_first_frame;
static uint32_t  s_frames;
static int       s_filter;
static int       s_save_targets;    /* also save the render targets when the recording ends */
static uint32_t  s_regs[256];
static int       s_rtt_left;

static void dbg_printf(const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    int n = vsnprintf(s_buf + s_len, GE_DEBUG_BUF_SIZE - s_len, fmt, ap);
    va_end(ap);

    if (n > 0 && (uint32_t)n < GE_DEBUG_BUF_SIZE - s_len)
        s_len += (uint32_t)n;
}

static void dbg_start(GxmGeCtx *c, int filter, uint32_t frames)
{
    if (s_buf == NULL) {
        SceUID uid  = sceKernelAllocMemBlock("ge_debug", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW,
                                             GE_DEBUG_BUF_SIZE, NULL);
        void  *base = NULL;
        if (uid < 0 || sceKernelGetMemBlockBase(uid, &base) < 0) {
            geBootLog("[gxm_ge] debug buffer: 0x%08X\n", (unsigned)uid);
            return;
        }
        s_buf = (char *)base;
    }

    memset(s_regs, 0, sizeof(s_regs));
    s_len                = 0U;
    s_draw               = 0U;
    s_filter             = filter;
    s_frames             = frames;
    s_first_frame        = c->frame_no + 1U;
    g_ge_debug_recording = 1;
}

static void dbg_finish(void)
{
    g_ge_debug_recording = 0;

    SceUID fd = sceIoOpen(GE_DEBUG_OUT_PATH, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
    if (fd >= 0) {
        sceIoWrite(fd, s_buf, s_len);
        sceIoClose(fd);
    }
    geBootLog("[gxm_ge] draws dumped: %u draws, %u bytes\n", (unsigned)s_draw, (unsigned)s_len);
}

/* One 8-word header (offset, PSP size, GXM size, stride, tiled, last frame) + pixels per target */
static void dbg_save_vfbs(GxmGeCtx *c)
{
    geVfbEndScene(c);
    sceGxmFinish(c->gxm);

    SceUID fd = sceIoOpen(GE_DEBUG_VFB_PATH, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
    if (fd < 0)
        return;
    for (uint32_t i = 0; i < GE_MAX_VFBS; ++i) {
        const GeVfb *v = &c->vfbs[i];
        if (!v->in_use)
            continue;
        uint32_t head[8] = { v->vram_off, v->psp_w, v->psp_h, v->gxm_w, v->gxm_h, v->gxm_stride,
                             (uint32_t)v->is_tiled, v->last_draw_frame };
        sceIoWrite(fd, head, sizeof(head));
        sceIoWrite(fd, v->mem, v->gxm_stride * v->gxm_h * 4U);
    }
    for (uint32_t i = 0; i < GE_RAM_COPIES; ++i) {
        const GeRamCopy *r = &c->ram_copies[i];
        if (r->mem == NULL)
            continue;
        uint32_t head[8] = { r->addr, r->w, r->h, r->gxm_w, r->gxm_h, r->gxm_w, 1U, r->last_frame };
        sceIoWrite(fd, head, sizeof(head));
        sceIoWrite(fd, r->mem, r->gxm_w * r->gxm_h * 4U);
    }
    sceIoClose(fd);
    geBootLog("[gxm_ge] render targets saved at F%u\n", (unsigned)c->frame_no);
}

/* Save the real 2 MiB of eDRAM, leaving out what only the shadow holds */
static void dbg_save_edram(GxmGeCtx *c)
{
    geVramBounceInvalidate(c);
    const void *src = gePspVramFresh(c, 0U, PSP_VRAM_SIZE);
    SceUID      fd  = sceIoOpen(GE_DEBUG_VFB_PATH, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
    if (fd < 0)
        return;
    if (src != NULL)
        sceIoWrite(fd, src, PSP_VRAM_SIZE);
    sceIoClose(fd);
    geBootLog("[gxm_ge] eDRAM saved: %d\n", src != NULL);
}

/* Count how often the game flips its framebuffer: works with 960x544 on and off */
static void dbg_count_flips(const GxmGeCtx *c, uint64_t now)
{
    static uint64_t s_since_us;
    static uint32_t s_last_fb;
    static uint32_t s_flips;

    uint32_t fb = c->shm->live_fb_topaddr;
    if (fb != s_last_fb) {
        s_last_fb = fb;
        s_flips++;
    }
    if (now - s_since_us < 5000000ULL)
        return;
    geBootLog("[gxm_ge] game flips: %.1f/s (mode %u)\n",
              (double)s_flips * 1e6 / (double)(uint32_t)(now - s_since_us), (unsigned)c->shm->mode);
    s_since_us = now;
    s_flips    = 0U;
}

/* Run a scene with the GPU idle before and after it: slow, but shows what each one costs */
static volatile int s_gpu_left;

void geDebugGpuScene(const GxmGeCtx *c, int ended)
{
    static uint64_t s_t0;

    if (s_gpu_left <= 0)
        return;
    sceGxmFinish(c->gxm);
    if (!ended) {
        s_t0 = sceKernelGetProcessTimeWide();
        return;
    }
    s_gpu_left--;
    uint32_t us = (uint32_t)(sceKernelGetProcessTimeWide() - s_t0);
    geBootLog("[gpu] F%u fb=%06X %ux%u draws=%u depth=%d: %u us from %d\n", (unsigned)c->frame_no,
              c->cur_vfb ? (unsigned)c->cur_vfb->vram_off : 0U,
              c->cur_vfb ? (unsigned)c->cur_vfb->gxm_w : 0U,
              c->cur_vfb ? (unsigned)c->cur_vfb->gxm_h : 0U,
              (unsigned)c->scene_draw_count, c->cur_depth != NULL, (unsigned)us,
              (g_ge_debug_end_from != NULL) ? (int)((char *)g_ge_debug_end_from - (char *)(uintptr_t)geDebugGpuScene) : 0);
    g_ge_debug_end_from = NULL;
}

void geDebugGpuSplit(const GeState *ge, uint32_t pass, int two_pass, int overlay)
{
    if (s_gpu_left <= 0)
        return;
    geBootLog("[gpu] split: pass=%u 2p=%d overlay=%d abe=%X/%X zte=%X zmsk=%X ste=%X/%X ate=%X/%X vt=%X\n",
              (unsigned)pass, two_pass, overlay,
              (unsigned)ge->regs[GE_CMD_ABE], (unsigned)ge->regs[GE_CMD_ALPHA],
              (unsigned)ge->regs[GE_CMD_ZTE], (unsigned)ge->regs[GE_CMD_ZMSK],
              (unsigned)ge->regs[GE_CMD_STE], (unsigned)ge->regs[GE_CMD_STEST],
              (unsigned)ge->regs[GE_CMD_ATE], (unsigned)ge->regs[GE_CMD_ATEST],
              (unsigned)ge->regs[GE_CMD_VTYPE]);
}

/*
 * Input latency probe. "lag" waits for the left stick to move, then logs when the game's view
 * matrix reacts, when that picture is queued, finished, handed to the display and shown.
 */
enum { LAG_VIEW, LAG_QUEUED, LAG_FINISHED, LAG_HANDED, LAG_SHOWN, LAG_STEPS };

static volatile int      s_lag_state;   /* 0 = off, 1 = armed, else 2 + steps already timed */
static volatile uint32_t s_lag_seq;
static uint64_t          s_lag_t0;
static uint32_t          s_lag_ms[LAG_STEPS];
static float             s_lag_view[12];
static uint32_t          s_lag_lists;
static uint64_t          s_lag_lists_t0;

/* Nothing is written to the card before the end: that alone takes ~10 ms per line */
static void lag_step(int step)
{
    if (s_lag_state != 2 + step)
        return;
    s_lag_ms[step] = (uint32_t)((sceKernelGetProcessTimeWide() - s_lag_t0) / 1000ULL);
    s_lag_state    = 3 + step;
}

void geDebugLagList(GxmGeCtx *c)
{
    SceCtrlData pad;
    int         moved = memcmp(s_lag_view, c->ge.view, sizeof(s_lag_view)) != 0;

    s_lag_lists++;
    if (s_lag_state == 1 && !moved) {
        sceCtrlPeekBufferPositive(0, &pad, 1);
        if (pad.lx > 200 || pad.lx < 56 || pad.ly > 200 || pad.ly < 56) {
            s_lag_t0    = sceKernelGetProcessTimeWide();
            s_lag_state = 2;
        }
    } else if (moved) {
        lag_step(LAG_VIEW);
    }
    memcpy(s_lag_view, c->ge.view, sizeof(s_lag_view));

    /* The console draws the picture itself while tracing: there is nothing more to time */
    int done = (s_lag_state == 2 + LAG_STEPS) ||
               (s_lag_state > 2 && c->shm->mode == GXM_GE_MODE_TRACE);
    if (done) {
        uint32_t dt = (uint32_t)(sceKernelGetProcessTimeWide() - s_lag_lists_t0);
        int      n  = s_lag_state - 2;
        s_lag_state = 0;
        for (int i = n; i < LAG_STEPS; ++i)
            s_lag_ms[i] = 0U;
        geBootLog("[lag] view %u queued %u finished %u handed %u shown %u ms | %.1f lists/s\n",
                  (unsigned)s_lag_ms[LAG_VIEW], (unsigned)s_lag_ms[LAG_QUEUED],
                  (unsigned)s_lag_ms[LAG_FINISHED], (unsigned)s_lag_ms[LAG_HANDED],
                  (unsigned)s_lag_ms[LAG_SHOWN], (double)s_lag_lists * 1e6 / (double)dt);
    }
}

void geDebugLagPresent(uint32_t seq)
{
    if (s_lag_state != 2 + LAG_QUEUED)
        return;
    s_lag_seq = seq;
    lag_step(LAG_QUEUED);
}

void geDebugLagDisplay(uint32_t ready_seq, int handed_over)
{
    if (s_lag_state >= 2 + LAG_FINISHED && (int32_t)(ready_seq - s_lag_seq) >= 0) {
        lag_step(LAG_FINISHED);
        if (handed_over)
            lag_step(LAG_HANDED);
        else
            lag_step(LAG_SHOWN);
    }
}

/* Log the next display lists: where they start and end, and why they ended */
static volatile int s_lists_left;

void geDebugList(uint32_t start, uint32_t end, uint32_t stall, uint32_t why, uint32_t cmds, uint32_t draws)
{
    if (s_lists_left <= 0)
        return;
    s_lists_left--;
    geBootLog("[list] %08X..%08X stall=%08X why=%u cmds=%u draws=%u\n", (unsigned)start, (unsigned)end,
              (unsigned)stall, (unsigned)why, (unsigned)cmds, (unsigned)draws);
}

/* Log 64 words of PSP memory */
static void dbg_peek(uint32_t addr)
{
    const uint32_t *p = (const uint32_t *)ge_psp_ram_ptr(addr & GE_ADDR_MASK_WORD);
    for (uint32_t i = 0; p != NULL && i < 64U; i += 8U)
        geBootLog("[peek] %08X: %08X %08X %08X %08X %08X %08X %08X %08X\n", (unsigned)(addr + i * 4U),
                  (unsigned)p[i], (unsigned)p[i + 1], (unsigned)p[i + 2], (unsigned)p[i + 3],
                  (unsigned)p[i + 4], (unsigned)p[i + 5], (unsigned)p[i + 6], (unsigned)p[i + 7]);
}

/* Largest block each memory pool really hands out, next to what it claims to have left */
static void dbg_probe_memory(void)
{
    static const struct { const char *name; SceKernelMemBlockType type; uint32_t step; } pools[] = {
        { "user_uc", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE,          256U * 1024U },
        { "user_rw", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW,                  256U * 1024U },
        { "phycont", SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_PHYCONT_NC_RW, 1024U * 1024U },
        { "cdram",   SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW,            256U * 1024U },
    };
    SceKernelFreeMemorySizeInfo fmi = { sizeof(fmi) };
    sceKernelGetFreeMemorySize(&fmi);
    geBootLog("[mem] claimed: user=%uK cdram=%uK phycont=%uK\n", (unsigned)(fmi.size_user >> 10),
              (unsigned)(fmi.size_cdram >> 10), (unsigned)(fmi.size_phycont >> 10));

    for (uint32_t i = 0; i < sizeof(pools) / sizeof(pools[0]); ++i) {
        uint32_t best = 0U, total = 0U, n = 0U;
        void    *base = NULL;
        SceUID   uids[64];
        for (uint32_t size = 32U * 1024U * 1024U; size >= pools[i].step && n < 64U;) {
            uids[n] = sceKernelAllocMemBlock("probe", pools[i].type, size, NULL);
            if (uids[n] < 0) {
                size = (size / 2U >= pools[i].step) ? size / 2U : 0U;
                if (size == 0U)
                    break;
                continue;
            }
            if (best == 0U) {
                best = size;
                sceKernelGetMemBlockBase(uids[n], &base);
            }
            total += size;
            n++;
        }
        while (n > 0U)
            sceKernelFreeMemBlock(uids[--n]);
        geBootLog("[mem] %s: largest=%uK total=%uK at %p\n", pools[i].name,
                  (unsigned)(best >> 10), (unsigned)(total >> 10), base);
    }
}

static void dbg_run_command(GxmGeCtx *c, const char *cmd, uint64_t now);

/*
 * Commands to run at set times, for games that switch the network off. They are read once
 * per launch, from lines of "SECONDS COMMAND".
 */
static void dbg_run_script(GxmGeCtx *c, uint64_t now)
{
    static char     s_script[512];
    static char    *s_line;
    static uint64_t s_start;

    if (s_start == 0ULL) {
        s_start   = now;
        SceUID fd = sceIoOpen(GE_DEBUG_SCRIPT_PATH, SCE_O_RDONLY, 0);
        if (fd < 0)
            return;
        sceIoRead(fd, s_script, sizeof(s_script) - 1U);
        sceIoClose(fd);
        sceIoRemove(GE_DEBUG_SCRIPT_PATH);
        s_line = s_script;
    }
    if (s_line == NULL || *s_line == '\0')
        return;

    char    *cmd = NULL;
    uint32_t at  = (uint32_t)strtoul(s_line, &cmd, 10);
    if (now - s_start < at * 1000000ULL)
        return;

    char *end = strchr(cmd, '\n');
    if (end != NULL)
        *end = '\0';
    s_line = (end != NULL) ? end + 1 : NULL;
    dbg_run_command(c, cmd + 1, now);
}

void geDebugPoll(GxmGeCtx *c)
{
    static uint64_t s_next_us;
    static char     s_last[32];

    uint64_t now = sceKernelGetProcessTimeWide();
    dbg_count_flips(c, now);
    if (now < s_next_us)
        return;
    s_next_us = now + 1000000ULL;

    if (g_ge_debug_recording)
        return;
    if (s_save_targets) {
        s_save_targets = 0;
        dbg_save_vfbs(c);
    }
    dbg_run_script(c, now);

    char   cmd[32] = { 0 };
    SceUID fd      = sceIoOpen(GE_DEBUG_CMD_PATH, SCE_O_RDONLY, 0);
    if (fd < 0)
        return;
    sceIoRead(fd, cmd, sizeof(cmd) - 1U);
    sceIoClose(fd);

    if (s_last[0] == '\0') {
        /* Never act on a command left over from an earlier launch */
        memcpy(s_last, cmd, sizeof(s_last));
        return;
    }
    if (memcmp(s_last, cmd, sizeof(s_last)) == 0)
        return;
    memcpy(s_last, cmd, sizeof(s_last));
    dbg_run_command(c, cmd, now);
}

static uint32_t s_check_n[9], s_check_us[9], s_check_page[32], s_push_n, s_push_us;

void geDebugBounceDone(uint32_t op, uint32_t asked, uint32_t changed, uint64_t us)
{
    (void)asked;
    if (op != 4U) {
        s_push_n++;
        s_push_us += (uint32_t)us;
        return;
    }
    uint32_t n = 0U;
    for (uint32_t p = 0; p < 32U; ++p) {
        if ((changed >> p) & 1U) {
            s_check_page[p]++;
            n++;
        }
    }
    if (n > 8U)
        n = 8U;
    s_check_n[n]++;
    s_check_us[n] += (uint32_t)us;
}

/* Look 5000 times per second at what Cores 2 and 3 are doing, for three seconds */
static int dbg_prof_thread(SceSize args, void *argp)
{
    static const char *const names[GE_MARK_COUNT] = {
        "idle", "packet", "l1", "tex", "select", "bind", "state", "vuni", "draw", "after", "wait", "end"
    };
    static uint32_t stage[18];
    static uint32_t mark[GE_MARK_COUNT];
    GxmGeCtx       *c = &g_ge_ctx;
    uint32_t        n = 0U;
    (void)args; (void)argp;

    memset(stage, 0, sizeof(stage));
    memset(mark, 0, sizeof(mark));
    memset(g_ge_debug_bounces, 0, sizeof(g_ge_debug_bounces));
    memset(s_check_n, 0, sizeof(s_check_n));
    memset(s_check_us, 0, sizeof(s_check_us));
    memset(s_check_page, 0, sizeof(s_check_page));
    s_push_n = s_push_us = 0U;
    uint32_t f0 = c->frame_no;
    uint64_t t0 = sceKernelGetProcessTimeWide();
    while (sceKernelGetProcessTimeWide() - t0 < 3000000ULL) {
        uint32_t s = (c->list_queue_len == 0U) ? 0U : g_ge_debug_mark2;
        uint32_t m = g_ge_debug_mark;
        stage[(s < 17U) ? s : 17U]++;
        mark[(m < GE_MARK_COUNT) ? m : 0U]++;
        n++;
        sceKernelDelayThread(200);
    }
    uint32_t frames = c->frame_no - f0;
    geBootLog("[prof] %u samples, %u frames; permille of the time:\n", (unsigned)n, (unsigned)frames);
    geBootLog("[prof] bounces: push %u, scratchpad %u, check %u; dynamic %08X, hot %08X\n",
              (unsigned)g_ge_debug_bounces[1], (unsigned)g_ge_debug_bounces[3], (unsigned)g_ge_debug_bounces[4],
              (unsigned)c->vram_dynamic_pages, (unsigned)c->vram_hot_pages);
    geBootLog("[prof] push: %u, %u us\n", (unsigned)s_push_n, (unsigned)(s_push_us / (s_push_n + 1U)));
    for (uint32_t i = 0; i < 9U; ++i) {
        if (s_check_n[i] != 0U)
            geBootLog("[prof] check, %u changed: %u, %u us\n", (unsigned)i, (unsigned)s_check_n[i],
                      (unsigned)(s_check_us[i] / s_check_n[i]));
    }
    for (uint32_t i = 0; i < 32U; ++i) {
        if (s_check_page[i] != 0U)
            geBootLog("[prof] page %u changed: %u\n", (unsigned)i, (unsigned)s_check_page[i]);
    }
    for (uint32_t i = 0; i < 18U; ++i) {
        if (stage[i] != 0U)
            geBootLog("[prof] core 2 stage %u: %u\n", (unsigned)i, (unsigned)(stage[i] * 1000U / n));
    }
    for (uint32_t i = 0; i < GE_MARK_COUNT; ++i)
        geBootLog("[prof] core 3 %s: %u\n", names[i], (unsigned)(mark[i] * 1000U / n));
    return sceKernelExitDeleteThread(0);
}

static void dbg_run_command(GxmGeCtx *c, const char *cmd, uint64_t now)
{
    geBootLog("[gxm_ge] debug command: %s\n", cmd);

    if (strncmp(cmd, "on", 2) == 0)
        gxmGeSetMode(GXM_GE_MODE_NATIVE);
    else if (strncmp(cmd, "trace", 5) == 0)
        gxmGeSetMode(GXM_GE_MODE_TRACE);
    else if (strncmp(cmd, "off", 3) == 0)
        gxmGeSetMode(GXM_GE_MODE_OFF);
    else if (strncmp(cmd, "save ", 5) == 0)
        saveState((int)strtol(cmd + 5, NULL, 10));
    else if (strncmp(cmd, "load ", 5) == 0)
        loadState((int)strtol(cmd + 5, NULL, 10));
    else if (strncmp(cmd, "gpu", 3) == 0)
        s_gpu_left = 60;
    else if (strncmp(cmd, "lag", 3) == 0) {
        s_lag_lists    = 0U;
        s_lag_lists_t0 = now;
        s_lag_state    = 1;
    } else if (strncmp(cmd, "peek ", 5) == 0) {
        dbg_peek((uint32_t)strtoul(cmd + 5, NULL, 16));
    } else if (strncmp(cmd, "lists", 5) == 0) {
        s_lists_left = 40;
    } else if (strncmp(cmd, "mem", 3) == 0 && cmd[3] != 'u')
        dbg_probe_memory();
    else if (strncmp(cmd, "menu", 4) == 0)
        EnterAdrenalineMenu();
    else if (strncmp(cmd, "dump", 4) == 0)
        dbg_start(c, DBG_ALL, 1U);
    else if (strncmp(cmd, "prof", 4) == 0) {
        SceUID th = sceKernelCreateThread("ge_prof", dbg_prof_thread, 0x40, 0x4000, 0, 0x10000, NULL);
        if (th >= 0)
            sceKernelStartThread(th, 0, NULL);
    } else if (strncmp(cmd, "mesh", 4) == 0)
        dbg_start(c, DBG_MESH, 1U);
    else if (strncmp(cmd, "skin", 4) == 0)
        dbg_start(c, DBG_SKIN, GE_DEBUG_SKIN_FRAMES);
    else if (strncmp(cmd, "skip ", 5) == 0) {
        char *end = NULL;
        g_ge_debug_skip_op  = (uint32_t)strtoul(cmd + 5, &end, 16) & 0xFFU;
        g_ge_debug_skip_val = (uint32_t)strtoul(end, NULL, 16) & 0xFFFFFFU;
    } else if (strncmp(cmd, "cut ", 4) == 0) {
        char *end = NULL;
        g_ge_debug_cut_from = (uint32_t)strtoul(cmd + 4, &end, 10);
        g_ge_debug_cut_to   = (uint32_t)strtoul(end, NULL, 10);
    } else if (strncmp(cmd, "rtt", 3) == 0)
        s_rtt_left = 16;
    else if (strncmp(cmd, "partial", 7) == 0)
        g_ge_debug_no_partial = (strncmp(cmd + 7, " off", 4) == 0);
    else if (strncmp(cmd, "ramcopy", 7) == 0)
        g_ge_debug_no_ram_copy = (strncmp(cmd + 7, " off", 4) == 0);
    else if (strncmp(cmd, "edram", 5) == 0)
        dbg_save_edram(c);
    else if (strncmp(cmd, "vfb", 3) == 0)
        dbg_save_vfbs(c);
    else if (strncmp(cmd, "exit", 4) == 0)
        sceKernelExitProcess(0);
}

void geDebugRttDraw(GxmGeCtx *c, const GeVfb *vfb, const GeVertex *v, const uint16_t *idx,
                    uint32_t count, int rc, const float vp[6], const uint32_t clip[5],
                    const float uv_so[4], uint32_t fvar, uint32_t pass)
{
    if (s_rtt_left <= 0 || geVfbIsMainOff(c, vfb->vram_off))
        return;
    s_rtt_left--;

    geBootLog("[rtt] F%u fb=%06X rc=%08X n=%u fvar=%X pass=%u ext=%X,%X mem=%p cd=%d d=%d\n",
              (unsigned)c->frame_no, (unsigned)vfb->vram_off, (unsigned)rc, (unsigned)count,
              (unsigned)fvar, (unsigned)pass, (unsigned)c->scene_ext_x, (unsigned)c->scene_ext_y,
              vfb->mem, vfb->in_cdram, c->cur_depth != NULL);
    geBootLog("[rtt]   vp=%.1f,%.1f,%.1f,%.1f,%.2f,%.2f clip=%X:%u,%u,%u,%u uv=%f,%f,%f,%f\n",
              vp[0], vp[1], vp[2], vp[3], vp[4], vp[5], (unsigned)clip[0], (unsigned)clip[1],
              (unsigned)clip[2], (unsigned)clip[3], (unsigned)clip[4],
              uv_so[0], uv_so[1], uv_so[2], uv_so[3]);
    for (uint32_t i = 0; i < 4U && i < count; ++i) {
        const GeVertex *p = &v[idx[i]];
        geBootLog("[rtt]   i%u xyz=%.1f,%.1f,%.1f uv=%.2f,%.2f\n", (unsigned)idx[i],
                  p->pos[0], p->pos[1], p->pos[2], p->uv[0], p->uv[1]);
    }
    const uint32_t *t = c->st_tex0_words;
    geBootLog("[rtt]   tex=%08X %08X %08X %08X\n", (unsigned)t[0], (unsigned)t[1],
              (unsigned)t[2], (unsigned)t[3]);
}

/* Registers that only steer the parser: they would bury the state changes that matter */
static int dbg_reg_is_noise(uint32_t op)
{
    return op <= GE_CMD_BASE || (op >= GE_CMD_OFFSETADDR && op <= GE_CMD_ORIGIN) ||
           (op >= GE_CMD_BOFS && op <= GE_CMD_BONE) || (op >= GE_CMD_WMS && op <= GE_CMD_TGEN) ||
           op == GE_CMD_TFLUSH || op == GE_CMD_TSYNC;
}

void geDebugRecordPrim(GxmGeCtx *c, uint32_t arg)
{
    GeState             *ge = &c->ge;
    const uint32_t      *r  = ge->regs;
    const GeVtypeLayout *l  = &ge->cached_vlayout;
    uint32_t             vc = arg & 0xFFFFU;

    if (s_filter == DBG_MESH) {
        if (vc < GE_DEBUG_MESH_VERTS || ((r[GE_CMD_VTYPE] >> 23) & 1U) == 0U || (r[GE_CMD_TME] & 1U) == 0U)
            return;
        geBootLog("[gxm_ge] mesh of %u vertices in frame %u\n", (unsigned)vc, (unsigned)c->frame_no);
        s_filter       = DBG_ALL;
        s_first_frame  = c->frame_no + 1U;
        s_save_targets = 1;
    }
    if ((int32_t)(c->frame_no - s_first_frame) < 0)
        return;
    /* Some games flip twice per picture: wait for a frame that draws something */
    if (s_draw == 0U)
        s_first_frame = c->frame_no;
    if (c->frame_no - s_first_frame >= s_frames) {
        dbg_finish();
        return;
    }
    if (s_filter == DBG_SKIN) {
        int changed = 0;
        if ((r[GE_CMD_VTYPE] & 0x600U) == 0U)
            return;
        for (uint32_t op = 0; op < 256U && !changed; ++op)
            changed = (r[op] & 0xFFFFFFU) != s_regs[op] && !dbg_reg_is_noise(op);
        if (!changed)
            return;
    }

    dbg_printf("D%u F%u p%u n%u va=%08X st=%u ch=%08X :", (unsigned)s_draw, (unsigned)c->frame_no,
               (unsigned)((arg >> 16) & 7U), (unsigned)vc, (unsigned)ge->vaddr,
               (unsigned)l->stride, (unsigned)ge->clut_hash);
    for (uint32_t op = 0; op < 256U; ++op) {
        uint32_t v = r[op] & 0xFFFFFFU;
        if (v == s_regs[op] || dbg_reg_is_noise(op))
            continue;
        s_regs[op] = v;
        dbg_printf(" %02X=%X", (unsigned)op, (unsigned)v);
    }

    uint32_t show  = (vc < 4U) ? vc : (s_filter == DBG_SKIN) ? 1U : (vc <= 64U) ? 4U : 1U;
    uint32_t bytes = show * l->stride * l->mrp_cnt;
    uint32_t avail = 0U;
    const uint8_t *src = (l->idx_fmt == 0U && bytes > 0U)
                       ? (const uint8_t *)gePspDataPtr(c, ge->vaddr, bytes, &avail) : NULL;
    if (src != NULL) {
        dbg_printf(" |");
        for (uint32_t i = 0; i < bytes; ++i)
            dbg_printf("%s%02X", (i != 0U && i % l->stride == 0U) ? "," : "", src[i]);
    }
    dbg_printf("\n");
    s_draw++;
}

#endif
