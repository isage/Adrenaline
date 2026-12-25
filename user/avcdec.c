/*
    Adrenaline
    Copyright (C) 2026, Adrenaline contributors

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
 * Lift ScePspemu's 480x272 limit on the emulated Media Engine AVC decoder.
 *
 * ScePspemu decodes the PSP's H.264 streams with the Vita hardware decoder,
 * but sets it up for 480x272 only:
 *
 *   - sceVideodecInitLibrary, sceAvcdecQueryDecoderMemSize and
 *     sceAvcdecCreateDecoder are given 480x272,
 *   - every decode, stop and get-picture call passes a 480x272 output
 *     picture (pitch 480) into its 1 MiB YUV buffer.
 *
 * The PSP's ME decodes up to 720x576 (UMD Video, Memory Stick video).  The
 * decoder is set up for that size here, and the output picture is resized
 * only while the current stream is larger than 480x272, so games keep the
 * exact layout they always had.  The rest of ScePspemu (eDRAM copy, CSC,
 * YCbCr conversion) already works from the decoded picture's own size.
 *
 * UMD Video is mostly interlaced.  With interlaced stream mode off (ScePspemu
 * never turns it on) the decoder fails every field picture with
 * SCE_AVCDEC_ERROR_INTERLACED, yet still reports it as output with its size
 * left unset; ScePspemu then copies a 0x0 picture and stops on a fatal
 * error.  With the mode on, the decoder converts the two fields one after
 * the other into the two halves of the output picture (half-height NV12
 * each, pPicture[1] pointing at the second), which is woven back into one
 * frame here before ScePspemu sees it.
 *
 * The two fields of a frame come as two access units.  ScePspemu submits
 * its first access unit, drains the decoder to get that picture at once
 * (sceAvcdecDecodeStop) and submits it again.  With one field of a frame in
 * the decoder that drain never ends: the kernel waits for the decoder to
 * report the stop for ever.  So a first field is kept back here until its
 * second field arrives, both go to the decoder as one unit, and the drain
 * after the first access unit, when the decoder is still empty, is left out.
 *
 * The drain at the end of a stream is another matter.  The decoder hands a
 * picture out some time after its access units went in, so the last one is
 * still inside when the stream ends, and the UMD Video player does not end a
 * clip before it has been given every picture of it.  ScePspemu throws away
 * what that drain outputs (it keeps it only for streams whose first picture
 * says it is a bottom field), so the picture is put where ScePspemu puts
 * every decoded picture, in ME eDRAM, from here.
 *
 * A field picture is woven by the conversion that copies it there: each
 * field goes to every other row of the frame, as a picture of twice the
 * pitch and half the height.
 *
 * The UMD Video player converts a frame to RGB in eight strips of
 * macroblock columns, into three textures.  Each conversion costs about as
 * much as that of a whole frame, as most of it is setting up.  The strips of
 * a texture are converted in one go here, with the first of them.
 *
 * The copy of a decoded picture into ME eDRAM is the dearest thing ScePspemu
 * does with it.  The conversion itself is quick, but eDRAM is ordinary cached
 * memory, and the kernel invalidates the data cache over all of a conversion's
 * destination first: about 8 ms for 720x480, and a field picture takes two
 * conversions.  The XMB's players do not need the copy.  The UMD Video player
 * converts its strips out of eDRAM and the Memory Stick player copies the
 * picture on to its own memory, both with conversions that pass through
 * here, and a player that is behind converts only some of its pictures.  So
 * while the XMB runs the copy is put off, and what would read it is served
 * from the decoder's own picture; it is made after all before anything else
 * could look at eDRAM (see "The copy into ME eDRAM").  Games keep the copy as
 * it always was.
 *
 * ScePspemu also waits before every conversion that starts at column 0, for
 * as long as its compatibility table says for the title it was started as.
 * The XMB is not that title, and its Memory Stick player converts a whole
 * picture every vertical blank: the wait is taken away while the XMB runs.
 *
 * The hardware decoder (the VIP: two processing units and the H.264 units
 * they drive) has two firmwares in os0:kd/vipimg.skprx, and a process picks
 * one with sceVideodecSetConfigInternal before it sets the library up:
 *
 *   1  the first, the default: one decoder, paced like a player
 *   2  the second: up to four decoders, run command by command
 *
 * The Videos application picks the second (and interlaced stream mode) for
 * everything it plays.  ScePspemu picks it only for the titles its
 * compatibility table marks for low latency, and leaves all others on the
 * first.  Here every title gets the second, as in the Videos application.
 */

#include <psp2/kernel/dmac.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/videodec.h>
#include <taihen.h>

#include <arm_neon.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include "../cef/include/avc_access_unit.h"

#include "avcdec.h"
#include "main.h"
#include "utils.h"

/* How far a pixel may fall outside its neighbours before it counts as combing */
#define COMB_THRESHOLD 12

static SceUID g_hook_id[HOOK_COUNT];
static tai_hook_ref_t g_hook_ref[HOOK_COUNT];

/* Limits the library was set up with (the large ones, or Sony's on fallback) */
static uint32_t g_max_width = PSPEMU_WIDTH;
static uint32_t g_max_height = PSPEMU_HEIGHT;

/* The VIP firmware the library was set up with */
static int g_firmware = VIDEODEC_CONFIG_FIRMWARE_1;

/* Limits of the decoder in use, which may have had to settle for less */
static uint32_t g_decoder_width = PSPEMU_WIDTH;
static uint32_t g_decoder_height = PSPEMU_HEIGHT;

/* Frame memory of our own for the large decoder, when the kernel has none to give */
static SceUID g_frame_block = -1;
static void *g_frame_buf;
static uint32_t g_frame_size;

/* The stream being decoded: its last SPS, and the field waiting for its pair */
static AvcStream g_stream;

static SceUID g_weave_block = -1;
static uint8_t *g_weave_buf;

static FieldPicture g_fields;

/* The picture output last, and ScePspemu's copy of it into ME eDRAM */
static const void *g_output_buf;
static CscPicture g_copy_dst;
static CscPicture g_copy_src;
static int g_copy_known;
static int g_copy_pending;  /* put off: eDRAM still holds an older picture */

/* Guards the above and g_fields: decoder, conversions and requests have threads of their own */
static SceKernelLwMutexWork g_picture_lock;

/* The PSP is in the XMB, by what it said when it last started */
static int g_in_xmb;

/* ScePspemu's wait before a conversion at column 0, in microseconds */
static uint32_t *g_csc_delay;       /* NULL when it was not found */
static uint32_t g_csc_delay_kept;  /* what it was, while it is taken away */
static int g_csc_delay_off;

static Strip g_heads[STRIP_HEADS];
static uint32_t g_head_next;

/* The strips of one texture, as they come */
static TextureStrips g_run;

/* The first field of a frame, kept back until the second one comes */
static SceUID g_pair_block = -1;
static uint8_t *g_pair_buf;
static uint32_t g_pair_size;
static SceAvcdecAu g_pair_au;

/* Since the decoder was last reset: */
static int g_au_count;          /* access units ScePspemu handed over */
static int g_field_stream;      /* some of them were field pictures */
static int g_submitted;         /* pictures handed on to the decoder */
static int g_output_count;      /* pictures it gave back */

/* The drain after ScePspemu's first access unit was skipped: it submits that unit again */
static int g_drain_skipped;
static const void *g_last_buf;
static uint32_t g_last_size;

static int g_log_count;
static int g_error_count;
static int g_csc_error_count;
static int g_too_large_logged;

/* What playing the stream cost, since the decoder was last reset */
#ifdef DEBUG
static StreamCost g_cost;
#endif

#ifdef DEBUG
#define AVC_START_TIME(name) uint32_t name = Now()
#define AVC_END_TIME(time, name) AddCallTime((time), (name))
#define AVC_COST_INC(field) g_cost.field++
#define AVC_COST_SET(field, value) g_cost.field = (value)
#define AVC_SAVE_COST(units) SaveCost(units)
#define AVC_RESET_COST() memset(&g_cost, 0, sizeof(g_cost))
#else
#define AVC_START_TIME(name) ((void)0)
#define AVC_END_TIME(time, name) ((void)0)
#define AVC_COST_INC(field) ((void)0)
#define AVC_COST_SET(field, value) ((void)0)
#define AVC_SAVE_COST(units) ((void)(units))
#define AVC_RESET_COST() ((void)0)
#endif

// /*
//  * Every call goes into the record of recent events, on entry and on return
//  * (a call that never returns shows).  Never into the log: see pspemu_trace.c.
//  */
// #define TRACE(fmt, ...) PspemuTraceEvent(fmt, ##__VA_ARGS__)

////////////////////////////////////////////////////////////////////////////////
// Cost
////////////////////////////////////////////////////////////////////////////////

#ifdef DEBUG
static uint32_t Now(void) {
    return sceKernelGetProcessTimeLow();
}

static void AddCallTime(CallTime *time, uint32_t since) {
    uint32_t taken = Now() - since;

    time->calls++;
    time->total += taken;

    if (taken > time->longest) {
        time->longest = taken;
    }
}

static uint32_t Average(const CallTime *time) {
    return (time->calls != 0) ? time->total / time->calls : 0;
}

