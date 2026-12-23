#ifndef __ME_VIDEO__
#define __ME_VIDEO__

#define ME_WRAPPER_MODULE "sceMeCodecWrapper"
#define ME_VIDEO_LIBRARY "sceMeVideo_driver"

#define NID_ME_VIDEO_OPEN 0xC441994C
#define NID_ME_VIDEO_INIT 0xE8CD3C75
#define NID_ME_VIDEO_DECODE 0x8768915D
#define NID_ME_VIDEO_STOP 0x4D78330C
#define NID_ME_VIDEO_CMD 0x6D68B223

#define ME_INFO_VERSION 0x05100601

#define ME_CODEC_AVC 0

#define ME_CMD_SET_MEMORY 1
#define ME_CMD_GET_SEI 5
#define ME_CMD_GET_CROP 6

#define ME_AVC_SEI_SIZE 0xA4

/* The ME's own memory, at the bottom of the address space */
#define ME_MEMORY_SIZE 0x400000

/* info[13]: what a decode is asked to fill in besides the picture */
#define ME_DECODE_WITH_SEI 0x80000000
#define ME_DECODE_WITH_CROP 0x40000000

/* sceMeVideo return codes, as avcodec maps them */
#define ME_RET_INVALID (-1)
#define ME_RET_ERROR (-3)

/* AVC error codes the ME reports through info[2] */
#define ME_AVC_ERR_NO_MEM (-5)

#define ALIGN_1K(x) (((x) + 0x3FF) & ~0x3FF)

/*
 * workArea layout (u32 words) shared by avcodec and the ME:
 *
 *   [0]  version          [2]  ME error code    [3]  decoder handle
 *   [4]  detail buffer    [11] picture records  [12] stream record
 *   [13] decode flags     [14] picture SEI      [15] picture records, count
 *   [16] width            [17] height           [18] reference frames
 *   [19] allow eDRAM      [20] SEI buffer       [21] crop buffer
 *
 * The detail buffer is filled by every decode:
 *   [2] frame width  [3] frame height  [4..7] crop left, right, top, bottom
 *   [8] pictures output
 *
 * So is a record of 11 words for each picture output:
 *   [0..7] planes    [8] first picture of the stream
 *   [9], [10] SEI of its first and second field, inside the picture SEI
 *             buffer: 0x148 bytes a picture, the second record at 0xA4
 *
 * The stream record holds what the SPS says:
 *   [8] num_units_in_tick  [9] time_scale
 */
enum {
    INFO_VERSION = 0,
    INFO_ERROR = 2,
    INFO_DETAIL = 4,
    INFO_ES = 9,
    INFO_ES_SIZE = 10,
    INFO_RECORDS = 11,
    INFO_STREAM = 12,
    INFO_FLAGS = 13,
    INFO_PICTURE_SEI = 14,
    INFO_RECORD_COUNT = 15,
    INFO_WIDTH = 16,
    INFO_HEIGHT = 17,
    INFO_REFS = 18,
    INFO_EDRAM = 19,
    INFO_SEI = 20,
    INFO_CROP = 21,
};

enum {
    DETAIL_CROP_LEFT = 4,
    DETAIL_PICTURES = 8,
};

enum {
    RECORD_FIRST_PICTURE = 8,
    RECORD_SEI = 9,
    RECORD_SEI_SECOND = 10,
    RECORD_WORDS = 11,
};

enum {
    STREAM_UNITS_IN_TICK = 8,
    STREAM_TIME_SCALE = 9,
};

#define MAX_RECORDS 4
#define PICTURE_SEI_SIZE 0x148

typedef int (*MeVideoFn)(int codec, u32 *info);
typedef int (*MeVideoCmdFn)(int codec, int cmd, u32 *info);

#define ME_AUDIO_LIBRARY "sceMeAudio_driver"

#define NID_ME_AUDIO_MEMSIZE 0x81956A0B
#define NID_ME_AUDIO_INIT 0x6AD33F60
#define NID_ME_AUDIO_INIT2 0xB57F033A
#define NID_ME_AUDIO_DECODE 0x9A9E21EE
#define NID_ME_AUDIO_CMD 0xC300D466

#define ME_CODEC_AT3PLUS 0x1000

/* The words of an audio codec block */
#define AUDIO_INFO_ERROR 2
#define AUDIO_INFO_WORK 3
#define AUDIO_INFO_ES 6
#define AUDIO_INFO_ES_USED 7
#define AUDIO_INFO_PCM 8
#define AUDIO_INFO_PCM_SIZE 9
#define AUDIO_INFO_HEADER 10
#define AUDIO_INFO_VSH_MODE 14

typedef int (*MeAudioFn)(u32 codec, u32 *info);
typedef int (*MeAudioCmdFn)(u32 codec, u32 cmd, u32 *info);

#endif
