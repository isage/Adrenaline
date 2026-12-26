/*
 * This file is part of PRO CFW.

 * PRO CFW is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.

 * PRO CFW is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with PRO CFW. If not, see <http://www.gnu.org/licenses/ .
 */

#include <string.h>

#include <pspdisplay.h>
#include <pspsdk.h>
#include <pspsysmem_kernel.h>

#include <cfwmacros.h>
#include <modulepatches.h>
#include <systemctrl.h>
#include <systemctrl_adrenaline.h>

#define _ADRENALINE_LOG_IMPL_
#include <adrenaline_log.h>

#include "../bits/ttystdio.h"
#include "adrenaline.h"
#include "externs.h"
#include "ge_bridge.h"
#include "modulepatches.h"

PSP_MODULE_INFO("Pentazemin", 0x1007, 1, 0);

// Previous Module Start Handler
static STMOD_HANDLER previous = NULL;
static SYSBOOT_HANDLER sysboot_previous = NULL;

static int MusicPlayerPowerTickThread(SceSize _args, void *_argp) {
    while (1) {
        if (sceKernelFindModuleByName("music_player_module") != NULL) {
            sctrlSendAdrenalineCmd(ADRENALINE_VITA_CMD_POWER_LOCK, 0);
        } else {
            sctrlSendAdrenalineCmd(ADRENALINE_VITA_CMD_POWER_UNLOCK, 0);
        }

        sceKernelDelayThread(10 * 1000 * 1000);
    }

    return 0;
}

static void PentazeminOnSystemBooted(void) {
    initAdrenalineInfo();
    PatchVolatileMemBug();

    // Set fake framebuffer so that cwcheat can be displayed
    if (g_adrenaline->pops_mode) {
        sceDisplaySetFrameBuf(
            (void *)NATIVE_FRAMEBUFFER, PSP_SCREEN_LINE, PSP_DISPLAY_PIXEL_FORMAT_8888,
            PSP_DISPLAY_SETBUF_NEXTFRAME
        );
        memset((void *)NATIVE_FRAMEBUFFER, 0, SCE_PSPEMU_FRAMEBUFFER_SIZE);
    } else {
        sctrlSendAdrenalineCmd(ADRENALINE_VITA_CMD_RESUME_POPS, 0);
    }
    sctrlSendAdrenalineCmd(ADRENALINE_VITA_CMD_APP_STARTED, 0);

    if (sysboot_previous != NULL) {
        sysboot_previous();
    }

    SceUID thid = sceKernelCreateThread(
        "MusicPlayerPowerTick", MusicPlayerPowerTickThread, 0x10, 0x400, 0, NULL
    );
    if (thid < 0) {
        logmsg("[ERROR]: Failed to create music player power tick thread\n");
    } else {
        int res = sceKernelStartThread(thid, 0, NULL);
        if (res < 0) {
            logmsg("[ERROR]: Failed to start music player power tick thread\n");
            sceKernelDeleteThread(thid);
        }
    }
}

static int PentazeminOnModuleStart(SceModule *mod) {
    char *modname = mod->modname;

    patchGeBridgeModules(mod);

    if (strcmp(modname, "sceLowIO_Driver") == 0) {
        // Protect pops memory
        if (sceKernelApplicationType() == PSP_INIT_KEYCONFIG_POPS) {
            sceKernelAllocPartitionMemory(6, "", PSP_SMEM_Addr, 0x80000, (void *)0x09F40000);
        }

        memset((void *)0x49F40000, 0, 0x80000);
        memset((void *)0xABCD0000, 0, 0x1B0);

        PatchLowIODriver2(mod);

    } else if (strcmp(modname, "sceLoadExec") == 0) {
        PatchLoadExec(mod);

    } else if (strcmp(modname, "scePower_Service") == 0) {
        PatchPowerService(mod);
        PatchPowerService2(mod);

    } else if (strcmp(modname, "sceChkreg") == 0) {
        PatchChkreg(mod);

    } else if (strcmp(modname, "sceMesgLed") == 0) {
        PatchMesgLed(mod);

    } else if (strcmp(modname, "sceUmd_driver") == 0) {
        PatchUmdDriver(mod);

    } else if (strcmp(modname, "sceMeCodecWrapper") == 0) {
        PatchMeCodecWrapper(mod);

    } else if (strcmp(modname, "sceUtility_Driver") == 0) {
        PatchUtility(mod);

    } else if (strcmp(modname, "sceUSBCam_Driver") == 0) {
        PatchUSBCamDriver(mod);

    } else if (strcmp(modname, "sceImpose_Driver") == 0) {
        PatchImposeDriver(mod);

    } else if (strcmp(modname, "sceSAScore") == 0) {
        PatchSasCore(mod);

    } else if (strcmp(modname, "scePops_Manager") == 0) {
        PatchPopsMgr(mod);

    } else if (strcmp(modname, "pops") == 0) {
        PatchPops(mod);

    } else if (strcmp(modname, "sceAvcodec_wrapper") == 0) {
        PatchMeVideo(mod);
        PatchMpegbase(mod);

    } else if (strcmp(modname, "sceVideocodec_Driver") == 0) {
        PatchMeVideo(mod);

    } else if (strcmp(modname, "sceVaudio_driver") == 0) {
        PatchVaudio(mod);

    } else if (strcmp(modname, "sysconf_plugin_module") == 0) {
        PatchSysconfPlugin(mod);

    } else if (strcmp(modname, "CWCHEATPRX") == 0) {
        PatchCwCheatPlugin(mod);

    } else if (strcmp(modname, "VLF_Module") == 0) {
        PatchVlfLib(mod);
    }

    // Forward to previous Handler
    if (previous) {
        return previous(mod);
    }

    return 0;
}

// Boot Time Entry Point
int module_start(SceSize args, void *argp) {
    logInit("ms0:/log_pentazemin.txt");
    logmsg("Pentazemin started...\n");

    PatchSysmem();
    PatchLoaderCore();
    PatchIoFileMgr();
    PatchMemlmd();
    PatchMemUnlock();
    sctrlFlushCache();

    // initialize Adrenaline Layer
    initAdrenaline();
    initGeBridge();

    // Register Module Start Handler
    previous = sctrlHENSetStartModuleHandler(PentazeminOnModuleStart);
    sysboot_previous = sctrlHENSetSystemBootedHandler(PentazeminOnSystemBooted);

    if (g_config.patch_stdio) {
        tty_init();
    }

    // Return Success
    return 0;
}
