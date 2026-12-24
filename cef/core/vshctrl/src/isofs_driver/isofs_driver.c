#include <stdlib.h>
#include <string.h>

#include <psperror.h>
#include <pspiofilemgr.h>
#include <pspsdk.h>

#include <systemctrl_se.h>

#include "../bits/iso_common.h"
#include "isofs_driver/isofs_driver.h"

#define MAX_HANDLERS 32
#define SIZE_OF_SECTORS (SECTOR_SIZE * 8) + 64

static Iso9660DirectoryRecord g_main_record;
static FileHandle g_handlers[MAX_HANDLERS];
static u8 *g_sectors;

static int g_lastLBA, g_lastReadSize;

static int IsofsReadSectors(int lba, int nsectors, void *buf) {
    if (buf == g_sectors) {
        if (nsectors > 8) {
            return SCE_EFBIG;
        }
        memset(g_sectors + (nsectors * SECTOR_SIZE), 0, 64);
    }

    return Umd9660ReadSectors(lba, nsectors, buf);
}

static inline int SizeToSectors(int size) {
    int len = size / SECTOR_SIZE;
    if ((size % SECTOR_SIZE) != 0) {
        len++;
    }
    return len;
}

__attribute__((noinline)) static int GetFreeHandle() {
    // Lets ignore handler 0 to avoid problems with bad code...
    for (int i = 1; i < MAX_HANDLERS; i++) {
        if (g_handlers[i].opened == 0) {
            return i;
        }
    }

    return SCE_EMFILE;
}

static void UmdNormalizeName(char *filename) {
    char *p = strstr(filename, ";1");
    if (p) {
        *p = 0;
    }
}

static int GetPathAndName(char *fullpath, char *path, char *filename) {
    static char fullpath2[256];
    memset(fullpath2, 0, sizeof(fullpath2));
    strncpy(fullpath2, fullpath, sizeof(fullpath2) - 1);

    SceSize fullpath2_len = strnlen(fullpath2, sizeof(fullpath2));
    if (fullpath2_len == 0) {
        return SCE_EINVAL;
    }

    if (fullpath2[fullpath2_len - 1] == '/') {
        fullpath2[fullpath2_len - 1] = 0;
    }

    char *p = strrchr(fullpath2, '/');

    if (!p) {
        if (fullpath2_len + 1 > 32) {
            // filename too big for ISO9660
            return SCE_ENAMETOOLONG;
        }

        memset(path, 0, 256);
        UmdNormalizeName(fullpath2);
        strcpy(filename, fullpath2);

        return 0;
    }

    if (strlen(p + 1) + 1 > 32) {
        // filename too big for ISO9660
        return SCE_ENAMETOOLONG;
    }

    strcpy(filename, p + 1);
    p[1] = 0;

    if (fullpath2[0] == '/') {
        strcpy(path, fullpath2 + 1);
    } else {
        strcpy(path, fullpath2);
    }

    UmdNormalizeName(filename);

    return 0;
}

