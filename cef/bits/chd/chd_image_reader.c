#include "chd_image_reader.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>

#ifdef CHD_PORTABLE_ALLOC
#include "chd_port.h"
#define IR_MALLOC(sz) chd_port_malloc(sz)
#define IR_CALLOC(n, sz) chd_port_calloc((n), (sz))
#define IR_FREE(p) chd_port_free(p)
#else
#define IR_MALLOC(sz) malloc(sz)
#define IR_CALLOC(n, sz) calloc((n), (sz))
#define IR_FREE(p) free(p)
#endif

#ifdef __PSP__
#include <pspiofilemgr.h>
#ifdef CHD_KERNEL_PRX
#include <pspthreadman_kernel.h>
#define IR_PSP_OPEN_FLAGS (PSP_O_RDONLY | 0xF0000)
#else
#define IR_PSP_OPEN_FLAGS PSP_O_RDONLY
#endif

/* PSP newlib off_t is 32-bit; use the SDK's 64-bit file seek API. */
_Static_assert(sizeof(SceOff) == 8, "PSP file offset must be 64-bit");

#define IR_IO_BLOCK_SHIFT 14u
#define IR_IO_BLOCK_SIZE (1u << IR_IO_BLOCK_SHIFT)
#define IR_IO_MAX_SLOTS 8u

typedef struct {
    SceUID fd;
    int64_t pos;
    int64_t disk_pos;
    int64_t size;
    int disk_pos_valid;
    int size_valid;
    unsigned char *io_buf;
    uint32_t io_slots;
    uint32_t io_clock;
    uint64_t io_blk[IR_IO_MAX_SLOTS];
    uint32_t io_len[IR_IO_MAX_SLOTS];
    uint32_t io_stamp[IR_IO_MAX_SLOTS];
    uint8_t io_valid[IR_IO_MAX_SLOTS];
} psp_file;

static uint64_t psp_size(void *file) {
    psp_file *f = (psp_file *)file;
    if (f->size_valid) {
        return (uint64_t)f->size;
    }
    SceOff n = sceIoLseek(f->fd, 0, PSP_SEEK_END);
    if (n < 0) {
        f->disk_pos_valid = 0;
        return UINT64_MAX;
    }
    f->disk_pos = (int64_t)n;
    f->disk_pos_valid = 1;
    f->size = (int64_t)n;
    f->size_valid = 1;
    return (uint64_t)n;
}

static size_t psp_read_direct(psp_file *f, unsigned char *p, size_t total) {
    size_t done = 0;
    if (f->pos < 0) {
        return 0;
    }
    if (!f->disk_pos_valid || f->disk_pos != f->pos) {
        SceOff s = sceIoLseek(f->fd, (SceOff)f->pos, PSP_SEEK_SET);
        if (s < 0) {
            f->disk_pos_valid = 0;
            return 0;
        }
        f->disk_pos = (int64_t)s;
        f->disk_pos_valid = 1;
    }
    while (done < total) {
        size_t n = total - done;
        if (n > INT_MAX) {
            n = INT_MAX;
        }
        int got = sceIoRead(f->fd, p + done, (SceSize)n);
        if (got <= 0) {
            if (got < 0) {
                f->disk_pos_valid = 0;
            }
            break;
        }
        done += (size_t)got;
        f->disk_pos += (int64_t)got;
        f->pos += (int64_t)got;
    }
    return done;
}

