#include <pspctrl.h>
#include <pspiofilemgr_dirent.h>
#include <pspsdk.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include <cfwmacros.h>
#include <systemctrl.h>
#include <systemctrl_ark.h>
#include <systemctrl_se.h>
#include <vshctrl.h>

#include "externs.h"
#include "isofs_driver/isofs_driver.h"
#include "virtual_video_template.h"

// Fake UID to identify Virtual MP4
#define FAKE_UID_XMB_VIDEO_ISO (FAKE_UID | 0xD1)

// I/O related variables
static int file_pos = 0;
static SceUID video_dd = -1;
static SceUID isovideo_fd = -1;
static u8 *icon_data = NULL;
static int icon_size = 0;

// Controller data
extern SceCtrlData *g_last_control_data;

// Various important paths
static char *video_dir = "ms0:/VIDEO";
static char *isovideo_dir = "ms0:/ISO/VIDEO";
static const char *video_icon_path = "/UMD_VIDEO/ICON0.PNG";
static const char *music_icon_path = "/UMD_AUDIO/ICON0.PNG"; // does this even exist?

static const char *g_iso_modules[] = {
    "EPI-InfernoDriver", "EPI-March33Driver", "EPI-MEisoDriver", "EPI-GalaxyController"
};
// static int (*_isoSwapUmdFile)(const char *new_file_path, char *previous, SceSize previous_size) =
// NULL; static int findSwapIsoFunction() {

//     for (int i = 0; i < 4; i++) {
//         _isoSwapUmdFile =
//             (void *)sctrlHENFindFunction(g_iso_modules[i], "isoCtrl_driver", 0xBBF7527A);

//         if (_isoSwapUmdFile != NULL) {
//             return 1;
//         }
//     }

//     return 0;
// }

// Mount an ISO on XMB (reboots the system with ISO driver instead of UMD)
static void launch_umdvideo_mount(const char *path) {

    int type = vshDetectDiscType(path);
    if (type < 0) {
        return;
    }

    // TODO: DONT REMOVE: WIP
    // if (_isoSwapUmdFile == NULL) {
    //     int res = findSwapIsoFunction();
    // }

    // if (_isoSwapUmdFile != NULL) {
    //     _isoSwapUmdFile(path, NULL, 0);
    // } else {
    // sctrlSESetUmdFile(path);
    // sctrlSESetDiscType(type);
    // sctrlSESetBootConfFileIndex(BOOT_MODE_VSHUMD);
    // sctrlKernelExitVSH(NULL);
    // }
}

// Get icon0.png size in a Video ISO
static void getIconStatFromISO(const char *isopath) {
    int res;
    u32 size, lba;

    icon_size = 0;

    res = isofs_init_with(isopath);
    if (res < 0) {
        return;
    }

    res = isofs_get_file_info(video_icon_path, &size, &lba);
    if (res < 0) {
        // retry with UMD_AUDIO
        res = isofs_get_file_info(music_icon_path, &size, &lba);
    }
    isofs_exit();
    if (res < 0) {
        icon_size = sizeof(smallpng);
        return;
    }

    icon_size = size;
}