static int
FindFileLBA(char *filename, int lba, int dirSize, int isDir, Iso9660DirectoryRecord *retRecord) {
    char name[32];
    int oldDirLen = 0;
    int res;
    int remaining = 0;

    int pos = lba * SECTOR_SIZE;

    if (SizeToSectors(dirSize) <= 8) {
        res = IsofsReadSectors(lba, SizeToSectors(dirSize), g_sectors);
    } else {
        remaining = SizeToSectors(dirSize) - 8;
        res = IsofsReadSectors(lba, 8, g_sectors);
    }

    if (res < 0) {
        return res;
    }

    u8 *p = g_sectors;
    Iso9660DirectoryRecord *record = (Iso9660DirectoryRecord *)p;
    SceSize fi_offset = sizeof(Iso9660DirectoryRecord) - 1;
    while (1) {
        size_t offset = (size_t)(p - g_sectors);
        size_t buffer_end = SECTOR_SIZE * 8;

        if (offset >= buffer_end) {
            return SCE_EINVAL;
        }

        if (offset > buffer_end - fi_offset) {
            return SCE_EINVAL;
        }

        if (record->len_dr == 0) {
            if (SECTOR_SIZE - (pos % SECTOR_SIZE) <= oldDirLen) {
                p += (SECTOR_SIZE - (pos % SECTOR_SIZE));
                pos += (SECTOR_SIZE - (pos % SECTOR_SIZE));
                record = (Iso9660DirectoryRecord *)p;

                if (record->len_dr == 0) {
                    return SCE_ENOENT;
                }
            } else {
                return SCE_ENOENT;
            }

            offset = (size_t)(p - g_sectors);
            if (offset > buffer_end - fi_offset) {
                return SCE_EINVAL;
            }
        }

        if (record->len_dr < sizeof(Iso9660DirectoryRecord)
            || record->len_dr > buffer_end - offset) {
            return SCE_EINVAL;
        }

        if (record->len_fi > 32 || record->len_fi > record->len_dr - fi_offset) {
            return SCE_EINVAL;
        }

        if (record->fi == 0) {
            if (strcmp(filename, ".") == 0) {
                memcpy(retRecord, record, sizeof(Iso9660DirectoryRecord));
                return record->lsbStart;
            }
        } else if (record->fi == 1) {
            if (strcmp(filename, "..") == 0) {
                memcpy(retRecord, record, sizeof(Iso9660DirectoryRecord));
                return record->lsbStart;
            }
        } else {
            memset(name, 0, sizeof(name));
            memcpy(name, &record->fi, record->len_fi);
            UmdNormalizeName(name);

            if (strcmp(name, filename) == 0) {
                if (isDir) {
                    if (!(record->fileFlags & ISO9660_FILEFLAGS_DIR)) {
                        return SCE_ENOTDIR;
                    }
                }

                memcpy(retRecord, record, sizeof(Iso9660DirectoryRecord));
                return record->lsbStart;
            }
        }

        pos += record->len_dr;
        p += record->len_dr;
        oldDirLen = record->len_dr;
        record = (Iso9660DirectoryRecord *)p;

        if (remaining > 0) {
            int offset = (p - g_sectors);

            if ((offset + sizeof(Iso9660DirectoryRecord) + 0x60) >= (8 * SECTOR_SIZE)) {
                lba += (offset / SECTOR_SIZE);

                res = IsofsReadSectors(lba, 8, g_sectors);
                if (res < 0) {
                    return res;
                }

                if (offset >= (8 * SECTOR_SIZE)) {
                    remaining -= 8;
                } else {
                    remaining -= 7;
                }

                p = g_sectors + (offset % SECTOR_SIZE);
                record = (Iso9660DirectoryRecord *)p;
            }
        }
    }

    return -1;
}

static int FindPathLBA(char *path, Iso9660DirectoryRecord *retRecord) {
    char curdir[32];
    int level = 0;

    int lba = g_main_record.lsbStart;
    memcpy(retRecord, &g_main_record, sizeof(Iso9660DirectoryRecord));

    char *p = strchr(path, '/');
    char *curpath = path;

    while (p) {
        if (p - curpath + 1 > 32) {
            return SCE_ENAMETOOLONG;
        }

        memset(curdir, 0, sizeof(curdir));
        strncpy(curdir, curpath, p - curpath);

        if (strcmp(curdir, ".") == 0) {

        } else if (strcmp(curdir, "..") == 0) {
            level--;
        } else {
            level++;
        }

        if (level > 8) {
            return SCE_EINVAL;
        }

        lba = FindFileLBA(curdir, lba, retRecord->lsbDataLength, 1, retRecord);
        if (lba < 0) {
            return lba;
        }

        curpath = p + 1;
        p = strchr(curpath, '/');
    }

    return lba;
}

