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
 * Shared lockless ePSP (Allegrex) <-> Vita (ARM / SceGxm) GE bridge protocol.
 *
 * Lives in uncached bank 3 CDRAM (unused 512 KiB window between FLASH0.ARK
 * at 0x8BA40000 and Adrenaline savestate/control data at 0x8BCC0000):
 *   Allegrex uncached VA : 0xABC00000
 *   Vita     uncached VA : 0x73C00000  (CONVERT_ADDRESS(0xABC00000))
 *
 * Both CPUs are 32-bit little-endian; all cross-CPU control fields are
 * accessed via uncached memory + explicit hardware memory barriers.
 */

#ifndef GXM_GE_PROTO_H
#define GXM_GE_PROTO_H

#include <stdint.h>

#define GXM_GE_SHARED_MAGIC     0x47584D32U /* "GXM2" */
#define GXM_GE_SHARED_VERSION   7U

#define GXM_GE_SHARED_PSP_ADDR  0xABC00000U /* Allegrex uncached (kseg1) */
#define GXM_GE_SHARED_SIZE      0x00040000U /* 256 KiB reserved */

#define GXM_GE_SPAD_BOUNCE_PSP  0xABD00000U /* 16 KiB Scratchpad bounce (uncached) */
#define GXM_GE_SPAD_BOUNCE_SIZE 0x00004000U
#define GXM_GE_VRAM_BOUNCE_PSP  0xABE00000U /* 2 MiB VRAM bounce (uncached) */
#define GXM_GE_VRAM_BOUNCE_SIZE 0x00200000U

/* Handle tag for GXM-owned display lists (always positive 31-bit int) */
#define GXM_GE_DLID_TAG_MASK    0x7FFF0000U
#define GXM_GE_DLID_TAG_VAL     0x47580000U
#define GXM_GE_MAX_LISTS        256U
#define GXM_GE_RING_CAP         2048U       /* power of two */
#define GXM_GE_RING_MASK        (GXM_GE_RING_CAP - 1U)
#define GXM_GE_CB_RING_CAP      256U        /* power of two */
#define GXM_GE_CB_RING_MASK     (GXM_GE_CB_RING_CAP - 1U)

/* Virtual interrupt channel (Vita -> Allegrex) for GE callbacks / sync wake */
#define GXM_GE_VIRTUAL_INTR     12          /* KERMIT_VIRTUAL_INTR_USBGPS_CH1 (unused) */

/* Operating modes selectable live from Adrenaline menu */
enum GxmGeMode {
    GXM_GE_MODE_OFF    = 0,     /* Hardware ePSP GE passthrough */
    GXM_GE_MODE_TRACE  = 1,     /* Hardware ePSP GE + Vita shadow parser/stats */
    GXM_GE_MODE_NATIVE = 2,     /* Full Vita SGX543 960x544 rendering */
};

/* Display list states as returned by sceGeListSync() */
enum GxmGeListState {
    GXM_GE_LIST_DONE          = 0,
    GXM_GE_LIST_QUEUED        = 1,
    GXM_GE_LIST_DRAWING_DONE  = 2,
    GXM_GE_LIST_STALL_REACHED = 3,
    GXM_GE_LIST_CANCEL_DONE   = 4,
};

/* Ring command opcodes (Allegrex -> Vita) */
enum GxmGeOp {
    GXM_GE_OP_NOP             = 0,
    GXM_GE_OP_ENQUEUE         = 1,  /* dlid, list, stall, cbid, ctx, flags */
    GXM_GE_OP_DEQUEUE         = 2,  /* dlid */
    GXM_GE_OP_BREAK           = 3,  /* reset_queue */
    GXM_GE_OP_CONTINUE        = 4,
    GXM_GE_OP_SAVE_CTX        = 5,  /* ctx_guest_addr, seq */
    GXM_GE_OP_RESTORE_CTX     = 6,  /* ctx_guest_addr, seq */
    GXM_GE_OP_DISPLAY_SET_FB  = 7,  /* topaddr, stride, fmt, sync */
    GXM_GE_OP_DISPLAY_SET_MODE = 8, /* mode, width, height */
    GXM_GE_OP_DMAC_TO_VRAM    = 9,  /* dst_vram, src_ram, size */
    GXM_GE_OP_DMAC_FROM_VRAM  = 10, /* dst_ram, src_vram, size, seq */
    GXM_GE_OP_EDRAM_TRANS     = 11, /* width */
    GXM_GE_OP_SEED_STATE      = 12, /* snapshot live hw GE regs/mtx into shm */
    GXM_GE_OP_VBLANK          = 13, /* single-buffered VBlank present tick */
};