// Read icon0.png from a Video ISO
static void readIconFromISO(const char *isopath) {
    int res;
    u32 lba, size;

    res = isofs_init_with(isopath);
    if (res < 0) {
        isofs_exit();
        return;
    }

    const char *file_to_open = video_icon_path;
    res = isofs_get_file_info(video_icon_path, &size, &lba);

    if (res < 0) {
        // retry with UMD_AUDIO
        res = isofs_get_file_info(music_icon_path, &size, &lba);
        if (res > 0) {
            file_to_open = music_icon_path;
        }
    }
    if (res < 0) { // fall back to a dummy png
        isofs_exit();

        if (icon_data) {
            oe_free(icon_data);
        }

        // use our dummy png
        size = sizeof(smallpng);
        u8 *data = user_malloc(size);
        memcpy(data, smallpng, sizeof(smallpng));

        icon_data = data;
        icon_size = size;

        // patch smallvid
        size += 24;
        smallvid[0x9CC] = 0; // icon count
        smallvid[0x9DE] = icon_data[0x13]; // icon width
        smallvid[0x9E0] = icon_data[0x17]; // icon size
        smallvid[0xB1A] = (unsigned char)size; // size of png + size of tag (24)
        smallvid[0xB19] = (unsigned char)(size >> 8);
        smallvid[0xA2E] = (unsigned char)icon_size; // size of png
        smallvid[0xA2D] = (unsigned char)(icon_size >> 8);
        smallvid[0xB1A] = (unsigned char)size; // size of png + size of tag (24)
        smallvid[0x6E2] = 0; // nullify titles so it uses filename instead
        smallvid[0x71C] = 0;
        smallvid[0x770] = 0;
        smallvid[0x7AC] = 0;
        smallvid[0x7EE] = 0;
        smallvid[0x832] = 0;
        smallvid[0x86A] = 0;
        smallvid[0x8AB] = 0;
        smallvid[0x8AC] = 0;
        smallvid[0x8AD] = 0;
        return;
    }

    int fd = isofs_open(file_to_open, PSP_O_RDONLY, 0);
    if (fd < 0) {
        isofs_exit();
        return;
    }

    u8 *data = user_malloc(size);

    res = isofs_read_exact(fd, data, size);
    isofs_close(fd);
    isofs_exit();

    if (res < 0) {
        oe_free(data);
        return;
    }

    if (icon_data) {
        oe_free(icon_data);
    }

    icon_data = data;
    icon_size = size;

    // patch smallvid
    size += 24;
    smallvid[0x9CC] = 1; // icon count
    smallvid[0x9DE] = icon_data[0x13]; // icon width
    smallvid[0x9E0] = icon_data[0x17]; // icon size
    smallvid[0xB1A] = (unsigned char)size; // size of png + size of tag (24)
    smallvid[0xB19] = (unsigned char)(size >> 8);
    smallvid[0xA2E] = (unsigned char)icon_size; // size of png
    smallvid[0xA2D] = (unsigned char)(icon_size >> 8);
    smallvid[0x6E2] = 0; // nullify titles so it uses filename instead
    smallvid[0x71C] = 0;
    smallvid[0x770] = 0;
    smallvid[0x7AC] = 0;
    smallvid[0x7EE] = 0;
    smallvid[0x832] = 0;
    smallvid[0x86A] = 0;
    smallvid[0x8AB] = 0;
    smallvid[0x8AC] = 0;
    smallvid[0x8AD] = 0;
}

static int user_input() {
    if (g_last_control_data) {
        u32 swap_xo;
        u32 pad = g_last_control_data->Buttons;
        vctrlGetRegistryValue("/CONFIG/SYSTEM/XMB", "button_assign", &swap_xo);
        // detect that some button has been pressed, user will have pressed any of these when
        // wanting to play the file
        if ((((pad & PSP_CTRL_CROSS) == PSP_CTRL_CROSS) && swap_xo)
            || (((pad & PSP_CTRL_CIRCLE) == PSP_CTRL_CIRCLE) && !swap_xo)
            || (pad & PSP_CTRL_START) == PSP_CTRL_START
            || (pad & PSP_CTRL_RIGHT) == PSP_CTRL_RIGHT) {
            return 1;
        }
    }
    return 0;
}

// sceIoOpen for Video ISO
SceUID videoIoOpen(const char *file, u32 flags, u32 mode) {
    SceUID res = sceIoOpen(file, flags, mode); // passthrough

    // failed, retry with ISO
    if (res < 0) {
        int k1 = pspSdkSetK1(0);
        char isopath[255];
        strcpy(isopath, isovideo_dir);
        // adjust device (psp go)
        isopath[0] = file[0];
        isopath[1] = file[1];
        char *filename = strrchr(file, '/');
        if (filename) {
            // redirect to /ISO/VIDEO/
            strcat(isopath, filename);
            char *ext = strstr(isopath, ".iso.mp4");
            // .mp4 extension found
            if (ext) {
                SceIoStat stat;
                // replace .mp4 with .iso
                ext[4] = 0;
                // strcpy(ext, ".iso");
                // ISO file exists
                if (sceIoGetstat(isopath, &stat) >= 0) {
                    // adjust error value with fake uid
                    res = FAKE_UID_XMB_VIDEO_ISO;
                    // reset file position
                    file_pos = 0;
                    // super nasty solution for detecting that you are trying to play a Video ISO
                    // file
                    if (user_input()) {
                        // launch ISO file
                        launch_umdvideo_mount(isopath);
                        return 0;
                    }
                    // read icon0.png from the ISO to make it viable in the XMB
                    readIconFromISO(isopath);
                }
            }
        }
        pspSdkSetK1(k1);
    }

    return res;
}