int isofs_init() {
    // Already INIT
    if (g_sectors != NULL) {
        return 0;
    }
    g_sectors = oe_malloc(SIZE_OF_SECTORS);
    if (!g_sectors) {
        return -1;
    }

    memset(g_sectors, 0, SIZE_OF_SECTORS);

    int res = IsofsReadSectors(0x10, 1, g_sectors);
    if (res < 0) {
        isofs_exit();
        return res;
    }

    if (memcmp(g_sectors + 1, "CD001", 5) != 0) {
        isofs_exit();
        return SCE_EINVAL;
    }

    memcpy(&g_main_record, g_sectors + 0x9C, sizeof(Iso9660DirectoryRecord));
    memset(g_handlers, 0, sizeof(g_handlers));

    g_lastLBA = -1;
    g_lastReadSize = 0;

    return 0;
}

int isofs_fastinit() {
    // Already INIT
    if (g_sectors != NULL) {
        return 0;
    }

    g_sectors = oe_malloc(SIZE_OF_SECTORS);
    if (!g_sectors) {
        return -1;
    }

    memset(g_sectors, 0, SIZE_OF_SECTORS);

    memset(&g_main_record, 0, sizeof(Iso9660DirectoryRecord));
    memset(g_handlers, 0, sizeof(g_handlers));

    g_lastLBA = -1;
    g_lastReadSize = 0;

    return 0;
}

int isofs_init_with(const char *isopath) {
    // drop the previously opened ISO
    iso_close();
    strncpy(g_iso_fn, isopath, sizeof(g_iso_fn) - 1);

    return isofs_init();
}

int isofs_exit() {
    if (g_sectors) {
        oe_free(g_sectors);
        g_sectors = NULL;
    }

    g_lastLBA = -1;
    g_lastReadSize = 0;

    return 0;
}

int isofs_reset() {
    memset(&g_main_record, 0, sizeof(Iso9660DirectoryRecord));
    memset(g_handlers, 0, sizeof(g_handlers));

    g_lastLBA = -1;
    g_lastReadSize = 0;

    return 0;
}

int isofs_open(const char *file, int flags, SceMode mode) {
    Iso9660DirectoryRecord record;
    static char fullpath[256], path[256], filename[32];

    int res, lba, i;
    int notallowedflags = PSP_O_WRONLY | PSP_O_APPEND | PSP_O_CREAT | PSP_O_TRUNC | PSP_O_EXCL;

    if (!file) {
        return SCE_EINVAL;
    }

    if (strcmp(file, "/") == 0) {
        i = GetFreeHandle();
        if (i < 0) {
            return i;
        }

        g_handlers[i].opened = 1;
        g_handlers[i].lba = g_main_record.lsbStart;
        g_handlers[i].filesize = g_main_record.lsbDataLength;
        g_handlers[i].filepointer = 0;

        return i;
    }

    memset(fullpath, 0, sizeof(fullpath));
    strncpy(fullpath, file, sizeof(fullpath));

    int fullpath_len = strnlen(fullpath, sizeof(fullpath));

    if (fullpath_len == 0) {
        return SCE_EINVAL;
    }

    if (fullpath[fullpath_len - 1] == '/') {
        fullpath[fullpath_len - 1] = 0;
    }

    if (fullpath_len + 1 > 256) {
        // path too big for ISO9660
        return SCE_ENAMETOOLONG;
    }

    if (flags & notallowedflags) {
        return SCE_EFLAG;
    }

    if (strncmp(fullpath, "/sce_lbn", 8) != 0) {
        if ((res = GetPathAndName(fullpath, path, filename)) < 0) {
            return res;
        }

        if (path[0]) {
            lba = FindPathLBA(path, &record);
        } else {
            memcpy(&record, &g_main_record, sizeof(Iso9660DirectoryRecord));
            lba = record.lsbStart;
        }

        if (lba < 0) {
            return lba;
        }

        lba = FindFileLBA(filename, lba, record.lsbDataLength, 0, &record);
        if (lba < 0) {
            return lba;
        }

        i = GetFreeHandle();
        if (i < 0) {
            return i;
        }

        g_handlers[i].opened = 1;
        g_handlers[i].lba = lba;
        g_handlers[i].filesize = record.lsbDataLength;
        g_handlers[i].filepointer = 0;

    } else {
        // lba  access
        char str[11];

        char *p = strstr(fullpath, "_size");
        if (!p) {
            return SCE_EINVAL;
        }

        if ((p - (fullpath + 8)) > 10) {
            return SCE_ENAMETOOLONG;
        }

        memset(str, 0, 11);
        strncpy(str, fullpath + 8, p - (fullpath + 8));

        lba = strtol(str, NULL, 0);
        if (lba < 0) {
            return SCE_EINVAL;
        }

        if ((p + strlen(p) - (p + 5)) > 10) {
            return SCE_ENAMETOOLONG;
        }

        memset(str, 0, 11);
        strncpy(str, p + 5, p + strlen(p) - (p + 5));

        int size = strtol(str, NULL, 0);
        if (size < 0) {
            return SCE_EINVAL;
        }

        i = GetFreeHandle();
        if (i < 0) {
            return i;
        }

        g_handlers[i].opened = 1;
        g_handlers[i].lba = lba;
        g_handlers[i].filesize = size;
        g_handlers[i].filepointer = 0;
    }

    return i;
}

