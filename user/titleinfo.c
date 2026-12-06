/*
    Adrenaline
    Copyright (C) 2016-2018, TheFloW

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

#include <stdio.h>

#include "main.h"
#include "titleinfo.h"

int ScePspemuInitTitleSpecificInfoPatched(const char *titleid, SceUID uid) {
    (void)uid;
    int res = 0;
    uint32_t *info = NULL;
    uint32_t *unk = NULL;

    if (module_nid == 0x2714F07D) { // 3.60 retail
        // Make __sce_menuinfo path
        snprintf((char *)(data_addr + 0x11C7D0C), 0x80, "ms0:PSP/GAME/%s/__sce_menuinfo", titleid);

        info = (uint32_t *)(data_addr + 0x1156450);
        unk = (uint32_t *)(data_addr + 0x115644c);
    } else if (module_nid == 0x3F75D4D3) { // 3.65/3.67/3.68 retail
        // Make __sce_menuinfo path
        snprintf((char *)(data_addr + 0x11C7E0C), 0x80, "ms0:PSP/GAME/%s/__sce_menuinfo", titleid);

        info = (uint32_t *)(data_addr + 0x1156550);
        unk = (uint32_t *)(data_addr + 0x115654c);
    } else if (module_nid == 0xEA8C1AE2 || module_nid == 0x5459B715) { // 3.71-3.74 retail
        snprintf((char *)(data_addr + 0x11C850C), 0x80, "ms0:PSP/GAME/%s/__sce_menuinfo", titleid);

        info = (uint32_t *)(data_addr + 0x1156C50);
        unk = (uint32_t *)(data_addr + 0x1156C4C);
    } else {
        return -1;
    }

    // flags
    // 0x00000001 - if not set, call sceCompatLCDCSync() in menu
    // 0x00000002 - defer msfs closes
    // 0x00000004 - param for sceCompatInitEx. also returned by subsystem 0x9 cmd 0x423
    // 0x00000008 - use uncached cdram
    // 0x00000010 - enable usbpspcm pairing (also controls sceShellUtilUnlock(0x10)). Vita-only
    // 0x00000020 - dmacplus: use direct edram
    // 0x00000040 - if set, wlan config | 2
    // 0x00000080 - adds 2sec delay to subsystem 0x9 cmd 0x424
    // 0x00000100 - limit ime input
    // 0x00000200 - acc subsystem. if not set calls scePowerRequestSuspend on cmd 0x421
    // 0x00000400 - is PBP write allowed
    // 0x00000800 - me-related. sets msfs seek flag
    // 0x00001000 - pocketstation control-related, along with 0x00400000 and 0x40000000
    // 0x00002000 - msfs related. cache sceCompatGetDevInf info
    // 0x00004000 - fake camera availability on pstv
    // 0x00008000 - net: close all sockets on disconnect
    // 0x00010000 - camera: delay and return last frame instead
    // 0x00020000 - mjpeg-csc related
    // 0x00040000 - force not-restricted boot title
    // 0x00080000 - msfs. update short filenames in dread
    // 0x00100000 - use cached mem for iocache
    // 0x00200000 - force JP button assign
    // 0x00400000 - pocketstation wake debounce. osk force languages (0x4)
    // 0x00800000 - pocketstation irda stream. filesystem access policy
    // 0x01000000 - use memcpy instead of dmacmemcpy in iocache/dmacch2, pocketstation lcd flicker
    // 0x02000000 - pocketstation irda - force pulse
    // 0x04000000 - pocketstation irda - related
    // 0x08000000 - pocketstation irda: skip pc
    // 0x10000000 - pocketstation irda - related
    // 0x20000000 - pocketstation irda keep stream
    // 0x40000000 - pocketstation control - related
    // 0x80000000 - enable pocketstation screenshot compat. enable pocs adhoc support
    unk[0] = 0x10;

    // Video csc delay
    // Buzz!: Brain Bender: 3000. Fixes buggy PMF sequence
    info[0x00] = 3000;

    // Adhoc scan thread delay
    // if set - also use current title id for adhoc
    info[0x01] = 0xFFFFFFFF;

    // MSFS IO read delay
    info[0x02] = 0xFFFFFFFF;

    // One of those games. Adhoc related
    // use hardcoded titleid for adhoc filtering (unless flag 0x1 or 0xA set)
    // 0x0: ULJS00218
    // 0x1: ULES01275
    // 0x2: ULES00703
    // 0x3: ULES00125
    // 0x4: UCJS10003
    info[0x03] = 0xFFFFFFFF;

    // Msfs max hashes
    info[0x04] = 0xFFFFFFFF;

    // Adhoc send delay
    info[0x05] = 0xFFFFFFFF;

    // Audio in delay. Used in socom
    info[0x06] = 0xFFFFFFFF;

    // Adhoc tx rate
    info[0x07] = 0xFFFFFFFF;

    // adhoc join delay
    info[0x08] = 0xFFFFFFFF;

    // Msfs lseek mode. Value 0 or 1. Used in Ratched & Clank
    info[0x09] = 0xFFFFFFFF;

    // delay/throttle adhoc scan
    // if set - also use current title id for adhoc
    info[0x0A] = 0xFFFFFFFF;

    // Game patches
    // 0x01: UCUS98687 Twisted Metal: Head-On
    // 0x02: UCES00018 Twisted Metal: Head-On
    // 0x03: NPJG00115 INFLUENCE
    // 0x04: ULJM05500 Monster Hunter Portable 2nd G
    // 0x05: ULJM05800 Monster Hunter Portable 3rd
    // 0x06: ULES00851 Monster Hunter Freedom 2
    // 0x07: ULES01213 Monster Hunter Freedom Unite
    // 0x08: UCES01563 Geronimo Stilton: Return to the Kingdom of Fantasy
    // 0x09: NPUG80850 Geronimo Stilton: Return to the Kingdom of Fantasy
    // 0x0A: NPJH00039 Hatsune Miku: Project Diva - Tsuika Gakkyoku Shuu Deluxe Pack 1 - Miku Uta,
    // Okawar 0x0B: NPJH00040 Hatsune Miku: Project Diva - Tsuika Gakkyoku Shuu Deluxe Pack 2 -
    // Motto Okawari Rin, Len, Luka 0x0C: NPJH50594 Jikkyou Powerful Pro Yakyuu 2012 0x0D: NPJH50708
    // Jikkyou Powerful Pro Yakyuu 2012 Ketteiban 0x0E: ULES00981 Star Wars: The Force Unleashed
    // 0x0F: ULUS10345 Star Wars: The Force Unleashed
    // 0x10: ULUS10088 Field Commander
    // 0x11: NPUH10091 Pool Hall Pro
    // 0x12: ULES00821 World of Pool
    info[0x0B] = 0xFFFFFFFF;

    // ME compat flags
    // This enables audio in MotorStorm
    // values:
    // 0x1000 - Low latency audio
    // 0x800  - SAS: SAS2: enable silence state
    // 0x400  - ATX: adec: keep slots on delete
    // 0x200  - AT3: silence on error
    // 0x100  - ATX: corrupt filter
    // 0x80   - ATX: no audio fade. Adjust fade in audioout
    // 0x20   - MP3: use audiodec backend (otherwise audiocodec)
    // 0x10   - SAS: enable SAS2
    // 0x4    - MP3: set compat bit (unused?)
    // 0x2    - ATX: disable
    info[0x0C] = 0x1000 | 0x100 | 0x400 | 0x10 | 0x800;

    // Adhoc leave delay
    info[0x0D] = 0xFFFFFFFF;

    // Use ME 2. Used in Harvest Moon
    // 0x1 - use kermit_peripheral instead of ge (???)
    // 0x2 - use ge2 instead of ge
    // 0x4 - use me2 instead of me
    info[0x0E] = 0xFFFFFFFF;

    // Wlan initial packet drop count. Only used in B-Boy
    info[0x0F] = 0xFFFFFFFF;

    // memory check MD5 size (-1 = don't run check thread)
    info[0x10] = 0xFFFFFFFF;

    // memory check MD5 hash digest (-1 = don't run check thread)
    info[0x11] = 0xFFFFFFFF;

    // Io cache file buffer size. Used in LocoRoco
    info[0x12] = 0xFFFFFFFF;

    // The game Thrillville sets this to 1
    // VAG audio params
    info[0x13] = 0xFFFFFFFF;

    // Video init delay. Used in Dangan-Ronpa
    info[0x14] = 0xFFFFFFFF;

    // If set to 0, the wlan switch is turned off. Used in Metal Slug
    // (sceWlanGetConfiguration)
    // if set to 1 adhoc create always returns 0
    info[0x15] = 0xFFFFFFFF;

    // Video checksum mode
    info[0x16] = 0xFFFFFFFF;

    // Flashfs per-byte-read delay
    // This is only used in one unknown game
    info[0x17] = 0xFFFFFFFF;

    // AVCDEC flags
    // 0x0800 - low latency mode
    // 0x0400 - direct output mode.  This will cause problems with PMF.
    // 0x0200 - ignore unsupported size
    // 0x0100 - use external timestamps
    // 0x0080 - disable interlace detection
    // 0x0040 - resume hold
    // 0x0020 - synth pts
    // 0x0010 - repeat last frame
    // 0x0008 - ignore audio errors
    // 0x0004 - blank on missing frame
    // 0x0002 - separate audio thread. This will cause problems with PMF. KillZone wont't work for example
    // 0x0001 - disable async decode
    info[0x18] = 0xFFFFFFFF;

    // PocketStation irda send timeout, pulse bias,
    info[0x19] = 0xFFFFFFFF;

    // Pocketstation irda gap cycles
    info[0x1A] = 0xFFFFFFFF;

    // PocketStation irda (break pc)
    info[0x1B] = 0xFFFFFFFF;

    // Pocketstation LCD flicker
    info[0x1C] = 0xFFFFFFFF;

    // Title ID for pocketstation adhoc
    info[0x1D] = 0xFFFFFFFF;

    // Used for peripheral
    info[0x1E] = 0xFFFFFFFF;

    // msfs max file size limit
    info[0x1F] = 0xFFFFFFFF;

    return res;
}