static size_t psp_read(void *dst, size_t size, size_t count, void *file) {
    psp_file *f = (psp_file *)file;
    size_t total, done = 0;
    unsigned char *p = dst;
    if (!size || count > SIZE_MAX / size) {
        return 0;
    }
    total = size * count;
    if (!total) {
        return 0;
    }
    if (!f->io_buf || f->io_slots == 0) {
        return psp_read_direct(f, p, total) / size;
    }
    if (f->pos < 0) {
        return 0;
    }

    while (done < total) {
        uint64_t blk = (uint64_t)f->pos >> IR_IO_BLOCK_SHIFT;
        size_t in_blk = (size_t)((uint64_t)f->pos & (IR_IO_BLOCK_SIZE - 1u));
        uint32_t slot = 0;
        int hit = 0;
        for (uint32_t i = 0; i < f->io_slots; i++) {
            if (f->io_valid[i] && f->io_blk[i] == blk) {
                slot = i;
                hit = 1;
                break;
            }
        }
        if (!hit) {
            uint32_t oldest = UINT32_MAX;
            for (uint32_t i = 0; i < f->io_slots; i++) {
                if (!f->io_valid[i]) {
                    slot = i;
                    break;
                }
                if (f->io_stamp[i] < oldest) {
                    oldest = f->io_stamp[i];
                    slot = i;
                }
            }
            int64_t blk_off = (int64_t)(blk << IR_IO_BLOCK_SHIFT);
            if (!f->disk_pos_valid || f->disk_pos != blk_off) {
                SceOff s = sceIoLseek(f->fd, (SceOff)blk_off, PSP_SEEK_SET);
                if (s < 0) {
                    f->disk_pos_valid = 0;
                    break;
                }
                f->disk_pos = (int64_t)s;
                f->disk_pos_valid = 1;
            }
            unsigned char *sbuf = f->io_buf + (size_t)slot * IR_IO_BLOCK_SIZE;
            uint32_t got_blk = 0;
            int io_err = 0;
            while (got_blk < IR_IO_BLOCK_SIZE) {
                int got = sceIoRead(f->fd, sbuf + got_blk, (SceSize)(IR_IO_BLOCK_SIZE - got_blk));
                if (got < 0) {
                    f->disk_pos_valid = 0;
                    io_err = 1;
                    break;
                }
                if (got == 0) {
                    break;
                }
                got_blk += (uint32_t)got;
                f->disk_pos += (int64_t)got;
            }
            if (io_err) {
                f->io_valid[slot] = 0;
                break;
            }
            f->io_blk[slot] = blk;
            f->io_len[slot] = got_blk;
            f->io_valid[slot] = 1;
        }
        if (++f->io_clock == 0) {
            for (uint32_t i = 0; i < f->io_slots; i++) {
                f->io_stamp[i] = 0;
            }
            f->io_clock = 1;
        }
        f->io_stamp[slot] = f->io_clock;
        if (in_blk >= f->io_len[slot]) {
            break;
        }
        size_t avail = f->io_len[slot] - in_blk;
        size_t take = total - done;
        if (take > avail) {
            take = avail;
        }
        memcpy(p + done, f->io_buf + (size_t)slot * IR_IO_BLOCK_SIZE + in_blk, take);
        done += take;
        f->pos += (int64_t)take;
    }
    return done / size;
}

static int psp_seek(void *file, int64_t offset, int whence) {
    psp_file *f = (psp_file *)file;
    int64_t target;
    switch (whence) {
        case SEEK_SET:
            target = offset;
            break;
        case SEEK_CUR:
            target = f->pos + offset;
            break;
        case SEEK_END:
            {
                uint64_t sz = psp_size(f);
                if (sz == UINT64_MAX) {
                    return -1;
                }
                target = (int64_t)sz + offset;
                break;
            }
        default:
            return -1;
    }
    if (target < 0) {
        return -1;
    }
    f->pos = target;
    return 0;
}

static int psp_close(void *file) {
    psp_file *f = (psp_file *)file;
    int result = sceIoClose(f->fd);
    IR_FREE(f->io_buf);
    IR_FREE(f);
    return result;
}

static const core_file_callbacks psp_io = {psp_size, psp_read, psp_close, psp_seek};
#endif

#define IR_MAX_SLOTS 8u

struct image_reader {
    chd_file *chd;
    unsigned char *buffer;
    uint64_t bytes;
    uint64_t sector_count;
    uint32_t hunk_bytes;
    uint32_t unit_stride;
    uint32_t unit_data_offset;
    uint32_t units_per_hunk;
    uint32_t slot_count;
    uint32_t lru_clock;
    uint32_t slot_hunk[IR_MAX_SLOTS];
    uint32_t slot_stamp[IR_MAX_SLOTS];
    uint8_t slot_valid[IR_MAX_SLOTS];
#ifdef __PSP__
    psp_file *psp_handle;
#endif
};

/* Diagnostic stages: 1=io_open, 2=chd_open, 3=header, 4=alloc, 5=chd_read */
static int g_last_err_stage = 0;
static int g_last_err_detail = 0;

void image_get_last_error(int *stage, int *detail) {
    if (stage) {
        *stage = g_last_err_stage;
    }
    if (detail) {
        *detail = g_last_err_detail;
    }
}