int isofs_close(SceUID fd) {

    if (fd < 0 || fd >= MAX_HANDLERS) {
        return SCE_EBADF;
    }

    if (!g_handlers[fd].opened) {
        return SCE_EBADF;
    }

    g_handlers[fd].opened = 0;

    return 0;
}

int isofs_read(SceUID fd, char *data, int len) {
    int sectorscanbewritten = 0; // Sectors that can be written directly to the output buffer
    int res, read = 0;

    if (fd < 0 || fd >= MAX_HANDLERS) {
        return SCE_EBADF;
    }
    if (!g_handlers[fd].opened) {
        return SCE_EBADF;
    }
    if (len < 0) {
        return SCE_EINVAL;
    }

    u8 *p = (u8 *)data;
    int remaining = len;

    if (remaining + g_handlers[fd].filepointer > g_handlers[fd].filesize) {
        remaining -= (remaining + g_handlers[fd].filepointer) - g_handlers[fd].filesize;
    }

    if (remaining <= 0) {
        return 0;
    }

    int nextsector = g_handlers[fd].lba + (g_handlers[fd].filepointer / SECTOR_SIZE);

    if ((g_handlers[fd].filepointer % SECTOR_SIZE) != 0) {
        res = IsofsReadSectors(nextsector, 1, g_sectors);
        if (res != 1) {
            return res;
        }

        read = SECTOR_SIZE - (g_handlers[fd].filepointer % SECTOR_SIZE);

        if (read > remaining) {
            read = remaining;
        }

        memcpy(p, g_sectors + (g_handlers[fd].filepointer % SECTOR_SIZE), read);

        remaining -= read;
        p += read;
        g_handlers[fd].filepointer += read;
        nextsector++;
    }

    if (remaining <= 0) {
        return read;
    }

    int sectorstoread = SizeToSectors(remaining);

    if ((remaining % SECTOR_SIZE) != 0) {
        sectorscanbewritten = sectorstoread - 1;
    } else {
        sectorscanbewritten = sectorstoread;
    }

    if (sectorscanbewritten > 0) {
        res = IsofsReadSectors(nextsector, sectorscanbewritten, p);
        if (res < 0) {
            return res;
        }

        remaining -= (res * SECTOR_SIZE);
        p += (res * SECTOR_SIZE);
        g_handlers[fd].filepointer += (res * SECTOR_SIZE);
        read += (res * SECTOR_SIZE);
        nextsector += res;
    }

    if (remaining <= 0) {
        return read;
    }

    res = IsofsReadSectors(nextsector, 1, g_sectors);
    if (res < 0) {
        return res;
    }

    memcpy(p, g_sectors, (remaining % SECTOR_SIZE));
    read += (remaining % SECTOR_SIZE);
    g_handlers[fd].filepointer += (remaining % SECTOR_SIZE);
    remaining -= (remaining % SECTOR_SIZE);

    if (remaining > 0) {
        return SCE_EIO;
    }

    return read;
}