// sceIoDopen for Video ISO
SceUID videoIoDopen(const char *dir) {
    SceUID res = sceIoDopen(dir);

    // adjust device (psp go)
    video_dir[0] = dir[0];
    video_dir[1] = dir[1];
    // check if /VIDEO/ folder has been opened
    if (strcasecmp(dir, video_dir) == 0) {
        int k1 = pspSdkSetK1(0);
        // adjust device (psp go)
        isovideo_dir[0] = dir[0];
        isovideo_dir[1] = dir[1];
        // open /ISO/VIDEO/ folder too
        isovideo_fd = sceIoDopen(isovideo_dir);
        pspSdkSetK1(k1);
        if (res < 0) {
            res = FAKE_UID_XMB_VIDEO_ISO;
        }
        video_dd = res;
    }

    return res;
}

// sceIoGetstat for Video ISO
int videoIoGetstat(const char *path, SceIoStat *stat) {
    int res = sceIoGetstat(path, stat);

    // failed, retry
    if (res < 0) {
        int k1 = pspSdkSetK1(0);
        char isopath[255];
        // retry with /ISO/VIDEO/
        strcpy(isopath, isovideo_dir);
        // adjust device (psp go)
        isopath[0] = path[0];
        isopath[1] = path[1];
        char *filename = strrchr(path, '/');
        if (filename) {
            strcat(isopath, filename);
            char *ext = strstr(isopath, ".iso.mp4");
            // .mp4 extension found
            if (ext) {
                // retry with .iso
                ext[4] = 0;
                // strcpy(ext, ".iso");
                res = sceIoGetstat(isopath, stat);
                // ISO file found
                if (res >= 0) {
                    // get size of ISO's icon0.png
                    getIconStatFromISO(isopath);
                    // adjust virtual mp4 file size
                    stat->st_size = sizeof(smallvid) + icon_size;
                }
            }
        }
        pspSdkSetK1(k1);
    }

    return res;
}

// sceIoRead for Video ISO
int videoIoRead(SceUID fd, void *buf, u32 size) {

    // Fake UID of Virtual MP4 file
    if (fd == FAKE_UID_XMB_VIDEO_ISO) {
        // Out of Bouds read
        if (file_pos >= sizeof(smallvid) + icon_size) {
            return 0;
        }
        // more data requested than available
        if (file_pos + size > sizeof(smallvid) + icon_size) {
            size = sizeof(smallvid) + icon_size - file_pos;
        }

        // current position is within mp4 header
        if (file_pos < sizeof(smallvid)) {
            // data to be read is split between mp4 header and png icon
            if (file_pos + size > sizeof(smallvid)) {
                // calculate how much from mp4 header to read
                int size_1 = sizeof(smallvid) - file_pos;
                // calculate how much from png to read
                int size_2 = file_pos + size - sizeof(smallvid);
                // read from mp4 header
                memcpy(buf, &smallvid[file_pos], size_1);
                // read from png icon
                memcpy((u8 *)buf + size_1, icon_data, size_2);

            } else {
                // only mp4 header needs to be read
                memcpy(buf, &smallvid[file_pos], size);
            }
        } else {
            // only png icon needs to be read
            memcpy(buf, &icon_data[file_pos - sizeof(smallvid)], size);
        }

        // adjust virtual file position
        file_pos += size;
        return size;
    }

    return sceIoRead(fd, buf, size);
}