/* One line for the user log on how the stream that just ended went. */
static void SaveCost(int units) {
    char line[384];

    uint32_t ms = (g_cost.last_unit - g_cost.first_unit) / 1000;

    snprintf(
        line, sizeof(line),
        "[AVC]: firmware %d, %dx%d, %d access units and %u pictures in %u ms; "
        "us avg/max: decode %u/%u, output %u/%u, weave %u/%u, convert %u/%u (%u calls, %u spared); "
        "copies put off %u, made late %u, wait of %u us %s",
        g_firmware, (int)g_stream.width, (int)g_stream.height, units, (unsigned)g_cost.pictures,
        (unsigned)ms, (unsigned)Average(&g_cost.decode), (unsigned)g_cost.decode.longest,
        (unsigned)Average(&g_cost.output), (unsigned)g_cost.output.longest,
        (unsigned)Average(&g_cost.weave), (unsigned)g_cost.weave.longest,
        (unsigned)Average(&g_cost.convert), (unsigned)g_cost.convert.longest,
        (unsigned)g_cost.convert.calls, (unsigned)g_cost.spared, (unsigned)g_cost.put_off,
        (unsigned)g_cost.made_late,
        (unsigned)(g_csc_delay_off ? g_csc_delay_kept : (g_csc_delay != NULL ? *g_csc_delay : 0)),
        g_csc_delay_off ? "taken away" : "kept"
    );

    // PspemuTraceSave(line);
}
#endif

static int AllocWeaveBuffer(void) {
    if (g_weave_buf != NULL) {
        return 1;
    }

    g_weave_block = sceKernelAllocMemBlock(
        "AdrenalineAvcWeave", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW, WEAVE_BUF_SIZE, NULL
    );
    if (g_weave_block < 0 || sceKernelGetMemBlockBase(g_weave_block, (void **)&g_weave_buf) < 0) {
        debugPrintf("[AVC]: weave buffer: 0x%08X\n", g_weave_block);
        g_weave_buf = NULL;
        return -1;
    }
    return 0;
}

////////////////////////////////////////////////////////////////////////////////
// Output pictures
////////////////////////////////////////////////////////////////////////////////

static void LockPictures(void) {
    sceKernelLockLwMutex(&g_picture_lock, 1, NULL);
}

static void UnlockPictures(void) {
    sceKernelUnlockLwMutex(&g_picture_lock, 1);
}

static void MakeCopy(void);
static void LookForXmb(void);

/*
 * ScePspemu always asks for a 480x272 NV12 picture with pitch 480.  When the
 * stream is bigger, hand the decoder a picture of the stream's own size in
 * the same buffer (720x576 NV12 is 0x97E00 bytes, the buffer is 1 MiB).
 */
static void ResizeOutputPicture(SceAvcdecPicture *pic) {
    uint32_t width = g_stream.width, height = g_stream.height;

    if (width <= PSPEMU_WIDTH && height <= PSPEMU_HEIGHT) {
        return;
    }

    if (width > g_decoder_width || height > g_decoder_height) {
        return;
    }

    if (width * height * 3 / 2 > PSPEMU_YUV_BUF_SIZE) {
        return;
    }

    SceAvcdecFrame *frame = &pic->frame;

    if (frame->pixelType != SCE_AVCDEC_PIXELFORMAT_YUV420_PACKED_RASTER
        || frame->frameWidth != PSPEMU_WIDTH || frame->frameHeight != PSPEMU_HEIGHT
        || frame->framePitch != PSPEMU_WIDTH) {
        return;
    }

    frame->framePitch = width;
    frame->frameWidth = width;
    frame->frameHeight = height;
}

/* Field picture order, the way the decoder works it out, or 0 for a frame. */
static uint32_t FieldMode(const SceAvcdecInfo *info) {
    uint32_t ct_type = info->ctType, mode = 0;

    if (ct_type & CT_TYPE_ENABLE_CT_TYPE) {
        uint32_t pic_struct = info->picStruct[0], field = ct_type & CT_TYPE_CT_TYPE_FIELD;

        if (pic_struct == 1 || (pic_struct == 3 && field == 1)) {
            mode = FIELD_MODE_TOP_FIRST;
        } else if (pic_struct == 2 || (pic_struct == 4 && field == 1)) {
            mode = FIELD_MODE_BOTTOM_FIRST;
        }
    }

    if (ct_type & CT_TYPE_FIELD_PAIR) {
        mode = (ct_type & CT_TYPE_TOP_FIELD_FIRST) ? FIELD_MODE_TOP_FIRST : FIELD_MODE_BOTTOM_FIRST;
    }

    return mode;
}

static void CopyRows(
    uint8_t *dst, uint32_t dst_pitch, const uint8_t *src, uint32_t src_pitch, uint32_t width,
    uint32_t rows
) {
    for (uint32_t y = 0; y < rows; y++) {
        FastCopy(dst + y * dst_pitch, src + y * src_pitch, width);
    }
}

static void DecombRows(
    uint8_t *dst, uint32_t dst_pitch, const uint8_t *top, const uint8_t *bottom, uint32_t pitch,
    uint32_t width, uint32_t rows
) {
    const uint8x16_t limit = vdupq_n_u8(COMB_THRESHOLD);

    for (uint32_t y = 0; y < rows; y++) {
        const uint8_t *above = top + y * pitch, *below = (y + 1 < rows) ? above + pitch : above,
                      *row = bottom + y * pitch;
        uint8_t *out = dst + y * dst_pitch;
        uint32_t x = 0;

        for (; x + 16 <= width; x += 16) {
            uint8x16_t a = vld1q_u8(above + x), b = vld1q_u8(row + x), c = vld1q_u8(below + x);

            uint8x16_t outside =
                vorrq_u8(vqsubq_u8(b, vmaxq_u8(a, c)), vqsubq_u8(vminq_u8(a, c), b));

            vst1q_u8(out + x, vbslq_u8(vcgtq_u8(outside, limit), vrhaddq_u8(a, c), b));
        }

        for (; x < width; x++) {
            out[x] = row[x];
        }
    }
}

static void DecombBottomField(uint8_t *top, uint8_t *bottom, uint32_t pitch, uint32_t rows) {
    uint32_t luma = pitch * rows;

    /* Holds top, bottom and the filtered result */
    if (3 * luma > WEAVE_BUF_SIZE || (luma & 15) != 0 || (pitch & 15) != 0) {
        return;
    }

    if (g_weave_buf == NULL) {
        int res = AllocWeaveBuffer();
        if (res < 0) {
            return;
        }
    }

    uint8_t *in_top = g_weave_buf, *in_bottom = in_top + luma, *out = in_bottom + luma;

    FastCopy(in_top, top, luma);
    FastCopy(in_bottom, bottom, luma);

    DecombRows(out, pitch, in_top, in_bottom, pitch, pitch, rows);

    FastCopy(bottom, out, luma);
}

/*
 * The decoder left the first field (half-height NV12) at pPicture[0] and the
 * second at pPicture[1].  Remember where: the conversion that takes the
 * picture out of this buffer weaves the two (see ConvertFieldPicture).
 */
static void NoteFieldPicture(const SceAvcdecPicture *pic) {
    const SceAvcdecFrame *frame = &pic->frame;
    uint8_t *base = frame->pPicture[0];
    uint8_t *second = frame->pPicture[1];
    uint32_t pitch = frame->framePitch, width = frame->horizontalSize, height = frame->verticalSize,
             mode = FieldMode(&pic->info);

    uint32_t half = pitch * (height / 2) * 3 / 2;

    g_fields.first = NULL;

    if (mode == 0 || second != base + half || (height & 3) != 0 || width > pitch) {
        if (g_log_count < LOG_LIMIT) {
            g_log_count++;
            debugPrintf(
                "[AVC] field picture not woven: mode %d, %dx%d pitch %d, second +0x%X\n", (int)mode,
                (int)width, (int)height, (int)pitch, (unsigned)(second - base)
            );
        }
        return;
    }

    g_fields.first = base;
    g_fields.second = second;
    g_fields.pitch = pitch;
    g_fields.width = width;
    g_fields.height = height;
    g_fields.top_first = (mode == FIELD_MODE_TOP_FIRST);
    DecombBottomField(
        g_fields.top_first ? base : second, g_fields.top_first ? second : base, pitch, height / 2
    );
}

/*
 * Weaves the field picture where it lies, row by row.  Only for what the
 * conversion cannot do: it reads the whole picture out of uncached memory.
 */
static void WeaveFields(void) {
    uint8_t *base = g_fields.first;
    uint32_t pitch = g_fields.pitch, width = g_fields.width, height = g_fields.height;

    uint32_t field_rows = height / 2, half = pitch * field_rows * 3 / 2;

    g_fields.first = NULL;

    if (2 * half > WEAVE_BUF_SIZE) {
        return;
    }

    if (g_weave_buf == NULL) {
        int res = AllocWeaveBuffer();
        if (res < 0) {
            return;
        }
    }

    /* One sequential read of the picture, then rows back from cached memory */
    FastCopy(g_weave_buf, base, 2 * half);

    const uint8_t *top = g_weave_buf + (g_fields.top_first ? 0 : half),
                  *bottom = g_weave_buf + (g_fields.top_first ? half : 0);

    uint32_t chroma_rows = field_rows / 2, field_luma = pitch * field_rows;
    uint8_t *frame_chroma = base + 2 * field_luma;

    CopyRows(base, 2 * pitch, top, pitch, width, field_rows);
    CopyRows(base + pitch, 2 * pitch, bottom, pitch, width, field_rows);

    CopyRows(frame_chroma, 2 * pitch, top + field_luma, pitch, width, chroma_rows);
    CopyRows(frame_chroma + pitch, 2 * pitch, bottom + field_luma, pitch, width, chroma_rows);
}

