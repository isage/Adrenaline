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

#ifndef __UTILS_H__
#define __UTILS_H__

#include <stdint.h>

#include <psp2common/types.h>
#include <psp2/kernel/dmac.h>

#define ANALOG_CENTER 128
#define ANALOG_THRESHOLD 64
#define ANALOG_SENSITIVITY 16

enum PadButtons {
    PAD_UP,
    PAD_DOWN,
    PAD_LEFT,
    PAD_RIGHT,
    PAD_LTRIGGER,
    PAD_RTRIGGER,
    PAD_TRIANGLE,
    PAD_CIRCLE,
    PAD_CROSS,
    PAD_SQUARE,
    PAD_START,
    PAD_SELECT,
    PAD_PSBUTTON,
    PAD_ENTER,
    PAD_CANCEL,
    PAD_LEFT_ANALOG_UP,
    PAD_LEFT_ANALOG_DOWN,
    PAD_LEFT_ANALOG_LEFT,
    PAD_LEFT_ANALOG_RIGHT,
    PAD_RIGHT_ANALOG_UP,
    PAD_RIGHT_ANALOG_DOWN,
    PAD_RIGHT_ANALOG_LEFT,
    PAD_RIGHT_ANALOG_RIGHT,
    PAD_N_BUTTONS
};

typedef uint8_t Pad[PAD_N_BUTTONS];

extern Pad old_pad, current_pad, pressed_pad, released_pad, hold_pad, hold2_pad;

#ifdef DEBUG
int debugPrintf(const char *text, ...);
#else
#define debugPrintf(text, ...)
#endif
int ReadFile(const char *file, void *buf, int size);
int WriteFile(const char *file, const void *buf, int size);

void readPad(void);
int doubleClick(uint32_t buttons, uint64_t max_time);

void getSizeString(char string[16], uint64_t size);
void getTimeString(char string[16], int time_format, const SceDateTime *time);
void getDateString(char string[24], int date_format, const SceDateTime *time);

void SetPspemuFrameBuffer(void *base);

char *getPspemuMemoryStickLocation(void);
char *getPspemuMemoryStickDevice(void);
char *getPspemuEfLocation(void);
char *getPspemuEfDevice(void);

uint32_t encode_movw(uint8_t rd, uint16_t imm16);
uint32_t encode_movt(uint8_t rd, uint16_t imm16);
uint32_t encode_bl(uint32_t patch_offset, uint32_t target_offset);

void mspace_init(void);
void *adr_malloc(size_t size);
void *adr_realloc(void *ptr, size_t size);
void adr_free(void *ptr);

static inline void FastCopy(void *dst, const void *src, uint32_t size) {
    if (size == 0) {
        return;
    }

    if ((((uintptr_t)dst | (uintptr_t)src) & 15) == 0 && (size & 15) == 0) {
        sceDmacMemcpy(dst, src, size);
    } else {
        memcpy(dst, src, size);
    }
}

static inline void FastFill(void *dst, int value, uint32_t size) {
    if (size == 0) {
        return;
    }

    if (((uintptr_t)dst & 15) == 0 && (size & 15) == 0) {
        sceDmacMemset(dst, value, size);
    } else {
        memset(dst, value, size);
    }
}

#endif