SceOff isofs_lseek(SceUID fd, SceOff ofs, int whence) {
    if (fd < 0 || fd >= MAX_HANDLERS) {
        return SCE_EBADF;
    }

    if (!g_handlers[fd].opened) {
        return SCE_EBADF;
    }

    SceOff position = 0;
    if (whence == PSP_SEEK_SET) {
        position = (int)ofs;
    } else if (whence == PSP_SEEK_CUR) {
        position += (int)ofs;
    } else if (whence == PSP_SEEK_END) {
        position = g_handlers[fd].filesize + (int)ofs;
    } else {
        return SCE_EINVAL;
    }

    if (position < 0 || position > g_handlers[fd].filesize) {
        return SCE_EINVAL;
    }

    g_handlers[fd].filepointer = (int)position;
    return position;
}

int isofs_getstat(const char *file, SceIoStat *stat) {
    Iso9660DirectoryRecord record;
    static char fullpath[256], path[256], filename[32];
    int res, lba;

    if (!file || !stat) {
        return SCE_EINVAL;
    }

    if (strlen(file) + 1 > 256) {
        // path too big for ISO9660
        return SCE_ENAMETOOLONG;
    }

    memset(fullpath, 0, sizeof(fullpath));
    strncpy(fullpath, file, sizeof(fullpath) - 1);

    SceSize fullpath_len = strnlen(file, sizeof(fullpath));

    if (fullpath_len == 0) {
        return SCE_EINVAL;
    }

    if (fullpath_len >= sizeof(fullpath)) {
        return SCE_ENAMETOOLONG;
    }

    if (fullpath[fullpath_len - 1] == '/') {
        fullpath[fullpath_len - 1] = 0;
    }

    if (strncmp(fullpath, "/sce_lbn", 8) != 0) {
        if ((res = GetPathAndName(fullpath, path, filename)) < 0) {
            return res;
        }

        if (path[0]) {
            lba = FindPathLBA(path, &record);
        } else {
            memcpy(&record, &g_main_record, sizeof(Iso9660DirectoryRecord));
            lba = record.lsbStart;
        }

        if (lba < 0) {
            return lba;
        }

        lba = FindFileLBA(filename, lba, record.lsbDataLength, 0, &record);
        if (lba < 0) {
            return lba;
        }

        memset(stat, 0, sizeof(SceIoStat));
        stat->st_size = record.lsbDataLength;
        stat->st_private[0] = lba;
    }

    return 0;
}

int isofs_read_exact(SceUID fd, void *buffer, u32 size) {
    u8 *p = buffer;
    u32 remaining = size;

    while (remaining > 0) {
        int res = isofs_read(fd, (char *)p, remaining);
        if (res < 0) {
            return res;
        }
        if (res == 0) {
            break;
        }

        p += res;
        remaining -= res;
    }

    return size - remaining;
}

int isofs_get_file_info(const char *path, u32 *filesize, u32 *lba) {
    int k1 = pspSdkSetK1(0);
    SceIoStat stat;
    int res = isofs_getstat(path, &stat);
    if (res >= 0) {
        if (filesize) {
            *filesize = stat.st_size;
        }
        if (lba) {
            *lba = stat.st_private[0];
        }
    }
    pspSdkSetK1(k1);
    return res;
}