/*
 * Before a call that outputs pictures: resize them, and clear pPicture[1],
 * which the decoder sets only for a field picture.
 */
static void PrepareOutputPictures(SceAvcdecArrayPicture *array, void **saved) {
    if (array == NULL || array->pPicture == NULL) {
        return;
    }

    for (uint32_t i = 0; i < array->numOfElm && i < MAX_OUTPUT_PICTURES; i++) {
        SceAvcdecPicture *pic = array->pPicture[i];

        if (pic == NULL) {
            continue;
        }

        ResizeOutputPicture(pic);

        saved[i] = pic->frame.pPicture[1];
        pic->frame.pPicture[1] = NULL;
    }
}

/* After it: take note of field pictures and give pPicture[1] back. */
static void
FinishOutputPictures(SceAvcdecArrayPicture *array, void **saved, int res, const char *call) {
    if (array == NULL || array->pPicture == NULL) {
        return;
    }

    for (uint32_t i = 0; i < array->numOfElm && i < MAX_OUTPUT_PICTURES; i++) {
        SceAvcdecPicture *pic = array->pPicture[i];

        if (pic == NULL) {
            continue;
        }

        if (i < array->numOfOutput) {
            if (g_log_count < LOG_LIMIT) {
                g_log_count++;
                debugPrintf(
                    "[AVC] %s 0x%08X: %dx%d pitch %d ctType 0x%02X picStruct %d%s\n", call, res,
                    (int)pic->frame.horizontalSize, (int)pic->frame.verticalSize,
                    (int)pic->frame.framePitch, pic->info.ctType, pic->info.picStruct[0],
                    pic->frame.pPicture[1] != NULL ? " (fields)" : ""
                );
            }

            AVC_COST_INC(pictures);
            g_output_count++;

            LockPictures();

            g_output_buf = pic->frame.pPicture[0];
            g_fields.first = NULL;

            if (res >= 0 && pic->frame.pPicture[1] != NULL) {
                NoteFieldPicture(pic);
            }

            UnlockPictures();
        }

        pic->frame.pPicture[1] = saved[i];
    }
}

/* Have the decoder output field pictures instead of failing them. */
static void EnableInterlacedStreams(void) {
    static int (*set_interlaced)(uint32_t type, uint32_t enable);

    if (set_interlaced == NULL) {
        uintptr_t func = 0;

        if (taiGetModuleExportFunc(
                "SceAvcodecUser", LIB_SCE_VIDEODEC_USER, NID_AVCDEC_SET_INTERLACED, &func
            ) < 0
            || func == 0) {
            debugPrintf("[AVC]: sceAvcdecSetInterlacedStreamMode not found\n");
            return;
        }

        set_interlaced = (void *)func;
    }

    int res = set_interlaced(SCE_VIDEODEC_TYPE_HW_AVCDEC, 1);

    if (res < 0) {
        debugPrintf("[AVC]: sceAvcdecSetInterlacedStreamMode: 0x%08X\n", res);
    }
}

////////////////////////////////////////////////////////////////////////////////
// Field pairs
////////////////////////////////////////////////////////////////////////////////

static const char *const g_kind_name[] = {"unknown", "frame", "first field", "second field"};

/* The decoder starts over: nothing is waiting, nothing has been seen. */
static void ResetDecoderState(void) {
    LockPictures();

    /* The last picture is still the decoder's: eDRAM gets it while it can */
    MakeCopy();

    if (g_au_count != 0) {
        AVC_SAVE_COST(g_au_count);
    }

    AVC_RESET_COST();

    AvcResetPairing(&g_stream);

    g_pair_size = 0;
    g_au_count = 0;
    g_field_stream = 0;
    g_submitted = 0;
    g_output_count = 0;
    g_drain_skipped = 0;

    g_fields.first = NULL;
    g_output_buf = NULL;
    g_copy_known = 0;

    UnlockPictures();

    memset(g_heads, 0, sizeof(g_heads));
    g_run.head = NULL;

    g_log_count = 0;
    g_error_count = 0;
    g_too_large_logged = 0;
}

/* What the access unit holds.  Takes in its SPS, if it has one. */
static int ClassifyAccessUnit(const SceAvcdecAu *au) {
    if (au == NULL || au->es.pBuf == NULL || au->es.size == 0) {
        return AVC_AU_UNKNOWN;
    }

    return AvcClassifyAccessUnit(&g_stream, (const uint8_t *)au->es.pBuf, au->es.size);
}

/* Keeps a first field back.  Returns 0 when it could not be copied. */
static int HoldFirstField(const SceAvcdecAu *au) {
    g_pair_size = 0;

    if (au->es.size > PAIR_BUF_SIZE) {
        return 0;
    }

    if (g_pair_buf == NULL) {
        g_pair_block = sceKernelAllocMemBlock(
            "AdrenalineAvcPair", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW, PAIR_BUF_SIZE, NULL
        );
        if (g_pair_block < 0 || sceKernelGetMemBlockBase(g_pair_block, (void **)&g_pair_buf) < 0) {
            debugPrintf("[AVC]: field pair buffer: 0x%08X\n", g_pair_block);
            g_pair_buf = NULL;
            return 0;
        }
    }

    FastCopy(g_pair_buf, au->es.pBuf, au->es.size);

    g_pair_au = *au;
    g_pair_size = au->es.size;

    return 1;
}

/* Hands the field kept back and its second field to the decoder. */
static int SubmitFieldPair(const SceAvcdecCtrl *ctrl, const SceAvcdecAu *second, int *status) {
    SceAvcdecAu pair = g_pair_au;

    pair.es.pBuf = g_pair_buf;
    pair.es.size = g_pair_size;

    g_pair_size = 0;

    if (pair.es.size + second->es.size <= PAIR_BUF_SIZE) {
        FastCopy(g_pair_buf + pair.es.size, second->es.pBuf, second->es.size);
        pair.es.size += second->es.size;

        return TAI_CONTINUE(int, g_hook_ref[HOOK_DECODE_AU], ctrl, &pair, status);
    }

    /* Too large to join: one right after the other */
    int res = TAI_CONTINUE(int, g_hook_ref[HOOK_DECODE_AU], ctrl, &pair, status);

    if (res < 0) {
        return res;
    }

    return TAI_CONTINUE(int, g_hook_ref[HOOK_DECODE_AU], ctrl, second, status);
}

////////////////////////////////////////////////////////////////////////////////
// Hooks
////////////////////////////////////////////////////////////////////////////////

/*
 * Picks the VIP firmware for the library about to be set up.  The choice
 * lasts until the library is taken down, so it is made again every time.
 */
static int SelectFirmware(int firmware) {
    static int (*set_config)(uint32_t type, uint32_t config);

    if (set_config == NULL) {
        uintptr_t func = 0;

        if (taiGetModuleExportFunc(
                "SceAvcodecUser", LIB_SCE_VIDEODEC_USER, NID_VIDEODEC_SET_CONFIG_INT, &func
            ) < 0
            || func == 0) {
            debugPrintf("[AVC]: sceVideodecSetConfigInternal not found\n");
            return -1;
        }

        set_config = (void *)func;
    }

    int res = set_config(SCE_VIDEODEC_TYPE_HW_AVCDEC, firmware);

    if (res < 0) {
        debugPrintf("[AVC]: firmware %d not selected: 0x%08X\n", firmware, res);
    }

    return res;
}

/* One attempt at setting the library up: with one firmware, for one size. */
static int
TryInitLibrary(SceVideodecType type, const SceVideodecQueryInitInfoHwAvcdec *info, int firmware) {
    /* The first firmware is what a process has when nothing was selected */
    if (SelectFirmware(firmware) < 0 && firmware != VIDEODEC_CONFIG_FIRMWARE_1) {
        return -1;
    }

    int res = TAI_CONTINUE(int, g_hook_ref[HOOK_INIT_LIBRARY], type, info);

    debugPrintf(
        "[AVC]: init library %dx%d, firmware %d: 0x%08X\n", (int)info->horizontal,
        (int)info->vertical, firmware, res
    );

    if (res >= 0) {
        g_firmware = firmware;
        g_max_width = info->horizontal;
        g_max_height = info->vertical;
    }

    return res;
}

/*
 * The large decoder on the second firmware if it can be had, then on the
 * first; when there is not enough memory for it, Sony's size.
 */