#define GXM_GE_ENQ_FLAG_HEAD        0x01U
#define GXM_GE_ENQ_FLAG_HAS_CTX     0x02U
#define GXM_GE_ENQ_FLAG_HAS_STACK   0x04U

/* Signal callback kinds */
#define GXM_GE_SIG_SIGNAL       0U
#define GXM_GE_SIG_FINISH       1U

/* VRAM & Scratchpad bounce requests (Vita -> Allegrex via 0xABE00000 / 0xABD00000) */
#define GXM_GE_VRAM_REQ_NONE        0U
#define GXM_GE_VRAM_REQ_PUSH        1U  /* Allegrex copies eDRAM -> 0xABE00000 */
#define GXM_GE_VRAM_REQ_PULL        2U  /* Allegrex copies 0xABE00000 -> eDRAM */
#define GXM_GE_VRAM_REQ_PUSH_SPAD   3U  /* Allegrex copies Scratchpad -> 0xABD00000 */
#define GXM_GE_VRAM_REQ_PUSH_MASK   4U  /* Allegrex checks/copies only pages in off(bitmask) */

/* 32-byte ring entry */
typedef struct {
    uint32_t op;
    uint32_t arg0;
    uint32_t arg1;
    uint32_t arg2;
    uint32_t arg3;
    uint32_t arg4;
    uint32_t arg5;
    uint32_t seq;
} GxmGeRingCmd;

/* 16-byte callback dispatch event (Vita -> Allegrex FIFO ring) */
typedef struct {
    uint32_t cbid;
    uint32_t kind;              /* GXM_GE_SIG_SIGNAL / FINISH */
    uint32_t arg;               /* 16-bit signal/finish arg */
    uint32_t pc;                /* cmdList arg for user CB */
} GxmGeCbEvent;

/* 68-byte live display list slot */
typedef struct {
    volatile uint32_t in_use;
    volatile uint32_t state;
    volatile uint32_t dlid;             /* unique tagged dlid owning this slot */
    volatile uint32_t list_addr;
    volatile uint32_t stall_addr;       /* updated directly by Allegrex */
    volatile int32_t  cbid;
    volatile uint32_t ctx_addr;
    volatile uint32_t stack_addr;
    volatile uint32_t stack_depth;

    volatile uint32_t submit_seq;
    volatile uint32_t done_seq;

    volatile uint32_t sig_pending;      /* 1 = Vita raised callback */
    volatile uint32_t sig_kind;         /* GXM_GE_SIG_SIGNAL / FINISH */
    volatile uint32_t sig_arg;          /* 16-bit signal/finish arg */
    volatile uint32_t sig_list_pc;      /* cmdList arg for user CB */
    volatile uint32_t sig_suspend;      /* 1 = Vita waits for sig_ack */
    volatile uint32_t sig_ack;          /* Allegrex sets == sig_pending */
} GxmGeListSlot;

/* Total matrices in PSP GE: 8 bones (12) + world (12) + view (12) + proj (16) + tgen (12) = 148 floats */
#define GXM_GE_MTX_FLOATS       148U

