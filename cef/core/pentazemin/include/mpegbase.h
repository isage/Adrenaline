#ifndef __MPEGBASE__
#define __MPEGBASE__

#define MPEGBASE_LIBRARY "sceMpegbase"
#define DMACPLUS_MODULE "sceLowIO_Driver"
#define DMACPLUS_LIBRARY "sceDmacplus_driver"
#define KERMIT_MEM_LIBRARY "sceKermitMemory_driver"

#define ME_WRAPPER_MODULE "sceMeCodecWrapper"
#define ME_CORE_LIBRARY "sceMeCore_driver"

#define NID_YCRCB_COPY 0x7AC0321A
#define NID_YCRCB_COPY_VME 0xBE45C284
#define NID_CSC_VME 0xCE8EB837
#define NID_CSC_INIT 0x492B5E4B
#define NID_CSC_SET_MATRIX 0xAC9E717E
#define NID_CSC_SET_FORMAT 0x0530BE4E
#define NID_CSC_SET_RANGE 0xF652F09D
#define NID_CSC_START 0xD126494B
#define NID_ME_CALL 0xFA398D71
#define NID_KERMIT_PULL 0x90B662D0

#define ERROR_FAILED 0x80000001
#define ERROR_PRIVILEGE 0x80000023
#define ERROR_TOO_LARGE 0x80000104
#define ERROR_PITCH 0x800001FE

#define COPY_TOP_FIELD 1
#define COPY_BOTTOM_FIELD 2

/* Frame copies remembered, a power of two */
#define COPY_HISTORY 8

/* What makes an address of user memory the uncached one */
#define UNCACHED 0x40000000

/* ME eDRAM, where the host leaves the frame, and what marks an offset into it */
#define EDRAM_SIZE 0x200000
#define EDRAM_ADDRESS 0x40000000

/* Macroblock columns of the narrowest strip the host converts in hardware */
#define HOST_MIN_COLUMNS 4

#define MB_SIZE 16

#ifdef DEBUG
#define MPEGBASE_TRACE(fmt, ...) \
    logmsg("[MPEGBASE] %u: " fmt, sceKernelGetSystemTimeLow() / 1000, ##__VA_ARGS__)
#else
#define MPEGBASE_TRACE(fmt, ...)
#endif

/* SceDmacplusAvcSrc: the picture given to YCrCbCopy and the CSC */
typedef struct {
    u32 mb_height;
    u32 mb_width;
    u32 interlace;
    u32 field_select;
    u32 plane[8];
} MpegYuv;

/* Where one host frame was copied to */
typedef struct {
    u32 even;           /* plane 0 of the copy: the NV12 frame itself */
    u32 odd;            /* plane 1 of the copy: the player's odd columns */
    u32 luma;           /* luma bytes of the frame */
} FrameCopy;

/* How the columns of a host frame lie, as the host looks for them */
typedef struct {
    u32 even;           /* column 0 */
    u32 odd;            /* from an even column to the odd one before it: .75L */
    u32 stride;         /* bytes of two columns */
} FrameColumns;

/* A strip of macroblock columns, converted into part of a texture */
typedef struct {
    u32 frame;          /* column 0 of the frame it is from */
    u32 column;
    u32 mb_width;
    u32 mb_height;
    u32 dst;
} Strip;

/*
 * An MPEG-4 picture in an MpegYuv: three planes, each in a top and a bottom
 * half.  The copy has the size of the picture in pixels where the conversion
 * has it in macroblocks, and the two planes after these six are not there.
 */
enum {
    VME_LUMA_TOP,
    VME_LUMA_BOTTOM,
    VME_CB_TOP,
    VME_CR_TOP,
    VME_CB_BOTTOM,
    VME_CR_BOTTOM,
};

#define VME_YUV_SIZE offsetof(MpegYuv, plane[VME_CR_BOTTOM + 1])

/* The largest copy sceMpegBaseYCrCbCopyVme makes, in 16 byte blocks of a half's luma */
#define VME_COPY_BLOCKS 0xBFF4

typedef int (*YCrCbCopyFn)(MpegYuv *dst, MpegYuv *src, int flags);
typedef int (*CscSetRangeFn)(u32 x, u32 y, u32 width, u32 height);
typedef int (*CscStartFn)(u32 dst, u32 dst_odd, const MpegYuv *src);
typedef int (*CscInitFn)(int pitch);
typedef int (*CscSetMatrixFn)(int pitch, const void *matrix);
typedef int (*CscSetFormatFn)(int format);
typedef int (*MeCallFn)(u32 cmd, ...);
typedef int (*KermitPullFn)(void *addr, u32 size);

#endif /* __MPEGBASE__ */