static int
sceVideodecInitLibraryPatched(SceVideodecType type, const SceVideodecQueryInitInfoHwAvcdec *info) {
    if (type != SCE_VIDEODEC_TYPE_HW_AVCDEC || info == NULL) {
        return TAI_CONTINUE(int, g_hook_ref[HOOK_INIT_LIBRARY], type, info);
    }

    SceVideodecQueryInitInfoHwAvcdec large = *info;

    if (large.horizontal < AVC_MAX_WIDTH) {
        large.horizontal = AVC_MAX_WIDTH;
    }
    if (large.vertical < AVC_MAX_HEIGHT) {
        large.vertical = AVC_MAX_HEIGHT;
    }

    const SceVideodecQueryInitInfoHwAvcdec *const sizes[] = {&large, info};

    static const int firmwares[] = {VIDEODEC_CONFIG_FIRMWARE_2, VIDEODEC_CONFIG_FIRMWARE_1};

    int res = -1;

    for (int i = 0; i < 2; i++) {
        for (int j = 0; j < 2; j++) {
            res = TryInitLibrary(type, sizes[i], firmwares[j]);

            if (res >= 0) {
                return res;
            }
        }
    }

    return res;
}

static void RaiseQuery(SceAvcdecQueryDecoderInfo *dst, const SceAvcdecQueryDecoderInfo *src) {
    *dst = *src;

    if (dst->horizontal < g_max_width) {
        dst->horizontal = g_max_width;
    }
    if (dst->vertical < g_max_height) {
        dst->vertical = g_max_height;
    }
}

static int sceAvcdecQueryDecoderMemSizePatched(
    uint32_t type, const SceAvcdecQueryDecoderInfo *query, SceAvcdecDecoderInfo *info
) {
    if (type != SCE_VIDEODEC_TYPE_HW_AVCDEC || query == NULL) {
        return TAI_CONTINUE(int, g_hook_ref[HOOK_QUERY_MEM_SIZE], type, query, info);
    }

    SceAvcdecQueryDecoderInfo large;
    RaiseQuery(&large, query);

    int res = TAI_CONTINUE(int, g_hook_ref[HOOK_QUERY_MEM_SIZE], type, &large, info);

    if (res < 0) {
        res = TAI_CONTINUE(int, g_hook_ref[HOOK_QUERY_MEM_SIZE], type, query, info);
    }

    return res;
}

static void LogFreeMemory(void) {
    SceKernelFreeMemorySizeInfo info = {0};

    info.size = sizeof(info);

    if (sceKernelGetFreeMemorySize(&info) >= 0) {
        debugPrintf(
            "[AVC]: free memory: main 0x%X, video 0x%X, continuous 0x%X\n",
            (unsigned)info.size_user, (unsigned)info.size_cdram, (unsigned)info.size_phycont
        );
    }
}

/*
 * Frame memory of this process's own for a decoder of the given limits.
 *
 * The kernel would take it from video memory, but the PSP's RAM has 64 MiB
 * of that and what is left is too little for the large decoder.  The decoder
 * works on any physically continuous memory, and a game process such as
 * ScePspemu has 26 MiB of continuous main memory that nothing in it uses.
 * Such blocks come in whole MiB on a 1 MiB boundary, as the decoder wants
 * them (asking for an alignment is an error).
 *
 * The block is kept and used again by the next decoder: ScePspemu has one at
 * a time.
 */
static int TakeFrameMemory(uint32_t type, const SceAvcdecQueryDecoderInfo *query) {
    SceAvcdecDecoderInfo info = {0};

    int res = TAI_CONTINUE(int, g_hook_ref[HOOK_QUERY_MEM_SIZE], type, query, &info);

    if (res < 0 || info.frameMemSize == 0) {
        debugPrintf("[AVC]: frame memory size: 0x%08X\n", res);
        return 0;
    }

    uint32_t size = (info.frameMemSize + FRAME_MEM_ALIGN - 1) & ~(FRAME_MEM_ALIGN - 1);

    if (g_frame_buf != NULL && g_frame_size >= size) {
        return 1;
    }

    if (g_frame_block >= 0) {
        sceKernelFreeMemBlock(g_frame_block);
        g_frame_block = -1;
        g_frame_buf = NULL;
    }

    LogFreeMemory();

    SceUID block = sceKernelAllocMemBlock(
        "AdrenalineAvcFrames", SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_PHYCONT_NC_RW, size, NULL
    );
    void *base = NULL;

    debugPrintf(
        "[AVC]: frame memory, 0x%X of 0x%X bytes: 0x%08X\n", (unsigned)info.frameMemSize,
        (unsigned)size, block
    );

    if (block < 0) {
        return 0;
    }

    if (sceKernelGetMemBlockBase(block, &base) < 0
        || ((uintptr_t)base & (FRAME_MEM_ALIGN - 1)) != 0) {
        debugPrintf("[AVC]: frame memory at %p is no use\n", base);
        sceKernelFreeMemBlock(block);
        return 0;
    }

    g_frame_block = block;
    g_frame_buf = base;
    g_frame_size = size;

    return 1;
}

/* One try at a decoder.  ctrl is left as it was when the try fails. */
static int TryCreateDecoder(
    uint32_t type, SceAvcdecCtrl *ctrl, const SceAvcdecQueryDecoderInfo *query, void *frame_buf,
    uint32_t frame_size, const char *memory
) {
    SceAvcdecCtrl saved = *ctrl;

    if (frame_buf != NULL) {
        ctrl->frameBuf.pBuf = frame_buf;
        ctrl->frameBuf.size = frame_size;
    }

    int res = TAI_CONTINUE(int, g_hook_ref[HOOK_CREATE_DECODER], type, ctrl, query);

    debugPrintf(
        "[AVC]: create decoder %dx%d, %d reference frames, %s frame memory: 0x%08X\n",
        (int)query->horizontal, (int)query->vertical, (int)query->numOfRefFrames, memory, res
    );

    if (res < 0) {
        *ctrl = saved;
        return res;
    }

    debugPrintf(
        "[AVC]: decoder handle %u: %s\n", (unsigned)ctrl->handle,
        (ctrl->handle < DECODER_HANDLE_SOFTWARE) ? "hardware (VIP)" : "software"
    );

    g_decoder_width = query->horizontal;
    g_decoder_height = query->vertical;

    return res;
}

/*
 * The large decoder if it can be had: with our frame memory, or with the
 * kernel's, as ScePspemu asks.  Otherwise the decoder ScePspemu asked for.
 */
static int sceAvcdecCreateDecoderPatched(
    uint32_t type, SceAvcdecCtrl *ctrl, const SceAvcdecQueryDecoderInfo *query
) {
    if (type != SCE_VIDEODEC_TYPE_HW_AVCDEC || query == NULL || ctrl == NULL) {
        return TAI_CONTINUE(int, g_hook_ref[HOOK_CREATE_DECODER], type, ctrl, query);
    }

    SceAvcdecQueryDecoderInfo large;
    RaiseQuery(&large, query);

    EnableInterlacedStreams();

    int res = -1;

    if (large.horizontal != query->horizontal || large.vertical != query->vertical) {
        if (ctrl->frameBuf.pBuf == NULL && TakeFrameMemory(type, &large)) {
            res = TryCreateDecoder(type, ctrl, &large, g_frame_buf, g_frame_size, "own");
        }

        if (res < 0) {
            res = TryCreateDecoder(type, ctrl, &large, NULL, 0, "kernel");
        }
    }

    if (res < 0) {
        res = TryCreateDecoder(type, ctrl, query, NULL, 0, "kernel");
    }

    ResetDecoderState();
    sceDmacMemset(&g_stream, 0, sizeof(g_stream));

    return res;
}

/* The synchronous decode, which ScePspemu uses for a few games only. */
static int sceAvcdecDecodePatched(
    const SceAvcdecCtrl *ctrl, const SceAvcdecAu *au, SceAvcdecArrayPicture *array
) {
    void *saved[MAX_OUTPUT_PICTURES];

    LookForXmb();
    ClassifyAccessUnit(au);
    PrepareOutputPictures(array, saved);

    debugPrintf("[AVC] > decode\n");

    AVC_START_TIME(since);
    int res = TAI_CONTINUE(int, g_hook_ref[HOOK_DECODE], ctrl, au, array);

    AVC_END_TIME(&g_cost.decode, since);

    debugPrintf("[AVC] < decode 0x%08X\n", res);

    FinishOutputPictures(array, saved, res, "decode");

    return res;
}

static int ConvertOutputPicture(CscPicture *dst, const CscPicture *src);

/*
 * The drain at the end of a stream of field pictures.  The decoder gives one
 * picture a call until it has no more; the last of them is the one the
 * stream ends on, and it goes where ScePspemu's own copy put the others.
 */
static int DrainFieldStream(const SceAvcdecCtrl *ctrl, SceAvcdecArrayPicture *array) {
    void *saved[MAX_OUTPUT_PICTURES];

    AVC_START_TIME(since);
    int drained = 0, res;

    do {
        PrepareOutputPictures(array, saved);

        debugPrintf("[AVC] > stop\n");

        res = TAI_CONTINUE(int, g_hook_ref[HOOK_DECODE_STOP], ctrl, array);

        debugPrintf(
            "[AVC] < stop 0x%08X out %d\n", res, array != NULL ? (int)array->numOfOutput : -1
        );

        FinishOutputPictures(array, saved, res, "stop");

        if (res < 0 || array == NULL || array->numOfOutput == 0) {
            break;
        }

        drained++;
    } while (drained < DRAIN_LIMIT);

    AVC_END_TIME(&g_cost.output, since);

    if (drained == 0) {
        return res;
    }

    LockPictures();

    if (g_copy_known && g_copy_src.plane[0] == g_output_buf) {
        int copied = ConvertOutputPicture(&g_copy_dst, &g_copy_src);

        g_copy_pending = 0;

        debugPrintf("[AVC] = last picture of %d drained, copied: 0x%08X\n", drained, copied);
    } else {
        debugPrintf("[AVC] = last picture of %d drained, nowhere to copy it\n", drained);
    }

    UnlockPictures();

    array->numOfOutput = 1;

    return 0;
}

