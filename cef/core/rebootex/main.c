#include <string.h>

#include <bootloadex.h>
#include <bootloadex_ark.h>
#include <cfwmacros.h>
#include <systemctrl.h>
#include <systemctrl_epi.h>
#include <systemctrl_se.h>

RebootexConfigEPI *g_rebootex_config = (RebootexConfigEPI *)REBOOTEX_CONFIG;
SEConfigEPI *g_cfw_config = (SEConfigEPI *)EPI_CONFIG_ADDR;

int pspemuLfatOpenEPI(BootFile *file) {
    int ret = -1;
    char *p = file->name;

    if (strcmp(p, "pspbtcnf.bin") == 0) {
        switch (g_rebootex_config->bootfileindex) {
            case BOOT_MODE_NORMAL:
                file->name = "/kd/pspbtjnf.bin";
                break;

            case BOOT_MODE_INFERNO:
                file->name = "/kd/pspbtknf.bin";
                break;

            case BOOT_MODE_MARCH33:
                file->name = "/kd/pspbtlnf.bin";
                break;

            case BOOT_MODE_ME:
                file->name = "/kd/pspbtnnf.bin";
                break;

            case BOOT_MODE_NP9660:
                file->name = "/kd/pspbtmnf.bin";
                break;

            case BOOT_MODE_RECOVERY:
                file->name = "/kd/pspbtrnf.bin";
                g_rebootex_config->bootfileindex = BOOT_MODE_NORMAL;
                break;

            case BOOT_MODE_OE_LEGACY:
                {
                    if (g_cfw_config->umd_mode == ISO_MODE_INFERNO) {
                        g_rebootex_config->bootfileindex = BOOT_MODE_INFERNO;
                        file->name = "/kd/pspbtknf.bin";
                    } else if (g_cfw_config->umd_mode == ISO_MODE_MARCH33) {
                        g_rebootex_config->bootfileindex = BOOT_MODE_MARCH33;
                        file->name = "/kd/pspbtlnf.bin";
                    } else if (g_cfw_config->umd_mode == ISO_MODE_ME) {
                        g_rebootex_config->bootfileindex = BOOT_MODE_ME;
                        file->name = "/kd/pspbtnnf.bin";
                    } else if (g_cfw_config->umd_mode == ISO_MODE_NP9660) {
                        g_rebootex_config->bootfileindex = BOOT_MODE_NP9660;
                        file->name = "/kd/pspbtmnf.bin";
                    } else {
                        g_rebootex_config->bootfileindex = BOOT_MODE_INFERNO;
                        file->name = "/kd/pspbtknf.bin";
                    }
                    break;
                }

            case BOOT_MODE_VSHUMD:
                g_rebootex_config->bootfileindex = BOOT_MODE_INFERNO;
                file->name = "/kd/pspbtknf.bin";
                break;
        }
    }

    return ret;
}

BootLoadExConfig g_bleconf = {
    .boot_type = TYPE_REBOOTEX,
    .boot_storage = FLASH_BOOT,
    .extra_io.vita_io = {.redirect_flash = 0, .pspemuLfatOpenExtra = &pspemuLfatOpenEPI}
};

// Entry Point
int cfwBoot(int arg1, int arg2, int arg3, int arg4, int arg5, int arg6, int arg7) {
    g_bleconf.rtm_mod.before = g_rebootex_config->module_after;
    g_bleconf.rtm_mod.buffer = g_rebootex_config->buf;
    g_bleconf.rtm_mod.size = g_rebootex_config->size;
    g_bleconf.rtm_mod.flags = g_rebootex_config->flags;
    // Configure
    configureBoot(&g_bleconf);

    // scan for reboot functions
    findBootFunctions();

    // patch reboot buffer
    patchBootVita();

    // Forward Call
    return sceBoot(arg1, arg2, arg3, arg4, arg5, arg6, arg7);
}