// sceIoDread for Video ISO
int videoIoDread(SceUID fd, SceIoDirent *dir) {
    int res = sceIoDread(fd, dir);

    // no more items being read in /VIDEO/ folder
    if (res == 0 || fd == FAKE_UID_XMB_VIDEO_ISO) {
        int k1 = pspSdkSetK1(0);
        // continue reading items from /ISO/VIDEO/
        res = sceIoDread(isovideo_fd, dir);
        // got valid item
        if (res > 0 && dir->d_name[0] != '.') {
            char *ext = strrchr(dir->d_name, '.');
            // replace extension with .mp4
            if (ext) {
                strcpy(ext, ".iso.mp4");
            }
            // adjust private dirent data
            if (dir->d_private) {
                SceIoFatDirentPrivate *pri_dirent = dir->d_private;
                // long file name
                ext = strrchr(pri_dirent->l_name, '.');
                if (ext) {
                    // change extension to .mp4
                    strcpy(ext, ".iso.mp4");
                }
                // short file name
                ext = strrchr(pri_dirent->s_name, '.');
                if (ext) {
                    // change extension to .MP4
                    strcpy(ext, ".MP4");
                }
            }
        }
        pspSdkSetK1(k1);
    }

    return res;
}

// sceIoClose for Video ISO
int videoIoClose(SceUID fd) {
    if (fd != FAKE_UID_XMB_VIDEO_ISO) {
        return sceIoClose(fd);
    }

    // reset file position
    file_pos = 0;

    // free icon data
    if (icon_data) {
        oe_free(icon_data);
        icon_data = 0;
        icon_size = 0;
    }

    return 0;
}

// sceIoDclose for Video ISO
int videoIoDclose(SceUID fd) {
    int res = sceIoDclose(fd);
    // when closing /VIDEO/, close /ISO/VIDEO/ too
    if (fd == video_dd) {
        if (isovideo_fd != fd) {
            int k1 = pspSdkSetK1(0);
            sceIoDclose(isovideo_fd);
            pspSdkSetK1(k1);
        }
        video_dd = -1;
        isovideo_fd = -1;
    }
    return res;
}

// sceIoLseek for Video ISO
SceOff videoIoLseek(SceUID fd, SceOff offset, int whence) {
    if (fd != FAKE_UID_XMB_VIDEO_ISO) {
        return sceIoLseek(fd, offset, whence);
    }
    // adjust virtual mp4 file position
    switch (whence) {
        case PSP_SEEK_SET:
            file_pos = offset;
            break;
        case PSP_SEEK_CUR:
            file_pos += offset;
            break;
        case PSP_SEEK_END:
            file_pos = icon_size + sizeof(smallvid) - offset;
            break;
    }
    return file_pos;
}

// sceIoRemove for Video ISO
int videoRemove(const char *file) {
    int res = sceIoRemove(file);

    // failed, retry with Video ISO
    if (res < 0) {
        int k1 = pspSdkSetK1(0);
        char *filename;
        char path[256];
        // redirect file to /ISO/VIDEO/ folder
        // redirect device (psp go)
        isovideo_dir[0] = file[0];
        isovideo_dir[1] = file[1];
        strcpy(path, isovideo_dir);
        // find file name
        filename = strrchr(file, '/');
        if (filename) {
            strcat(path, filename);
        }
        // find .mp4 extension
        filename = strstr(path, ".iso.mp4");
        // replace with .iso
        if (filename) {
            filename[4] = 0;
            // strcpy(filename, ".iso");
        }
        // retry sceIoRemove
        res = sceIoRemove(path);
        pspSdkSetK1(k1);

        if (res >= 0 && strcasecmp(g_mounted_iso, path) == 0) {
            // trigger reboot if we have deleted the currently mounted ISO
            sctrlKernelExitVSH(NULL);
        }
    }

    return res;
}

// determine if a given path is from /VIDEO/ folder
int is_video_path(const char *path) {
    video_dir[0] = path[0];
    video_dir[1] = path[1];
    return strncasecmp(path, video_dir, 10) == 0;
}

// determine if an opened file is a Virtual MP4
int is_video_file(SceUID fd) {
    return fd == FAKE_UID_XMB_VIDEO_ISO;
}

// determine if an opened folder is /VIDEO/
int is_video_folder(SceUID dd) {
    return dd == video_dd;
}
