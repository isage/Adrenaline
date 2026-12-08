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
 * sceMpegbase picture copy and colour conversion of the Vita host's frame.
 *
 * On ePSP the Vita decodes AVC and leaves every picture in ME eDRAM as one
 * NV12 frame at offset 0 (pitch = width).  The PSP plane list it returns
 * describes that blob with fixed offsets (L = luma bytes):
 *
 *   plane  0     1      2      3     4      5       6       7
 *   offset 0     .75L   .25L   L     .5L    1.25L   .625L   1.375L
 *
 * On a real PSP the eight planes are the luma and chroma of the top and
 * bottom field, split into even and odd 16 pixel columns:
 *
 *   top field     luma 0 (even), 1 (odd)     chroma 4, 5
 *   bottom field  luma 2 (even), 3 (odd)     chroma 6, 7
 *
 * The host's DMAC+ emulation understands two kinds of request:
 *
 *   copy  an LLI chain that starts at eDRAM offset 0 and spans the whole
 *         frame is copied, NV12, to its first destination; anything else
 *         is a plain memcpy.
 *   CSC   plane 0 points into the copied frame where the PSP's column
 *         layout puts the column of the crop set with F652F09D; the host
 *         works the frame base back out of it and converts that crop.
 *
 * The XMB video players break both:
 *
 *   - msvideo_main_plugin copies only the fields whose luma plane is not
 *     zero, as a PSP field picture may leave one out.  The host's top field
 *     is at offset 0, so only the chain from .25L is sent: the top quarter
 *     of luma and all of chroma are never written (green, cut off picture).
 *   - Both players convert in strips of macroblock columns with
 *     sceMpegBaseCscAvc, moving the plane pointers to each strip but never
 *     the crop, which stays at column 0, so every strip shows column 0.
 *   - video_main_plugin (UMD Video) does not copy at all: its strips come
 *     straight from the decoder's planes in eDRAM.  The host takes plane 0
 *     for an eDRAM offset only when it is 0, or when it has bit 30 set (the
 *     PSP's uncached address of it); any other offset is not found and the
 *     strip is silently left out, so all but the first strip stay empty.
 *
 *   - The host converts a strip of less than 64 pixels in software, a pixel
 *     at a time.  The UMD Video player's textures end on one of 32.
 *
 * sceMpegBaseYCrCbCopy is made to copy both fields of the host's frame and
 * remembers where the frame went; each CSC whose plane 0 points into such a
 * copy, or into the frame in eDRAM, gets the crop of the column it points
 * at, and in eDRAM an address the host can find.  A strip too narrow for the
 * host's hardware conversion is begun further left, over columns the strip
 * before it has just put in the same texture.
 *
 * MPEG-4 Part 2 pictures have a copy and a conversion of their own,
 * sceMpegBaseYCrCbCopyVme and sceMpegBaseCscVme, which also go through the
 * DMA emulation.  That has no way to a picture of the MPEG-4 decoder, which
 * the Vita side of Adrenaline stands in for; both are done there instead,
 * asked for the way the decoder itself is (see me_mpeg4.h).
 */

#include <stddef.h>

#include <pspkernel.h>
#include <pspsdk.h>

#include <cfwmacros.h>
#include <systemctrl.h>

#include <adrenaline_log.h>
#include <me_mpeg4.h>

#include "modulepatches.h"
#include "mpegbase.h"

static YCrCbCopyFn g_ycrcb_copy;
static CscSetRangeFn g_csc_set_range;
static CscStartFn g_csc_start;
static CscInitFn g_csc_init;
static CscSetMatrixFn g_csc_set_matrix;
static CscSetFormatFn g_csc_set_format;
static MeCallFn g_me_call;
static KermitPullFn g_kermit_pull;

/* What sceMpegbase converts to when a conversion does not say: kept as it keeps it */
static u32 g_csc_pitch;
static u32 g_csc_format;

static FrameCopy g_copies[COPY_HISTORY];
static u32 g_copy_next;

/* Crop of the CSC being set up, in macroblocks */
static u32 g_range_x, g_range_y, g_range_width, g_range_height;

/* The strip the player converted last */
static Strip g_last_strip;

////////////////////////////////////////////////////////////////////////////////
// Frame copy
////////////////////////////////////////////////////////////////////////////////

/* The caller of the syscall may access [addr, addr + size). */
static int IsCallerRange(const void *addr, u32 size) {
    u32 start = (u32)addr;

    return start != 0 && (int)((start | (start + size)) & (pspSdkGetK1() << 11)) >= 0;
}

/* Luma size of the host frame src describes, or 0 if it is not one. */
static u32 HostFrameLuma(const MpegYuv *src) {
    u32 quarter = src->plane[2];

    if (src->plane[0] != 0 || quarter == 0 || src->plane[1] != 3 * quarter
        || src->plane[3] != 4 * quarter || src->plane[4] != 2 * quarter) {
        return 0;
    }

    return 4 * quarter;
}

/*
 * The host writes the whole frame at dst's plane 0, whatever the flags.  That
 * needs plane 0 to be the start of the block holding all eight planes, which
 * together are as large as the frame.  The players keep them in one block
 * sized for 720x576, at fixed offsets.
 */
static int StartsFrameBlock(const MpegYuv *dst) {
    for (int i = 1; i < 8; i++) {
        if (dst->plane[i] <= dst->plane[0]) {
            return 0;
        }
    }

    return 1;
}

static void RememberCopy(const MpegYuv *dst, u32 luma) {
    FrameCopy *copy = &g_copies[g_copy_next & (COPY_HISTORY - 1)];

    copy->even = dst->plane[0];
    copy->odd = dst->plane[1];
    copy->luma = luma;

    g_copy_next++;
}

static int sceMpegBaseYCrCbCopyPatched(MpegYuv *dst, MpegYuv *src, int flags) {
    if (!IsCallerRange(dst, sizeof(*dst)) || !IsCallerRange(src, sizeof(*src))) {
        return g_ycrcb_copy(dst, src, flags);
    }

    u32 luma = HostFrameLuma(src);

    if (luma != 0 && StartsFrameBlock(dst)) {

        /* Copy needs a chain from offset 0 over the whole frame */
        flags |= COPY_TOP_FIELD | COPY_BOTTOM_FIELD;

        /* Before the copy: it rewrites dst's planes */
        RememberCopy(dst, luma);
    }

    return g_ycrcb_copy(dst, src, flags);
}

////////////////////////////////////////////////////////////////////////////////
// Colour conversion
////////////////////////////////////////////////////////////////////////////////

/*
 * Find the column (in macroblocks) src's plane 0 points at in a remembered
 * copy, and how the host finds the columns of that frame:
 *
 *   even column c   copy + 4 * H * c                 (where the player points)
 *   odd column c    copy + .75L + 4 * H * (c - 1)
 *
 * The player steps through each field's luma in 16 pixel columns of H / 2
 * rows, so a column holds 8 * H bytes.
 */
static int FindCopyColumn(const MpegYuv *src, FrameColumns *frame, u32 *column) {
    u32 luma_top = src->plane[0], stride = 128 * src->mb_height;

    if (stride == 0) {
        return 0;
    }

    for (u32 i = 1; i <= COPY_HISTORY; i++) {
        const FrameCopy *copy = &g_copies[(g_copy_next - i) & (COPY_HISTORY - 1)];

        if (copy->luma == 0) {
            continue;
        }

        u32 field = copy->luma / 4, offset;

        if (luma_top - copy->even < field) {
            offset = luma_top - copy->even;
            *column = 2 * (offset / stride);
        } else if (luma_top - copy->odd < field) {
            offset = luma_top - copy->odd;
            *column = 2 * (offset / stride) + 1;
        } else {
            continue;
        }

        u32 frame_mb_width = copy->luma / (256 * src->mb_height);

        frame->even = copy->even;
        frame->odd = 3 * field;
        frame->stride = stride;

        return offset % stride == 0 && *column + src->mb_width <= frame_mb_width;
    }

    return 0;
}

/*
 * The same for the frame in eDRAM, which the planes describe themselves: a
 * quarter of its luma lies between the top and the bottom field (planes 0
 * and 2), and three quarters between the even and the odd columns.  A strip
 * that starts on an odd column has the two swapped: plane 0 is the odd plane
 * and plane 1 the even one, already a column further.
 *
 * The first strip is left alone: offset 0 is the one the host finds.
 */
static int FindEdramColumn(const MpegYuv *src, FrameColumns *frame, u32 *column) {
    u32 start = src->plane[0], other = src->plane[1], quarter = src->plane[2] - start,
        stride = 128 * src->mb_height, offset;

    if (stride == 0 || start == 0 || start >= EDRAM_SIZE || other >= EDRAM_SIZE || quarter == 0
        || 6 * quarter > EDRAM_SIZE) {
        return 0;
    }

    if (other == start + 3 * quarter) {
        offset = start;
        *column = 2 * (offset / stride);
    } else if (start >= 3 * quarter && start + stride == other + 3 * quarter) {
        offset = start - 3 * quarter;
        *column = 2 * (offset / stride) + 1;
    } else {
        return 0;
    }

    u32 frame_mb_width = quarter / (64 * src->mb_height);

    frame->even = EDRAM_ADDRESS;
    frame->odd = 3 * quarter;
    frame->stride = stride;

    return offset % stride == 0 && quarter % (64 * src->mb_height) == 0
           && *column + src->mb_width <= frame_mb_width;
}

/* The plane 0 the host needs to find the frame from a column. */
static u32 HostPlane(const FrameColumns *frame, u32 column) {
    u32 pair = (column / 2) * frame->stride;

    return (column & 1) ? frame->even + frame->odd + pair : frame->even + pair;
}

/*
 * Begin a strip the host would convert in software further left, if the
 * strip before it went into the same texture right up to it: the columns
 * taken in are then that strip's, and get the pixels they already have.
 * The size of a pixel shows in how far apart the two were put.
 */
static void WidenStrip(Strip *strip, u32 *dst_odd) {
    const Strip *last = &g_last_strip;

    if (strip->mb_width >= HOST_MIN_COLUMNS) {
        return;
    }

    u32 columns = HOST_MIN_COLUMNS - strip->mb_width;

    if (last->frame != strip->frame || last->mb_height != strip->mb_height
        || last->column + last->mb_width != strip->column || last->mb_width < columns) {
        return;
    }

    u32 column_size = (strip->dst - last->dst) / last->mb_width;

    if (strip->dst <= last->dst || column_size * last->mb_width != strip->dst - last->dst
        || (column_size != 2 * MB_SIZE && column_size != 4 * MB_SIZE)) {
        return;
    }

    strip->column -= columns;
    strip->mb_width += columns;
    strip->dst -= columns * column_size;

    if (*dst_odd != 0) {
        *dst_odd -= columns * column_size;
    }
}

static int CscSetRangePatched(u32 x, u32 y, u32 width, u32 height) {
    g_range_x = x;
    g_range_y = y;
    g_range_width = width;
    g_range_height = height;

    return g_csc_set_range(x, y, width, height);
}

static int CscStartPatched(u32 dst, u32 dst_odd, const MpegYuv *src) {

    /* Only a whole-strip CSC (sceMpegBaseCscAvc) keeps the crop at column 0 */
    if (src == NULL || g_range_x != 0 || g_range_y != 0 || g_range_width != src->mb_width
        || g_range_height != src->mb_height) {
        return g_csc_start(dst, dst_odd, src);
    }

    FrameColumns frame;
    u32 column;

    if ((!FindCopyColumn(src, &frame, &column) && !FindEdramColumn(src, &frame, &column))
        || column == 0) {
        return g_csc_start(dst, dst_odd, src);
    }

    Strip strip = {
        .frame = frame.even,
        .column = column,
        .mb_width = src->mb_width,
        .mb_height = src->mb_height,
        .dst = dst,
    };

    Strip asked = strip;

    WidenStrip(&strip, &dst_odd);

    g_last_strip = asked;

    MpegYuv host = *src;

    host.mb_width = strip.mb_width;
    host.plane[0] = HostPlane(&frame, strip.column);

    g_csc_set_range(strip.column, 0, strip.mb_width, strip.mb_height);

    return g_csc_start(strip.dst, dst_odd, &host);
}

////////////////////////////////////////////////////////////////////////////////
// MPEG-4 pictures
////////////////////////////////////////////////////////////////////////////////

static int sceMpegBaseCscInitPatched(int pitch) {
    int res = g_csc_init(pitch);

    if (res == 0) {
        g_csc_pitch = pitch;
        g_csc_format = MPEG4_PIXEL_8888;
    }

    return res;
}

static int sceMpegBaseCscSetMatrixPatched(int pitch, const void *matrix) {
    int res = g_csc_set_matrix(pitch, matrix);

    if (res == 0) {
        g_csc_pitch = pitch;
        g_csc_format = MPEG4_PIXEL_8888;
    }

    return res;
}

static int sceMpegBaseCscSetFormatPatched(int format) {
    g_csc_format = format & 3;

    return g_csc_set_format(format);
}

/*
 * The host cannot reach all of the PSP's memory: of video memory and of the
 * scratchpad it has a mirror in main memory instead, which is what it reads
 * and writes when given an address of theirs.  The ePSP's drivers copy to the
 * mirror before the host reads and from it after the host wrote, as its DMAC+
 * driver does with a picture the host converted to a texture.
 *
 * Fill the video memory or scratchpad at addr with what the host wrote there.
 * Other memory is the host's as it is, and left alone.
 *
 * The mirror is kernel memory and the copy from it is sceDmacMemcpy's, which
 * refuses kernel memory to a caller from user mode without saying so here:
 * hence the k1.
 */
static void PullFromHost(u32 addr, u32 size) {
    int k1 = pspSdkSetK1(0);

    g_kermit_pull((void *)addr, size);

    pspSdkSetK1(k1);
}

/* Have the Vita side do something with a picture.  args is in kernel memory. */
static int Mpeg4Picture(u32 operation, void *args, u32 size) {
    sceKernelDcacheWritebackInvalidateRange(args, size);

    int k1 = pspSdkSetK1(0);
    int res = g_me_call(ME_MPEG4_PICTURE, operation, (u32)args);

    pspSdkSetK1(k1);

    return (res == 0) ? 0 : ERROR_FAILED;
}

static Mpeg4Planes VmePlanes(const MpegYuv *yuv, int half) {
    Mpeg4Planes planes;

    if (half == MPEG4_HALF_TOP) {
        planes.luma = yuv->plane[VME_LUMA_TOP];
        planes.cb = yuv->plane[VME_CB_TOP];
        planes.cr = yuv->plane[VME_CR_TOP];
    } else {
        planes.luma = yuv->plane[VME_LUMA_BOTTOM];
        planes.cb = yuv->plane[VME_CB_BOTTOM];
        planes.cr = yuv->plane[VME_CR_BOTTOM];
    }

    return planes;
}

/* The caller may access a half's planes, of these sizes. */
static int IsCallerPlanes(const Mpeg4Planes *planes, u32 luma_size, u32 chroma_size) {
    return IsCallerRange((void *)planes->luma, luma_size)
           && IsCallerRange((void *)planes->cb, chroma_size)
           && IsCallerRange((void *)planes->cr, chroma_size);
}

/*
 * Copy the halves of a picture that flags name.  The rows of a picture are
 * as long as the decoder made them, which is longer than the picture is
 * wide: the width given here is the picture's.
 */
static int sceMpegBaseYCrCbCopyVmePatched(MpegYuv *dst, MpegYuv *src, int flags) {
    if (!IsCallerRange(dst, VME_YUV_SIZE) || !IsCallerRange(src, VME_YUV_SIZE)) {
        return ERROR_PRIVILEGE;
    }

    u32 rows = src->mb_height, pitch = Mpeg4LumaPitch(src->mb_width), blocks = (pitch * rows) >> 5;

    if (blocks > VME_COPY_BLOCKS) {
        return ERROR_TOO_LARGE;
    }

    Mpeg4Copy copy;

    copy.halves = flags & ((1 << MPEG4_HALVES) - 1);
    copy.luma_size = blocks << 4;
    copy.chroma_size = ((pitch * rows) >> 7) << 4;

    for (int half = 0; half < MPEG4_HALVES; half++) {
        copy.dst[half] = VmePlanes(dst, half);
        copy.src[half] = VmePlanes(src, half);

        if (!(copy.halves & (1 << half))) {
            continue;
        }

        if (!IsCallerPlanes(&copy.dst[half], copy.luma_size, copy.chroma_size)
            || !IsCallerPlanes(&copy.src[half], copy.luma_size, copy.chroma_size)) {
            return ERROR_PRIVILEGE;
        }
    }

    if (copy.halves == 0) {
        return 0;
    }

    return Mpeg4Picture(MPEG4_PICTURE_COPY, &copy, sizeof(copy));
}

/* Convert a picture, its top half to rgb_top and its bottom half to rgb_bottom. */
static int sceMpegBaseCscVmePatched(u32 rgb_top, u32 rgb_bottom, int pitch, const MpegYuv *src) {
    if (!IsCallerRange(src, VME_YUV_SIZE)) {
        return ERROR_PRIVILEGE;
    }

    Mpeg4Convert convert;

    convert.dst[MPEG4_HALF_TOP] = rgb_top;
    convert.dst[MPEG4_HALF_BOTTOM] = rgb_bottom;
    convert.dst_pitch = (pitch != 0) ? (u32)pitch : g_csc_pitch;
    convert.pixel_format = g_csc_format;
    convert.mb_width = src->mb_width;
    convert.mb_height = src->mb_height;

    if (convert.dst_pitch < convert.mb_width * MB_SIZE) {
        return ERROR_PITCH;
    }

    /* Of a half: a macroblock has 8 rows in each */
    u32 luma_size = convert.mb_width * convert.mb_height * MB_SIZE * (MB_SIZE / 2),
        chroma_size = luma_size / 4,
        pixel_size = (convert.pixel_format == MPEG4_PIXEL_8888) ? 4 : 2,
        rgb_size = convert.dst_pitch * convert.mb_height * (MB_SIZE / 2) * pixel_size;

    for (int half = 0; half < MPEG4_HALVES; half++) {
        convert.src[half] = VmePlanes(src, half);

        if (!IsCallerPlanes(&convert.src[half], luma_size, chroma_size)) {
            return ERROR_PRIVILEGE;
        }
    }

    if (!IsCallerRange((void *)rgb_top, rgb_size)
        || (rgb_bottom != 0 && !IsCallerRange((void *)rgb_bottom, rgb_size))
        || (rgb_bottom == 0 && !IsCallerRange((void *)rgb_top, 2 * rgb_size))) {
        return ERROR_PRIVILEGE;
    }

    int res = Mpeg4Picture(MPEG4_PICTURE_CONVERT, &convert, sizeof(convert));

    if (res != 0) {
        return res;
    }

    u32 bottom = (rgb_bottom != 0) ? rgb_bottom : rgb_top + rgb_size;

    if (bottom == rgb_top + rgb_size) {
        PullFromHost(rgb_top, 2 * rgb_size);
    } else {
        PullFromHost(rgb_top, rgb_size);
        PullFromHost(bottom, rgb_size);
    }

    return 0;
}

static void PatchMpeg4Pictures(SceModule *mod) {
    YCrCbCopyFn copy =
        (YCrCbCopyFn)sctrlHENFindFunctionInMod(mod, MPEGBASE_LIBRARY, NID_YCRCB_COPY_VME);
    void *convert = (void *)sctrlHENFindFunctionInMod(mod, MPEGBASE_LIBRARY, NID_CSC_VME);

    g_csc_init = (CscInitFn)sctrlHENFindFunctionInMod(mod, MPEGBASE_LIBRARY, NID_CSC_INIT);
    g_csc_set_matrix =
        (CscSetMatrixFn)sctrlHENFindFunctionInMod(mod, MPEGBASE_LIBRARY, NID_CSC_SET_MATRIX);
    g_csc_set_format =
        (CscSetFormatFn)sctrlHENFindFunctionInMod(mod, MPEGBASE_LIBRARY, NID_CSC_SET_FORMAT);
    g_me_call = (MeCallFn)sctrlHENFindFunction(ME_WRAPPER_MODULE, ME_CORE_LIBRARY, NID_ME_CALL);
    g_kermit_pull =
        (KermitPullFn)sctrlHENFindFunction(DMACPLUS_MODULE, KERMIT_MEM_LIBRARY, NID_KERMIT_PULL);

    if (copy == NULL || convert == NULL || g_csc_init == NULL || g_csc_set_matrix == NULL
        || g_csc_set_format == NULL || g_me_call == NULL || g_kermit_pull == NULL) {
        logmsg("[ERROR]: %s: exports not found\n", __func__);
        return;
    }

    sctrlHENPatchSyscall(g_csc_init, sceMpegBaseCscInitPatched);
    sctrlHENPatchSyscall(g_csc_set_matrix, sceMpegBaseCscSetMatrixPatched);
    sctrlHENPatchSyscall(g_csc_set_format, sceMpegBaseCscSetFormatPatched);

    sctrlHENPatchSyscall(copy, sceMpegBaseYCrCbCopyVmePatched);
    sctrlHENPatchSyscall(convert, sceMpegBaseCscVmePatched);
}

////////////////////////////////////////////////////////////////////////////////
// Install
////////////////////////////////////////////////////////////////////////////////

/* Called when sceAvcodec_wrapper starts. */
void PatchMpegbase(SceModule *mod) {
    g_ycrcb_copy = (YCrCbCopyFn)sctrlHENFindFunctionInMod(mod, MPEGBASE_LIBRARY, NID_YCRCB_COPY);
    g_csc_set_range =
        (CscSetRangeFn)sctrlHENFindFunction(DMACPLUS_MODULE, DMACPLUS_LIBRARY, NID_CSC_SET_RANGE);
    g_csc_start =
        (CscStartFn)sctrlHENFindFunction(DMACPLUS_MODULE, DMACPLUS_LIBRARY, NID_CSC_START);

    if (g_ycrcb_copy == NULL || g_csc_set_range == NULL || g_csc_start == NULL) {
        logmsg("[ERROR]: %s: exports not found\n", __func__);
        return;
    }

    sctrlHENPatchSyscall(g_ycrcb_copy, sceMpegBaseYCrCbCopyPatched);

    sctrlHookImportByNID(mod, DMACPLUS_LIBRARY, NID_CSC_SET_RANGE, CscSetRangePatched);
    sctrlHookImportByNID(mod, DMACPLUS_LIBRARY, NID_CSC_START, CscStartPatched);

    PatchMpeg4Pictures(mod);

    sctrlFlushCache();
}
