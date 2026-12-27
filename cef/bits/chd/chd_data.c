#include "chd_data.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>

#ifdef CHD_DATA_KERNEL
#include <pspinit.h>
#include <pspintrman.h>
#include <pspiofilemgr.h>
#include <psploadcore.h>
#include <pspsdk.h>
#include <pspsysmem_kernel.h>
#include <pspthreadman_kernel.h>

#include <adrenaline_log.h>

#include "chd_port.h"

#ifndef PSP_MEMORY_PARTITION_KERNEL
#define PSP_MEMORY_PARTITION_KERNEL 1
#endif

#define CD_CALLOC(n, sz) chd_port_calloc((n), (sz))
#define CD_FREE(p) chd_port_free(p)

static SceUID g_chd_heap = -1;
static SceSize g_chd_heap_size = 0;
static SceUID g_chd_sema = -1;

static void chd_kernel_lock(void) {
    if (g_chd_sema < 0) {
        SceUID s = sceKernelCreateSema("ChdDataSema", 0, 1, 1, NULL);
        if (s >= 0) {
            int intr = sceKernelCpuSuspendIntr();
            if (g_chd_sema < 0) {
                g_chd_sema = s;
                s = -1;
            }
            sceKernelCpuResumeIntr(intr);
            if (s >= 0) {
                sceKernelDeleteSema(s);
            }
        }
    }
    if (g_chd_sema >= 0) {
        sceKernelWaitSema(g_chd_sema, 1, NULL);
    }
}

static void chd_kernel_unlock(void) {
    if (g_chd_sema >= 0) {
        sceKernelSignalSema(g_chd_sema, 1);
    }
}

static void chd_log_err(const char *tag, int code, const char *path) {
    int stage = 0;
    int detail = 0;
    image_get_last_error(&stage, &detail);
    (void)tag;
    (void)code;
    (void)path;
    (void)stage;
    (void)detail;
    logmsg(
        "[ERROR]: chd(%s): rc=%d(0x%08X) stage=%d detail=%d(0x%08X) heap=%d/%u live=%u peak=%u path=%s\n",
        tag ? tag : "chd", code, (unsigned int)code, stage, detail, (unsigned int)detail,
        (int)g_chd_heap, (unsigned int)g_chd_heap_size,
        (unsigned int)chd_port_live_bytes(), (unsigned int)chd_port_peak_bytes(),
        path ? path : ""
    );
}

static void *chd_kalloc(void *ctx, size_t bytes) {
    (void)ctx;
    if (g_chd_heap < 0) {
        return NULL;
    }
    return sceKernelAllocHeapMemory(g_chd_heap, (SceSize)bytes);
}

static void chd_kfree(void *ctx, void *ptr) {
    (void)ctx;
    if (g_chd_heap >= 0 && ptr) {
        sceKernelFreeHeapMemory(g_chd_heap, ptr);
    }
}

static int chd_kernel_ensure_heap(void) {
    if (g_chd_heap >= 0) {
        return 0;
    }

    static const SceSize vsh_sizes[] = {320 * 1024, 256 * 1024, 224 * 1024, 192 * 1024};
    static const SceSize np9660_sizes[] = {288 * 1024, 256 * 1024, 224 * 1024, 192 * 1024};
    static const SceSize game_sizes[] = {448 * 1024, 384 * 1024, 320 * 1024, 256 * 1024};
    const SceSize *sizes;
    size_t count;
    if (sceKernelApplicationType() == PSP_INIT_KEYCONFIG_VSH) {
        sizes = vsh_sizes;
        count = sizeof(vsh_sizes) / sizeof(vsh_sizes[0]);
    } else if (sceKernelFindModuleByName("sceNp9660_driver") != NULL) {
        /* Sony's np9660.prx already occupies extra Partition 1 RAM; keep ChdHeap lean
         * so heavy games (e.g. GTA VCS) still have Partition 1 headroom for their modules. */
        sizes = np9660_sizes;
        count = sizeof(np9660_sizes) / sizeof(np9660_sizes[0]);
    } else {
        sizes = game_sizes;
        count = sizeof(game_sizes) / sizeof(game_sizes[0]);
    }
    for (size_t i = 0; i < count; i++) {
        g_chd_heap = sceKernelCreateHeap(PSP_MEMORY_PARTITION_KERNEL, sizes[i], 1, "ChdHeap");
        if (g_chd_heap >= 0) {
            g_chd_heap_size = sizes[i];
            break;
        }
    }
    if (g_chd_heap < 0) {
        g_chd_heap_size = 0;
        return -3;
    }

    if (chd_port_configure(chd_kalloc, chd_kfree, NULL) != 0) {
        if (chd_port_live_bytes() == 0) {
            sceKernelDeleteHeap(g_chd_heap);
            g_chd_heap = -1;
            g_chd_heap_size = 0;
        }
        return -3;
    }
    return 0;
}

typedef struct {
    image_reader **out;
    const char *path;
    int rc;
} chd_open_stack_args;

static int chd_open_on_extended_stack(void *argp) {
    chd_open_stack_args *a = (chd_open_stack_args *)argp;
    a->rc = image_open_path(a->out, a->path);
    return 0;
}
#else
#define CD_CALLOC(n, sz) calloc((n), (sz))
#define CD_FREE(p) free(p)
#endif

struct chd_data {
    image_reader *reader;
};

int chd_data_is_path(const char *path) {
    if (!path) {
        return 0;
    }
    size_t n = strlen(path);
    if (n < 4) {
        return 0;
    }
    const char *s = path + n - 4;
    return s[0] == '.' && (s[1] == 'c' || s[1] == 'C')
           && (s[2] == 'h' || s[2] == 'H') && (s[3] == 'd' || s[3] == 'D');
}

