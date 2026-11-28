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

#ifndef __POPCORN_H__
#define __POPCORN_H__

#include <psploadcore.h>
#include <psptypes.h>

#define KIRK7_HEADER_SIZE 0x14

#define VERSION_KEY_SIZE 0x10
#define CONTENT_ID_SIZE 0x30

#define PGD_MAGIC 0x44475000
#define LIBCRYPT_XOR_MAGIC 0x72D0EE59

// Number of 0x9300-byte blocks (16 sectors each) stored for a disc, counted from its
// block index at PSISOIMG+0x4000. Some converters (popstation, PSX2PSP) write a fixed
// placeholder TOC lead-out (27:19:22) and a zero disc size, so POPS believes the disc
// is shorter than it is and reads past that point fail (e.g. FMV/XA streams).
#define PSISO_INDEX_OFFSET 0x4000
#define PSISO_DATA_OFFSET  0x100000
#define PSISO_BLOCK_SIZE   0x9300
#define PSISO_BLOCK_SECTORS 16

u32 searchLibCryptMagicWord(const char *disc_id);
int initGlobals(void);

void PatchScePopsMgr(void);
void PatchPops(SceModule *mod);
void PatchForceEf0Io(SceModule *mod);

#endif // __POPCORN_H__
