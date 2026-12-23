#include "chd_port.h"

#include <stdint.h>
#include <string.h>

typedef union {
    struct {
        size_t bytes;
    } info;
    max_align_t alignment;
} chd_port_header;

static chd_port_alloc_fn g_allocate;
static chd_port_free_fn g_release;
static void *g_ctx;
static size_t g_live;
static size_t g_peak;
static size_t g_blocks;

int chd_port_configure(chd_port_alloc_fn alloc, chd_port_free_fn release, void *context) {
    if (g_blocks || !alloc || !release) {
        return -1;
    }
    g_allocate = alloc;
    g_release = release;
    g_ctx = context;
    g_live = 0;
    g_peak = 0;
    return 0;
}

size_t chd_port_live_bytes(void) {
    return g_live;
}

size_t chd_port_peak_bytes(void) {
    return g_peak;
}

void *chd_port_malloc(size_t bytes) {
    if (!g_allocate || bytes > SIZE_MAX - sizeof(chd_port_header) || bytes > SIZE_MAX - g_live) {
        return NULL;
    }
    chd_port_header *h = g_allocate(g_ctx, sizeof(chd_port_header) + (bytes ? bytes : 1));
    if (!h) {
        return NULL;
    }
    h->info.bytes = bytes;
    g_live += bytes;
    g_blocks++;
    if (g_live > g_peak) {
        g_peak = g_live;
    }
    return h + 1;
}

void chd_port_free(void *ptr) {
    if (!ptr) {
        return;
    }
    chd_port_header *h = (chd_port_header *)ptr - 1;
    g_live -= h->info.bytes;
    g_blocks--;
    g_release(g_ctx, h);
}

void *chd_port_calloc(size_t count, size_t bytes) {
    if (bytes && count > SIZE_MAX / bytes) {
        return NULL;
    }
    size_t n = count * bytes;
    void *p = chd_port_malloc(n);
    if (p) {
        memset(p, 0, n);
    }
    return p;
}

void *chd_port_realloc(void *ptr, size_t bytes) {
    if (!ptr) {
        return chd_port_malloc(bytes);
    }
    if (!bytes) {
        chd_port_free(ptr);
        return NULL;
    }
    size_t old_bytes = ((chd_port_header *)ptr - 1)->info.bytes;
    void *p = chd_port_malloc(bytes);
    if (!p) {
        return NULL;
    }
    memcpy(p, ptr, old_bytes < bytes ? old_bytes : bytes);
    chd_port_free(ptr);
    return p;
}
