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

#ifndef __AVC_ACCESS_UNIT_H__
#define __AVC_ACCESS_UNIT_H__

/*
 * What an H.264 access unit holds: a whole frame, or one field of a frame.
 *
 * Interlaced streams (UMD Video) code most pictures as two fields, each in an
 * access unit of its own.  The PSP's Media Engine takes them one at a time;
 * the Vita decoder that stands in for it must be given both together.
 *
 * Shared by systemctrl (PSP side) and the Vita user plugin, so both tell the
 * first field of a frame from the second the same way.
 */

#include <stdint.h>

enum {
    AVC_AU_UNKNOWN,         /* no slice found, or no SPS seen yet */
    AVC_AU_FRAME,
    AVC_AU_FIRST_FIELD,
    AVC_AU_SECOND_FIELD,
};

#define AVC_NAL_SLICE 1
#define AVC_NAL_IDR_SLICE 5
#define AVC_NAL_SPS 7

typedef struct {
    /* From the last SPS */
    int sps_valid;
    uint32_t width;
    uint32_t height;
    int frame_num_bits;
    int frame_mbs_only;
    uint32_t num_units_in_tick;     /* 0 when the stream does not say */
    uint32_t time_scale;

    /* The field still waiting for its other half */
    int first_pending;
    int first_bottom;
    uint32_t first_frame_num;
} AvcStream;

/* Reads a NAL unit bit by bit, skipping its emulation prevention bytes. */
typedef struct {
    const uint8_t *data;
    uint32_t size;
    uint32_t pos;
    uint32_t bit;
    uint32_t zeros;
    int overrun;
} AvcBits;

static inline uint32_t AvcReadBit(AvcBits *br) {
    if (br->bit == 0 && br->zeros >= 2 && br->pos < br->size && br->data[br->pos] == 3) {
        br->pos++;
        br->zeros = 0;
    }

    if (br->pos >= br->size) {
        br->overrun = 1;
        return 0;
    }

    uint8_t byte = br->data[br->pos];
    uint32_t value = (byte >> (7 - br->bit)) & 1;

    if (++br->bit == 8) {
        br->zeros = (byte == 0) ? br->zeros + 1 : 0;
        br->bit = 0;
        br->pos++;
    }

    return value;
}

static inline uint32_t AvcReadBits(AvcBits *br, int n) {
    uint32_t value = 0;

    while (n-- > 0) {
        value = (value << 1) | AvcReadBit(br);
    }

    return value;
}

static inline uint32_t AvcReadUe(AvcBits *br) {
    int zeros = 0;

    while (AvcReadBit(br) == 0 && zeros < 32 && !br->overrun) {
        zeros++;
    }

    return ((1u << zeros) - 1) + AvcReadBits(br, zeros);
}

static inline int32_t AvcReadSe(AvcBits *br) {
    uint32_t value = AvcReadUe(br);

    return (value & 1) ? (int32_t)((value + 1) >> 1) : -(int32_t)(value >> 1);
}

static inline void AvcSkipScalingList(AvcBits *br, int size) {
    int32_t last = 8, next = 8;

    for (int i = 0; i < size; i++) {
        if (next != 0) {
            next = (last + AvcReadSe(br) + 256) % 256;
        }
        last = (next == 0) ? last : next;
    }
}

static inline int AvcIsHighProfile(uint32_t profile) {
    return profile == 100 || profile == 110 || profile == 122 || profile == 244 || profile == 44
           || profile == 83 || profile == 86 || profile == 118 || profile == 128 || profile == 138
           || profile == 139 || profile == 134;
}

/* The clock of the stream, from the VUI that ends an SPS. */
static inline void AvcParseVuiTiming(AvcStream *stream, AvcBits *br) {
    if (AvcReadBit(br)) {               /* aspect_ratio_info_present */
        if (AvcReadBits(br, 8) == 255) {
            AvcReadBits(br, 32);        /* sar_width, sar_height */
        }
    }

    if (AvcReadBit(br)) {               /* overscan_info_present */
        AvcReadBit(br);
    }

    if (AvcReadBit(br)) {               /* video_signal_type_present */
        AvcReadBits(br, 4);             /* video_format, video_full_range */

        if (AvcReadBit(br)) {           /* colour_description_present */
            AvcReadBits(br, 24);
        }
    }

    if (AvcReadBit(br)) {               /* chroma_loc_info_present */
        AvcReadUe(br);
        AvcReadUe(br);
    }

    if (!AvcReadBit(br)) {              /* timing_info_present */
        return;
    }

    uint32_t num_units_in_tick = AvcReadBits(br, 32), time_scale = AvcReadBits(br, 32);

    if (!br->overrun) {
        stream->num_units_in_tick = num_units_in_tick;
        stream->time_scale = time_scale;
    }
}

