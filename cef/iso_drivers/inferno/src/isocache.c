#include <string.h>

#include <pspiofilemgr.h>
#include <pspkernel.h>
#include <pspsdk.h>
#include <pspsysevent.h>
#include <pspsysmem.h>
#include <psputilsforkernel.h>

#include <cfwmacros.h>
#include <infernoctrl.h>
#include <systemctrl.h>
#include <systemctrl_se.h>

#include <adrenaline_log.h>

#include "inferno.h"

static u32 read_call = 0;
static u32 read_hit = 0;
static u32 read_missed = 0;

static u32 cache_on = 0;

static SceUID cache_ctrl = -1;
static SceUID g_cache_mem = -1;

#define NR_CACHE_REQ 8
#define CACHE_MINIMUM_THRESHOLD (16 * 1024)

// #define CACHE_TEST 1
#undef CACHE_TEST

static u32 cache_policy = INFERNO_CACHE_DISABLED;

typedef struct ISOCacheRequest {
    u32 pos;
    int len;
} ISOCacheRequest;

static ISOCacheRequest g_cache_request[NR_CACHE_REQ];
static int g_cache_request_idx = 0;

typedef struct ISOCache {
    char *buf;
    int bufsize;
    u32 pos; /* -1 = invalid */
    int age;
} ISOCache;

static ISOCache *g_caches = NULL;
static int g_caches_num = 0, g_caches_cap = 0;

static inline int is_within_range(u32 pos, u32 start, int len) {
    if (start != (u32)-1 && pos >= start && pos < start + len) {
        return 1;
    }

    return 0;
}

static int binary_search(const ISOCache *caches, size_t n, u32 pos) {
    int low = 0;
    int high = n - 1;

    while (low <= high) {
        int mid = (low + high) / 2;

        if (is_within_range(pos, caches[mid].pos, caches[mid].bufsize)) {
            return mid;
        } else if (pos < caches[mid].pos) {
            high = mid - 1;
        } else {
            low = mid + 1;
        }
    }

    return -1;
}

static ISOCache *get_matched_buffer(u32 pos) {
    int cache_pos = binary_search(g_caches, g_caches_num, pos);

    if (cache_pos == -1) {
        return NULL;
    }

    return &g_caches[cache_pos];
}

static int get_hit_caches(u32 pos, int len, char *data, ISOCache **last_cache) {
    ISOCache *cache = NULL;

    *last_cache = NULL;

    u32 cur;
    for (cur = pos; cur < pos + len;) {
        *last_cache = cache;
        cache = get_matched_buffer(cur);

        if (cache == NULL) {
            break;
        }

        int read_len = MIN(len - (cur - pos), cache->pos + cache->bufsize - cur);

        if (data != NULL) {
            memcpy(data + cur - pos, cache->buf + cur - cache->pos, read_len);
        }

        cur += read_len;
        cache->age = -1;
    }

    if (cache == NULL) {
        return -1;
    }

    read_hit += len;

    return cur - pos;
}

static void update_cache_info(void) {
    if (cache_policy != INFERNO_CACHE_LRU) {
        return;
    }

    for (int i = 0; i < g_caches_num; ++i) {
        if (g_caches[i].pos != (u32)-1) {
            g_caches[i].age++;
        }
    }
}

static ISOCache *get_retiring_cache(void) {
    int retiring = 0;

    // invalid cache first
    for (int i = 0; i < g_caches_num; ++i) {
        if (g_caches[i].pos == (u32)-1) {
            retiring = i;
            goto exit;
        }
    }

    if (cache_policy == INFERNO_CACHE_LRU) {
        for (int i = 0; i < g_caches_num; ++i) {
            if (g_caches[i].age > g_caches[retiring].age) {
                retiring = i;
            }
        }
    } else if (cache_policy == INFERNO_CACHE_RR) {
        if (g_caches_num == 0) {
            logmsg("[ERROR]: %s: `g_caches_num` is zero\n", __func__);
            return NULL;
        } else {
            retiring = sctrlKernelRand() % g_caches_num;
        }
    }

exit:
    return &g_caches[retiring];
}

