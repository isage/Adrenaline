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
 * The PSP Media Engine's MPEG-4 Part 2 decoder, on the Vita's.
 *
 * The XMB plays MPEG-4 Simple Profile video (the mp4v of older PSP files)
 * with a decoder of its own in the Media Engine, apart from the AVC one.
 * ePSP still sends that decoder's commands, but ScePspemu has nothing behind
 * them: each of commands 32 to 39 stops it on a fatal error.
 *
 * The Vita has an MPEG-4 decoder, sceM4vdec, which its own video player
 * uses.  The commands are answered with it here, before ScePspemu sees them:
 *
 *   memory size, work size   sizes of memory the PSP sets aside; token values
 *   init                     a decoder for up to 480x272
 *   decode                   one access unit in, one picture out
 *   stop, delete             the decoder is flushed, or given up
 *
 * The player puts the stream's header (the video object layer, which says
 * how large the pictures are and how to read them) before the first access
 * unit only.  It is kept here and given to the decoder again with the first
 * unit after a stop, which is how the player seeks: the Vita's decoder may
 * have forgotten it by then.
 *
 * The PSP is told of a decoded picture as three planes at addresses in the
 * Media Engine's memory, which it never reads itself: it passes them on to
 * sceMpegBaseYCrCbCopyVme and sceMpegBaseCscVme, to have the picture copied
 * into its own memory and converted to RGB.  ePSP does both through the
 * host's DMA emulation, which knows nothing of these pictures, so Pentazemin
 * sends the two here as well, as one more command (see me_mpeg4.h).
 *
 * The decoder is driven the way the Vita's Videos application drives it:
 * the library in memory handed over to the codec engine, the decoder with
 * frames the kernel finds, a flush before it is given up.
 *
 * The decoder converts each picture into a frame of ours, from where it is
 * laid out the way the PSP expects: rows of the picture's width and 32 bytes
 * more.
 *
 * The conversion to RGB is the scaler's work as well, straight into the
 * PSP's memory, as ScePspemu has it done for AVC pictures.  The scaler reads
 * and writes physical memory, behind the CPU's cache, and each plane it is
 * given must be in one piece.  So the frame and the pictures are in video
 * memory, which is continuous and not cached, and so is a third picture:
 * what the PSP had copied last, the halves of each plane together again,
 * since the PSP keeps them apart.  What the scaler cannot take (a format or
 * a size it has no way with) is converted here instead.
 *
 * Multiple outputs: the decoder is given OUT_SLOTS picture slots, each with
 * its own frame buffer, and every output it produces is stored into the
 * picture ring.  For MPEG-4 Simple Profile at most one picture comes out
 * per access unit, so in practice only the first slot is used; the extra
 * slots exist for robustness (decoder buffering, or a unit that packs more
 * than one VOP).  The PSP protocol carries only one picture description per
 * Decode call, so the PSP is told of the last picture stored; any earlier
 * outputs in the same call are decoded (keeping the decoder's state right)
 * but not announced.  DecodeStop's outputs are likewise dropped, because
 * its command has no detail buffer to describe them in.
 */

#include <psp2/kernel/dmac.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/videodec.h>

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "../cef/include/me_mpeg4.h"

#include "m4vdec.h"
#include "main.h"
#include "utils.h"

/* How many pictures the decoder can produce in one call */
#define OUT_SLOTS 4

static int g_library;
static int g_decoder;
static SceAvcdecCtrl g_ctrl;

/* The library's memory, while the codec engine has it */
static SceUID g_library_block = -1;
static SceUID g_unmapped = -1;
static uint32_t g_context;

/* The decoder's own memory, when the kernel found none */
static SceUID g_frame_block = -1;

/* The frames the decoder writes: one per output slot */
static SceUID g_out_blocks[OUT_SLOTS] = {-1, -1, -1, -1};
static uint8_t *g_out_slots[OUT_SLOTS];

/*
 * The pictures the PSP is told of, one after the other, and the one it had
 * copied.  Whether the scaler converts them: it can read them, and has not
 * refused yet.
 */
static SceUID g_picture_block = -1;
static uint8_t *g_pictures;
static int g_scaler;

/* Where an access unit is put behind the stream's header */
static SceUID g_stream_block = -1;
static uint8_t *g_stream;

/* The stream's header, and whether the decoder is to be given it with the next unit */
static uint8_t g_header[MAX_HEADER_SIZE];
static uint32_t g_header_size;
static int g_header_due;

/* The decoder has been given access units since it was made or stopped */
static int g_started;

/* The picture decoded last: which of them, and its size.  No size, no picture yet. */
static uint32_t g_current;
static uint32_t g_width, g_height;

static Copied g_copied;

static uint32_t g_frames;
static uint32_t g_conversions;
static uint32_t g_errors;

static Timing g_decode_time, g_copy_time, g_convert_time;

/* Conversions the scaler did, of those timed */
static uint32_t g_scaled;

////////////////////////////////////////////////////////////////////////////////
// Timings
////////////////////////////////////////////////////////////////////////////////

static uint64_t TimeNow(void) {
    return sceKernelGetProcessTimeWide();
}

static void AddTime(Timing *timing, uint64_t since) {
    timing->time += TimeNow() - since;
    timing->count++;
}

static uint32_t MeanTime(const Timing *timing) {
    return timing->count ? (uint32_t)(timing->time / timing->count) : 0;
}

/*
 * What the work since the last such line took.  Written when the decoder is
 * stopped: the log is a file, and writing it while a video plays holds the
 * video up.
 */
static void LogTimings(void) {
    if (g_decode_time.count == 0) {
        return;
    }

    LOG("%u decodes of %u us, %u copies of %u us, %u conversions of %u us, %u by the scaler\n",
        (unsigned)g_decode_time.count, (unsigned)MeanTime(&g_decode_time),
        (unsigned)g_copy_time.count, (unsigned)MeanTime(&g_copy_time),
        (unsigned)g_convert_time.count, (unsigned)MeanTime(&g_convert_time), (unsigned)g_scaled);

    memset(&g_decode_time, 0, sizeof(g_decode_time));
    memset(&g_copy_time, 0, sizeof(g_copy_time));
    memset(&g_convert_time, 0, sizeof(g_convert_time));

    g_scaled = 0;
}

////////////////////////////////////////////////////////////////////////////////
// Memory
////////////////////////////////////////////////////////////////////////////////

/* A little of the PSP's memory at addr, to read, to write (then call Written), or both. */
static void *GuestMemory(uint32_t addr, int mode, uint32_t size) {
    if (addr == 0 || size == 0) {
        return NULL;
    }

    return (void *)ScePspemuConvertAddress(addr, mode, size);
}

static void Written(void *memory, uint32_t size) {
    ScePspemuWritebackCache(memory, size);
}

/* The PSP's memory at addr, to fill from there on: its uncached view. */
static uint8_t *GuestOutput(uint32_t addr) {
    return (addr != 0) ? (uint8_t *)ScePspemuConvertAddress(addr, 0, 0) : NULL;
}

/* Much of the PSP's memory, to read: its cached view, which holds whole lines only. */
static const uint8_t *GuestInput(uint32_t addr, uint32_t size) {
    uint32_t start = addr & ~(CACHE_LINE - 1), end = ALIGN(addr + size, CACHE_LINE);

    const uint8_t *memory = GuestMemory(start, KERMIT_INPUT_MODE, end - start);

    return (memory != NULL) ? memory + (addr - start) : NULL;
}

static void *
AllocBlock(const char *name, SceKernelMemBlockType type, uint32_t size, SceUID *block) {
    void *base = NULL;

    *block = sceKernelAllocMemBlock(name, type, size, NULL);

    if (*block < 0) {
        LOG("%s, 0x%X bytes: 0x%08X\n", name, (unsigned)size, *block);
        return NULL;
    }

    if (sceKernelGetMemBlockBase(*block, &base) < 0) {
        sceKernelFreeMemBlock(*block);
        *block = -1;
        return NULL;
    }

    return base;
}

static void FreeBlock(SceUID *block) {
    if (*block >= 0) {
        sceKernelFreeMemBlock(*block);
        *block = -1;
    }
}

////////////////////////////////////////////////////////////////////////////////
// Stream header
////////////////////////////////////////////////////////////////////////////////

static uint32_t ReadBits(Bits *bits, uint32_t count) {
    uint32_t value = 0;

    while (count-- > 0) {
        uint32_t byte = bits->pos >> 3;
        uint32_t bit = (byte < bits->size) ? (bits->data[byte] >> (7 - (bits->pos & 7))) & 1 : 0;

        value = (value << 1) | bit;
        bits->pos++;
    }

    return value;
}

/* The picture size a video object layer header declares, read up to there. */
static int ReadLayerSize(Bits *bits, uint32_t *width, uint32_t *height) {
    ReadBits(bits, 1 + 8);                  /* random accessible, object type */

    if (ReadBits(bits, 1)) {                /* is object layer identifier */
        ReadBits(bits, 4 + 3);              /* version, priority */
    }

    if (ReadBits(bits, 4) == 15) {          /* aspect ratio: extended */
        ReadBits(bits, 8 + 8);
    }

    if (ReadBits(bits, 1)) {                /* control parameters */
        ReadBits(bits, 2 + 1);              /* chroma format, low delay */

        if (ReadBits(bits, 1)) {            /* buffer verifier parameters, 79 bits */
            ReadBits(bits, 32);
            ReadBits(bits, 32);
            ReadBits(bits, 15);
        }
    }

    if (ReadBits(bits, 2) != 0) {           /* shape: rectangular only */
        return 0;
    }

    ReadBits(bits, 1);

    uint32_t resolution = ReadBits(bits, 16);

    ReadBits(bits, 1);

    if (ReadBits(bits, 1)) {                /* fixed rate: an increment follows */
        uint32_t length = 1;

        while ((1u << length) < resolution) {
            length++;
        }

        ReadBits(bits, length);
    }

    ReadBits(bits, 1);
    *width = ReadBits(bits, 13);
    ReadBits(bits, 1);
    *height = ReadBits(bits, 13);

    return bits->pos <= 8 * bits->size && *width != 0 && *height != 0;
}

/* Where the first start code like code is in es, or size when there is none. */
static uint32_t FindStartCode(const uint8_t *es, uint32_t size, uint8_t code, uint8_t mask) {
    uint32_t i = 0;

    while (i + 4 <= size) {
        /* Jump to the next zero byte: a start code begins with one */
        const uint8_t *zero = memchr(es + i, 0, size - i - 3);

        if (zero == NULL) {
            break;
        }

        uint32_t j = (uint32_t)(zero - es);

        if (es[j + 1] == 0 && es[j + 2] == 1 && (es[j + 3] & mask) == code) {
            return j;
        }

        i = j + 1;
    }

    return size;
}

/* The picture size the stream's header declares, if there is one that does. */
static int StreamSize(uint32_t *width, uint32_t *height) {
    uint32_t layer =
        FindStartCode(g_header, g_header_size, START_CODE_LAYER, START_CODE_LAYER_MASK);

    if (layer == g_header_size) {
        return 0;
    }

    Bits bits = {g_header + layer + 4, g_header_size - layer - 4, 0};

    return ReadLayerSize(&bits, width, height);
}

/*
 * Keep the header an access unit begins with: all there is before its first
 * picture, when that has a video object layer in it.  Whether it had one.
 */
static int KeepHeader(const uint8_t *es, uint32_t size) {
    uint32_t limit = (size < MAX_HEADER_SIZE) ? size : MAX_HEADER_SIZE,
             picture = FindStartCode(es, limit, START_CODE_PICTURE, 0xFF);

    /* A header cut short is no header: take none rather than a wrong one */
    if (picture == limit && size > MAX_HEADER_SIZE) {
        return 0;
    }

    if (FindStartCode(es, picture, START_CODE_LAYER, START_CODE_LAYER_MASK) == picture) {
        return 0;
    }

    FastCopy(g_header, es, picture);
    g_header_size = picture;

    return 1;
}

////////////////////////////////////////////////////////////////////////////////
// Pictures
////////////////////////////////////////////////////////////////////////////////

static Layout PictureLayout(uint32_t width, uint32_t height) {
    Layout layout;

    layout.luma_pitch = Mpeg4LumaPitch(ALIGN(width, 16));
    layout.rows = ALIGN(height, 16);
    layout.cb = layout.luma_pitch * layout.rows;
    layout.cr = layout.cb + layout.cb / 4;

    return layout;
}

static uint8_t *CurrentPicture(void) {
    return g_pictures + g_current * MPEG4_PICTURE_SIZE;
}

/* Whether the count-th of something goes into the log: the first few, then ever fewer. */
static int Logged(uint32_t count) {
    return count < LOG_FRAMES || (count <= LOG_LAST && (count & (count - 1)) == 0);
}

/* The mean of samples of a plane. */
static uint32_t MeanSample(const uint8_t *plane, uint32_t pitch, uint32_t width, uint32_t rows) {
    uint32_t sum = 0, count = 0;

    for (uint32_t row = 0; row < rows; row += SAMPLE_STEP) {
        for (uint32_t x = 0; x < width; x += SAMPLE_STEP) {
            sum += plane[row * pitch + x];
            count++;
        }
    }

    return (count != 0) ? sum / count : 0;
}

/*
 * Lay a plane out for the PSP: each row is filled up with its last pixel,
 * and the plane with its last row.
 */
static void StorePlane(
    uint8_t *dst, uint32_t dst_pitch, uint32_t dst_rows, const uint8_t *src, uint32_t src_pitch,
    uint32_t width, uint32_t height
) {
    if (width == 0 || height == 0 || dst_rows == 0) {
        return;
    }

    const uint8_t *last = src + (height - 1) * src_pitch;
    uint32_t pad = dst_pitch - width;

    for (uint32_t row = 0; row < dst_rows; row++) {
        const uint8_t *from = (row < height) ? src + row * src_pitch : last;

        FastCopy(dst, from, width);

        if (pad != 0) {
            FastFill(dst + width, from[width - 1], pad);
        }

        dst += dst_pitch;
    }
}

/* Make the frame the decoder has written the picture the PSP is told of. */
static void StorePictureFrom(const uint8_t *src, uint32_t width, uint32_t height) {
    if (width == 0 || height == 0) {
        return;
    }

    uint32_t out_rows = ALIGN(height, 8);

    /* A larger picture than the PSP plays was scaled down to fill the frame */
    if (ALIGN(width, 16) > MPEG4_MAX_WIDTH || out_rows > MPEG4_MAX_HEIGHT) {
        width = MPEG4_MAX_WIDTH;
        height = MPEG4_MAX_HEIGHT;
        out_rows = MPEG4_MAX_HEIGHT;
    }

    /* The decoder puts the chroma planes right after the rows of luma it wrote */
    const uint8_t *luma = src, *cb = luma + OUT_PITCH * out_rows,
                  *cr = cb + OUT_PITCH * out_rows / 4;

    Layout layout = PictureLayout(width, height);

    g_current = (g_current + 1) % MPEG4_PICTURES;

    uint8_t *picture = CurrentPicture();

    StorePlane(picture, layout.luma_pitch, layout.rows, luma, OUT_PITCH, width, height);
    StorePlane(
        picture + layout.cb, layout.luma_pitch / 2, layout.rows / 2, cb, OUT_PITCH / 2,
        (width + 1) / 2, (height + 1) / 2
    );
    StorePlane(
        picture + layout.cr, layout.luma_pitch / 2, layout.rows / 2, cr, OUT_PITCH / 2,
        (width + 1) / 2, (height + 1) / 2
    );

    if (Logged(g_frames)) {
        LOG("picture %u: luma %u, chroma %u and %u on average\n", (unsigned)g_frames,
            (unsigned)MeanSample(luma, OUT_PITCH, width, height),
            (unsigned)MeanSample(cb, OUT_PITCH / 2, width / 2, height / 2),
            (unsigned)MeanSample(cr, OUT_PITCH / 2, width / 2, height / 2));
    }

    g_width = width;
    g_height = height;
}

/* A black picture, for a stream that has not given one yet. */
static void StoreBlackPicture(uint32_t width, uint32_t height) {
    if (width < 64 || width > MPEG4_MAX_WIDTH || height < 64 || height > MPEG4_MAX_HEIGHT) {
        width = DEFAULT_WIDTH;
        height = DEFAULT_HEIGHT;
    }

    Layout layout = PictureLayout(width, height);
    uint8_t *picture = CurrentPicture();

    FastFill(picture, BLACK_LUMA, layout.cb);
    FastFill(picture + layout.cb, BLACK_CHROMA, layout.cb / 2);

    g_width = width;
    g_height = height;
}

/* Tell the PSP of the current picture. */
static void DescribePicture(uint32_t *detail, int decoded) {
    Layout layout = PictureLayout(g_width, g_height);
    uint32_t address = MPEG4_PICTURE_ADDRESS + g_current * MPEG4_PICTURE_SIZE;

    detail[MPEG4_DETAIL_PICTURE] = decoded;
    detail[MPEG4_DETAIL_WIDTH] = g_width;
    detail[MPEG4_DETAIL_HEIGHT] = g_height;
    detail[MPEG4_DETAIL_LUMA] = address;
    detail[MPEG4_DETAIL_CB] = address + layout.cb;
    detail[MPEG4_DETAIL_CR] = address + layout.cr;
    detail[MPEG4_DETAIL_LUMA_PITCH] = layout.luma_pitch;
    detail[MPEG4_DETAIL_CB_PITCH] = layout.luma_pitch / 2;
    detail[MPEG4_DETAIL_CR_PITCH] = layout.luma_pitch / 2;
}

/* Part of a plane of one of the pictures the PSP was told of, if addr is in one. */
static uint8_t *PicturePlane(uint32_t addr, uint32_t size) {
    uint32_t offset = addr - MPEG4_PICTURE_ADDRESS;

    if (g_pictures == NULL || offset >= MPEG4_PICTURES * MPEG4_PICTURE_SIZE
        || size > MPEG4_PICTURES * MPEG4_PICTURE_SIZE - offset) {
        return NULL;
    }

    return g_pictures + offset;
}

/*
 * Part of a plane the PSP names, to read: of one of the pictures it was told
 * of, or in its own memory, where it has had one copied.
 */
static const uint8_t *PlaneSource(uint32_t addr, uint32_t size) {
    uint32_t offset = addr - MPEG4_PICTURE_ADDRESS;

    if (offset < MPEG4_PICTURES * MPEG4_PICTURE_SIZE) {
        return PicturePlane(addr, size);
    }

    return GuestInput(addr, size);
}

/* The planes of the picture the PSP had copied, as the scaler is given them. */
static uint8_t *CopiedPlane(uint32_t offset) {
    return g_pictures + COPIED_PICTURE * MPEG4_PICTURE_SIZE + offset;
}

////////////////////////////////////////////////////////////////////////////////
// Decoder
////////////////////////////////////////////////////////////////////////////////

/* Take the library's memory back from the codec engine. */
static void ReleaseLibraryMemory(void) {
    if (g_unmapped >= 0) {
        if (g_context != 0) {
            sceCodecEngineFreeMemoryFromUnmapMemBlock(g_unmapped, g_context);
        }

        sceCodecEngineCloseUnmapMemBlock(g_unmapped);
    }

    g_unmapped = -1;
    g_context = 0;

    FreeBlock(&g_library_block);
}

static void DeleteDecoder(void) {
    if (g_decoder) {
        sceM4vdecDecodeFlush(&g_ctrl);

        int res = sceM4vdecDeleteDecoder(&g_ctrl);

        LOG("delete decoder after %u frames: 0x%08X\n", (unsigned)g_frames, res);
        LogTimings();

        g_decoder = 0;
    }

    if (g_library) {
        sceVideodecTermLibrary(VIDEODEC_TYPE_MPEG4);
        g_library = 0;
    }

    ReleaseLibraryMemory();

    FreeBlock(&g_frame_block);

    for (int i = 0; i < OUT_SLOTS; i++) {
        FreeBlock(&g_out_blocks[i]);
        g_out_slots[i] = NULL;
    }

    FreeBlock(&g_picture_block);
    FreeBlock(&g_stream_block);

    g_pictures = NULL;
    g_stream = NULL;
    g_scaler = 0;

    memset(&g_copied, 0, sizeof(g_copied));
}

/*
 * Memory in one physical piece that the CPU does not cache: what the scaler
 * writes there is read here at once, and what is written here is there for
 * the scaler.  The Vita's own players and ScePspemu keep their pictures in
 * such memory: video memory, or else main memory of the kind.
 */
static void *AllocUncached(const char *name, uint32_t size, SceUID *block) {
    void *base =
        AllocBlock(name, SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, ALIGN(size, CDRAM_ALIGN), block);

    if (base == NULL) {
        base = AllocBlock(
            name, SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_PHYCONT_NC_RW, ALIGN(size, PHYCONT_ALIGN),
            block
        );
    }

    return base;
}

/*
 * The library in memory of ours, handed over to the codec engine: how the
 * Videos application sets it up.
 */
static int InitLibraryInOurMemory(const LibraryInfo *info, uint32_t size) {
    /* A stretch more than is asked for, for the codec engine to line the memory up in */
    uint32_t context_size = ALIGN(size, CONTEXT_ALIGN),
             block_size = ALIGN(context_size + CONTEXT_ALIGN, PHYCONT_ALIGN);

    void *base = AllocBlock(
        "AdrenalineM4vLibrary", SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_PHYCONT_NC_RW, block_size,
        &g_library_block
    );

    if (base == NULL) {
        base = AllocBlock(
            "AdrenalineM4vLibrary", SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, block_size,
            &g_library_block
        );
    }

    if (base == NULL) {
        return -1;
    }

    int res = -1;

    g_unmapped = sceCodecEngineOpenUnmapMemBlock(base, block_size);

    if (g_unmapped >= 0) {
        uint32_t context =
            sceCodecEngineAllocMemoryFromUnmapMemBlock(g_unmapped, context_size, CONTEXT_ALIGN);

        /* An address of ours, or else nothing or an error */
        if ((int)context > 0) {
            LibraryCtrl ctrl = {.context = context, .context_size = context_size};

            g_context = context;
            res = sceVideodecInitLibraryWithUnmapMemInternal(VIDEODEC_TYPE_MPEG4, &ctrl, info);
        }
    }

    LOG("init library in 0x%X bytes of ours (block 0x%08X, at 0x%08X): 0x%08X\n",
        (unsigned)context_size, g_unmapped, (unsigned)g_context, res);

    if (res < 0) {
        ReleaseLibraryMemory();
    }

    return res;
}

/* Set the library up, in memory of ours or else in the kernel's. */
static int InitLibrary(void) {
    LibraryInfo info;

    memset(&info, 0, sizeof(info));

    info.decoder.size = sizeof(info.decoder);
    info.decoder.horizontal = MPEG4_MAX_WIDTH;
    info.decoder.vertical = MPEG4_MAX_HEIGHT;
    info.decoder.numOfRefFrames = 1;
    info.decoder.numOfStreams = 1;

    uint32_t size = 0;

    int res = sceVideodecQueryMemSizeInternal(VIDEODEC_TYPE_MPEG4, &info, &size);

    LOG("library for %ux%u, 0x%X bytes: 0x%08X\n", (unsigned)info.decoder.horizontal,
        (unsigned)info.decoder.vertical, (unsigned)size, res);

    if (res >= 0 && size != 0 && InitLibraryInOurMemory(&info, size) >= 0) {
        return 0;
    }

    res = sceVideodecInitLibraryInternal(VIDEODEC_TYPE_MPEG4, &info);

    LOG("init library in the kernel's memory: 0x%08X\n", res);

    return res;
}

/* A decoder with its frames in the memory given, or in the kernel's if none. */
static int MakeDecoder(const M4vdecQuery *query, void *frame, uint32_t frame_size) {
    memset(&g_ctrl, 0, sizeof(g_ctrl));

    g_ctrl.frameBuf.pBuf = frame;
    g_ctrl.frameBuf.size = frame_size;

    int res = sceM4vdecCreateDecoder(VIDEODEC_TYPE_MPEG4, &g_ctrl, query);

    LOG("create decoder, %s frames, handle %u: 0x%08X\n", (frame != NULL) ? "our" : "the kernel's",
        (unsigned)g_ctrl.handle, res);

    return res;
}

static int CreateDecoder(void) {
    DeleteDecoder();

    int res = InitLibrary();

    if (res < 0) {
        return res;
    }

    g_library = 1;

    M4vdecQuery query = {
        .horizontal = MPEG4_MAX_WIDTH,
        .vertical = MPEG4_MAX_HEIGHT,
        .max_es_size = MAX_ES_SIZE,
    };

    SceSize frame_size = 0;

    res = sceM4vdecQueryDecoderMemSize(VIDEODEC_TYPE_MPEG4, &query, &frame_size);

    LOG("frame memory 0x%X bytes: 0x%08X\n", (unsigned)frame_size, res);

    if (res < 0 || frame_size == 0) {
        return (res < 0) ? res : -1;
    }

    /* One frame buffer per output slot */
    int out_ok = 1;

    for (int i = 0; i < OUT_SLOTS; i++) {
        g_out_slots[i] = AllocUncached("AdrenalineM4vOutput", OUT_SIZE, &g_out_blocks[i]);

        if (g_out_slots[i] == NULL) {
            out_ok = 0;
        }
    }

    g_pictures = AllocUncached("AdrenalineM4vPictures", PICTURE_MEMORY, &g_picture_block);
    g_scaler = (g_pictures != NULL);

    /* The scaler has no way to cached memory in pieces: the pictures are converted here then */
    if (g_pictures == NULL) {
        g_pictures = AllocBlock(
            "AdrenalineM4vPictures", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW, PICTURE_MEMORY,
            &g_picture_block
        );
    }

    g_stream = AllocBlock(
        "AdrenalineM4vStream", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW,
        ALIGN(MAX_HEADER_SIZE + MAX_ES_SIZE, PAGE_SIZE), &g_stream_block
    );

    if (!out_ok || g_pictures == NULL || g_stream == NULL) {
        return -1;
    }

    /* The decoder's frames: the kernel's as in the Videos application, or else memory of ours */
    res = MakeDecoder(&query, NULL, 0);

    if (res < 0) {
        frame_size = ALIGN(frame_size, PHYCONT_ALIGN);

        void *frame = AllocBlock(
            "AdrenalineM4vFrames", SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_PHYCONT_NC_RW, frame_size,
            &g_frame_block
        );

        if (frame != NULL) {
            res = MakeDecoder(&query, frame, frame_size);
        }
    }

    if (res < 0) {
        return res;
    }

    g_decoder = 1;
    g_current = 0;
    g_width = 0;
    g_height = 0;
    g_frames = 0;
    g_conversions = 0;
    g_errors = 0;
    g_header_size = 0;
    g_header_due = 0;
    g_started = 0;

    return 0;
}

/* The picture the decoder is to convert its output into. */
static void SetUpOutput(M4vdecPicture *picture, uint8_t *out) {
    memset(picture, 0, sizeof(*picture));

    picture->size = sizeof(*picture);
    picture->frame.pixelType = SCE_AVCDEC_PIXELFORMAT_YUV420_RASTER;
    picture->frame.framePitch = OUT_PITCH;
    picture->frame.frameWidth = MPEG4_MAX_WIDTH;
    picture->frame.frameHeight = MPEG4_MAX_HEIGHT;
    picture->frame.pPicture[0] = out;
}

/*
 * Give the decoder an access unit, and store every picture it produces.
 * Whether a picture came out, or an error.
 *
 * For MPEG-4 Simple Profile at most one picture comes out per unit, so the
 * loop below stores at most one; the extra slots are there for the cases
 * where the decoder does produce several (buffered frames, a unit that
 * packs more than one VOP).
 */
static int DecodeUnit(const uint8_t *es, uint32_t size) {
    M4vdecPicture slots[OUT_SLOTS];
    M4vdecPicture *list[OUT_SLOTS];

    for (int i = 0; i < OUT_SLOTS; i++) {
        list[i] = &slots[i];
        SetUpOutput(&slots[i], g_out_slots[i]);
    }

    M4vdecPictures pictures = {.outputs = 0, .count = OUT_SLOTS, .pictures = list};

    SceAvcdecAu au;

    au.pts.upper = NO_TIMESTAMP;
    au.pts.lower = NO_TIMESTAMP;
    au.dts.upper = NO_TIMESTAMP;
    au.dts.lower = NO_TIMESTAMP;
    au.es.pBuf = (void *)es;
    au.es.size = size;

    int res = sceM4vdecDecode(&g_ctrl, &au, &pictures);

    uint32_t n = pictures.outputs;

    if (n > OUT_SLOTS) {
        n = OUT_SLOTS;
    }

    for (uint32_t i = 0; i < n; i++) {
        M4vdecPicture *p = list[i];

        StorePictureFrom(p->frame.pPicture[0], p->frame.horizontalSize, p->frame.verticalSize);
    }

#ifdef DEBUG
    if (Logged(g_frames) || (res < 0 && g_errors < LOG_ERRORS)) {
        LOG("decode %u, 0x%X bytes: 0x%08X, %u pictures\n", (unsigned)g_frames, (unsigned)size, res,
            (unsigned)pictures.outputs);
    }
#endif

    if (res < 0) {
        g_errors++;
        return res;
    }

    return pictures.outputs > 0;
}

/*
 * Decode: the access unit is named in the detail buffer, and the picture is
 * described there.
 *
 * A unit that gives no picture, or that the decoder cannot make sense of, is
 * no reason to end the video: the picture before it stays.
 */
static uint32_t Decode(uint32_t detail_addr) {
    uint32_t *detail = GuestMemory(
        detail_addr, KERMIT_INPUT_MODE | KERMIT_OUTPUT_MODE, MPEG4_DETAIL_WORDS * sizeof(uint32_t)
    );

    if (!g_decoder || detail == NULL) {
        return ME_FAILED;
    }

    uint32_t size = detail[MPEG4_DETAIL_ES_SIZE], es_addr = detail[MPEG4_DETAIL_ES];

    /* Check the size before asking for a view of it */
    if (size == 0 || size > MAX_ES_SIZE) {
        LOG("decode: stream of 0x%X bytes at 0x%08X\n", (unsigned)size, (unsigned)es_addr);
        return ME_FAILED;
    }

    const uint8_t *es = GuestMemory(es_addr, KERMIT_INPUT_MODE, size);

    if (es == NULL) {
        LOG("decode: stream of 0x%X bytes at 0x%08X\n", (unsigned)size, (unsigned)es_addr);
        return ME_FAILED;
    }

    uint64_t start = TimeNow();

    /* A unit without the header, for a decoder that may not have it any more */
    if (!KeepHeader(es, size) && g_header_due && g_header_size != 0) {
        FastCopy(g_stream, g_header, g_header_size);
        FastCopy(g_stream + g_header_size, es, size);

        es = g_stream;
        size += g_header_size;
    }

    g_header_due = 0;
    g_started = 1;

    int decoded = DecodeUnit(es, size);

    /* The decoder took only part of the unit: it takes the rest now */
    if (decoded == M4VDEC_ERROR_ES_FULL) {
        decoded = DecodeUnit(es, size);
    }

    if (g_width == 0) {
        uint32_t width = 0, height = 0;

        int known = StreamSize(&width, &height);

        StoreBlackPicture(width, height);

        LOG("no picture yet, header of %u bytes: %s %ux%u\n", (unsigned)g_header_size,
            known ? "pictures of" : "no size,", (unsigned)width, (unsigned)height);
    }

    DescribePicture(detail, decoded > 0);
    Written(detail, MPEG4_DETAIL_WORDS * sizeof(uint32_t));

    AddTime(&g_decode_time, start);
    g_frames++;

    return 0;
}

/*
 * Stop: the stream ends here, or goes on from somewhere else.  The player
 * also stops a decoder it has only just made, which has nothing to end.
 *
 * Any picture the decoder flushes here is dropped: the ME_MPEG4_STOP
 * request has no detail buffer to describe it in, and storing it would only
 * leave a stale picture to be announced after the next seek.
 */
static uint32_t Stop(void) {
    if (!g_decoder) {
        return ME_FAILED;
    }

    if (g_started) {
        M4vdecPicture slots[OUT_SLOTS];
        M4vdecPicture *list[OUT_SLOTS];

        for (int i = 0; i < OUT_SLOTS; i++) {
            list[i] = &slots[i];
            SetUpOutput(&slots[i], g_out_slots[i]);
        }

        M4vdecPictures pictures = {.outputs = 0, .count = OUT_SLOTS, .pictures = list};

        int res = sceM4vdecDecodeStop(&g_ctrl, &pictures);

        LOG("stop after %u frames: 0x%08X, %u flushed\n", (unsigned)g_frames, res,
            (unsigned)pictures.outputs);
        LogTimings();
    }

    g_started = 0;
    g_header_due = 1;

    return 0;
}

static uint32_t Init(uint32_t handle_addr) {
    uint32_t *handle = GuestMemory(handle_addr, KERMIT_OUTPUT_MODE, sizeof(*handle));

    if (handle == NULL || CreateDecoder() < 0) {
        DeleteDecoder();
        return ME_FAILED;
    }

    *handle = 1;
    Written(handle, sizeof(*handle));

    return 0;
}

////////////////////////////////////////////////////////////////////////////////
// Picture copy
////////////////////////////////////////////////////////////////////////////////

/* Copy part of a plane into the PSP's memory, and to kept if that is somewhere. */
static int CopyPlane(uint32_t dst_addr, uint32_t src_addr, uint32_t size, uint8_t *kept) {
    const uint8_t *src = PlaneSource(src_addr, size);
    uint8_t *dst = GuestOutput(dst_addr);

    if (src == NULL || dst == NULL || size == 0) {
        return 0;
    }

    FastCopy(dst, src, size);

    if (kept != NULL) {
        FastCopy(kept, src, size);
    }

    return 1;
}

/*
 * sceMpegBaseYCrCbCopyVme: planes of a picture, into the PSP's memory.
 *
 * What is copied is kept as well, for the scaler to convert from: the PSP
 * will name its copy then.
 */
static uint32_t CopyPicture(uint32_t copy_addr) {
    const Mpeg4Copy *copy = GuestMemory(copy_addr, KERMIT_INPUT_MODE, sizeof(*copy));

    if (copy == NULL) {
        return ME_FAILED;
    }

    uint64_t start = TimeNow();

    int keeps = g_scaler && 2 * copy->luma_size <= COPIED_CB
                && 2 * copy->chroma_size <= COPIED_CR - COPIED_CB;

    /* Halves of another size are of another picture */
    if (!keeps || copy->luma_size != g_copied.luma_size
        || copy->chroma_size != g_copied.chroma_size) {
        g_copied.halves = 0;
    }

    g_copied.luma_size = copy->luma_size;
    g_copied.chroma_size = copy->chroma_size;

    for (int half = 0; half < MPEG4_HALVES; half++) {
        const Mpeg4Planes *dst = &copy->dst[half], *src = &copy->src[half];

        if (!(copy->halves & (1 << half))) {
            continue;
        }

        uint8_t *luma = keeps ? CopiedPlane(half * copy->luma_size) : NULL,
                *cb = keeps ? CopiedPlane(COPIED_CB + half * copy->chroma_size) : NULL,
                *cr = keeps ? CopiedPlane(COPIED_CR + half * copy->chroma_size) : NULL;

        g_copied.halves &= ~(1 << half);

        if (!CopyPlane(dst->luma, src->luma, copy->luma_size, luma)
            || !CopyPlane(dst->cb, src->cb, copy->chroma_size, cb)
            || !CopyPlane(dst->cr, src->cr, copy->chroma_size, cr)) {
            if (g_errors++ < LOG_ERRORS) {
                LOG("copy: half %d from 0x%08X to 0x%08X, 0x%X bytes\n", half, (unsigned)src->luma,
                    (unsigned)dst->luma, (unsigned)copy->luma_size);
            }

            return ME_FAILED;
        }

        if (keeps) {
            g_copied.planes[half] = *dst;
            g_copied.halves |= 1 << half;
        }
    }

    AddTime(&g_copy_time, start);

    return 0;
}

////////////////////////////////////////////////////////////////////////////////
// Colour conversion
////////////////////////////////////////////////////////////////////////////////

/* ITU-R BT.601, video range, in 8 bit fixed point */
#define LUMA_GAIN 298
#define CR_TO_RED 409
#define CR_TO_GREEN 208
#define CB_TO_GREEN 100
#define CB_TO_BLUE 516
#define ROUNDING 128

static inline uint32_t Clamp(int value) {
    value >>= 8;

    return (value < 0) ? 0 : (value > 255) ? 255 : (uint32_t)value;
}

/* A pixel in one of the PSP's formats: red is the lowest bits of each, the alpha is clear */
static inline uint32_t Pack8888(uint32_t r, uint32_t g, uint32_t b) {
    return (b << 16) | (g << 8) | r;
}

static inline uint32_t Pack565(uint32_t r, uint32_t g, uint32_t b) {
    return ((b >> 3) << 11) | ((g >> 2) << 5) | (r >> 3);
}

static inline uint32_t Pack5551(uint32_t r, uint32_t g, uint32_t b) {
    return ((b >> 3) << 10) | ((g >> 3) << 5) | (r >> 3);
}

static inline uint32_t Pack4444(uint32_t r, uint32_t g, uint32_t b) {
    return ((b >> 4) << 8) | ((g >> 4) << 4) | (r >> 4);
}

CONVERT_ROW(ConvertRow8888, uint32_t, Pack8888)
CONVERT_ROW(ConvertRow565, uint16_t, Pack565)
CONVERT_ROW(ConvertRow5551, uint16_t, Pack5551)
CONVERT_ROW(ConvertRow4444, uint16_t, Pack4444)

/* The row converter for a pixel format: chosen once for a whole picture */
typedef void (*RowConverter)(
    void *dst, const uint8_t *luma, const uint8_t *cb, const uint8_t *cr, uint32_t width
);

static RowConverter SelectConverter(uint32_t format) {
    switch (format) {
        case MPEG4_PIXEL_565:
            return (void *)ConvertRow565;

        case MPEG4_PIXEL_5551:
            return (void *)ConvertRow5551;

        case MPEG4_PIXEL_4444:
            return (void *)ConvertRow4444;

        default:
            return (void *)ConvertRow8888;
    }
}

static uint32_t PixelSize(uint32_t format) {
    return (format == MPEG4_PIXEL_8888) ? 4 : 2;
}

/*
 * The planes of the whole picture where the scaler reads them: one of the
 * pictures the PSP was told of, or the one it had copied.  It takes the two
 * halves only as one.
 */
static int ScalerPlanes(const Conversion *conversion, uint8_t **luma, uint8_t **cb, uint8_t **cr) {
    const Mpeg4Planes *top = &conversion->convert->src[MPEG4_HALF_TOP],
                      *bottom = &conversion->convert->src[MPEG4_HALF_BOTTOM];

    *luma = PicturePlane(top->luma, 2 * conversion->luma_size);
    *cb = PicturePlane(top->cb, 2 * conversion->chroma_size);
    *cr = PicturePlane(top->cr, 2 * conversion->chroma_size);

    if (*luma != NULL && *cb != NULL && *cr != NULL) {
        return bottom->luma == top->luma + conversion->luma_size
               && bottom->cb == top->cb + conversion->chroma_size
               && bottom->cr == top->cr + conversion->chroma_size;
    }

    if (g_copied.halves != (1 << MPEG4_HALVES) - 1 || g_copied.luma_size != conversion->luma_size
        || g_copied.chroma_size != conversion->chroma_size
        || memcmp(g_copied.planes, conversion->convert->src, sizeof(g_copied.planes)) != 0) {
        return 0;
    }

    *luma = CopiedPlane(0);
    *cb = CopiedPlane(COPIED_CB);
    *cr = CopiedPlane(COPIED_CR);

    return 1;
}

/*
 * Have the scaler convert the picture, all of it at once, into the PSP's
 * memory.  ScePspemu converts AVC pictures the same way, with the same call.
 *
 * Whether it did.  It takes formats with five bits or more of each colour,
 * and sizes and places of its liking.
 */
static int ConvertWithScaler(const Conversion *conversion) {
    const Mpeg4Convert *convert = conversion->convert;

    uint32_t width = conversion->width, height = 2 * conversion->rows;

    if (!g_scaler || convert->pixel_format > MPEG4_PIXEL_5551) {
        return 0;
    }

    if (width < SCALER_MIN_SIZE || height < SCALER_MIN_SIZE || width % SCALER_PITCH_ALIGN != 0
        || convert->dst_pitch % SCALER_PLANE_ALIGN != 0) {
        return 0;
    }

    if (conversion->dst[MPEG4_HALF_BOTTOM]
        != conversion->dst[MPEG4_HALF_TOP] + conversion->dst_size) {
        return 0;
    }

    uint8_t *luma, *cb, *cr,
        *rgb = GuestMemory(
            conversion->dst[MPEG4_HALF_TOP], KERMIT_OUTPUT_MODE, 2 * conversion->dst_size
        );

    if (rgb == NULL || !ScalerPlanes(conversion, &luma, &cb, &cr)
        || (((uintptr_t)luma | (uintptr_t)cb | (uintptr_t)cr | (uintptr_t)rgb) % SCALER_PLANE_ALIGN)
               != 0) {
        return 0;
    }

    ScalerPicture src, dst;

    memset(&src, 0, sizeof(src));
    memset(&dst, 0, sizeof(dst));

    src.size = sizeof(src);
    src.frame.pixelType = SCE_AVCDEC_PIXELFORMAT_YUV420_RASTER | FRAME_SEPARATE_PLANES;
    src.frame.framePitch = width;
    src.frame.frameWidth = width;
    src.frame.frameHeight = height;
    src.frame.horizontalSize = width;
    src.frame.verticalSize = height;
    src.frame.pPicture[0] = luma;
    src.planes[0] = luma;
    src.planes[1] = cb;
    src.planes[2] = cr;

    /* Nothing is known of the stream's colours: the destination says how to convert */
    memset(&src.info, 0xFF, sizeof(src.info));

    dst.size = sizeof(dst);
    dst.frame.pixelType = FRAME_OPTIONS | convert->pixel_format;
    dst.frame.framePitch = convert->dst_pitch;
    dst.frame.frameWidth = width;
    dst.frame.frameHeight = height;
    dst.frame.opt.rgba.alpha = CSC_ALPHA;
    dst.frame.opt.rgba.cscCoefficient = CSC_ITU601;
    dst.frame.pPicture[0] = rgb;
    dst.planes[0] = rgb;

    int res = sceAvcdecCscInternal(&dst, &src);

    if (res < 0) {
        LOG("scaler: %ux%u to 0x%08X, pitch %u, format %u: 0x%08X; converting here from now on\n",
            (unsigned)width, (unsigned)height, (unsigned)conversion->dst[MPEG4_HALF_TOP],
            (unsigned)convert->dst_pitch, (unsigned)convert->pixel_format, res);

        g_scaler = 0;
        return 0;
    }

    return 1;
}

/*
 * Convert the picture here, a half at a time.  The pixels go through
 * ScePspemu's cached view of the PSP's memory where it has one, which is
 * much the faster, and are written back from there.
 */
static int ConvertHere(const Conversion *conversion) {
    const Mpeg4Convert *convert = conversion->convert;

    uint32_t width = conversion->width, half_width = width / 2;

    /* The pixel format does not change from row to row: choose its converter once */
    RowConverter converter = SelectConverter(convert->pixel_format);

    for (int half = 0; half < MPEG4_HALVES; half++) {
        const Mpeg4Planes *src = &convert->src[half];

        const uint8_t *luma = PlaneSource(src->luma, conversion->luma_size),
                      *cb = PlaneSource(src->cb, conversion->chroma_size),
                      *cr = PlaneSource(src->cr, conversion->chroma_size);

        uint8_t *dst = GuestMemory(
            conversion->dst[half], KERMIT_INPUT_MODE | KERMIT_OUTPUT_MODE, conversion->dst_size
        );

        if (luma == NULL || cb == NULL || cr == NULL || dst == NULL) {
            return 0;
        }

        const uint8_t *chroma_cb = cb, *chroma_cr = cr;

        for (uint32_t row = 0; row < conversion->rows; row++) {
            converter(
                dst + row * conversion->dst_pitch, luma + row * width, chroma_cb, chroma_cr, width
            );

            /* The chroma planes have a row for every two rows of luma */
            if ((row & 1) != 0) {
                chroma_cb += half_width;
                chroma_cr += half_width;
            }
        }

        Written(dst, conversion->dst_size);
    }

    return 1;
}

/* The pixel in the middle of a half of the destination, as the PSP's memory has it. */
static uint32_t MiddlePixel(const Conversion *conversion, int half) {
    const uint8_t *pixel = GuestOutput(conversion->dst[half]);

    if (pixel == NULL) {
        return 0;
    }

    pixel += (conversion->rows / 2) * conversion->dst_pitch
             + (conversion->width / 2) * conversion->pixel_size;

    return (conversion->pixel_size == sizeof(uint32_t)) ? *(const uint32_t *)pixel
                                                        : *(const uint16_t *)pixel;
}

/* sceMpegBaseCscVme: a picture, as RGB into the PSP's memory. */
static uint32_t ConvertPicture(uint32_t convert_addr) {
    const Mpeg4Convert *convert = GuestMemory(convert_addr, KERMIT_INPUT_MODE, sizeof(*convert));

    if (convert == NULL) {
        return ME_FAILED;
    }

    Conversion conversion;

    conversion.convert = convert;
    conversion.width = convert->mb_width * 16;
    conversion.rows = convert->mb_height * 8;
    conversion.luma_size = conversion.width * conversion.rows;
    conversion.chroma_size = conversion.luma_size / 4;
    conversion.pixel_size = PixelSize(convert->pixel_format);
    conversion.dst_pitch = convert->dst_pitch * conversion.pixel_size;
    conversion.dst_size = conversion.dst_pitch * conversion.rows;

    if (conversion.width == 0 || conversion.rows == 0 || conversion.width > 1024
        || conversion.rows > 512 || convert->dst_pitch < conversion.width
        || convert->dst[MPEG4_HALF_TOP] == 0) {
        return ME_FAILED;
    }

    /* A bottom half that is not named follows the top one */
    conversion.dst[MPEG4_HALF_TOP] = convert->dst[MPEG4_HALF_TOP];
    conversion.dst[MPEG4_HALF_BOTTOM] = convert->dst[MPEG4_HALF_BOTTOM]
                                            ? convert->dst[MPEG4_HALF_BOTTOM]
                                            : convert->dst[MPEG4_HALF_TOP] + conversion.dst_size;

    uint64_t start = TimeNow();
    int scaled = ConvertWithScaler(&conversion);

    if (!scaled && !ConvertHere(&conversion)) {
        if (g_errors++ < LOG_ERRORS) {
            LOG("convert: %ux%u from 0x%08X to 0x%08X\n", (unsigned)conversion.width,
                (unsigned)(2 * conversion.rows), (unsigned)convert->src[MPEG4_HALF_TOP].luma,
                (unsigned)conversion.dst[MPEG4_HALF_TOP]);
        }

        return ME_FAILED;
    }

    AddTime(&g_convert_time, start);
    g_scaled += scaled;

    if (Logged(g_conversions)) {
        LOG("conversion %u, %s: %ux%u from 0x%08X, format %u; pixels 0x%08X and 0x%08X\n",
            (unsigned)g_conversions, scaled ? "the scaler's" : "done here",
            (unsigned)conversion.width, (unsigned)(2 * conversion.rows),
            (unsigned)convert->src[MPEG4_HALF_TOP].luma, (unsigned)convert->pixel_format,
            (unsigned)MiddlePixel(&conversion, MPEG4_HALF_TOP),
            (unsigned)MiddlePixel(&conversion, MPEG4_HALF_BOTTOM));
    }

    g_conversions++;

    return 0;
}

static uint32_t PictureOperation(uint32_t operation, uint32_t addr) {
    switch (operation) {
        case MPEG4_PICTURE_COPY:
            return CopyPicture(addr);

        case MPEG4_PICTURE_CONVERT:
            return ConvertPicture(addr);
    }

    return ME_FAILED;
}

////////////////////////////////////////////////////////////////////////////////
// Requests
////////////////////////////////////////////////////////////////////////////////

int M4vdecServe(const SceKermitRequest *request, uint64_t *response) {
    if ((request->cmd & 0xFFFF) != KERMIT_CMD_ME_EXEC) {
        return 0;
    }

    uint32_t res;

    switch (ARG(0)) {
        case ME_MPEG4_MEMORY_SIZE:
            res = MPEG4_MEMORY_SIZE;
            break;

        case ME_MPEG4_WORK_SIZE:
            res = MPEG4_WORK_SIZE;
            break;

        case ME_MPEG4_VERSION:
            res = MPEG4_VERSION;
            break;

        case ME_MPEG4_INIT:
            res = Init(ARG(1));
            break;

        case ME_MPEG4_DECODE:
            res = Decode(ARG(2));
            break;

        case ME_MPEG4_STOP:
            res = Stop();
            break;

        case ME_MPEG4_DELETE:
            DeleteDecoder();
            res = 0;
            break;

        case ME_MPEG4_SCAN_HEADER:
            res = ME_FAILED;
            break;

        case ME_MPEG4_PICTURE:
            res = PictureOperation(ARG(1), ARG(2));
            break;

        default:
            return 0;
    }

    *response = res;

    return 1;
}

void M4vdecTerm(void) {
    DeleteDecoder();
}