/* Shared control structure at 0xABC00000 / 0x73C00000 */
typedef struct {
    volatile uint32_t magic;
    volatile uint32_t version;
    volatile uint32_t mode;             /* written by Vita, read by Allegrex */
    volatile uint32_t vita_ready;       /* 1 once Vita worker is running */
    volatile uint32_t psp_ready;        /* 1 once ePSP ge_bridge is hooked */
    volatile uint32_t psp_sdk_ver;
    volatile uint32_t edram_addr_trans;
    volatile uint32_t boot_gen;         /* incremented by ePSP on every boot/game launch */

    /* Lockless ring pointers */
    volatile uint32_t ring_write;       /* Allegrex only */
    volatile uint32_t ring_read;        /* Vita only */
    volatile uint32_t draw_submit_seq;  /* Allegrex increments per enqueue */
    volatile uint32_t draw_done_seq;    /* Vita updates when queue empties */
    volatile uint32_t sync_req_seq;     /* Allegrex sync barrier (save/restore/dmac) */
    volatile uint32_t sync_ack_seq;     /* Vita acks barrier */
    volatile uint32_t psp_waiting_sync; /* non-zero while Allegrex sleeps on wake_evf */
    volatile uint32_t vram_dirty_mask;  /* 32-bit 64 KiB eDRAM page dirty bitmask */

    /* Latest presented display framebuffer (from sceDisplaySetFrameBuf / GetFrameBuf) */
    volatile uint32_t disp_topaddr;
    volatile uint32_t disp_stride;
    volatile uint32_t disp_fmt;
    volatile uint32_t disp_width;
    volatile uint32_t disp_height;
    volatile uint32_t disp_seq;
    volatile uint32_t vblank_seq;       /* Allegrex VBlank heartbeat counter */
    volatile uint32_t disp_set_since_enq;   /* 1 if SetFrameBuf called since last enqueue */

    /* On-demand CPU <-> VRAM/Scratchpad bounce handshake */
    volatile uint32_t vram_req_seq;     /* Vita writes params then increments */
    volatile uint32_t vram_req_op;
    volatile uint32_t vram_req_off;     /* offset within 2 MiB eDRAM */
    volatile uint32_t vram_req_len;
    volatile uint32_t vram_ack_seq;     /* Allegrex sets == vram_req_seq */
    volatile uint32_t dbg_bad_usp;      /* last out-of-range sceKernelGetUserIntrStack() */
    volatile uint32_t dbg_bad_c14;      /* COP0_CTRL_14 when bad usp observed */
    volatile uint32_t dbg_bad_usp_cnt;  /* count of bad usp deferrals */

    /* Live telemetry counters (updated by Vita) */
    volatile uint32_t stat_lists;
    volatile uint32_t stat_draws;
    volatile uint32_t stat_verts;
    volatile uint32_t stat_rtts;
    volatile uint32_t stat_xstart;
    volatile uint32_t stat_bbox;
    volatile uint32_t stat_patches;
    volatile uint32_t stat_frames;
    volatile uint32_t stat_parse_us;
    volatile uint32_t stat_gxm_us;
    volatile uint32_t stat_tex_uploads;
    volatile uint32_t stat_vfb_count;

    /* Lockless callback ring (Vita -> Allegrex) & registered callback bitmasks */
    volatile uint32_t cb_write;         /* Vita only */
    volatile uint32_t cb_read;          /* Allegrex only */
    volatile uint32_t cb_has_signal_mask;
    volatile uint32_t cb_has_finish_mask;
    volatile uint32_t cb_tracking_ready;
    volatile uint32_t irq_pending;      /* Dekker guard: 1 while virtual IRQ active */
    volatile uint32_t stat_irq_deferred;    /* count of nested lvl-3 IRQs safely deferred */
    volatile uint32_t dbg_kermit_lvl;       /* sceKernelSetIntrLevel(0x1F, 2) result */

    /* Allegrex diagnostic breadcrumbs (uncached, readable by Vita if Allegrex halts) */
    volatile uint32_t dbg_stage;        /* 0=idle 1=enter_irq 2=in_subintr 3=post_subintr 4=exit_irq */
    volatile uint32_t dbg_sub;
    volatile uint32_t dbg_arg;
    volatile uint32_t dbg_pc;
    volatile uint32_t dbg_intr_epc;
    volatile uint32_t dbg_intr_status;
    volatile uint32_t dbg_intr_depth;
    volatile uint32_t dbg_user_depth;
    volatile uint32_t dbg_enq_in_intr;
    volatile uint32_t dbg_exc_hit;
    volatile uint32_t dbg_exc_cause;
    volatile uint32_t dbg_exc_epc;
    volatile uint32_t dbg_exc_badva;
    volatile uint32_t dbg_exc_status;
    volatile uint32_t dbg_exc_sp;
    volatile uint32_t dbg_exc_ra;

    /* Live VBlank framebuffer heartbeat (IRQ 30 sub-intr 31, zero ring push) */
    volatile uint32_t live_fb_topaddr;
    volatile uint32_t live_fb_stride;
    volatile uint32_t live_fb_fmt;
    volatile uint32_t dbg_vblank_sub_rc;    /* sceKernelRegisterSubIntrHandler(30, 31) rc */
    volatile uint32_t dbg_disp_hook_fb;     /* hooked sceDisplaySetFrameBuf address */

    /* Hardware GE state seed flags (bit0=drv_getcmd, bit1=drv_getmtx, bit2=save_ctx) */
    volatile uint32_t seed_flags;
    volatile uint32_t seed_ctx[512];        /* GE context snapshot */

    GxmGeCbEvent      cb_ring[GXM_GE_CB_RING_CAP];

    /* Live shadow GE register file & matrices (updated by Vita) */
    volatile uint32_t ge_regs[256];
    volatile uint32_t ge_mtx[GXM_GE_MTX_FLOATS];

    /* 64 live display list slots */
    GxmGeListSlot slots[GXM_GE_MAX_LISTS];

    /* 2048-entry lockless command ring (64 KiB) */
    GxmGeRingCmd ring[GXM_GE_RING_CAP];

    /* 1 while the PSP system shows its own screen instead of the game's (HOME dialog). Last, so
     * that older save states, which hold older bridge code, keep working */
    volatile uint32_t system_screen;
} GxmGeShared;

#endif /* GXM_GE_PROTO_H */
