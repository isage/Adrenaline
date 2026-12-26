/*
    Adrenaline
    Copyright (C) 2016-2018, TheFloW
    Copyright (C) 2026 shoui520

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

#include <psp2/io/fcntl.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/sysmem.h>

#include <stdlib.h>
#include <string.h>

#include "main.h"
#include "msfs.h"
#include "states.h"
#include "savestate.h"
#include "gxm_ge/gxm_ge.h"
#include "../adrenaline_version.h"

#include "lz4/lz4.h"

#define LZ4_ACCELERATION 8

#define ERROR_BAD_STATE (-1)

// RAM is stored in blocks this big, so that saving needs little memory
#define CHUNK_SIZE  (1024 * 1024)
#define CHUNK_BOUND LZ4_COMPRESSBOUND(CHUNK_SIZE)

// PSP RAM is uncached here, which makes LZ4 crawl: chunks are packed and unpacked in normal memory
typedef struct {
    char plain[CHUNK_SIZE];
    uint32_t packed_size;
    char packed[CHUNK_BOUND];
} ChunkBuffer;

#define BUFFER_SIZE ((sizeof(ChunkBuffer) + 0xFFF) & ~0xFFF)

// Old states hold RAM as two halves. LZ4 can unpack a half over its own packed data
// when that data ends this far behind the unpacked end.
#define HALF_SIZE   (PSP_RAM_SIZE / 2)
#define HALF_MARGIN ((HALF_SIZE >> 8) + 64)

volatile int savestate_failed = 0;

static int writeAll(SceUID fd, const void *data, uint32_t size) {
    int res = sceIoWrite(fd, data, size);
    if (res < 0) {
        return res;
    }

    return ((uint32_t)res == size) ? 0 : ERROR_BAD_STATE;
}

static int readAll(SceUID fd, void *data, uint32_t size) {
    int res = sceIoRead(fd, data, size);
    if (res < 0) {
        return res;
    }

    return ((uint32_t)res == size) ? 0 : ERROR_BAD_STATE;
}

static int readAt(SceUID fd, uint32_t offset, void *data, uint32_t size) {
    SceOff pos = sceIoLseek(fd, offset, SCE_SEEK_SET);
    return (pos == (SceOff)offset) ? readAll(fd, data, size) : ERROR_BAD_STATE;
}

static ChunkBuffer *allocBuffer(SceUID *uid) {
    void *base = NULL;

    *uid = sceKernelAllocMemBlock("ScePspemuSavestateTemp", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW, BUFFER_SIZE, NULL);
    if (*uid < 0 || sceKernelGetMemBlockBase(*uid, &base) < 0) {
        return NULL;
    }

    return base;
}

static void freeBuffer(SceUID uid) {
    if (uid >= 0) {
        sceKernelFreeMemBlock(uid);
    }
}

// Every chunk is its packed size followed by the packed data
static int writeChunks(SceUID fd, const char *data, uint32_t size, ChunkBuffer *buffer) {
    while (size > 0) {
        uint32_t len = (size < CHUNK_SIZE) ? size : CHUNK_SIZE;

        sceClibMemcpy(buffer->plain, data, len);
        buffer->packed_size = LZ4_compress_fast(buffer->plain, buffer->packed, len, CHUNK_BOUND, LZ4_ACCELERATION);
        if (buffer->packed_size == 0) {
            return ERROR_BAD_STATE;
        }

        int res = writeAll(fd, &buffer->packed_size, sizeof(uint32_t) + buffer->packed_size);
        if (res < 0) {
            return res;
        }

        data += len;
        size -= len;
    }

    return 0;
}

static int readChunks(SceUID fd, char *data, uint32_t size, ChunkBuffer *buffer) {
    while (size > 0) {
        uint32_t len = (size < CHUNK_SIZE) ? size : CHUNK_SIZE;

        int res = readAll(fd, &buffer->packed_size, sizeof(uint32_t));
        if (res < 0) {
            return res;
        }

        if (buffer->packed_size == 0 || buffer->packed_size > CHUNK_BOUND) {
            return ERROR_BAD_STATE;
        }

        res = readAll(fd, buffer->packed, buffer->packed_size);
        if (res < 0) {
            return res;
        }

        if (LZ4_decompress_safe(buffer->packed, buffer->plain, buffer->packed_size, len) != (int)len) {
            return ERROR_BAD_STATE;
        }

        sceClibMemcpy(data, buffer->plain, len);

        data += len;
        size -= len;
    }

    return 0;
}

// Walk over the chunk sizes, so that a truncated file is refused before RAM is touched
static int checkChunks(SceUID fd, const AdrenalineStateHeader *header) {
    SceOff end = sceIoLseek(fd, 0, SCE_SEEK_END);
    uint32_t offset = header->ram_part1_offset;

    for (int i = 0; i < PSP_RAM_SIZE / CHUNK_SIZE; i++) {
        uint32_t packed = 0;

        int res = readAt(fd, offset, &packed, sizeof(uint32_t));
        if (res < 0) {
            return res;
        }

        if (packed == 0 || packed > CHUNK_BOUND) {
            return ERROR_BAD_STATE;
        }

        offset += sizeof(uint32_t) + packed;
    }

    return (offset == header->ram_part1_offset + header->ram_part1_size && offset <= end) ? 0 : ERROR_BAD_STATE;
}

static int checkHalves(SceUID fd, const AdrenalineStateHeader *header) {
    SceOff end = sceIoLseek(fd, 0, SCE_SEEK_END);

    if (header->ram_part1_size == 0 || header->ram_part1_size > HALF_SIZE ||
        header->ram_part2_size == 0 || header->ram_part2_size > HALF_SIZE) {
        return ERROR_BAD_STATE;
    }

    return ((SceOff)header->ram_part1_offset + header->ram_part1_size <= end &&
        (SceOff)header->ram_part2_offset + header->ram_part2_size <= end) ? 0 : ERROR_BAD_STATE;
}

/*
 * There is no room for a 32 MB buffer, so RAM itself holds the packed data: the upper half
 * is unpacked from the lower one, then the lower half is unpacked in place. The packed lower
 * half reaches a little into the upper one, which is kept in the buffer meanwhile.
 */