/*
 * The drain.  ScePspemu calls it right after its first access unit, and when
 * the PSP stops decoding (see the top).
 */
static int sceAvcdecDecodeStopPatched(const SceAvcdecCtrl *ctrl, SceAvcdecArrayPicture *array) {
    /* Nothing but a first field kept back: the decoder is empty */
    if (g_field_stream && g_submitted == 0) {
        if (g_au_count == 1) {
            g_drain_skipped = 1;
        } else {
            g_pair_size = 0;
        }

        if (array != NULL) {
            array->numOfOutput = 0;
        }

        debugPrintf("[AVC] = stop skipped after %d access units\n", g_au_count);

        return 0;
    }

    /* A first field whose second never came */
    g_pair_size = 0;

    if (g_field_stream) {
        return DrainFieldStream(ctrl, array);
    }

    void *saved[MAX_OUTPUT_PICTURES];

    PrepareOutputPictures(array, saved);

    debugPrintf("[AVC] > stop\n");

    AVC_START_TIME(since);
    int res = TAI_CONTINUE(int, g_hook_ref[HOOK_DECODE_STOP], ctrl, array);

    AVC_END_TIME(&g_cost.output, since);

    debugPrintf("[AVC] < stop 0x%08X out %d\n", res, array != NULL ? (int)array->numOfOutput : -1);

    FinishOutputPictures(array, saved, res, "stop");

    return res;
}

/* The reset: the decoder starts over with the next access unit. */
static int sceAvcdecDecodeFlushPatched(const SceAvcdecCtrl *ctrl) {
    ResetDecoderState();

    debugPrintf("[AVC] > flush\n");

    int res = TAI_CONTINUE(int, g_hook_ref[HOOK_DECODE_FLUSH], ctrl);

    debugPrintf("[AVC] < flush 0x%08X\n", res);

    return res;
}

static int
sceAvcdecDecodeAuInternalPatched(const SceAvcdecCtrl *ctrl, const SceAvcdecAu *au, int *status) {
    /* The first access unit once more, after a drain that did not happen */
    if (g_drain_skipped) {
        g_drain_skipped = 0;

        if (au != NULL && au->es.pBuf == g_last_buf && au->es.size == g_last_size) {
            debugPrintf("[AVC] = au again, dropped\n");
            return 0;
        }
    }

    int kind = ClassifyAccessUnit(au);

    AVC_START_TIME(since);

    LookForXmb();

    if (g_au_count == 0) {
        AVC_COST_SET(first_unit, since);
    }

    AVC_COST_SET(last_unit, since);
    g_au_count++;

    if (au != NULL) {
        g_last_buf = au->es.pBuf;
        g_last_size = au->es.size;
    }

    debugPrintf(
        "[AVC] > au size %d: %s, stream %dx%d\n", au != NULL ? (int)au->es.size : -1,
        g_kind_name[kind], (int)g_stream.width, (int)g_stream.height
    );

    if ((g_stream.width > g_decoder_width || g_stream.height > g_decoder_height)
        && !g_too_large_logged) {
        g_too_large_logged = 1;
        debugPrintf(
            "[AVC]: stream %dx%d is larger than the %dx%d decoder\n", (int)g_stream.width,
            (int)g_stream.height, (int)g_decoder_width, (int)g_decoder_height
        );
    }

    int res, pair = 0;

    if (kind == AVC_AU_FIRST_FIELD && HoldFirstField(au)) {
        g_field_stream = 1;
        res = 0;
    } else if (kind == AVC_AU_SECOND_FIELD && g_pair_size != 0) {
        g_field_stream = 1;
        pair = 1;
        res = SubmitFieldPair(ctrl, au, status);
    } else {
        g_field_stream |= (kind == AVC_AU_FIRST_FIELD || kind == AVC_AU_SECOND_FIELD);
        g_pair_size = 0;
        res = TAI_CONTINUE(int, g_hook_ref[HOOK_DECODE_AU], ctrl, au, status);
    }

    AVC_END_TIME(&g_cost.decode, since);

    debugPrintf("[AVC] < au 0x%08X\n", res);

    if (res < 0 && g_error_count < ERROR_LIMIT) {
        g_error_count++;
        debugPrintf("[AVC]: access unit %d failed: 0x%08X\n", g_au_count, res);
    }

    if (res >= 0 && (pair || kind != AVC_AU_FIRST_FIELD)) {
        g_submitted++;
    }

    /*
     * After every access unit ScePspemu waits up to 6 ms for a picture.  The
     * picture of a pair is not out that soon, and the one before it was taken
     * with the first field: the wait is for nothing.  Anything above zero has
     * ScePspemu go on at once and show the picture it has, which it can once
     * it has shown one.
     */
    if (res == 0 && pair && g_output_count != 0) {
        res = AU_PICTURE_LATER;
    }

    return res;
}

static int sceAvcdecDecodeGetPictureInternalPatched(
    const SceAvcdecCtrl *ctrl, SceAvcdecArrayPicture *array, uint32_t *opt
) {
    void *saved[MAX_OUTPUT_PICTURES];

    PrepareOutputPictures(array, saved);

    debugPrintf("[AVC] > picture\n");

    AVC_START_TIME(since);
    int res = TAI_CONTINUE(int, g_hook_ref[HOOK_GET_PICTURE], ctrl, array, opt);

    AVC_END_TIME(&g_cost.output, since);

    debugPrintf(
        "[AVC] < picture 0x%08X out %d\n", res, array != NULL ? (int)array->numOfOutput : -1
    );

    FinishOutputPictures(array, saved, res, "picture");

    return res;
}

////////////////////////////////////////////////////////////////////////////////
// Conversions
////////////////////////////////////////////////////////////////////////////////

static int IsPackedYuv(const CscPicture *pic) {
    return (pic->frame.pixelType & PIXEL_FORMAT_MASK)
           == SCE_AVCDEC_PIXELFORMAT_YUV420_PACKED_RASTER;
}

/* Bytes of a pixel the conversion writes, or 0 when it is not RGB. */
static uint32_t RgbPixelSize(const CscPicture *pic) {
    switch (pic->frame.pixelType & PIXEL_FORMAT_MASK) {
        case SCE_AVCDEC_PIXELFORMAT_RGBA8888:
            return 4;

        case SCE_AVCDEC_PIXELFORMAT_RGBA565:
        case SCE_AVCDEC_PIXELFORMAT_RGBA5551:
            return 2;
    }

    return 0;
}

/* The conversion takes the picture the decoder output last out of its buffer. */
static int IsOutputPicture(const CscPicture *src) {
    return g_output_buf != NULL && src->plane[0] == g_output_buf && IsPackedYuv(src)
           && (src->frame.pixelType & PIXEL_SEPARATE_PLANES);
}

/* What a conversion tells its caller about the picture it wrote. */
static void DescribeConverted(CscPicture *dst, const CscPicture *src) {
    dst->info = src->info;
    dst->frame.horizontalSize = src->frame.horizontalSize;
    dst->frame.verticalSize = src->frame.verticalSize;
    dst->frame.frameCropLeftOffset = src->frame.frameCropLeftOffset;
    dst->frame.frameCropRightOffset = src->frame.frameCropRightOffset;
    dst->frame.frameCropTopOffset = src->frame.frameCropTopOffset;
    dst->frame.frameCropBottomOffset = src->frame.frameCropBottomOffset;
}

/*
 * One field into every other row of dst: a picture of twice the pitch and
 * half the height, which starts on the field's first row.  The chroma of
 * such a picture follows its luma where the frame's does.
 */
static int
ConvertField(const CscPicture *dst, const CscPicture *src, uint8_t *field, uint32_t row) {
    CscPicture in = *src, out = *dst;

    uint32_t rows = g_fields.height / 2;

    in.frame.frameHeight = rows;
    in.frame.verticalSize = rows;
    in.frame.pPicture[0] = field;
    in.frame.pPicture[1] = NULL;
    in.plane[0] = field;
    in.plane[1] = field + g_fields.pitch * rows;
    in.plane[2] = NULL;

    uint32_t pitch = 2 * dst->frame.framePitch;
    uint8_t *first = (uint8_t *)dst->frame.pPicture[0] + row * dst->frame.framePitch;

    out.frame.framePitch = pitch;
    out.frame.frameHeight = rows;
    out.frame.pPicture[0] = first;
    out.frame.pPicture[1] = NULL;
    out.plane[0] = first;
    out.plane[1] = first + pitch * rows;
    out.plane[2] = NULL;

    return TAI_CONTINUE(int, g_hook_ref[HOOK_CSC], &out, &in);
}

