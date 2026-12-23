#ifndef __VIDEO_PLUGIN_MAIN_H_
#define __VIDEO_PLUGIN_MAIN_H_

#include <psptypes.h>

typedef struct ListWidget {
    u32 unk[204];   // +0x0
    u32 has_focus;  // +0x330
    u32 unk334;     // +0x334
    u32 unk338;     // +0x338
    u32 focus_idx;  // +0x33c
} ListWidget;

typedef struct Event {
    void     *vtbl;     // +0x00
    u32  flags;    // +0x04  bits 16-19: state, bit 18 = already handled
    u8   code;     // +0x08  key code (paf)
    u8   flags9;   // +0x09  bit 7: skip (release/repeat?)
    u16  _pad;
    s32   index;    // +0x0c  (list events only, not used here)
} Event;

typedef struct VideoListPage {
    uint8_t     unk0[56];   // +0x00 (0x38 bytes)
    void       *data_src;   // +0x38 (used by 0x800c)  [4-byte pointer]
    uint8_t     unk3c[4];   // +0x3c (gap before list)
    ListWidget *list;       // +0x40
    int32_t     cur_idx;    // +0x44 (written by 0xc670)
    uint8_t     unk48[10];  // +0x48 (gap before skip_once)
    uint8_t     skip_once;  // +0x52
} VideoListPage;

void *scePaf_6ECCC997(void);

int vctrlMountIso(const char *path);

#endif /* __VIDEO_PLUGIN_MAIN_H_ */