static void disable_cache(ISOCache *cache) {
    if (cache == NULL) {
        return;
    }

    cache->pos = (u32)-1;
    cache->age = -1;
    cache->bufsize = 0;
}

static void reorder_iso_cache(int idx) {
    ISOCache tmp;

    if (idx < 0 || idx >= g_caches_num) {
        logmsg("[ERROR]: %s: wrong idx\n", __func__);
        return;
    }

    memmove(&tmp, &g_caches[idx], sizeof(g_caches[idx]));
    memmove(&g_caches[idx], &g_caches[idx + 1], sizeof(g_caches[idx]) * (g_caches_num - idx - 1));

    int i;
    for (i = 0; i < g_caches_num - 1; ++i) {
        if (g_caches[i].pos >= tmp.pos) {
            break;
        }
    }

    memmove(&g_caches[i + 1], &g_caches[i], sizeof(g_caches[idx]) * (g_caches_num - i - 1));
    memmove(&g_caches[i], &tmp, sizeof(tmp));
}

static int add_cache(IoReadArg *arg) {
    int read_len, ret;
    IoReadArg cache_arg;
    ISOCache *cache, *last_cache;
    u32 cur;

    int len = arg->size;
    u32 pos = arg->offset;
    char *data = (char *)arg->address;

    for (cur = pos; cur < pos + len;) {
        if (data == NULL) {
            ret = get_hit_caches(cur, len - (cur - pos), NULL, &last_cache);
        } else {
            ret = get_hit_caches(cur, len - (cur - pos), data + cur - pos, &last_cache);
        }

        if (ret >= 0) {
            cur += ret;
            continue;
        }

        if (last_cache != NULL) {
            if (pos + len <= last_cache->pos + last_cache->bufsize) {
                logmsg("[ERROR]: %s: error pos\n", __func__);
                asm("break");
            }

            cur = last_cache->pos + last_cache->bufsize;
        }

        cache = get_retiring_cache();
        disable_cache(cache);
        cache_arg.offset = cur & (~(64 - 1));
        cache_arg.address = (u8 *)cache->buf;
        cache_arg.size = g_caches_cap;

        ret = iso_read(&cache_arg);

        if (ret > 0) {
            cache->pos = cache_arg.offset;
            cache->age = -1;
            cache->bufsize = ret;

            read_len = MIN(len - (cur - pos), cache->pos + cache->bufsize - cur);

            if (data != NULL) {
                memcpy(data + cur - pos, cache->buf + cur - cache->pos, read_len);
            }

            cur += read_len;
            reorder_iso_cache(cache - g_caches);
        } else if (ret == 0) {
            // EOF reached, time to exit
            reorder_iso_cache(cache - g_caches);
            break;
        } else {
            reorder_iso_cache(cache - g_caches);
            logmsg3("[DEBUG]: %s: read -> 0x%08X\n", __func__, ret);
            return ret;
        }
    }

    return cur - pos;
}

static void process_request(void) {
    IoReadArg cache_arg;

    if (g_cache_request_idx <= 0) {
        return;
    }

    g_cache_request_idx--;
    int pos = g_cache_request[g_cache_request_idx].pos;
    int len = g_cache_request[g_cache_request_idx].len;

    cache_arg.size = len;
    cache_arg.offset = pos;
    cache_arg.address = NULL;

    add_cache(&cache_arg);
}