static int readHalves(SceUID fd, const AdrenalineStateHeader *header, char *ram, ChunkBuffer *buffer) {
    char *upper = ram + HALF_SIZE;

    int res = readAt(fd, header->ram_part2_offset, ram, header->ram_part2_size);
    if (res < 0) {
        return res;
    }

    if (LZ4_decompress_safe(ram, upper, header->ram_part2_size, HALF_SIZE) != HALF_SIZE) {
        return ERROR_BAD_STATE;
    }

    memcpy(buffer->plain, upper, HALF_MARGIN);

    char *packed = upper + HALF_MARGIN - header->ram_part1_size;
    res = readAt(fd, header->ram_part1_offset, packed, header->ram_part1_size);
    if (res < 0) {
        return res;
    }

    int unpacked = LZ4_decompress_safe(packed, ram, header->ram_part1_size, HALF_SIZE);
    memcpy(upper, buffer->plain, HALF_MARGIN);

    return (unpacked == HALF_SIZE) ? 0 : ERROR_BAD_STATE;
}

// The renderer keeps part of the PSP graphics state outside of PSP RAM
static int writeRendererState(SceUID fd, AdrenalineStateHeader *header, ChunkBuffer *buffer) {
    GxmGeStateBlock blocks[GXM_GE_STATE_BLOCKS];
    int count = gxmGeStateGetBlocks(blocks);

    header->ge_offset = 0;
    if (count == 0) {
        return 0;
    }

    uint32_t offset = (uint32_t)sceIoLseek(fd, 0, SCE_SEEK_CUR);

    for (int i = 0; i < count; i++) {
        int res = writeAll(fd, &blocks[i].size, sizeof(uint32_t));
        if (res >= 0) {
            res = writeChunks(fd, blocks[i].data, blocks[i].size, buffer);
        }
        if (res < 0) {
            return res;
        }
    }

    header->ge_offset = offset;
    return 0;
}

static int readRendererState(SceUID fd, const AdrenalineStateHeader *header, ChunkBuffer *buffer) {
    GxmGeStateBlock blocks[GXM_GE_STATE_BLOCKS];
    int count = gxmGeStateGetBlocks(blocks);

    if (count == 0 || sceIoLseek(fd, header->ge_offset, SCE_SEEK_SET) != (SceOff)header->ge_offset) {
        return ERROR_BAD_STATE;
    }

    for (int i = 0; i < count; i++) {
        uint32_t size = 0;

        int res = readAll(fd, &size, sizeof(uint32_t));
        if (res >= 0) {
            res = (size == blocks[i].size) ? readChunks(fd, blocks[i].data, size, buffer) : ERROR_BAD_STATE;
        }
        if (res < 0) {
            return res;
        }
    }

    return 0;
}