int chd_data_open(chd_data **out, const char *path) {
    if (!out) {
        return -1;
    }
    *out = NULL;
    if (!path) {
        return -1;
    }

#ifdef CHD_DATA_KERNEL
    chd_kernel_lock();
    if (chd_kernel_ensure_heap() != 0) {
        chd_log_err("heap", -3, path);
        chd_kernel_unlock();
        return -3;
    }
#endif

    chd_data *disc = CD_CALLOC(1, sizeof(*disc));
    if (!disc) {
#ifdef CHD_DATA_KERNEL
        chd_log_err("alloc", -3, path);
        chd_kernel_unlock();
#endif
        return -3;
    }

#ifdef CHD_DATA_KERNEL
    chd_open_stack_args args = {&disc->reader, path, -1};
    int stack_rc =
        sceKernelExtendKernelStack(0x8000, (void (*)(void *))chd_open_on_extended_stack, &args);
    if (stack_rc < 0) {
        args.rc = -1;
        stack_rc =
            sceKernelExtendKernelStack(0x5000, (void (*)(void *))chd_open_on_extended_stack, &args);
    }
    int rc = (stack_rc < 0) ? stack_rc : args.rc;
    if (rc) {
        chd_log_err(stack_rc < 0 ? "stack" : "open", rc, path);
        CD_FREE(disc);
        chd_kernel_unlock();
        return rc;
    }
    *out = disc;
    chd_kernel_unlock();
    return 0;
#else
    int rc = image_open_path(&disc->reader, path);
    if (rc) {
        CD_FREE(disc);
        return rc;
    }
    *out = disc;
    return 0;
#endif
}

void chd_data_close(chd_data *disc) {
    if (!disc) {
        return;
    }
#ifdef CHD_DATA_KERNEL
    chd_kernel_lock();
#endif
    image_close(disc->reader);
    CD_FREE(disc);
#ifdef CHD_DATA_KERNEL
    chd_kernel_unlock();
#endif
}

uint64_t chd_data_sectors(const chd_data *disc) {
    return disc ? image_sector_count(disc->reader) : 0;
}

int chd_data_read(chd_data *disc, uint64_t offset, void *dst, size_t bytes) {
    if (!disc) {
        return -1;
    }
#ifdef CHD_DATA_KERNEL
    chd_kernel_lock();
    int rc = image_read_some(disc->reader, offset, dst, bytes);
    if (rc < 0) {
        chd_log_err("read", rc, NULL);
    }
    chd_kernel_unlock();
    return rc;
#else
    return image_read_some(disc->reader, offset, dst, bytes);
#endif
}

int chd_data_read_sectors(chd_data *disc, uint64_t lba, void *dst, size_t count) {
    if (!disc || count > (size_t)INT_MAX / IMAGE_SECTOR_BYTES
        || (count && !dst) || lba > UINT64_MAX / IMAGE_SECTOR_BYTES) {
        return -1;
    }
#ifdef CHD_DATA_KERNEL
    chd_kernel_lock();
    int bytes = image_read_some(
        disc->reader, lba * IMAGE_SECTOR_BYTES, dst, count * IMAGE_SECTOR_BYTES
    );
    if (bytes < 0) {
        chd_log_err("rsec", bytes, NULL);
    }
    chd_kernel_unlock();
#else
    int bytes = image_read_some(
        disc->reader, lba * IMAGE_SECTOR_BYTES, dst, count * IMAGE_SECTOR_BYTES
    );
#endif
    return bytes < 0 ? bytes : bytes / (int)IMAGE_SECTOR_BYTES;
}

int chd_data_set_cache_budget(chd_data *disc, size_t bytes) {
    if (!disc) {
        return -1;
    }
#ifdef CHD_DATA_KERNEL
    chd_kernel_lock();
    int rc = image_set_cache_budget(disc->reader, bytes);
    chd_kernel_unlock();
    return rc;
#else
    return image_set_cache_budget(disc->reader, bytes);
#endif
}

int chd_data_set_decoded_cache_budget(chd_data *disc, size_t bytes) {
    if (!disc) {
        return -1;
    }
#ifdef CHD_DATA_KERNEL
    chd_kernel_lock();
    int rc = image_set_decoded_cache_budget(disc->reader, bytes);
    chd_kernel_unlock();
    return rc;
#else
    return image_set_decoded_cache_budget(disc->reader, bytes);
#endif
}

int chd_data_set_io_cache_budget(chd_data *disc, size_t bytes) {
    if (!disc) {
        return -1;
    }
#ifdef CHD_DATA_KERNEL
    chd_kernel_lock();
    int rc = image_set_io_cache_budget(disc->reader, bytes);
    chd_kernel_unlock();
    return rc;
#else
    return image_set_io_cache_budget(disc->reader, bytes);
#endif
}

int chd_data_is_alive(const chd_data *disc) {
    if (!disc) {
        return 0;
    }
#ifdef CHD_DATA_KERNEL
    chd_kernel_lock();
    int alive = image_is_alive(disc->reader);
    chd_kernel_unlock();
    return alive;
#else
    return image_is_alive(disc->reader);
#endif
}

void chd_data_kernel_shutdown(void) {
#ifdef CHD_DATA_KERNEL
    chd_kernel_lock();
    if (g_chd_heap >= 0 && chd_port_live_bytes() == 0) {
        sceKernelDeleteHeap(g_chd_heap);
        g_chd_heap = -1;
        g_chd_heap_size = 0;
    }
    chd_kernel_unlock();
#endif
}