/* Whether the two fields can be converted straight into dst, as a frame. */
static int CanWeaveInto(const CscPicture *dst, const CscPicture *src) {
    uint32_t rows = g_fields.height / 2;

    return IsPackedYuv(dst) && !(dst->frame.pixelType & (PIXEL_SEPARATE_PLANES | PIXEL_KEEP_SIZE))
           && dst->frame.frameWidth == src->frame.frameWidth
           && dst->frame.frameHeight == g_fields.height && src->frame.frameHeight == g_fields.height
           && src->frame.framePitch == g_fields.pitch && (rows & 15) == 0
           && 2 * dst->frame.framePitch <= CSC_MAX_PITCH;
}

/*
 * Takes a field picture out of the decoder's output buffer as the frame it
 * is.  The two conversions it takes are a frame's worth of pixels together.
 */
static int ConvertFieldPicture(CscPicture *dst, const CscPicture *src) {
    if (CanWeaveInto(dst, src)) {
        uint8_t *top = g_fields.top_first ? g_fields.first : g_fields.second,
                *bottom = g_fields.top_first ? g_fields.second : g_fields.first;

        int res = ConvertField(dst, src, top, 0);

        if (res >= 0) {
            res = ConvertField(dst, src, bottom, 1);
        }

        if (res >= 0) {
            DescribeConverted(dst, src);
            return res;
        }

        if (g_csc_error_count < ERROR_LIMIT) {
            g_csc_error_count++;
            debugPrintf("[AVC]: field conversion failed: 0x%08X\n", res);
        }
    }

    AVC_START_TIME(since);

    WeaveFields();
    AVC_END_TIME(&g_cost.weave, since);

    return TAI_CONTINUE(int, g_hook_ref[HOOK_CSC], dst, src);
}

/* The picture the decoder output last, out of its buffer. */
static int ConvertOutputPicture(CscPicture *dst, const CscPicture *src) {
    if (g_fields.first != NULL && src->plane[0] == g_fields.first) {
        return ConvertFieldPicture(dst, src);
    }

    return TAI_CONTINUE(int, g_hook_ref[HOOK_CSC], dst, src);
}

////////////////////////////////////////////////////////////////////////////////
// The copy into ME eDRAM
////////////////////////////////////////////////////////////////////////////////

/*
 * While the XMB runs the copy of a decoded picture into eDRAM is only noted
 * (g_copy_pending).  Until the decoder's next picture the buffer it was
 * output to holds the same pixels, at a pitch of its own, and what reads the
 * frame in eDRAM is given those:
 *
 *   - a conversion out of the frame (ScePspemu's CSC, a player's strips) is
 *     made out of the same rows and columns of the decoder's picture,
 *   - a copy of the whole frame to the PSP (sceMpegBaseYCrCbCopy) is one
 *     more conversion, and made the way the copy into eDRAM would have been.
 *
 * Everything else that could read the frame, or write where it lies, has
 * the copy made first: a conversion that does not fit the above, here, and
 * any request of the PSP that ScePspemu serves without a conversion, where
 * its server threads fetch their requests (see RequestNeedsCopy).  A copy
 * nobody asked for before the next picture came is never made at all.
 */

/* Whether the copy of the picture the decoder output last may be put off. */
static int CanPutOff(const CscPicture *dst, const CscPicture *src) {
    const SceAvcdecFrame *from = &src->frame, *to = &dst->frame;

    return g_in_xmb && IsPackedYuv(dst)
           && !(to->pixelType & (PIXEL_SEPARATE_PLANES | PIXEL_KEEP_SIZE))
           && from->horizontalSize <= from->frameWidth && from->verticalSize <= from->frameHeight
           && to->frameWidth == from->horizontalSize && to->framePitch == to->frameWidth
           && to->frameHeight == from->verticalSize
           && ((to->frameWidth | to->frameHeight) & 15) == 0;
}

/* Bytes of the frame in eDRAM the copy fills. */
static uint32_t CopySize(void) {
    return g_copy_dst.frame.framePitch * g_copy_dst.frame.frameHeight * 3 / 2;
}

/* Whether addr lies in that frame. */
static int InCopy(const void *addr) {
    return (uint32_t)((const uint8_t *)addr - (const uint8_t *)g_copy_dst.frame.pPicture[0])
           < CopySize();
}

/* The copy that was put off, after all.  Call with the pictures locked. */
static void MakeCopy(void) {
    if (!g_copy_pending) {
        return;
    }

    g_copy_pending = 0;
    AVC_COST_INC(made_late);

    int res = ConvertOutputPicture(&g_copy_dst, &g_copy_src);

    if (res < 0 && g_csc_error_count < ERROR_LIMIT) {
        g_csc_error_count++;
        debugPrintf("[AVC]: late copy into eDRAM failed: 0x%08X\n", res);
    }
}

/*
 * Columns of one field into every other row of dst, which is RGB: as
 * ConvertField, a picture of twice the pitch and half the height.
 */
static int ConvertFieldColumns(
    const CscPicture *dst, const CscPicture *src, uint8_t *field, uint32_t line, uint32_t column
) {
    CscPicture in = *src, out = *dst;

    uint32_t rows = g_fields.height / 2;
    uint8_t *luma = field + column;

    in.frame.framePitch = g_fields.pitch;
    in.frame.frameHeight = rows;
    in.frame.verticalSize = rows;
    in.frame.pPicture[0] = luma;
    in.frame.pPicture[1] = NULL;
    in.plane[0] = luma;
    in.plane[1] = luma + g_fields.pitch * rows;
    in.plane[2] = NULL;

    uint8_t *first =
        (uint8_t *)dst->frame.pPicture[0] + line * dst->frame.framePitch * RgbPixelSize(dst);

    out.frame.framePitch = 2 * dst->frame.framePitch;
    out.frame.frameHeight = rows;
    out.frame.pPicture[0] = first;
    out.plane[0] = first;
    out.plane[1] = NULL;
    out.plane[2] = NULL;

    return TAI_CONTINUE(int, g_hook_ref[HOOK_CSC], &out, &in);
}

/*
 * A conversion out of the frame in eDRAM whose copy was put off, made out
 * of the decoder's picture instead.  Returns NOT_FROM_DECODER when it is
 * not one that can be.
 */
static int ConvertFromDecoder(CscPicture *dst, const CscPicture *src) {
    const uint8_t *edram = g_copy_dst.frame.pPicture[0];
    uint32_t width = g_copy_dst.frame.framePitch, height = g_copy_dst.frame.frameHeight,
             pitch = g_copy_src.frame.framePitch;

    uint32_t offset = (uint32_t)((const uint8_t *)src->plane[0] - edram), row = offset / width,
             column = offset % width;

    /* The frame as ScePspemu describes it: luma at its pitch, the chroma of the same place */
    if (!IsPackedYuv(src) || !(src->frame.pixelType & PIXEL_SEPARATE_PLANES)
        || src->frame.pPicture[1] != NULL || src->frame.framePitch != width || (row & 1) != 0
        || (const uint8_t *)src->plane[1] != edram + width * height + (row / 2) * width + column
        || column + src->frame.frameWidth > width || row + src->frame.frameHeight > height) {
        return NOT_FROM_DECODER;
    }

    int whole = (offset == 0 && src->frame.frameWidth == width && src->frame.frameHeight == height),
        fields = (g_fields.first != NULL && g_copy_src.plane[0] == g_fields.first);

    /* The frame itself, to memory of the PSP */
    if (IsPackedYuv(dst)) {
        if (!whole || InCopy(dst->frame.pPicture[0])) {
            return NOT_FROM_DECODER;
        }

        return ConvertOutputPicture(dst, &g_copy_src);
    }

    if (RgbPixelSize(dst) == 0
        || (dst->frame.pixelType & (PIXEL_SEPARATE_PLANES | PIXEL_KEEP_SIZE))) {
        return NOT_FROM_DECODER;
    }

    if (!fields) {
        CscPicture in = *src;

        uint8_t *luma = (uint8_t *)g_copy_src.plane[0] + row * pitch + column,
                *chroma = (uint8_t *)g_copy_src.plane[1] + (row / 2) * pitch + column;

        in.frame.framePitch = pitch;
        in.frame.pPicture[0] = luma;
        in.plane[0] = luma;
        in.plane[1] = chroma;

        return TAI_CONTINUE(int, g_hook_ref[HOOK_CSC], dst, &in);
    }

    /* Fields: only columns from top to bottom can be woven while they are converted */
    uint32_t rows = g_fields.height / 2;

    if (row != 0 || src->frame.frameHeight != g_fields.height || g_fields.height != height
        || g_fields.pitch != pitch || (rows & 15) != 0
        || dst->frame.frameWidth != src->frame.frameWidth
        || dst->frame.frameHeight != src->frame.frameHeight
        || 2 * dst->frame.framePitch > CSC_MAX_PITCH) {
        return NOT_FROM_DECODER;
    }

    uint8_t *top = g_fields.top_first ? g_fields.first : g_fields.second,
            *bottom = g_fields.top_first ? g_fields.second : g_fields.first;

    int res = ConvertFieldColumns(dst, src, top, 0, column);

    if (res >= 0) {
        res = ConvertFieldColumns(dst, src, bottom, 1, column);
    }

    if (res >= 0) {
        DescribeConverted(dst, src);
    }

    return res;
}