#ifdef CACHE_TEST
void cache_test(IoReadArg *arg) {
    IoReadArg testarg;
    int ret;

    u32 cur = 0;
    testarg.size = MIN(16 * 1024, arg->size - cur);
    SceUID memid = sceKernelAllocPartitionMemory(
        1, "infernoCacheTest", PSP_SMEM_High, testarg.size + 64, NULL
    );

    if (memid < 0) {
        asm("break 1");
        return;
    }

    testarg.address = sceKernelGetBlockHeadAddr(memid);
    testarg.address = (void *)(((u32)testarg.address & (~(64 - 1))) + 64);
    memset(testarg.address, 0, testarg.size);

    while (cur < arg->size) {
        testarg.size = MIN(16 * 1024, arg->size - cur);
        testarg.offset = arg->offset + cur;
        ret = iso_read(&testarg);

        if (ret == 0) {
            if (cur != arg->size) {
                char buf[256];

                sprintf(
                    buf, "%s: 0x%08X <%d> unexpected EOF for %d bytes\n", __func__,
                    (uint)testarg.offset, (int)testarg.size, cur
                );
                sceIoWrite(2, buf, strlen(buf));
                asm("break 2");
            }

            break;
        }

        if (ret < 0 || 0 != memcmp(arg->address + cur, testarg.address, ret)) {
            char buf[256];

            sprintf(
                buf, "%s: 0x%08X <%d> cache error at pos 0x%08X, status %d\n", __func__,
                (uint)arg->offset, (int)arg->size, arg->offset + cur, ret
            );
            sceIoWrite(2, buf, strlen(buf));

            sprintf(
                buf, "%s: cbuf: 0x%08X tbuf: 0x%08X\n", __func__, (uint)arg->address + cur,
                (int)testarg.address
            );
            sceIoWrite(2, buf, strlen(buf));
            asm("break 3");
            break;
        }

        cur += ret;
    }

    sceKernelFreePartitionMemory(memid);
}
#endif

int iso_cache_read(IoReadArg *arg) {
    ISOCache *last_cache;

    if (!cache_on) {
        return iso_read(arg);
    }

    char *data = (char *)arg->address;
    u32 pos = arg->offset;
    int len = arg->size;
    int ret = get_hit_caches(pos, len, data, &last_cache);

    if (ret < 0) {
#if 0
		{
			char buf[256];

			sprintf(buf, "%s: 0x%08X <%d>\n", __func__, (uint)arg->offset, (int)arg->size);
			sceIoWrite(2, buf, strlen(buf));
		}
#endif

        // abandon the caching, because the bufsize is too small
        // if we cache it then random access performance will be hurt
        if (arg->size < MIN(CACHE_MINIMUM_THRESHOLD, (u32)g_caches_cap)) {
            return iso_read(arg);
        }

        ret = add_cache(arg);
        read_missed += len;
    } else {
        // we have to sleep a bit to prevent mystery freeze in KHBBS (from worldmap to location)
        // it's caused by caching too fast
        // tested NFS Carbon: Own the city, seems delaying 100 wasn't enough...
        sceKernelDelayThread(MAX(512, len / 16));
    }

#ifdef CACHE_TEST
    cache_test(arg);
#endif

    read_call += len;
    process_request();
    update_cache_info();

    return ret;
}

int infernoCacheInit(int cache_size, int cache_num, int partition) {
    // prevent ISO cache in homebrew
    int apitype = sceKernelInitApitype();
    if (apitype == PSP_INIT_APITYPE_MS2 || apitype == PSP_INIT_APITYPE_EF2) {
        return 0;
    }

    if (cache_size == 0) { // disable cache
        sceKernelFreePartitionMemory(cache_ctrl);
        sceKernelFreePartitionMemory(g_cache_mem);
        cache_ctrl = -1;
        g_cache_mem = -1;
        cache_on = 0;
        return 0;
    }

    // Cache already on
    if (cache_on) {
        return 0;
    }

    // cache policy not set
    if (cache_policy == INFERNO_CACHE_DISABLED) {
        return -10;
    }

    SceUID memid;
    int i;
    ISOCache *cache;
    void *pbuf;

    g_caches_num = cache_num;
    g_caches_cap = cache_size;

    if (g_caches_cap % 0x200 != 0) {
        return -1;
    }

    memid = sceKernelAllocPartitionMemory(
        partition, "infernoCacheCtl", PSP_SMEM_High, g_caches_num * sizeof(g_caches[0]), NULL
    );
    cache_ctrl = memid;

    if (memid < 0) {
        logmsg("[ERROR]: %s: `sctrlKernelAllocPartitionMemory` -> 0x%08X\n", __func__, memid);
        return -2;
    }

    g_caches = sceKernelGetBlockHeadAddr(memid);

    if (g_caches == NULL) {
        return -3;
    }

    memid = sceKernelAllocPartitionMemory(
        partition, "infernoCache", PSP_SMEM_High, g_caches_cap * g_caches_num + 64, NULL
    );
    g_cache_mem = memid;

    if (memid < 0) {
        logmsg("[ERROR]: %s: `sctrlKernelAllocPartitionMemory` -> 0x%08X\n", __func__, memid);
        return -4;
    }

    pbuf = sceKernelGetBlockHeadAddr(memid);
    pbuf = (void *)(((u32)pbuf & (~(64 - 1))) + 64);

    for (i = 0; i < g_caches_num; ++i) {
        cache = &g_caches[i];
        cache->buf = pbuf + i * g_caches_cap;
        disable_cache(cache);
    }

    cache_on = 1;

    extern int (*iso_reader)(IoReadArg *args);
    iso_reader = &iso_cache_read;

    return 0;
}

