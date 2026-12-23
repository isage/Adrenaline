#ifndef CHD_IMAGE_READER_H
#define CHD_IMAGE_READER_H

#include <stddef.h>
#include <stdint.h>
#include <libchdr/chd.h>

#define IMAGE_SECTOR_BYTES 2048u

typedef struct image_reader image_reader;

/* Read-only CHD v5 image reader (2048-byte UMD sectors).
 * On entry, ownership of the file is handed to libchdr (including when opening
 * fails), as documented by its callback API. Each reader owns its caches and is
 * not safe for concurrent access without external locking. */
int image_open_callbacks(image_reader **out, const core_file_callbacks *io, void *file);
int image_open_path(image_reader **out, const char *path);
void image_close(image_reader *r);

uint64_t image_sector_count(const image_reader *r);
uint64_t image_byte_count(const image_reader *r);

/* All-or-error: 0 on success, negative on failure. */
int image_read(image_reader *r, uint64_t offset, void *dst, size_t bytes);
int image_read_sectors(image_reader *r, uint64_t lba, size_t count, void *dst);

/* Optional compressed read-ahead budget (0 disables). */
int image_set_cache_budget(image_reader *r, size_t bytes);
size_t image_get_cache_budget(const image_reader *r);
void image_get_cache_stats(const image_reader *r, uint64_t *hits, uint64_t *misses);

/* Optional decoded hunk LRU cache budget (clamped to 1..8 slots). */
int image_set_decoded_cache_budget(image_reader *r, size_t bytes);

/* Optional multi-stream 16 KiB file-block LRU cache budget on PSP (0 disables). */
int image_set_io_cache_budget(image_reader *r, size_t bytes);

/* File-like byte read: returns bytes delivered (including short reads at EOF)
 * or a negative error; count must fit in INT_MAX. */
int image_read_some(image_reader *r, uint64_t offset, void *dst, size_t count);

/* Returns 1 if the backing file handle is still valid, 0 otherwise. */
int image_is_alive(const image_reader *r);

/* Diagnostic stage/detail from the most recent open/read failure. */
void image_get_last_error(int *stage, int *detail);

#endif