/* Any conversion but the copy into eDRAM itself. */
static int Convert(CscPicture *dst, const CscPicture *src) {
    if (g_copy_pending) {
        int reads = InCopy(src->plane[0]);

        if (reads) {
            int res = ConvertFromDecoder(dst, src);

            if (res >= 0 && res != NOT_FROM_DECODER) {
                return res;
            }
        }

        if (reads || InCopy(dst->frame.pPicture[0]) || InCopy(dst->plane[0])) {
            MakeCopy();
        }
    }

    return TAI_CONTINUE(int, g_hook_ref[HOOK_CSC], dst, src);
}

////////////////////////////////////////////////////////////////////////////////
// Requests of the PSP
////////////////////////////////////////////////////////////////////////////////

#define ARG(n) ((uint32_t)req->args[n])

/*
 * An address as the DMAC+ emulation reads it.  One below EDRAM_SIZE is an
 * offset into ME eDRAM, any other is memory of the PSP.
 */
static uint32_t DmacAddress(uint32_t addr) {
    if (addr != 0 && (addr >> 30) <= 1 && ((addr >> 28) & 3) <= 1) {
        return (addr >> 30) != 0 ? addr & ~0x40000000u : addr | 0x80000000u;
    }

    return addr;
}

/* The link after link in a chain, or NULL when it is the last. */
static const DmacLink *NextLink(const DmacLink *link) {
    if ((link->next & 0x03FFFFFF) == 0) {
        return NULL;
    }

    return (const DmacLink *)ScePspemuConvertAddress(
        DmacAddress(link->next), KERMIT_INPUT_MODE, sizeof(DmacLink)
    );
}

/*
 * A colour conversion.  ScePspemu converts in software, reading eDRAM
 * itself, what its hardware path does not take.
 */
static int CscNeedsCopy(const SceKermitRequest *req) {
    uint32_t size_word = ARG(8);

    if (DmacAddress(ARG(0)) >= EDRAM_SIZE) {
        return 0;
    }

    uint32_t width = 16 * ((size_word >> 8) & 0x3F);

    return (size_word & 1) != 0 || width < HARDWARE_CSC_WIDTH || (DmacAddress(ARG(9)) & 15) != 0;
}

/*
 * A copy out of eDRAM.  ScePspemu makes it with a conversion when it is of
 * the whole frame, and with memcpy when not.
 */
static int CopyNeedsCopy(const SceKermitRequest *req) {
    DmacLink first = {ARG(0), ARG(1), ARG(2), ARG(3)};
    uint32_t src = DmacAddress(first.src);

    if (src >= EDRAM_SIZE) {
        return 0;
    }

    if (src != 0) {
        return 1;
    }

    const DmacLink *link = &first;
    uint32_t total = 0;

    for (int i = 0; link != NULL; i++) {
        if (i == CHAIN_LIMIT) {
            return 1;
        }

        total += (link->attr & 0xFFF) << ((link->attr >> 18) & 7);
        link = NextLink(link);
    }

    return total != g_copy_dst.frame.horizontalSize * g_copy_dst.frame.verticalSize * 3 / 2;
}

/* A transfer from the PSP, which may go into eDRAM: over the frame? */
static int TransferNeedsCopy(const SceKermitRequest *req) {
    DmacLink first = {ARG(0), ARG(1), ARG(2), ARG(3)};
    const DmacLink *link = &first;

    for (int i = 0; link != NULL; i++) {
        if (i == CHAIN_LIMIT || DmacAddress(link->dst) < CopySize()) {
            return 1;
        }

        link = NextLink(link);
    }

    return 0;
}

/*
 * Whether ScePspemu may read the frame in eDRAM, or write over it, to
 * serve the request without a conversion that would pass through Convert.
 * A request that is not known here counts as one that does.
 */
static int RequestNeedsCopy(int mode, const SceKermitRequest *req) {
    if (mode != KERMIT_MODE_LOWIO) {
        uint32_t me_cmd = ARG(0);

        return !(
            me_cmd <= ME_CMD_AVC_LAST || me_cmd == ME_CMD_AVC_TIMESTAMPS
            || (me_cmd >= ME_CMD_AUDIO_FIRST && me_cmd <= ME_CMD_AUDIO_LAST)
        );
    }

    switch (req->cmd & 0xFFFF) {
        case DMACPLUS_CMD_SET_CROP:
            return 0;

        case DMACPLUS_CMD_CSC:
            return CscNeedsCopy(req);

        case DMACPLUS_CMD_COPY:
            return CopyNeedsCopy(req);

        case DMACPLUS_CMD_LLI:
            return TransferNeedsCopy(req);
    }

    return 1;
}

/*
 * Every server thread of ScePspemu fetches its next request here.  The
 * result is the PSP address of the request, halved.
 *
 * A request for the Media Engine's MPEG-4 decoder never gets to ScePspemu,
 * which has none and stops on a fatal error at the sight of one: it is
 * answered here, and the thread is given the request that comes after it.
 */
static int sceCompatWaitAndGetRequestPatched(int mode, int id) {
    for (;;) {
        int raw = TAI_CONTINUE(int, g_hook_ref[HOOK_WAIT_REQUEST], mode, id);

        if (raw < 0
            || (mode != KERMIT_MODE_ME && mode != KERMIT_MODE_ME_2 && mode != KERMIT_MODE_LOWIO)) {
            return raw;
        }

        SceKermitRequest *req =
            (SceKermitRequest *)ScePspemuConvertAddress((uint32_t)raw << 1, 0, 0);

        if (req == NULL) {
            return raw;
        }

        uint64_t response = 0;

        if (mode != KERMIT_MODE_LOWIO && M4vdecServe(req, &response)) {
            ScePspemuKermitSendResponse(mode, req, response);
            continue;
        }

        if (g_copy_pending) {
            LockPictures();

            if (g_copy_pending && RequestNeedsCopy(mode, req)) {
                MakeCopy();
            }

            UnlockPictures();
        }

        return raw;
    }
}

////////////////////////////////////////////////////////////////////////////////
// The XMB
////////////////////////////////////////////////////////////////////////////////

static int InXmb(void) {
    const SceAdrenaline *adrenaline = (const SceAdrenaline *)ScePspemuConvertAddress(
        ADRENALINE_ADDRESS, KERMIT_INPUT_MODE, ADRENALINE_SIZE
    );

    return adrenaline != NULL && adrenaline->app_type == SCE_APP_TYPE_VSH;
}

/* The 16 bits a Thumb-2 movw or movt (op) puts into reg, or -1 when insn is not one. */
static int MovImmediate(const uint16_t *insn, uint16_t op, uint32_t reg) {
    uint16_t first = insn[0], second = insn[1];

    if ((first & 0xFBF0) != op || (second & 0x8F00) != (reg << 8)) {
        return -1;
    }

    return ((first & 0x000F) << 12) | ((first & 0x0400) << 1) | ((second & 0x7000) >> 4)
           | (second & 0x00FF);
}

/* Reads where ScePspemu keeps its wait out of the code that loads it. */
static void FindCscDelay(void) {
    const uint16_t *code = (const uint16_t *)(text_addr + OFFSET_CSC_DELAY_LOAD);

    int low = MovImmediate(code, THUMB_MOVW, 4), high = MovImmediate(code + 2, THUMB_MOVT, 4);

    if (low < 0 || high < 0) {
        debugPrintf("[AVC]: conversion wait not found\n");
        return;
    }

    uint32_t addr = ((uint32_t)high << 16) | (uint32_t)low;

    if ((addr & 3) != 0 || addr < data_addr || addr - data_addr > data_size - sizeof(uint32_t)) {
        debugPrintf("[AVC]: conversion wait not in ScePspemu's data: 0x%08X\n", (unsigned)addr);
        return;
    }

    g_csc_delay = (uint32_t *)addr;
}

/* Takes ScePspemu's wait away, or gives it back. */
static void SetCscDelay(int wanted) {
    if (g_csc_delay == NULL || g_csc_delay_off == !wanted) {
        return;
    }

    if (wanted) {
        *g_csc_delay = g_csc_delay_kept;
    } else {
        g_csc_delay_kept = *g_csc_delay;
        *g_csc_delay = 0;
    }

    g_csc_delay_off = !wanted;
}

/*
 * Before every access unit: what holds for the XMB only is set when the PSP
 * has got there, and taken back when it has left.  ScePspemu stays the same
 * process while the PSP restarts into a game.
 */
static void LookForXmb(void) {
    int in_xmb = InXmb();

    if (in_xmb == g_in_xmb) {
        return;
    }

    LockPictures();

    g_in_xmb = in_xmb;

    if (!in_xmb) {
        MakeCopy();
    }

    UnlockPictures();

    SetCscDelay(!in_xmb);
}

////////////////////////////////////////////////////////////////////////////////
// Strips
////////////////////////////////////////////////////////////////////////////////

/*
 * Whether the conversion is one of a player's strips: columns of a frame
 * larger than a game's, to RGB, pixel for pixel.
 */
static int IsStrip(const CscPicture *dst, const CscPicture *src) {
    if (g_stream.width <= PSPEMU_WIDTH && g_stream.height <= PSPEMU_HEIGHT) {
        return 0;
    }

    return IsPackedYuv(src) && (src->frame.pixelType & PIXEL_SEPARATE_PLANES)
           && RgbPixelSize(dst) != 0
           && !(dst->frame.pixelType & (PIXEL_SEPARATE_PLANES | PIXEL_KEEP_SIZE))
           && src->frame.pPicture[1] == NULL && dst->frame.frameWidth == src->frame.frameWidth
           && dst->frame.frameHeight == src->frame.frameHeight
           && src->frame.frameWidth <= dst->frame.framePitch;
}

