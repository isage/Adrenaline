#ifndef ADRENALINE_CHD_DATA_H
#define ADRENALINE_CHD_DATA_H

#include <stddef.h>
#include <stdint.h>


#include "chd_image_reader.h"

/* Read-only CHD image data adapter.
 * Each handle belongs to its caller and must be closed before replacement.
 * In PSP kernel builds (CHD_DATA_KERNEL), uses a dedicated Partition 1 heap
 * via chd_port and extends the kernel stack during open. */
typedef struct chd_data chd_data;

/* Match the .chd suffix (case-insensitive) without changing ISO/CSO detection. */
int chd_data_is_path(const char *path);
int chd_data_open(chd_data **out, const char *path);
void chd_data_close(chd_data *disc);
uint64_t chd_data_sectors(const chd_data *disc);

/* Bytes or sectors actually delivered, including short reads at EOF.
 * Negative values indicate an error. */
int chd_data_read(chd_data *disc, uint64_t offset, void *dst, size_t bytes);
int chd_data_read_sectors(chd_data *disc, uint64_t lba, void *dst, size_t count);

/* Optional compressed read-ahead cache budget (0 disables). */
int chd_data_set_cache_budget(chd_data *disc, size_t bytes);

/* Optional decoded hunk LRU cache budget (clamped to 1..8 slots). */
int chd_data_set_decoded_cache_budget(chd_data *disc, size_t bytes);

/* Optional multi-stream 16 KiB file-block LRU cache budget on PSP (0 disables). */
int chd_data_set_io_cache_budget(chd_data *disc, size_t bytes);

/* Returns 1 if the backing file handle is valid, 0 otherwise. */
int chd_data_is_alive(const chd_data *disc);

/* Releases the kernel heap if no allocations remain; safe no-op otherwise. */
void chd_data_kernel_shutdown(void);

#endif
