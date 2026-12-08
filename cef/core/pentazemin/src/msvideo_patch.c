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
 * How long the Memory Stick video player shows a picture.
 *
 * Both of the XMB's video players show a picture for a number of vblanks
 * that a table gives for the picture structure in its SEI, and compare the
 * video with the audio clock on every frame they draw: a video that is a
 * vblank ahead keeps its picture for longer, one that is two behind skips
 * pictures.
 *
 * A picture without that SEI, which is every picture here (the Vita's
 * decoder hands none out), gets the table's first entry: two vblanks in the
 * UMD Video player, one in the Memory Stick player, whose streams can have
 * 60 pictures a second.
 *
 * A Memory Stick stream of 30 is then never timed by the table alone.  Each
 * of its pictures is taken up a vblank early and kept for one more only if
 * the comparison of the clocks says so, every time.  The audio clock is
 * worked out from the times blocks of audio are reported as played, which
 * the host does from a timer: when the comparison comes out a vblank off, a
 * picture is shown for one vblank and the next for three, or pictures are
 * skipped.  The UMD Video player, with two vblanks to begin with, has a
 * vblank to spare either way.
 *
 * The first entry is made what the stream needs instead: two vblanks, unless
 * the stream says it has more than 30 pictures a second.
 */

#include <string.h>

#include <pspkernel.h>
#include <pspsdk.h>

#include <cfwmacros.h>
#include <systemctrl.h>

#include <adrenaline_log.h>

#include "modulepatches.h"
#include "msvideo.h"

/* The tables of the two players in the module, in 6.61 */
static const u32 g_hold_tables[] = {0xC24EC, 0xC2798};

/* What they hold after the first entry */
static const u32 g_hold_rest[HOLD_ENTRIES - 1] = {2, 2, 2, 2, 3, 3};

/* Whether [addr, addr + size) is all in one segment of the module. */
static int InModule(const SceModule *mod, u32 addr, u32 size) {
    for (u32 i = 0; i < mod->nsegment && i < 4; i++) {
        u32 offset = addr - mod->segmentaddr[i];

        if (offset < mod->segmentsize[i] && size <= mod->segmentsize[i] - offset) {
            return 1;
        }
    }

    return 0;
}

static int IsHoldTable(const SceModule *mod, const u32 *table) {
    return InModule(mod, (u32)table, HOLD_ENTRIES * sizeof(u32)) && (table[0] == 1 || table[0] == 2)
           && memcmp(table + 1, g_hold_rest, sizeof(g_hold_rest)) == 0;
}

/*
 * Tell the player the rate of the stream it is about to show, as its SPS
 * has it: a frame lasts two ticks of time_scale / units_in_tick a second.
 * Zero when the stream does not say.
 */
void MsVideoSetPictureRate(u32 units_in_tick, u32 time_scale) {
    SceModule *mod = sceKernelFindModuleByName(MSVIDEO_MODULE);

    if (mod == NULL) {
        return;
    }

    u32 vblanks = 2;

    if (units_in_tick != 0 && time_scale / units_in_tick > MAX_HELD_FIELD_RATE) {
        vblanks = 1;
    }

    for (u32 i = 0; i < sizeof(g_hold_tables) / sizeof(g_hold_tables[0]); i++) {
        u32 *table = (u32 *)(mod->text_addr + g_hold_tables[i]);

        if (!IsHoldTable(mod, table)) {
            logmsg2("[WARN]: %s: no picture table at 0x%lX\n", __func__, g_hold_tables[i]);
            continue;
        }

        table[0] = vblanks;
    }

    logmsg4(
        "[INFO]: %s: %lu/%lu, %lu vblanks a picture\n", __func__, time_scale, units_in_tick, vblanks
    );
}