static void DescribeStrip(Strip *strip, const CscPicture *dst, const CscPicture *src) {
    strip->luma = src->plane[0];
    strip->chroma = src->plane[1];
    strip->dst = dst->frame.pPicture[0];
    strip->width = src->frame.frameWidth;
    strip->height = src->frame.frameHeight;
    strip->src_pitch = src->frame.framePitch;
    strip->dst_pitch = dst->frame.framePitch;
    strip->dst_type = dst->frame.pixelType;
    strip->run = strip->width;
}

static int SameShape(const Strip *a, const Strip *b) {
    return a->height == b->height && a->src_pitch == b->src_pitch && a->dst_pitch == b->dst_pitch
           && a->dst_type == b->dst_type;
}

/*
 * Whether strip goes on with the texture head began: further right in the
 * same rows of the frame, to the place in the texture that belongs to them,
 * and with no gap to what the strips before it reached.
 */
static int FollowsRun(const Strip *strip, uint32_t pixel_size, uint32_t *offset) {
    const Strip *head = g_run.head;

    if (head == NULL || !SameShape(head, strip) || strip->luma <= head->luma) {
        return 0;
    }

    *offset = (uint32_t)(strip->luma - head->luma);

    return *offset > g_run.last_offset && *offset <= g_run.reach
           && strip->chroma == head->chroma + *offset
           && strip->dst == head->dst + *offset * pixel_size;
}

/* The record of a texture's first strip, which knows how wide its texture got. */
static Strip *FindHead(const Strip *strip) {
    for (int i = 0; i < STRIP_HEADS; i++) {
        Strip *head = &g_heads[i];

        if (head->luma == strip->luma && head->dst == strip->dst && head->width == strip->width
            && head->chroma == strip->chroma && SameShape(head, strip)) {
            return head;
        }
    }

    Strip *head = &g_heads[g_head_next++ & (STRIP_HEADS - 1)];

    *head = *strip;

    return head;
}

/* The same conversion, of more columns to the right. */
static int ConvertWider(const CscPicture *dst, const CscPicture *src, uint32_t width) {
    CscPicture in = *src, out = *dst;

    in.frame.frameWidth = width;
    in.frame.horizontalSize = width;
    out.frame.frameWidth = width;

    return Convert(&out, &in);
}

/*
 * A player's strip.  The first strip of a texture is converted as wide as
 * the strips that followed it last time made the texture, and those are then
 * left out.  Nothing is written that the player did not write itself the
 * time before.
 */
static int ConvertStrip(CscPicture *dst, const CscPicture *src) {
    Strip strip;
    uint32_t offset = 0;

    DescribeStrip(&strip, dst, src);

    if (FollowsRun(&strip, RgbPixelSize(dst), &offset)) {
        uint32_t end = offset + strip.width;

        g_run.last_offset = offset;

        if (end <= g_run.reach) {
            g_run.followed = 1;
            AVC_COST_INC(spared);
            return 0;
        }

        /* Further than the texture went before */
        g_run.reach = end;

        if (end > g_run.head->run) {
            g_run.head->run = end;
        }

        return Convert(dst, src);
    }

    /* The texture before was made wider for strips that never came */
    if (g_run.head != NULL && g_run.widened && !g_run.followed) {
        g_run.head->run = g_run.head->width;
    }

    Strip *head = FindHead(&strip);

    g_run.head = head;
    g_run.reach = strip.width;
    g_run.last_offset = 0;
    g_run.widened = 0;
    g_run.followed = 0;

    if (head->run > strip.width && head->run <= strip.dst_pitch) {
        int res = ConvertWider(dst, src, head->run);

        if (res >= 0) {
            g_run.reach = head->run;
            g_run.widened = 1;
            return res;
        }

        head->run = strip.width;
    }

    return Convert(dst, src);
}

/*
 * ScePspemu's copy of the decoded picture into ME eDRAM, and its colour
 * conversions: several for every picture shown, so they are only recorded.
 */
static int sceAvcdecCscInternalPatched(CscPicture *dst, const CscPicture *src) {
    if (dst == NULL || src == NULL || dst->size != sizeof(*dst) || src->size != sizeof(*src)) {
        return TAI_CONTINUE(int, g_hook_ref[HOOK_CSC], dst, src);
    }

    AVC_START_TIME(since);
    int res;

    LockPictures();

    if (IsOutputPicture(src)) {
        /* Where the picture goes, for the one a drain gets out */
        g_copy_dst = *dst;
        g_copy_src = *src;
        g_copy_known = IsPackedYuv(dst);

        /* The copy before it, if it was never made, is not missed: this one takes its place */
        g_copy_pending = CanPutOff(dst, src);

        if (g_copy_pending) {
            DescribeConverted(dst, src);
            DescribeConverted(&g_copy_dst, src);

            AVC_COST_INC(put_off);
            res = 0;
        } else {
            res = ConvertOutputPicture(dst, src);
        }
    } else if (IsStrip(dst, src)) {
        res = ConvertStrip(dst, src);
    } else {
        res = Convert(dst, src);
    }

    UnlockPictures();

    AVC_END_TIME(&g_cost.convert, since);

    debugPrintf(
        "[AVC] vita csc %X %ux%u pitch %u -> %X %ux%u pitch %u: 0x%08X\n",
        (unsigned)src->frame.pixelType, (unsigned)src->frame.frameWidth,
        (unsigned)src->frame.frameHeight, (unsigned)src->frame.framePitch,
        (unsigned)dst->frame.pixelType, (unsigned)dst->frame.frameWidth,
        (unsigned)dst->frame.frameHeight, (unsigned)dst->frame.framePitch, res
    );

    if (res < 0 && g_csc_error_count < ERROR_LIMIT) {
        g_csc_error_count++;
        debugPrintf("[AVC]: colour conversion failed: 0x%08X\n", res);
    }

    return res;
}

////////////////////////////////////////////////////////////////////////////////
// Install
////////////////////////////////////////////////////////////////////////////////

static void HookVideodec(int index, uint32_t nid, const void *func) {
    g_hook_id[index] =
        taiHookFunctionImport(&g_hook_ref[index], "ScePspemu", LIB_SCE_VIDEODEC_USER, nid, func);
}

void AvcdecPatchInit(void) {
    sceKernelCreateLwMutex(
        &g_picture_lock, "AdrenalineAvcPictures", SCE_KERNEL_MUTEX_ATTR_RECURSIVE, 0, NULL
    );

    FindCscDelay();

    HookVideodec(HOOK_INIT_LIBRARY, NID_VIDEODEC_INIT_LIBRARY, sceVideodecInitLibraryPatched);
    HookVideodec(
        HOOK_QUERY_MEM_SIZE, NID_AVCDEC_QUERY_MEM_SIZE, sceAvcdecQueryDecoderMemSizePatched
    );
    HookVideodec(HOOK_CREATE_DECODER, NID_AVCDEC_CREATE_DECODER, sceAvcdecCreateDecoderPatched);
    HookVideodec(HOOK_DECODE, NID_AVCDEC_DECODE, sceAvcdecDecodePatched);
    HookVideodec(HOOK_DECODE_STOP, NID_AVCDEC_DECODE_STOP, sceAvcdecDecodeStopPatched);
    HookVideodec(HOOK_DECODE_FLUSH, NID_AVCDEC_DECODE_FLUSH, sceAvcdecDecodeFlushPatched);
    HookVideodec(HOOK_DECODE_AU, NID_AVCDEC_DECODE_AU_INT, sceAvcdecDecodeAuInternalPatched);
    HookVideodec(
        HOOK_GET_PICTURE, NID_AVCDEC_GET_PICTURE_INT, sceAvcdecDecodeGetPictureInternalPatched
    );
    HookVideodec(HOOK_CSC, NID_AVCDEC_CSC_INT, sceAvcdecCscInternalPatched);

    g_hook_id[HOOK_WAIT_REQUEST] = taiHookFunctionImport(
        &g_hook_ref[HOOK_WAIT_REQUEST], "ScePspemu", LIB_SCE_COMPAT, NID_WAIT_REQUEST,
        sceCompatWaitAndGetRequestPatched
    );
}

void AvcdecPatchTerm(void) {
    for (int i = 0; i < HOOK_COUNT; i++) {
        if (g_hook_id[i] >= 0) {
            taiHookRelease(g_hook_id[i], g_hook_ref[i]);
        }
        g_hook_id[i] = -1;
    }

    M4vdecTerm();

    SetCscDelay(1);
    sceKernelDeleteLwMutex(&g_picture_lock);

    if (g_weave_block >= 0) {
        sceKernelFreeMemBlock(g_weave_block);
        g_weave_block = -1;
        g_weave_buf = NULL;
    }

    if (g_pair_block >= 0) {
        sceKernelFreeMemBlock(g_pair_block);
        g_pair_block = -1;
        g_pair_buf = NULL;
        g_pair_size = 0;
    }

    if (g_frame_block >= 0) {
        sceKernelFreeMemBlock(g_frame_block);
        g_frame_block = -1;
        g_frame_buf = NULL;
        g_frame_size = 0;
    }
}
