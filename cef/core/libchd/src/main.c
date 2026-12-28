/*
    Adrenaline libchd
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

#include <pspinit.h>
#include <pspkernel.h>

#include <systemctrl_se.h>

#define _ADRENALINE_LOG_IMPL_
#include <adrenaline_log.h>
#include <libchd.h>

PSP_MODULE_INFO(LIBCHD_MODULE_NAME, 0x1006, 1, 0);

int module_start(SceSize args, void *argp) {
    logInit("ms0:/log_libchd.txt");

    // Stay resident in VSH so vshctrl can enumerate/read .chd images (and VSHUMD mounts work).
    if (sceKernelApplicationType() == PSP_INIT_KEYCONFIG_VSH) {
        logmsg("libchd started (VSH)\n");
        return 0;
    }

    // Stay resident when loaded on-demand for a .chd path (e.g. ISO -> CHD swap).
    if (args > 0 && argp != NULL && ((const char *)argp)[args - 1] == '\0'
        && chd_is_path((const char *)argp)) {
        logmsg("libchd started (on-demand: %s)\n", (const char *)argp);
        return 0;
    }

    // Outside VSH, stay resident only when booting a .chd UMD image.
    const char *umdfile = sctrlSEGetUmdFile();
    if (umdfile != NULL && chd_is_path(umdfile)) {
        logmsg("libchd started (UMD: %s)\n", umdfile);
        return 0;
    }

    // Unload immediately to avoid occupying kernel RAM for non-CHD contexts.
    logmsg("libchd skipped (non-CHD context)\n");
    return 1;
}

int module_stop(SceSize args, void *argp) {
    (void)args;
    (void)argp;

    chd_data_kernel_shutdown();
    return 0;
}