static int finish_open(image_reader **out, chd_file *chd) {
    const chd_header *h = chd_get_header(chd);
    image_reader *r;
    uint32_t unit_stride = 0;
    uint32_t units_per_hunk = 0;
    uint64_t sector_count = 0;

    if (!h || h->version != 5 || !h->logicalbytes || !h->hunkbytes || !h->unitbytes
        || h->hunkbytes > 512u * 1024u) {
        g_last_err_stage = 3;
        if (!h) {
            g_last_err_detail = -1;
        } else if (h->version != 5) {
            g_last_err_detail = (int)h->version;
        } else {
            g_last_err_detail = (int)h->hunkbytes;
        }
        chd_close(chd);
        return -2;
    }

    if (h->unitbytes <= IMAGE_SECTOR_BYTES) {
        /* Standard DVD/raw CHD (unitbytes=2048) or sub-sector unit (e.g. 512/1024). */
        if ((IMAGE_SECTOR_BYTES % h->unitbytes) != 0 || (h->hunkbytes % IMAGE_SECTOR_BYTES) != 0
            || (h->logicalbytes % IMAGE_SECTOR_BYTES) != 0) {
            g_last_err_stage = 3;
            g_last_err_detail = (int)h->unitbytes;
            chd_close(chd);
            return -2;
        }
        unit_stride = IMAGE_SECTOR_BYTES;
        units_per_hunk = h->hunkbytes / IMAGE_SECTOR_BYTES;
        sector_count = h->logicalbytes / IMAGE_SECTOR_BYTES;
    } else {
        /* CD-mode CHD (e.g. chdman createcd: unitbytes=2448, hunkbytes=8*2448). */
        if (h->hunkbytes < h->unitbytes || (h->hunkbytes % h->unitbytes) != 0 || h->unitcount == 0
            || h->unitcount > UINT64_MAX / IMAGE_SECTOR_BYTES) {
            g_last_err_stage = 3;
            g_last_err_detail = (int)h->unitbytes;
            chd_close(chd);
            return -2;
        }
        unit_stride = h->unitbytes;
        units_per_hunk = h->hunkbytes / h->unitbytes;
        sector_count = h->unitcount;
    }

    if (!sector_count || !units_per_hunk || (sector_count - 1) / units_per_hunk > UINT32_MAX) {
        g_last_err_stage = 3;
        g_last_err_detail = (int)h->hunkbytes;
        chd_close(chd);
        return -2;
    }

    r = IR_CALLOC(1, sizeof(*r));
    if (!r) {
        g_last_err_stage = 4;
        g_last_err_detail = 1;
        chd_close(chd);
        return -3;
    }
    r->buffer = IR_MALLOC(h->hunkbytes);
    if (!r->buffer) {
        g_last_err_stage = 4;
        g_last_err_detail = 2;
        IR_FREE(r);
        chd_close(chd);
        return -3;
    }
    r->chd = chd;
    r->sector_count = sector_count;
    r->bytes = sector_count * IMAGE_SECTOR_BYTES;
    r->hunk_bytes = h->hunkbytes;
    r->unit_stride = unit_stride;
    r->unit_data_offset = 0;
    r->units_per_hunk = units_per_hunk;
    r->slot_count = 1;
#ifdef __PSP__
    r->psp_handle = NULL;
#endif

    /* For CD-mode CHDs (unitbytes > 2048, e.g. 2448), detect whether 2048-byte
     * ISO9660 sector data sits at offset 0 (chdman createcd from .iso / MODE1),
     * offset 16 (MODE1_RAW/2352), or offset 24 (MODE2_FORM1/2352) via PVD sector 16. */
    if (r->unit_stride > IMAGE_SECTOR_BYTES && r->sector_count > 16u) {
        uint32_t pvd_hunk = (uint32_t)(16u / r->units_per_hunk);
        uint32_t pvd_unit = (uint32_t)(16u % r->units_per_hunk);
        if (chd_read(r->chd, pvd_hunk, r->buffer) == CHDERR_NONE) {
            const unsigned char *u = r->buffer + (size_t)pvd_unit * r->unit_stride;
            if (memcmp(u + 1, "CD001", 5) == 0) {
                r->unit_data_offset = 0;
            } else if (r->unit_stride >= 16u + IMAGE_SECTOR_BYTES
                       && memcmp(u + 16 + 1, "CD001", 5) == 0) {
                r->unit_data_offset = 16u;
            } else if (r->unit_stride >= 24u + IMAGE_SECTOR_BYTES
                       && memcmp(u + 24 + 1, "CD001", 5) == 0) {
                r->unit_data_offset = 24u;
            }
            r->slot_hunk[0] = pvd_hunk;
            r->slot_stamp[0] = 1;
            r->slot_valid[0] = 1;
            r->lru_clock = 1;
        }
    }

    *out = r;
    return 0;
}