/* nal points at the NAL header byte.  Returns 0 when the SPS was understood. */
static inline int AvcParseSps(AvcStream *stream, const uint8_t *nal, uint32_t size) {
    AvcBits br = {nal + 1, size - 1, 0, 0, 0, 0};

    uint32_t profile = AvcReadBits(&br, 8);

    AvcReadBits(&br, 16);               /* constraint flags, level */
    AvcReadUe(&br);                     /* seq_parameter_set_id */

    if (AvcIsHighProfile(profile)) {
        uint32_t chroma_format = AvcReadUe(&br);

        if (chroma_format == 3) {
            AvcReadBit(&br);            /* separate_colour_plane */
        }

        AvcReadUe(&br);                 /* bit_depth_luma_minus8 */
        AvcReadUe(&br);                 /* bit_depth_chroma_minus8 */
        AvcReadBit(&br);                /* qpprime_y_zero_transform_bypass */

        if (AvcReadBit(&br)) {          /* seq_scaling_matrix_present */
            int lists = (chroma_format == 3) ? 12 : 8;

            for (int i = 0; i < lists; i++) {
                if (AvcReadBit(&br)) {
                    AvcSkipScalingList(&br, (i < 6) ? 16 : 64);
                }
            }
        }
    }

    uint32_t frame_num_bits = AvcReadUe(&br) + 4, poc_type = AvcReadUe(&br);

    if (poc_type == 0) {
        AvcReadUe(&br);                 /* log2_max_pic_order_cnt_lsb_minus4 */
    } else if (poc_type == 1) {
        AvcReadBit(&br);                /* delta_pic_order_always_zero */
        AvcReadSe(&br);                 /* offset_for_non_ref_pic */
        AvcReadSe(&br);                 /* offset_for_top_to_bottom_field */

        uint32_t cycle = AvcReadUe(&br);

        for (uint32_t i = 0; i < cycle && i < 256; i++) {
            AvcReadSe(&br);
        }
    }

    AvcReadUe(&br);                     /* max_num_ref_frames */
    AvcReadBit(&br);                    /* gaps_in_frame_num_value_allowed */

    uint32_t mb_width = AvcReadUe(&br) + 1, map_height = AvcReadUe(&br) + 1,
             frame_mbs_only = AvcReadBit(&br);

    if (br.overrun || frame_num_bits > 16) {
        return -1;
    }

    stream->sps_valid = 1;
    stream->width = mb_width * 16;
    stream->height = map_height * (2 - frame_mbs_only) * 16;
    stream->frame_num_bits = (int)frame_num_bits;
    stream->frame_mbs_only = (int)frame_mbs_only;

    stream->num_units_in_tick = 0;
    stream->time_scale = 0;

    if (!frame_mbs_only) {
        AvcReadBit(&br);                /* mb_adaptive_frame_field */
    }

    AvcReadBit(&br);                    /* direct_8x8_inference */

    if (AvcReadBit(&br)) {              /* frame_cropping */
        for (int i = 0; i < 4; i++) {
            AvcReadUe(&br);
        }
    }

    if (AvcReadBit(&br) && !br.overrun) {
        AvcParseVuiTiming(stream, &br);
    }

    return 0;
}

/* Forget the field waiting for its other half (decoder stopped or reset). */
static inline void AvcResetPairing(AvcStream *stream) {
    stream->first_pending = 0;
}

/*
 * Tells what the picture of an Annex B access unit is, from its first slice
 * header, and keeps track of field pairs.  Takes in any SPS on the way.
 */
static inline int AvcClassifyAccessUnit(AvcStream *stream, const uint8_t *es, uint32_t size) {
    for (uint32_t i = 0; i + 4 < size; i++) {
        if (es[i] != 0 || es[i + 1] != 0 || es[i + 2] != 1) {
            continue;
        }

        const uint8_t *nal = &es[i + 3];
        uint32_t nal_size = size - (i + 3), type = nal[0] & 0x1F;

        if (type == AVC_NAL_SPS) {
            AvcParseSps(stream, nal, nal_size);
            continue;
        }

        if (type != AVC_NAL_SLICE && type != AVC_NAL_IDR_SLICE) {
            continue;
        }

        if (!stream->sps_valid) {
            return AVC_AU_UNKNOWN;
        }

        AvcBits br = {nal + 1, nal_size - 1, 0, 0, 0, 0};

        AvcReadUe(&br);                 /* first_mb_in_slice */
        AvcReadUe(&br);                 /* slice_type */
        AvcReadUe(&br);                 /* pic_parameter_set_id */

        uint32_t frame_num = AvcReadBits(&br, stream->frame_num_bits),
                 field = stream->frame_mbs_only ? 0 : AvcReadBit(&br),
                 bottom = field ? AvcReadBit(&br) : 0;

        if (br.overrun) {
            return AVC_AU_UNKNOWN;
        }

        if (!field) {
            stream->first_pending = 0;
            return AVC_AU_FRAME;
        }

        if (stream->first_pending && type != AVC_NAL_IDR_SLICE
            && frame_num == stream->first_frame_num && (int)bottom != stream->first_bottom) {
            stream->first_pending = 0;
            return AVC_AU_SECOND_FIELD;
        }

        stream->first_pending = 1;
        stream->first_bottom = (int)bottom;
        stream->first_frame_num = frame_num;

        return AVC_AU_FIRST_FIELD;
    }

    return AVC_AU_UNKNOWN;
}

#endif /* __AVC_ACCESS_UNIT_H__ */