int infernoCacheAdd(u32 pos, int len) {
    if (!cache_on) {
        return -1;
    }

    if (g_cache_request_idx < (int)NELEMS(g_cache_request)) {
        g_cache_request[g_cache_request_idx].pos = pos;
        g_cache_request[g_cache_request_idx].len = len;
        g_cache_request_idx++;

#if 0
		{
			char buf[256];

			sprintf(buf, "%s: 0x%08X <%d> added\n", __func__, pos, len);
			sceIoWrite(2, buf, strlen(buf));
		}
#endif

        return 0;
    }

    // TOO BUSY
    return -2;
}

// call @EPI-InfernoDriver:CacheCtrl,0x5CC24481@
#ifdef DEBUG
#include <stdio.h>
void isocache_stat(int reset) {
    char buf[256];
    int i, used;

    sprintf(buf, "caches stat:\n");
    sceIoWrite(2, buf, strlen(buf));

    for (i = 0, used = 0; i < g_caches_num; ++i) {
        if (g_caches[i].pos != (u32)-1) {
            used++;
        }

        sprintf(
            buf, "%d: 0x%08X size %d age %02d address 0x%08X\n", i + 1, (uint)g_caches[i].pos,
            g_caches[i].bufsize, g_caches[i].age, (int)g_caches[i].buf
        );
        sceIoWrite(2, buf, strlen(buf));
    }

    sprintf(
        buf, "%dKB per cache, %d caches policy %d\n", g_caches_cap / 1024, g_caches_num,
        (int)cache_policy
    );
    sceIoWrite(2, buf, strlen(buf));

    if (read_call == 0) {
        sprintf(
            buf, "hit percent: %02d%%/%02d%%, [%d/%d/%d]\n", (int)(0), (int)(0), (int)read_hit,
            (int)read_missed, (int)read_call
        );
    } else {
        sprintf(
            buf, "hit percent: %02d%%/%02d%%, [%d/%d/%d]\n", (int)(100 * read_hit / read_call),
            (int)(100 * read_missed / read_call), (int)read_hit, (int)read_missed, (int)read_call
        );
    }

    sceIoWrite(2, buf, strlen(buf));
    sprintf(buf, "%d caches used(%02d%%)\n", used, 100 * used / g_caches_num);
    sceIoWrite(2, buf, strlen(buf));

    if (reset) {
        read_call = read_hit = read_missed = 0;
    }
}
#else
void isocache_stat(int reset) {}
#endif

// call @EPI-InfernoDriver:CacheCtrl,0xC0736FD6@
void infernoCacheSetPolicy(int policy) {
    cache_policy = policy;
}

void infernoCacheInvalidate(void) {
    g_cache_request_idx = 0;

    if (!cache_on || g_caches == NULL) {
        return;
    }

    for (int i = 0; i < g_caches_num; ++i) {
        disable_cache(&g_caches[i]);
    }
}
