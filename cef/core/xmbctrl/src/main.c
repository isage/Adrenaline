
/*
    Adrenaline, XmbControl
    Copyright (C) 2011, Total_Noob
    Copyright (C) 2011, Frostegater
    Copyright (C) 2011, codestation
    Copyright (C) 2025, GrayJack

    main.c: XmbControl main code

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
#include <psputility_sysparam.h>

#include <cfwmacros.h>
#include <systemctrl.h>
#include <systemctrl_epi.h>
#include <vshctrl.h>

#define _ADRENALINE_LOG_IMPL_
#define _ADRENALINE_LOG_USE_PAF_
#include <adrenaline_log.h>

#include "utils.h"
#include "xmbctrl.h"

#include "list.h"
#include "options.h"
#include "plugins.h"

PSP_MODULE_INFO("EPI-XmbControl", 0x0007, 1, 0);

int g_psp_model;
SEConfigEPI g_cfw_config;

GetItem g_menu_items[] = {
    { 2, 0,          "CPU/BUS clock speed in XMB", 0, 0,       &g_cfw_config.vsh_cpu_speed},
    { 3, 0, "CPU/BUS clock speed in PSP game/app", 0, 0,       &g_cfw_config.app_cpu_speed},
    { 4, 0,                   "UMDemu ISO driver", 0, 0,            &g_cfw_config.umd_mode},
    { 5, 0,          "Skip Sony logo on coldboot", 1, 0,           &g_cfw_config.skip_logo},
    { 6, 0,          "Skip Sony logo on gameboot", 1, 0, &g_cfw_config.skip_game_boot_logo},
    { 7, 0,     "Hide corrupt icons in game menu", 1, 0,        &g_cfw_config.hide_corrupt},
    { 8, 0,              "Hide DLCs in game menu", 1, 0,           &g_cfw_config.hide_dlcs},
    { 9, 0,         "Hide PIC0/PIC1 in game menu", 1, 0,       &g_cfw_config.hide_pic0pic1},
    {10, 0,                    "Hide MAC address", 1, 0,       &g_cfw_config.hide_mac_addr},
    {11, 1,         "Hide CFW files in PSP games", 1, 0,   &g_cfw_config.no_hide_cfw_files},
    {12, 0,    "Autorun /PSP/GAME/BOOT/EBOOT.PBP", 1, 0,     &g_cfw_config.startup_program},
    {13, 0,                     "Fake VSH Region", 1, 0,         &g_cfw_config.fake_region},
    {14, 0,         "Extended screen colors mode", 1, 0,     &g_cfw_config.extended_colors},
    {15, 0,                    "Use Sony PSP OSK", 1, 0,     &g_cfw_config.use_sony_psposk},
    {16, 1,                  "Memory Stick Cache", 1, 0,         &g_cfw_config.no_ms_cache},
    {17, 1,                        "NoDRM engine", 1, 0,     &g_cfw_config.no_nodrm_engine},
    {18, 1,                    "XMB CFW Settings", 1, 0,    &g_cfw_config.no_xmb_cfw_items},
    {19, 0,                            "VSH Menu", 1, 0,            &g_cfw_config.vsh_menu},
    {20, 0,                  "High memory layout", 0, 1,         &g_cfw_config.high_memory},
    {21, 0,                "Fake max free memory", 0, 1,   &g_cfw_config.fake_max_free_mem},
    {22, 0,   "PSP game/app plugin RAM Partition", 0, 1, &g_cfw_config.psp_game_plugin_ram},
    {23, 0,                "Use Graphic Engine 2", 0, 1,             &g_cfw_config.use_ge2},
    {24, 0,                  "Use Media Engine 2", 0, 1,             &g_cfw_config.use_me2},
    {25, 0,      "Execute BOOT.BIN in UMDemu ISO", 0, 1,    &g_cfw_config.execute_boot_bin},
    {26, 0,            "Inferno ISO cache policy", 0, 1,           &g_cfw_config.iso_cache},
    {27, 0,            "Inferno ISO cache number", 0, 1,       &g_cfw_config.iso_cache_num},
    {28, 0,              "Inferno ISO cache size", 0, 1,      &g_cfw_config.iso_cache_size},
    {29, 0,   "UMDemu ISO seek time delay factor", 0, 1,            &g_cfw_config.umd_seek},
    {30, 0,  "UMDemu ISO read speed delay factor", 0, 1,           &g_cfw_config.umd_speed},
    {31, 0, "UMDemu ISO seek/read delay strategy", 0, 1,       &g_cfw_config.umd_sim_strat},
    {32, 0,                     "TTY redirection", 1, 1,     &g_cfw_config.tty_redirection},
    {33, 1,                         "XMB Plugins", 1, 1,      &g_cfw_config.no_xmb_plugins},
    {34, 1,                        "Game Plugins", 0, 1,     &g_cfw_config.no_game_plugins},
    {35, 1,                        "POPS Plugins", 0, 1,     &g_cfw_config.no_pops_plugins},
};

#define N_ITEMS (sizeof(g_menu_items) / sizeof(GetItem))

ItemOptions g_item_opts[] = {
    {0, NULL}, // None
    ITEM_OPT(g_plugins_options), // Plugins
    ITEM_OPT(g_cpuspeeds_options), // Clock VSH
    ITEM_OPT(g_cpuspeeds_options), // Clock Game
    ITEM_OPT(g_umd_driver_options), // UMD driver
    ITEM_OPT(g_boolean_options), // Skip ColdBoot logo
    ITEM_OPT(g_boolean_options), // Skip GameBoot logo
    ITEM_OPT(g_boolean_options), // Hide corrupt icons
    ITEM_OPT(g_boolean_options), // Hide DLCs in game menu
    ITEM_OPT(g_hide_pics_options), // Hide PIC0/PIC1.PNG in game menu
    ITEM_OPT(g_boolean_options), // Hide MAC address
    ITEM_OPT(g_boolean_options), // Hide CFW files in PSP games
    ITEM_OPT(g_boolean_options), // Autorun /PSP/GAME/BOOT/EBOOT.PBP
    ITEM_OPT(g_region_options), // Fake region
    ITEM_OPT(g_use_extended_color_option), // Use extended color
    ITEM_OPT(g_boolean_options), // Use Sony PSP OSK
    ITEM_OPT(g_boolean_options), // Memory Stick Cache
    ITEM_OPT(g_boolean_options), // Use NoDRM Engine
    ITEM_OPT(g_boolean_options), // XMB Control
    ITEM_OPT(g_vsh_menu_opt), // VSH Menu
    ITEM_OPT(g_highmem_options), // Force high memory layout
    ITEM_OPT(g_fake_free_mem), // Fake max free memory
    ITEM_OPT(g_psp_game_plugin_opt), // PSP game/app plugin RAM Partition
    ITEM_OPT(g_boolean_options), // Use Graphic Engine 2
    ITEM_OPT(g_boolean_options), // Use Media Engine 2
    ITEM_OPT(g_boolean_options), // Execute BOOT.BIN in Game
    ITEM_OPT(g_iso_cache_options), // ISO cache kind
    ITEM_OPT(g_iso_cache_num_options), // ISO cache number
    ITEM_OPT(g_iso_cache_size_options), // ISO cache size
    ITEM_OPT(g_iso_umd_seek_read_options), // ISO UMD seek delay
    ITEM_OPT(g_iso_umd_seek_read_options), // ISO UMD read speed delay
    ITEM_OPT(g_iso_umd_seek_read_strat_options), // ISO UMD read/seek strategy
    ITEM_OPT(g_boolean_options), // TTY redirection
    ITEM_OPT(g_boolean_options), // VSH/XMB Plugins
    ITEM_OPT(g_boolean_options), // Game Plugins
    ITEM_OPT(g_boolean_options), // POPS Plugins
};

TimeMachineOptions g_tm_paths[N_TM_OPTION] = {
    {  "6.61 ARK", "V661ARK/reboot.prx"},
    {"6.61 TN-V2",  "V661TN/reboot.prx"},
};

u8 g_tm_installs[N_TM_OPTION] = {0};
u8 g_num_tm_installs = 0;

static STMOD_HANDLER previous = NULL;
int g_num_items = N_ITEMS;

int g_needs_unload = 0;

// Modules that needs to unload
char *g_modules[] = {"game_plugin_module",         "msvideo_plugin_module",
                     "photo_browser_module",       "photo_main_plugin_module",
                     "photo_player_module",        "visualizer_module",
                     "music_parser_module",        "sceASFParser",
                     "music_player_module",        "sceFileParserBase_Module",
                     "content_browser_module",     "launcher_plugin_module",
                     "sceMGVideo_Service",         "mcore",
                     "sceFont_Library_ARIB",       "mp4msv_module",
                     "msvideo_main_plugin_module", "vsh_module",
                     "video_main_plugin_module",   "video_plugin_module"};

int OnModuleStart(SceModule *mod) {
    char *modname = mod->modname;
    u32 text_addr = mod->text_addr;
    u32 text_size = mod->text_size;

    if (paf_strcmp(modname, "sceVshSDPlugin_Module") == 0 && sctrlIsEfEnable()) {
        PatchIo(mod);
    }

    for (int i = 0; i < NELEMS(g_modules); i++) {
        if (paf_strcmp(modname, g_modules[i]) == 0) {
            PatchIo(mod);
        }
    }

    if (previous) {
        previous(mod);
    }

    if (paf_strcmp(modname, "vsh_module") == 0) {
        PatchVshMain(text_addr, text_size);

    } else if (paf_strcmp(modname, "sceVshAuthPlugin_Module") == 0) {
        PatchAuthPlugin(text_addr, text_size);

    } else if (paf_strcmp(modname, "sysconf_plugin_module") == 0) {
        PatchSysconfPlugin(text_addr, text_size);

    } else if (paf_strcmp(modname, "game_plugin_module") == 0) {
        PatchGamePlugin(mod);

    } else if (paf_strcmp(modname, "sceVshSDPlugin_Module") == 0 && sctrlIsEfEnable()) {
        PatchSavedataPlugin(mod);

    } else if (paf_strcmp(modname, "msvideo_main_plugin_module") == 0) {
        PatchVideoPlugin(mod);
    }

    return 0;
}

int module_start(SceSize args, void *argp) {
    logInit("ms0:/log_xmbctrl.txt");
    logmsg("XMBControl started...\n")

        g_psp_model = kuKernelGetModel();

    sctrlSEGetConfig((SEConfig *)&g_cfw_config);

    // Sanity check
    // `g_item_opts` always should have num of `g_menu_items` + 2
    if (NELEMS(g_menu_items) != (NELEMS(g_item_opts) - 2)) {
        logmsg("[ERROR]: CFW options not properly set\n");
        return -1;
    }

    previous = sctrlHENSetStartModuleHandler(OnModuleStart);

    vshgu_init();

    return 0;
}
