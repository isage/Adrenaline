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
 * Sound of the XMB video players.
 *
 * The players output through sceVaudio's variable speed channel
 * (sceVaudio_E8E78DC8), which has the Media Engine change the playback speed
 * of every block before it is output:
 *
 *   ME cmd 0x124 (freq, samples)        set up
 *   ME cmd 0x125 (out, in, speed)       process; speed is in 1/2048, 0.5x to 2x
 *
 * Command 0x125 returns bit 0 once the input block is used up and bit 1
 * when an output block is ready.  sceVaudioOutputBlocking calls it again and
 * again until bit 0 is set.
 *
 * The Vita host answers both with 0 and does nothing.  So no block is ever
 * output and sceVaudioOutputBlocking never returns: the video has no sound,
 * and the player hangs as soon as it waits for its audio thread (pause).
 *
 * Command 0x125 is done here instead.  Normal speed is a plain copy; other
 * speeds resample the block, which also shifts its pitch.
 *
 * The sample rate needs help too.  For 48 kHz sound sceVaudio switches the
 * audio hardware to 48 kHz and then outputs the samples as they are.  The
 * Vita's sceAudioSetFrequency says yes to 48 kHz and changes nothing, as the
 * host always plays at 44.1 kHz: the sound came out 8% slow and low.  Here
 * the switch is refused, and sceVaudio falls back to what it does when the
 * hardware cannot follow: an output channel that converts the rate.
 */

#include <string.h>

#include <pspaudio.h>
#include <pspkernel.h>
#include <pspsdk.h>

#include <cfwmacros.h>
#include <systemctrl.h>

#include <adrenaline_log.h>

#include "modulepatches.h"
#include "vaudio.h"

static MeCoreFn g_me_core_call;
static MeCoreFn g_me_core_call_fast;

static SpeedChanger g_speed;

static void SpeedReset(u32 samples) {
    g_speed.samples = samples;
    g_speed.position = 0;
    g_speed.filled = 0;
    g_speed.input_done = 0;
}

/*
 * Reads the input block at the current speed into the output block, and
 * stops when either runs out.  The caller comes back with the same input
 * until it is told the input is done.
 *
 * sceVaudio hands out the uncached address of its work buffer, as the ME
 * wrote there: the samples need no cache flush.
 */
static int SpeedProcess(s16 *out, const s16 *in, int speed) {
    SpeedChanger *s = &g_speed;

    /* Flush: whatever is half done is dropped */
    if (in == NULL || out == NULL) {
        SpeedReset(s->samples);
        return SPEED_INPUT_DONE;
    }

    /* The caller checks once more after a block that also ended its input */
    if (s->input_done) {
        s->input_done = 0;
        return SPEED_INPUT_DONE;
    }

    if (speed < SPEED_MIN || speed > SPEED_MAX) {
        speed = SPEED_NORMAL;
    }

    u32 end = s->samples << SPEED_SHIFT;

    while (s->filled < s->samples && s->position < end) {
        u32 index = s->position >> SPEED_SHIFT, next = (index + 1 < s->samples) ? index + 1 : index;
        int frac = s->position & (SPEED_NORMAL - 1);

        for (int ch = 0; ch < CHANNELS; ch++) {
            int a = in[CHANNELS * index + ch], b = in[CHANNELS * next + ch];

            out[CHANNELS * s->filled + ch] = (s16)(a + (((b - a) * frac) >> SPEED_SHIFT));
        }

        s->filled++;
        s->position += speed;
    }

    int res = 0;

    if (s->filled == s->samples) {
        s->filled = 0;
        res |= SPEED_OUTPUT_READY;
    }

    if (s->position >= end) {
        s->position -= end;
        res |= SPEED_INPUT_DONE;
    }

    s->input_done = (res == (SPEED_INPUT_DONE | SPEED_OUTPUT_READY));

    return res;
}

static int MeCoreCallPatched(int cmd, u32 a1, u32 a2, u32 a3, u32 a4, u32 a5, u32 a6, u32 a7) {
    int res = g_me_core_call(cmd, a1, a2, a3, a4, a5, a6, a7);

    /* (freq, samples) */
    if (cmd == ME_CMD_SPEED_INIT) {
        SpeedReset(a2);
        return 0;
    }

    return res;
}

static int MeCoreCallFastPatched(int cmd, u32 a1, u32 a2, u32 a3, u32 a4, u32 a5, u32 a6, u32 a7) {
    /* (out, in, speed) */
    if (cmd == ME_CMD_SPEED_PROCESS && g_speed.samples != 0) {
        return SpeedProcess((s16 *)a1, (const s16 *)a2, (int)a3);
    }

    return g_me_core_call_fast(cmd, a1, a2, a3, a4, a5, a6, a7);
}

////////////////////////////////////////////////////////////////////////////////
// Sample rate
////////////////////////////////////////////////////////////////////////////////

static int (*g_audio_set_frequency)(int freq);

static int AudioSetFrequencyPatched(int freq) {
    if (freq != OUTPUT_FREQUENCY) {
        return SCE_AUDIO_ERROR_INVALID_FREQUENCY;
    }

    return g_audio_set_frequency(freq);
}

////////////////////////////////////////////////////////////////////////////////
// Output trace (debug builds only)
////////////////////////////////////////////////////////////////////////////////

/* Called when sceVaudio_driver starts. */
void PatchVaudio(SceModule *mod) {
    g_me_core_call =
        (MeCoreFn)sctrlHENFindFunction(ME_WRAPPER_MODULE, ME_CORE_LIBRARY, NID_ME_CORE_CALL);
    g_me_core_call_fast =
        (MeCoreFn)sctrlHENFindFunction(ME_WRAPPER_MODULE, ME_CORE_LIBRARY, NID_ME_CORE_CALL_FAST);

    if (g_me_core_call == NULL || g_me_core_call_fast == NULL) {
        logmsg("[ERROR]: %s: %s exports not found\n", __func__, ME_CORE_LIBRARY);
        return;
    }

    sctrlHookImportByNID(mod, ME_CORE_LIBRARY, NID_ME_CORE_CALL, MeCoreCallPatched);
    sctrlHookImportByNID(mod, ME_CORE_LIBRARY, NID_ME_CORE_CALL_FAST, MeCoreCallFastPatched);

    g_audio_set_frequency =
        (void *)sctrlHENFindFunction(AUDIO_MODULE, AUDIO_LIBRARY, NID_AUDIO_SET_FREQUENCY);

    if (g_audio_set_frequency != NULL) {
        sctrlHookImportByNID(mod, AUDIO_LIBRARY, NID_AUDIO_SET_FREQUENCY, AudioSetFrequencyPatched);
    } else {
        logmsg("[ERROR]: %s: sceAudioSetFrequency not found\n", __func__);
    }

    sctrlFlushCache();
}
