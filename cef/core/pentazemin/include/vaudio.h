#ifndef __MPEGBASE__
#define __MPEGBASE__

#define ME_WRAPPER_MODULE "sceMeCodecWrapper"
#define ME_CORE_LIBRARY "sceMeCore_driver"

#define NID_ME_CORE_CALL 0x635397BB
#define NID_ME_CORE_CALL_FAST 0xFA398D71

#define ME_CMD_SPEED_INIT 0x124
#define ME_CMD_SPEED_PROCESS 0x125

#define AUDIO_MODULE "sceAudio_Driver"
#define AUDIO_LIBRARY "sceAudio_driver"

#define NID_AUDIO_SET_FREQUENCY 0x4A0FE97D

/* The only rate the Vita host plays at */
#define OUTPUT_FREQUENCY 44100

/* What ME cmd 0x125 returns */
#define SPEED_INPUT_DONE 1
#define SPEED_OUTPUT_READY 2

/* Playback speed is fixed point, 1.0 = 0x800 */
#define SPEED_SHIFT 11
#define SPEED_NORMAL (1 << SPEED_SHIFT)
#define SPEED_MIN (SPEED_NORMAL / 2)
#define SPEED_MAX (SPEED_NORMAL * 2)

#define CHANNELS 2

/* Both sceMeCore calls take the command and up to seven arguments in registers */
typedef int (*MeCoreFn)(int cmd, u32 a1, u32 a2, u32 a3, u32 a4, u32 a5, u32 a6, u32 a7);

typedef struct {
    u32 samples;        /* stereo samples in a block, input and output alike */
    u32 position;       /* read position in the input block, 1/2048 sample */
    u32 filled;         /* samples already written to the output block */
    int input_done;     /* the last call used up its input and output a block */
} SpeedChanger;

#endif /* __MPEGBASE__ */
