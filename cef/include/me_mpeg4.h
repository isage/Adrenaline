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

#ifndef __ME_MPEG4_H__
#define __ME_MPEG4_H__

/*
 * The Media Engine's MPEG-4 Part 2 decoder ("VME"), as the PSP talks to it.
 *
 * ePSP still sends its commands, but ScePspemu answers every one of them
 * with a fatal error: the Vita host has no decoder for them.  The Vita user
 * plugin answers them instead, with the Vita's own MPEG-4 decoder.
 *
 * Shared by systemctrl (PSP side) and the Vita user plugin.
 */

#include <stdint.h>

/* Media Engine commands of the decoder, as sceMeVideo sends them */
enum {
    ME_MPEG4_DECODE = 0x20,   /* handle, detail, work memory, its size */
    ME_MPEG4_STOP = 0x21,   /* handle, -1 */
    ME_MPEG4_DELETE = 0x22,   /* handle */
    ME_MPEG4_WORK_SIZE = 0x23,   /* width, height, pixels: size of the work memory */
    ME_MPEG4_MEMORY_SIZE = 0x24,   /* size of the decoder's own memory */
    ME_MPEG4_INIT = 0x25,   /* where the handle goes, memory, its size, 0 */
    ME_MPEG4_SCAN_HEADER = 0x26,   /* handle, detail */
    ME_MPEG4_VERSION = 0x27,   /* the decoder's version */

    /* Not a command of the Media Engine: a picture operation, see below */
    ME_MPEG4_PICTURE = 0x28,   /* operation, its arguments */
};

/*
 * The detail buffer of a decode, 0x100 bytes of 32 bit words.  The access
 * unit goes in, the picture comes out as three planes with their pitches:
 * all of the luma, then the two chroma planes.
 */
enum {
    MPEG4_DETAIL_ES = 0,
    MPEG4_DETAIL_ES_SIZE = 1,
    MPEG4_DETAIL_PICTURE = 11,   /* a picture was decoded */
    MPEG4_DETAIL_WIDTH = 12,
    MPEG4_DETAIL_HEIGHT = 13,
    MPEG4_DETAIL_LUMA = 21,
    MPEG4_DETAIL_CB = 22,
    MPEG4_DETAIL_CR = 23,
    MPEG4_DETAIL_LUMA_PITCH = 24,
    MPEG4_DETAIL_CB_PITCH = 25,
    MPEG4_DETAIL_CR_PITCH = 26,

    MPEG4_DETAIL_WORDS = 64,
};

/*
 * Where the planes of a decoded picture are said to be.  The Media Engine
 * keeps it in memory of its own, which the PSP's CPU cannot read: the PSP
 * only hands these addresses on, to the copy and to the colour conversion.
 *
 * Two pictures take turns, so the one before the last stays whole while
 * the player still shows it.
 */
#define MPEG4_PICTURE_ADDRESS 0x00100000
#define MPEG4_PICTURE_SIZE 0x00040000
#define MPEG4_PICTURES 2

/* What the PSP is asked to reserve for the decoder, which nothing is kept in */
#define MPEG4_MEMORY_SIZE 0x400
#define MPEG4_WORK_SIZE 0x400

#define MPEG4_VERSION 0x01000000

/* The largest picture the XMB plays */
#define MPEG4_MAX_WIDTH 480
#define MPEG4_MAX_HEIGHT 272

/*
 * Picture operations.  The PSP copies a decoded picture to memory of its own
 * (sceMpegBaseYCrCbCopyVme) and converts it to RGB (sceMpegBaseCscVme) by
 * DMA, from wherever its planes are.  The host's DMA emulation has no way to
 * the picture, so both are asked for here, with the address of one of these.
 *
 * A picture is handled as two halves, top and bottom: each has its own
 * planes, and its own destination.
 */
enum {
    MPEG4_PICTURE_COPY,
    MPEG4_PICTURE_CONVERT,
};

enum {
    MPEG4_HALF_TOP,
    MPEG4_HALF_BOTTOM,
    MPEG4_HALVES,
};

typedef struct {
    uint32_t luma;
    uint32_t cb;
    uint32_t cr;
} Mpeg4Planes;

typedef struct {
    uint32_t halves;                 /* bit 0: top, bit 1: bottom */
    uint32_t luma_size;              /* bytes of a half's luma */
    uint32_t chroma_size;            /* bytes of each of a half's chroma planes */
    Mpeg4Planes dst[MPEG4_HALVES];
    Mpeg4Planes src[MPEG4_HALVES];
} Mpeg4Copy;

/* Pixel formats of the colour conversion, as sceMpegbase numbers them */
enum {
    MPEG4_PIXEL_8888,
    MPEG4_PIXEL_565,
    MPEG4_PIXEL_5551,
    MPEG4_PIXEL_4444,
};

typedef struct {
    uint32_t dst[MPEG4_HALVES];      /* 0 for the bottom: it follows the top */
    uint32_t dst_pitch;              /* in pixels */
    uint32_t pixel_format;
    uint32_t mb_width;               /* of the planes, in macroblocks */
    uint32_t mb_height;
    Mpeg4Planes src[MPEG4_HALVES];
} Mpeg4Convert;

/*
 * A row of luma is as long as the picture is wide and 32 bytes more (48 for
 * the widths sceMpegBaseYCrCbCopyVme rounds up), which repeat its last pixel.
 */
static inline uint32_t Mpeg4LumaPitch(uint32_t width) {
    return width + (((width & 0x7F) == 0x50) ? 48 : 32);
}

#endif /* __ME_MPEG4_H__ */
