/*
     Adrenaline
     Copyright (C) 2026, GrayJack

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
#include <string.h>

#include <psptypes.h>
#include <psputility_sysparam.h>

#include <cfwmacros.h>
#include <kubridge.h>
#include <systemctrl.h>
#include <systemctrl_epi.h>
#include <vshctrl.h>

#include <adrenaline_log.h>

#include "utils.h"
#include "video_plugin.h"
#include "xmbctrl.h"

    static int (*pathToStr)(void *pathObj, char *buf, int size) = NULL;
static const u16 *(*pafGetText)(void *resource, const char *name) = NULL;
static void (*MsvOptionMenu_Execute)(u32 *m, int slot) = NULL;
static void (*MsvOptionMenu_SetItemLabel)(u32 *m, void *item, u32 *ev, void *unused) = NULL;
static const u16 txt_mount[] = {'P', 'l', 'a', 'y', '/', 'M', 'o', 'u', 'n', 't', ' ', 0xf8cb, 0};
static void (*VideoList_Back)(VideoListPage *page, void *widget, Event *event, void *ud) = NULL;
static void (*VideoList_OnKey)(void *widget, Event *ev, void *userdata) = NULL;
static void *(*VideoList_GetEntry)(VideoListPage *p, int idx) = NULL;
static VideoListPage *(*PageRegistry_Find)(void *reg, void *widget) = NULL;
static void *(*Entry_GetPath)(void *entry) = NULL;
static int (*Path_ToDevicePath)(void *path, char **s) = NULL;
static char *(*Path_ToDevicePath_NoAlloc)(void *path) = NULL;

static void *g_page_reg = NULL;

static u32 *g_curr_item = NULL;

////////////////////////////////////////////////////////////////////////////////
// HELPERS
////////////////////////////////////////////////////////////////////////////////

static const char *g_iso_modules[] = {
    "EPI-InfernoDriver", "EPI-March33Driver", "EPI-MEisoDriver", "EPI-GalaxyController"
};
static int (*_isoSwapUmdFile)(const char *new_file_path, char *previous, SceSize previous_size) =
    NULL;
static int findSwapIsoFunction() {

    for (int i = 0; i < 4; i++) {
        _isoSwapUmdFile =
            (void *)sctrlHENFindFunction(g_iso_modules[i], "isoCtrl_driver", 0xBBF7527A);

        if (_isoSwapUmdFile != NULL) {
            return 1;
        }
    }

    return 0;
}

// Mount an ISO on XMB (reboots the system with ISO driver instead of UMD)
static int launch_umdvideo_mount(const char *path) {

    int type = vshDetectDiscType(path);
    if (type < 0) {
        return -1;
    }

    // TODO: DONT REMOVE: WIP
    if (_isoSwapUmdFile == NULL) {
        int res = findSwapIsoFunction();
    }

    if (_isoSwapUmdFile != NULL) {
        KernelCallArg args;
        memset(&args, 0, sizeof(args));
        args.arg1 = (u32)path;
        kuKernelCall(_isoSwapUmdFile, &args);
        // _isoSwapUmdFile(path, NULL, 0);
        return 1;
    } else {
        sctrlSESetUmdFile(path);
        sctrlSESetDiscType(type);
        sctrlSESetBootConfFileIndex(BOOT_MODE_VSHUMD);
        sctrlKernelExitVSH(NULL);
        return 0;
    }
}

////////////////////////////////////////////////////////////////////////////////
// PATCHED IMPLEMENTATIONS
////////////////////////////////////////////////////////////////////////////////

static void MsvOptionMenu_ExecutePatched(u32 *m, int slot) {
    // int code = ((int *)(text_addr + 0xc35e0))[m->mode * 4 + slot];
    // if (code == 4) {
    //     if (m->entry && m->list) my_action(m->entry, m->list);
    //     return;
    // }

    static char g_rel[0x410];
    // static char g_full[0x418];

    logmsg("MsvOptionMenu_ExecutePatched: %d\n", slot);

    u32 *list = (u32 *)m[0x28 / 4];
    u32 *entry = (u32 *)m[0x24 / 4];

    logmsg("list: 0x%x, entry: 0x%x\n", list, entry);

    if (list && entry && slot == 0) {
        int mode = (int)m[0x3c / 4];

        u8 *pathObj = (u8 *)entry + 0x44;
        int root = *(int *)(pathObj + 4);
        logmsg("root: %s\n", root == 0 ? "ms0:" : root == 1 ? "ef0" : "unk");

        int n = pathToStr(pathObj, g_rel, sizeof(g_rel)); // e.g. "/VIDEO/foo.MP4"
        if (n < 0) {

            return;
        }

        logmsg("video path: %s\n", g_rel);

        char isopath[256];
        paf_strcpy(isopath, "ms0:/ISO/VIDEO/");
        // FIXME: Handle ef0
        // isopath[0] = g_rel[0];
        // isopath[1] = g_rel[1];
        char *filename = paf_strrchr(g_rel, '/');

        if (filename) {
            paf_strncat(isopath, filename, sizeof(isopath));
            char *ext = paf_strstr(isopath, ".iso.mp4");

            // .iso.mp4 extension found
            if (ext) {
                ext[4] = 0;
                logmsg("[DEBUG]: %s: isopath=%s\n", __func__, isopath);
                int res = vctrlMountIso(isopath);
                if (res == 1) {
                    return;
                }
            }
        }
    }

    MsvOptionMenu_Execute(m, slot);
}

static const u16 *getVideoMenuText(void *resource, const char *name) {
    u16 *txt = pafGetText(resource, name);

    if (name && strcmp(name, "msgshare_ctrlpnl_play_with_icon") == 0) {
        return txt_mount;
    }

    return txt;
}

static void VideoList_OnKey_Patched(void *widget, Event *ev, void *userdata) {

    // -> or Enter
    if (ev->code == 0x04 || ev->code == 0x1a) {
        if (ev->flags9 & 0x80) {                 /* 0xd3fc */
            return;
        }
        if ((ev->flags >> 18) & 1) {             /* 0xd410: already handled */
            return;
        }

        void *w = NULL;
        if (widget) {
            void *type = scePaf_6ECCC997();
            if ((*(int (**)(void *, void *))(*(void **)widget))(widget, type)) {
                w = widget;
            }
        }

        VideoListPage *page = PageRegistry_Find(g_page_reg, w);

        if (page && page->list) {
            void *entry = VideoList_GetEntry(page, page->list->focus_idx);
            if (!entry) {
                goto normal_path;
            }

            void *path = Entry_GetPath(entry);
            if (!path) {
                goto normal_path;
            }

            char *full_filename;
            int res = Path_ToDevicePath(path, &full_filename);

            logmsg("[DEBUG]: %s: 0x%08X %s\n", __func__, res, full_filename);

            char isopath[256];
            paf_strcpy(isopath, "ms0:/ISO/VIDEO/");
            isopath[0] = full_filename[0];
            isopath[1] = full_filename[1];
            char *filename = paf_strrchr(full_filename, '/');

            if (filename) {
                paf_strncat(isopath, filename, sizeof(isopath));
                char *ext = paf_strstr(isopath, ".iso.mp4");

                // .iso.mp4 extension found
                if (ext) {
                    ext[4] = 0;
                    logmsg("[DEBUG]: %s: isopath=%s\n", __func__, isopath);
                    res = vctrlMountIso(isopath);
                    if (res == 1) {
                        paf_free(full_filename);
                        VideoList_Back(page, widget, ev, userdata);
                        return;
                    }
                }
            }

            paf_free(full_filename);
        }
    }