int image_open_callbacks(image_reader **out, const core_file_callbacks *io, void *file) {
    chd_file *chd = NULL;
    chd_error cerr;
    if (!out || !io || !io->fsize || !io->fread || !io->fseek || !io->fclose || !file) {
        return -1;
    }
    *out = NULL;
    cerr = chd_open_core_file_callbacks(io, file, CHD_OPEN_READ, NULL, &chd);
    if (cerr != CHDERR_NONE) {
        g_last_err_stage = 2;
        g_last_err_detail = (int)cerr;
        return -2;
    }
    return finish_open(out, chd);
}

int image_open_path(image_reader **out, const char *path) {
    if (!out || !path) {
        return -1;
    }
    *out = NULL;
    g_last_err_stage = 0;
    g_last_err_detail = 0;
#ifdef __PSP__
    psp_file *file = IR_CALLOC(1, sizeof(*file));
    if (!file) {
        g_last_err_stage = 4;
        g_last_err_detail = 0;
        return -3;
    }
#ifdef CHD_KERNEL_PRX
    SceUID fd = -1;
    for (int i = 0; i < 16; i++) {
        fd = sceIoOpen(path, IR_PSP_OPEN_FLAGS, 0);
        if (fd >= 0) {
            break;
        }
        sceKernelDelayThread(20000);
    }
    file->fd = fd;
#else
    file->fd = sceIoOpen(path, IR_PSP_OPEN_FLAGS, 0);
#endif
    if (file->fd < 0) {
        g_last_err_stage = 1;
        g_last_err_detail = (int)file->fd;
        IR_FREE(file);
        return -2;
    }
    file->pos = 0;
    file->disk_pos = 0;
    file->disk_pos_valid = 1;
    int rc = image_open_callbacks(out, &psp_io, file);
    if (rc == 0 && *out) {
        (*out)->psp_handle = file;
    }
    return rc;
#else
    chd_file *chd = NULL;
    chd_error cerr = chd_open(path, CHD_OPEN_READ, NULL, &chd);
    if (cerr != CHDERR_NONE) {
        g_last_err_stage = 2;
        g_last_err_detail = (int)cerr;
        return -2;
    }
    return finish_open(out, chd);
#endif
}

void image_close(image_reader *r) {
    if (!r) {
        return;
    }
#ifdef __PSP__
    r->psp_handle = NULL;
#endif
    chd_close(r->chd);
    IR_FREE(r->buffer);
    IR_FREE(r);
}

uint64_t image_byte_count(const image_reader *r) {
    return r ? r->bytes : 0;
}

uint64_t image_sector_count(const image_reader *r) {
    return image_byte_count(r) / IMAGE_SECTOR_BYTES;
}

int image_set_decoded_cache_budget(image_reader *r, size_t bytes) {
    if (!r) {
        return -1;
    }
    uint32_t slots = (uint32_t)(bytes / r->hunk_bytes);
    if (slots < 1u) {
        slots = 1u;
    }
    if (slots > IR_MAX_SLOTS) {
        slots = IR_MAX_SLOTS;
    }
    if (slots == r->slot_count) {
        return 0;
    }

    unsigned char *nbuf = IR_MALLOC((size_t)slots * r->hunk_bytes);
    if (!nbuf) {
        return -3;
    }
    IR_FREE(r->buffer);
    r->buffer = nbuf;
    r->slot_count = slots;
    r->lru_clock = 0;
    memset(r->slot_valid, 0, sizeof(r->slot_valid));
    return 0;
}

int image_set_io_cache_budget(image_reader *r, size_t bytes) {
    if (!r) {
        return -1;
    }
#ifdef __PSP__
    psp_file *f = r->psp_handle;
    if (!f) {
        return 0;
    }
    uint32_t slots = (uint32_t)(bytes / IR_IO_BLOCK_SIZE);
    if (slots > IR_IO_MAX_SLOTS) {
        slots = IR_IO_MAX_SLOTS;
    }
    if (slots == f->io_slots) {
        return 0;
    }
    if (slots == 0) {
        IR_FREE(f->io_buf);
        f->io_buf = NULL;
        f->io_slots = 0;
        memset(f->io_valid, 0, sizeof(f->io_valid));
        return 0;
    }
    unsigned char *nbuf = IR_MALLOC((size_t)slots * IR_IO_BLOCK_SIZE);
    if (!nbuf) {
        return -3;
    }
    IR_FREE(f->io_buf);
    f->io_buf = nbuf;
    f->io_slots = slots;
    f->io_clock = 0;
    memset(f->io_valid, 0, sizeof(f->io_valid));
    return 0;
#else
    (void)bytes;
    return 0;
#endif
}

