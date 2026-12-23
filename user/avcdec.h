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

#ifndef __AVCDEC_H__
#define __AVCDEC_H__

#include <psp2/videodec.h>

#define LIB_SCE_VIDEODEC_USER 0x163C3727

#define NID_VIDEODEC_INIT_LIBRARY 0xF1AF65A3
#define NID_AVCDEC_QUERY_MEM_SIZE 0x97E95EDB
#define NID_AVCDEC_CREATE_DECODER 0xE82BB69B
#define NID_AVCDEC_DECODE 0xD6190A06
#define NID_AVCDEC_DECODE_STOP 0x9648D853
#define NID_AVCDEC_DECODE_FLUSH 0x25F31020
#define NID_AVCDEC_DECODE_AU_INT 0x2385A82B
#define NID_AVCDEC_GET_PICTURE_INT 0x63237A8F
#define NID_AVCDEC_SET_INTERLACED 0x2DD70FC8
#define NID_VIDEODEC_SET_CONFIG_INT 0x4A9CB138

/*
 * The kernel numbers the decoders of the VIP from 1 and those of its
 * software decoder (SCE_VIDEODEC_TYPE_SW_AVCDEC) from 256.
 */
#define DECODER_HANDLE_SOFTWARE 256

/* sceVideodecSetConfigInternal: which VIP firmware decodes for the process */
#define VIDEODEC_CONFIG_FIRMWARE_1 1
#define VIDEODEC_CONFIG_FIRMWARE_2 2
#define NID_AVCDEC_CSC_INT 0xC300BF46

/* SceAvcdecInfo.ctType */
#define CT_TYPE_ENABLE_CT_TYPE 0x40
#define CT_TYPE_FIELD_PAIR 0x20
#define CT_TYPE_TOP_FIELD_FIRST 0x10
#define CT_TYPE_CT_TYPE_FIELD 0x03

/* SceAvcdecFrame.pixelType: the format, and that the planes are given one by one */
#define PIXEL_FORMAT_MASK 0xFF
#define PIXEL_SEPARATE_PLANES 0x40000
#define PIXEL_KEEP_SIZE 0x80000

/* Widest picture a conversion writes */
#define CSC_MAX_PITCH 2032

/* What an access unit returns to have ScePspemu not wait for its picture */
#define AU_PICTURE_LATER 1

/* Pictures a drain is asked for at most */
#define DRAIN_LIMIT 8

/* First strips of a texture remembered, a power of two */
#define STRIP_HEADS 8

/* How the decoder's CSC splits a field picture (its first field) */
#define FIELD_MODE_TOP_FIRST 2
#define FIELD_MODE_BOTTOM_FIRST 3

/* Output pictures per call ScePspemu asks for (it asks for one) */
#define MAX_OUTPUT_PICTURES 4

/* Pictures described in the record of events */
#define LOG_LIMIT 16

/* Failed access units logged */
#define ERROR_LIMIT 8

/* Largest picture the PSP ME accepts (sceMpegCreate mode 6) */
#define AVC_MAX_WIDTH 720
#define AVC_MAX_HEIGHT 576

/* What ScePspemu was written for */
#define PSPEMU_WIDTH 480
#define PSPEMU_HEIGHT 272

/* ScePspemuAvcYuvFrameBuf */
#define PSPEMU_YUV_BUF_SIZE 0x100000

/* Cached copy of a field picture while it is woven: 720x576 NV12, 4 KiB aligned */
#define WEAVE_BUF_SIZE 0xA0000

/* The two field access units of a frame, joined */
#define PAIR_BUF_SIZE 0x100000

/* The decoder wants its frame memory on a 1 MiB boundary */
#define FRAME_MEM_ALIGN 0x100000

/* Where every server thread of ScePspemu fetches the PSP's next request */
#define LIB_SCE_COMPAT 0x0F35909D
#define NID_WAIT_REQUEST 0x8176C238

/* The second Media Engine channel, which some titles are given */
#define KERMIT_MODE_ME_2 8