normal_path:
    VideoList_OnKey(widget, ev, userdata);

exit:
    return;
}

////////////////////////////////////////////////////////////////////////////////
// MODULE PATCHERS
////////////////////////////////////////////////////////////////////////////////

void PatchVideoPlugin(SceModule *mod) {
    logmsg("Patching video_main_plugin_module\n");
    u32 text_addr = mod->text_addr;
    pathToStr = (void *)text_addr + 0xa31ec;
    pafGetText = (void *)text_addr + 0xBC400;
    VideoList_Back = (void *)text_addr + 0xcf50;
    VideoList_GetEntry = (void *)text_addr + 0x800c;
    PageRegistry_Find = (void *)text_addr + 0xe5c0;
    Entry_GetPath = (void *)text_addr + 0x145a8;
    g_page_reg = (void *)text_addr + 0xca7ec;
    Path_ToDevicePath = (void *)text_addr + 0xa4820;
    MAKE_CALL(text_addr + 0x1612C, getVideoMenuText);
    HIJACK_FUNCTION(text_addr + 0x15ef4, MsvOptionMenu_ExecutePatched, MsvOptionMenu_Execute);
    HIJACK_FUNCTION(text_addr + 0xd3dc, VideoList_OnKey_Patched, VideoList_OnKey);

    VWRITE32(text_addr + 0xc35ec, 4);
    VWRITE32(text_addr + 0xc3640, 4);
    sctrlFlushCache();
}