static uint32_t pick_slot(image_reader *r, uint32_t hunk, int *hit) {
    uint32_t best = 0;
    uint32_t oldest = UINT32_MAX;
    for (uint32_t i = 0; i < r->slot_count; i++) {
        if (r->slot_valid[i] && r->slot_hunk[i] == hunk) {
            *hit = 1;
            return i;
        }
    }
    *hit = 0;
    for (uint32_t i = 0; i < r->slot_count; i++) {
        if (!r->slot_valid[i]) {
            return i;
        }
        if (r->slot_stamp[i] < oldest) {
            oldest = r->slot_stamp[i];
            best = i;
        }
    }
    return best;
}

int image_read(image_reader *r, uint64_t offset, void *dst, size_t bytes) {
    unsigned char *p = dst;
    if (!r || (bytes && !dst) || offset > r->bytes || bytes > r->bytes - offset) {
        return -1;
    }
    while (bytes) {
        uint32_t hunk;
        size_t inside;
        size_t n;
        if (r->unit_stride == IMAGE_SECTOR_BYTES && r->unit_data_offset == 0) {
            hunk = (uint32_t)(offset / r->hunk_bytes);
            inside = (size_t)(offset % r->hunk_bytes);
            n = r->hunk_bytes - inside;
        } else {
            uint64_t sector = offset / IMAGE_SECTOR_BYTES;
            size_t in_sector = (size_t)(offset % IMAGE_SECTOR_BYTES);
            uint32_t unit_in_hunk = (uint32_t)(sector % r->units_per_hunk);
            hunk = (uint32_t)(sector / r->units_per_hunk);
            inside = (size_t)unit_in_hunk * r->unit_stride + r->unit_data_offset + in_sector;
            n = IMAGE_SECTOR_BYTES - in_sector;
        }
        if (n > bytes) {
            n = bytes;
        }
        int hit = 0;
        uint32_t slot = pick_slot(r, hunk, &hit);
        unsigned char *slot_buf = r->buffer + (size_t)slot * r->hunk_bytes;
        if (!hit) {
            chd_error cerr;
            r->slot_valid[slot] = 0;
            cerr = chd_read(r->chd, hunk, slot_buf);
            if (cerr != CHDERR_NONE) {
                g_last_err_stage = 5;
                g_last_err_detail = (int)cerr;
                return -4;
            }
            r->slot_hunk[slot] = hunk;
            r->slot_valid[slot] = 1;
        }
        if (++r->lru_clock == 0) {
            for (uint32_t i = 0; i < r->slot_count; i++) {
                r->slot_stamp[i] = 0;
            }
            r->lru_clock = 1;
        }
        r->slot_stamp[slot] = r->lru_clock;
        memcpy(p, slot_buf + inside, n);
        p += n;
        offset += n;
        bytes -= n;
    }
    return 0;
}

int image_read_sectors(image_reader *r, uint64_t lba, size_t count, void *dst) {
    if (lba > UINT64_MAX / IMAGE_SECTOR_BYTES || count > SIZE_MAX / IMAGE_SECTOR_BYTES) {
        return -1;
    }
    return image_read(r, lba * IMAGE_SECTOR_BYTES, dst, count * IMAGE_SECTOR_BYTES);
}

int image_set_cache_budget(image_reader *r, size_t bytes) {
    if (!r) {
        return -1;
    }
    return chd_set_cache_budget(r->chd, bytes) == CHDERR_NONE ? 0 : -3;
}

size_t image_get_cache_budget(const image_reader *r) {
    return r ? chd_get_cache_budget(r->chd) : 0;
}

void image_get_cache_stats(const image_reader *r, uint64_t *hits, uint64_t *misses) {
    chd_get_cache_stats(r ? r->chd : NULL, hits, misses);
}

int image_read_some(image_reader *r, uint64_t offset, void *dst, size_t count) {
    if (!r || count > INT_MAX || (count && !dst)) {
        return -1;
    }
    if (offset >= r->bytes) {
        return 0;
    }
    if (count > r->bytes - offset) {
        count = (size_t)(r->bytes - offset);
    }
    int rc = image_read(r, offset, dst, count);
    return rc ? rc : (int)count;
}

int image_is_alive(const image_reader *r) {
    if (!r) {
        return 0;
    }
#ifdef __PSP__
    if (!r->psp_handle || r->psp_handle->fd < 0) {
        return 0;
    }
    SceOff pos = sceIoLseek(r->psp_handle->fd, 0, PSP_SEEK_CUR);
    if (pos < 0) {
        r->psp_handle->disk_pos_valid = 0;
        return 0;
    }
    r->psp_handle->disk_pos = (int64_t)pos;
    r->psp_handle->disk_pos_valid = 1;
    return 1;
#else
    return 1;
#endif
}
