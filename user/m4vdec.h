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

#ifndef __M4VDEC_H__
#define __M4VDEC_H__

#include "main.h"

/* The decoder library next to the AVC one, and what its functions are given */
#define VIDEODEC_TYPE_MPEG4 (SCE_VIDEODEC_TYPE_HW_AVCDEC + 1)

#define M4VDEC_ERROR_ES_FULL ((int)0x8062090A)

/* An access unit that says nothing of when it is to be shown */
#define NO_TIMESTAMP 0xFFFFFFFF

/* The Media Engine request that carries a command, and what a failed one returns */
#define KERMIT_CMD_ME_EXEC 0xC60
#define ME_FAILED ((uint32_t)-1)

/* The largest access unit taken, and the largest stream header kept */
#define MAX_ES_SIZE 0x40000
#define MAX_HEADER_SIZE 0x100

/* Start codes: 00 00 01 and one of these */
#define START_CODE_LAYER 0x20      /* video object layer, 0x20 to 0x2F */
#define START_CODE_LAYER_MASK 0xF0
#define START_CODE_PICTURE 0xB6      /* video object plane */

/* The frame the decoder writes: luma rows of this pitch, then the chroma planes */
#define OUT_PITCH 480
#define OUT_SIZE (OUT_PITCH * MPEG4_MAX_HEIGHT * 3 / 2)

/* Continuous memory comes in whole MiB, video memory in quarters, any other in pages */
#define CDRAM_ALIGN 0x40000
#define PHYCONT_ALIGN 0x100000
#define PAGE_SIZE 0x1000

/* What the codec engine lines the library's memory up to */
#define CONTEXT_ALIGN 0x40000

/* pixelType of a frame: its planes are named one by one, its options count */
#define FRAME_SEPARATE_PLANES 0x40000
#define FRAME_OPTIONS 0x80000000

/* The colour conversion of the scaler: ITU-R BT.601, video range */
#define CSC_ITU601 1

/*
 * The alpha of a converted pixel.  The PSP's converter leaves it clear, and
 * so does ScePspemu for AVC pictures, which the XMB shows the same way.
 */
#define CSC_ALPHA 0

/* What the scaler takes: sizes from this up, rows of whole chroma words, lined up planes */
#define SCALER_MIN_SIZE 64
#define SCALER_PITCH_ALIGN 32
#define SCALER_PLANE_ALIGN 16

/* What ScePspemu's cached view of the PSP's memory is asked for in multiples of */
#define CACHE_LINE 64

/*
 * After the pictures the PSP is told of comes the one it had copied, as the
 * scaler is given it: all of the luma, then each chroma plane, here.
 */
#define COPIED_PICTURE MPEG4_PICTURES
#define COPIED_CB 0x28000
#define COPIED_CR 0x34000
#define PICTURE_MEMORY ((MPEG4_PICTURES + 1) * MPEG4_PICTURE_SIZE)

/* A picture is sampled every so many rows and columns, to tell it from none */
#define SAMPLE_STEP 16

/* What a stream that says nothing of its size is taken to be */
#define DEFAULT_WIDTH 320
#define DEFAULT_HEIGHT 240

#define BLACK_LUMA 16
#define BLACK_CHROMA 128

/* Decodes, and failures of a kind, that go into the log */
#define LOG_FRAMES 4
#define LOG_LAST 1024
#define LOG_ERRORS 8

#define ARG(n) ((uint32_t)request->args[n])

#define LOG(fmt, ...) debugPrintf("[MPEG4]: " fmt, ##__VA_ARGS__)

/*
 * A row of pixels, two to each chroma sample.  One for every format, so the
 * format is settled once for the row and not for each pixel.
 */
#define CONVERT_ROW(name, type, pack)                                                            \
    static void name(                                                                            \
        type *dst, const uint8_t *luma, const uint8_t *cb, const uint8_t *cr, uint32_t width     \
    ) {                                                                                          \
        for (uint32_t x = 0; x < width; x += 2) {                                                \
            int u = cb[x / 2] - 128, v = cr[x / 2] - 128;                                        \
                                                                                                 \
            int red = CR_TO_RED * v + ROUNDING,                                                  \
                green = -CB_TO_GREEN * u - CR_TO_GREEN * v + ROUNDING,                           \
                blue = CB_TO_BLUE * u + ROUNDING;                                                \
                                                                                                 \
            int first = LUMA_GAIN * (luma[x] - 16), second = LUMA_GAIN * (luma[x + 1] - 16);     \
                                                                                                 \
            dst[x] = pack(Clamp(first + red), Clamp(first + green), Clamp(first + blue));        \
            dst[x + 1] = pack(Clamp(second + red), Clamp(second + green), Clamp(second + blue)); \
        }                                                                                        \
    }

typedef struct {
    uint32_t horizontal;
    uint32_t vertical;
    uint32_t max_es_size;
} M4vdecQuery;