static int writeState(SceUID fd, SceAdrenaline *adrenaline, ChunkBuffer *buffer) {
    const char *ram = (char *)ScePspemuConvertAddress(0x88000000, KERMIT_INPUT_MODE, PSP_RAM_SIZE);

    AdrenalineStateHeader header;
    memset(&header, 0, sizeof(AdrenalineStateHeader));
    header.magic = ADRENALINE_SAVESTATE_MAGIC_CHUNKED;
    header.version = ADRENALINE_SAVESTATE_VERSION;
    header.screenshot_offset = sizeof(AdrenalineStateHeader);
    header.screenshot_size = SCREENSHOT_SIZE;
    header.descriptors_offset = header.screenshot_offset + header.screenshot_size;
    header.descriptors_size = MAX_DESCRIPTORS * sizeof(ScePspemuMsfsDescriptor);
    header.ram_part1_offset = header.descriptors_offset + header.descriptors_size;
    header.sp = adrenaline->sp;
    header.ra = adrenaline->ra;
    strcpy(header.title, adrenaline->title);

    sceIoLseek(fd, header.descriptors_offset, SCE_SEEK_SET);
    int res = writeAll(fd, ScePspemuMsfsGetFileDescriptors(), header.descriptors_size);
    if (res < 0) {
        return res;
    }

    res = writeChunks(fd, ram, PSP_RAM_SIZE, buffer);
    if (res < 0) {
        return res;
    }

    header.ram_part1_size = (uint32_t)sceIoLseek(fd, 0, SCE_SEEK_CUR) - header.ram_part1_offset;

    res = writeRendererState(fd, &header, buffer);
    if (res < 0) {
        return res;
    }

    // The header goes last: without it the file is not listed as a state
    sceIoLseek(fd, 0, SCE_SEEK_SET);
    return writeAll(fd, &header, sizeof(AdrenalineStateHeader));
}

int SaveState(SceAdrenaline *adrenaline) {
    char path[128];
    makeSaveStatePath(path, adrenaline->num);

    SceUID fd = sceIoOpen(path, SCE_O_WRONLY, 0777);
    if (fd < 0) {
        return fd;
    }

    SceUID buffer_uid;
    ChunkBuffer *buffer = allocBuffer(&buffer_uid);
    int res = ERROR_BAD_STATE;

    if (buffer) {
        res = gxmGeStatePark(0);
        if (res >= 0) {
            res = writeState(fd, adrenaline, buffer);
        }
        gxmGeStateResume(GXM_GE_STATE_KEPT);
    }

    freeBuffer(buffer_uid);
    sceIoClose(fd);

    if (res < 0) {
        sceIoRemove(path);
    }

    return res;
}

static int readState(SceUID fd, SceAdrenaline *adrenaline, ChunkBuffer *buffer) {
    AdrenalineStateHeader header;

    int res = readAt(fd, 0, &header, sizeof(AdrenalineStateHeader));
    if (res < 0) {
        return res;
    }

    int chunked = (header.magic == ADRENALINE_SAVESTATE_MAGIC_CHUNKED);
    if (!chunked && header.magic != ADRENALINE_SAVESTATE_MAGIC) {
        return ERROR_BAD_STATE;
    }

    if (header.descriptors_size != MAX_DESCRIPTORS * sizeof(ScePspemuMsfsDescriptor)) {
        return ERROR_BAD_STATE;
    }

    res = chunked ? checkChunks(fd, &header) : checkHalves(fd, &header);
    if (res < 0) {
        return res;
    }

    ScePspemuMsfsDescriptor *descriptors = malloc(header.descriptors_size);
    if (!descriptors) {
        return ERROR_BAD_STATE;
    }

    int has_ge_state = chunked && header.ge_offset != 0;

    res = readAt(fd, header.descriptors_offset, descriptors, header.descriptors_size);
    if (res >= 0) {
        res = gxmGeStatePark(has_ge_state);
    }

    // From here on RAM is replaced
    if (res >= 0) {
        char *ram = (char *)ScePspemuConvertAddress(0x88000000, KERMIT_OUTPUT_MODE, PSP_RAM_SIZE);

        if (chunked) {
            sceIoLseek(fd, header.ram_part1_offset, SCE_SEEK_SET);
            res = readChunks(fd, ram, PSP_RAM_SIZE, buffer);
        } else {
            res = readHalves(fd, &header, ram, buffer);
        }

        int ge_restored = has_ge_state && res >= 0 && readRendererState(fd, &header, buffer) >= 0;

        ScePspemuMsfsSetFileDescriptors(descriptors);

        // Set registers
        adrenaline->sp = header.sp;
        adrenaline->ra = header.ra;

        ScePspemuWritebackCache(ram, PSP_RAM_SIZE);
        gxmGeStateResume(ge_restored ? GXM_GE_STATE_RESTORED : GXM_GE_STATE_REPLACED);
    } else {
        gxmGeStateResume(GXM_GE_STATE_KEPT);
    }

    free(descriptors);

    return res;
}

int LoadState(SceAdrenaline *adrenaline) {
    char path[128];
    makeSaveStatePath(path, adrenaline->num);

    SceUID fd = sceIoOpen(path, SCE_O_RDONLY, 0);
    if (fd < 0) {
        return fd;
    }

    SceUID buffer_uid;
    ChunkBuffer *buffer = allocBuffer(&buffer_uid);
    int res = buffer ? readState(fd, adrenaline, buffer) : ERROR_BAD_STATE;

    freeBuffer(buffer_uid);
    sceIoClose(fd);

    return res;
}