/* Kermit commands of the DMAC+ emulation */
#define DMACPLUS_CMD_COPY 1385
#define DMACPLUS_CMD_SET_CROP 1386
#define DMACPLUS_CMD_CSC 1387
#define DMACPLUS_CMD_LLI 1388

/* Media Engine commands that leave the picture in eDRAM alone: the decoder's own, and sound */
#define ME_CMD_AVC_LAST 6
#define ME_CMD_AVC_TIMESTAMPS 11
#define ME_CMD_AUDIO_FIRST 0x60
#define ME_CMD_AUDIO_LAST 0x12F

/* ME eDRAM as the DMAC+ emulation addresses it: offsets below its size */
#define EDRAM_SIZE 0x200000

/* Links of a DMAC+ chain followed at most */
#define CHAIN_LIMIT 256

/* Narrowest conversion ScePspemu leaves to the hardware */
#define HARDWARE_CSC_WIDTH 64

/*
 * ScePspemu's conversion routine begins by loading the address of its wait
 * into r4 (movw, movt), here.  The code up to it is the same in every
 * firmware Adrenaline supports; where the wait lies in memory is not.
 */
#define OFFSET_CSC_DELAY_LOAD 0xF8B0

#define THUMB_MOVW 0xF240
#define THUMB_MOVT 0xF2C0

/* A conversion out of eDRAM that has to be made from the copy there */
#define NOT_FROM_DECODER 1

enum {
    HOOK_INIT_LIBRARY,
    HOOK_QUERY_MEM_SIZE,
    HOOK_CREATE_DECODER,
    HOOK_DECODE,
    HOOK_DECODE_STOP,
    HOOK_DECODE_FLUSH,
    HOOK_DECODE_AU,
    HOOK_GET_PICTURE,
    HOOK_CSC,
    HOOK_WAIT_REQUEST,
    HOOK_COUNT,
};

/*
 * SceAvcdecPictureInternal, which sceAvcdecCscInternal takes: a picture
 * whose planes may be given one by one.
 */
typedef struct {
    uint32_t size;
    SceAvcdecFrame frame;
    void *plane[3];
    uint32_t reserved[3];
    SceAvcdecInfo info;
} CscPicture;

/* A field picture as the decoder outputs it: two NV12 pictures of half the height */
typedef struct {
    uint8_t *first;             /* NULL when the picture output last is a frame */
    uint8_t *second;
    uint32_t pitch;
    uint32_t width;
    uint32_t height;            /* of the frame */
    int top_first;
} FieldPicture;

/* One link of a DMAC+ transfer */
typedef struct {
    uint32_t src;
    uint32_t dst;
    uint32_t next;
    uint32_t attr;
} DmacLink;

/* A strip of a decoded frame, converted to RGB into part of a texture */
typedef struct {
    const uint8_t *luma;
    const uint8_t *chroma;
    uint8_t *dst;
    uint32_t width;
    uint32_t height;
    uint32_t src_pitch;
    uint32_t dst_pitch;
    uint32_t dst_type;
    uint32_t run;         /* width of it and the strips that followed on its right */
} Strip;

/* The strips of one texture, as they come */
typedef struct {
    Strip *head;              /* the first of them, NULL when none */
    uint32_t reach;             /* how far right of it has been converted */
    uint32_t last_offset;       /* where the latest began */
    int widened;           /* the first was converted wider than asked */
    int followed;          /* and a strip came that it had covered */
} TextureStrips;

/* How long the calls of one kind took, in microseconds */
typedef struct {
    uint32_t calls;
    uint32_t total;
    uint32_t longest;
} CallTime;

/* What playing the stream cost, since the decoder was last reset */
typedef struct {
    uint32_t first_unit;        /* when the first and the latest access unit came */
    uint32_t last_unit;
    uint32_t pictures;
    uint32_t spared;            /* strip conversions another one had already done */
    uint32_t put_off;           /* copies into eDRAM that were put off */
    uint32_t made_late;         /* and those of them made after all */
    CallTime decode;
    CallTime output;
    CallTime weave;
    CallTime convert;
} StreamCost;

#endif