typedef struct {
    uint32_t vop_time_increment_resolution;
    uint8_t fixed_vop_rate;
    uint8_t aspect_ratio_info;
    uint16_t par_width;
    uint16_t par_height;
    uint8_t colour_primaries;
    uint8_t transfer_characteristics;
    uint8_t matrix_coefficients;
    uint8_t video_range;
    uint8_t flags;
    uint8_t padding;
    SceVideodecTimeStamp pts;
} M4vdecInfo;

typedef struct {
    uint32_t size;
    SceAvcdecFrame frame;
    M4vdecInfo info;
} M4vdecPicture;

typedef struct {
    uint32_t outputs;
    uint32_t count;
    M4vdecPicture **pictures;
} M4vdecPictures;

/* What a library is set up for.  The kernel reads all of it. */
typedef union {
    uint8_t reserved[32];
    SceVideodecQueryInitInfoHwAvcdec decoder;
} LibraryInfo;

/* Where a library is set up: in memory of the codec engine, if any is named */
typedef struct {
    void *memory;
    uint32_t memory_size;
    SceUID memory_block;
    uint32_t context;
    uint32_t context_size;
} LibraryCtrl;

/* A picture for the scaler: a frame, and its planes if they are apart */
typedef struct {
    uint32_t size;
    SceAvcdecFrame frame;
    void *planes[3];
    uint32_t reserved[3];
    SceAvcdecInfo info;
} ScalerPicture;

_Static_assert(sizeof(M4vdecPicture) == 92, "M4vdecPicture");
_Static_assert(sizeof(M4vdecPictures) == 12, "M4vdecPictures");
_Static_assert(sizeof(LibraryCtrl) == 20, "LibraryCtrl");
_Static_assert(sizeof(ScalerPicture) == 124, "ScalerPicture");

/*
 * SceVideodecUser and SceCodecEngineUser have these, the SDK's headers do
 * not.  The library of this decoder is only set up by the internal calls:
 * sceVideodecInitLibrary takes the AVC decoder's type and no other.
 */
int sceVideodecQueryMemSizeInternal(uint32_t type, const LibraryInfo *info, uint32_t *size);
int sceVideodecInitLibraryInternal(uint32_t type, const LibraryInfo *info);
int sceVideodecInitLibraryWithUnmapMemInternal(
    uint32_t type, LibraryCtrl *ctrl, const LibraryInfo *info
);

SceUID sceCodecEngineOpenUnmapMemBlock(void *base, uint32_t size);
int sceCodecEngineCloseUnmapMemBlock(SceUID block);
uint32_t
sceCodecEngineAllocMemoryFromUnmapMemBlock(SceUID block, uint32_t size, uint32_t alignment);
int sceCodecEngineFreeMemoryFromUnmapMemBlock(SceUID block, uint32_t address);

int sceAvcdecCscInternal(ScalerPicture *dst, const ScalerPicture *src);

int sceM4vdecDecodeFlush(SceAvcdecCtrl *ctrl);
int sceM4vdecQueryDecoderMemSize(uint32_t type, const M4vdecQuery *query, SceSize *frame_size);
int sceM4vdecCreateDecoder(uint32_t type, SceAvcdecCtrl *ctrl, const M4vdecQuery *query);
int sceM4vdecDeleteDecoder(SceAvcdecCtrl *ctrl);
int sceM4vdecDecode(SceAvcdecCtrl *ctrl, const SceAvcdecAu *au, M4vdecPictures *pictures);
int sceM4vdecDecodeStop(SceAvcdecCtrl *ctrl, M4vdecPictures *pictures);

/* A stretch of work, timed */
typedef struct {
    uint32_t count;
    uint64_t time;
} Timing;

/* The picture the PSP had copied: where it keeps each half, and how much of it */
typedef struct {
    uint32_t halves;
    uint32_t luma_size;
    uint32_t chroma_size;
    Mpeg4Planes planes[MPEG4_HALVES];
} Copied;

typedef struct {
    const uint8_t *data;
    uint32_t size;
    uint32_t pos;         /* in bits */
} Bits;

/* How the PSP is told a picture of some size lies in memory */
typedef struct {
    uint32_t luma_pitch;
    uint32_t rows;              /* of luma */
    uint32_t cb;                /* offsets of the chroma planes */
    uint32_t cr;
} Layout;

/* What a conversion is of, and into */
typedef struct {
    const Mpeg4Convert *convert;
    uint32_t width;          /* of the planes, in pixels */
    uint32_t rows;           /* of a half */
    uint32_t luma_size;      /* of a half's planes */
    uint32_t chroma_size;
    uint32_t pixel_size;
    uint32_t dst_pitch;      /* in bytes */
    uint32_t dst_size;       /* of a half */
    uint32_t dst[MPEG4_HALVES];
} Conversion;

#endif /* __M4VDEC_H__ */
