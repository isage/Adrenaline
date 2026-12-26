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

#ifndef _LIBCHD_H_
#define _LIBCHD_H_

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define LIBCHD_MODULE_NAME "EPI-LibChd"

typedef struct chd_data chd_data;

/* Header-only .chd suffix check (case-insensitive).
 * Kept inline so callers can test paths safely even when libchd.prx unloaded
 * itself in a non-CHD context. */
static inline int chd_is_path(const char *path) {
    if (path == NULL) {
        return 0;
    }
    size_t n = strlen(path);
    if (n < 4) {
        return 0;
    }
    const char *s = path + n - 4;
    return s[0] == '.' && (s[1] == 'c' || s[1] == 'C') && (s[2] == 'h' || s[2] == 'H')
           && (s[3] == 'd' || s[3] == 'D');
}

/* Kernel API exported by libchd.prx (library name: "libchd"). */
int chd_data_is_path(const char *path);
int chd_data_open(chd_data **out, const char *path);
void chd_data_close(chd_data *disc);
uint64_t chd_data_sectors(const chd_data *disc);
int chd_data_read(chd_data *disc, uint64_t offset, void *dst, size_t bytes);
int chd_data_read_sectors(chd_data *disc, uint64_t lba, void *dst, size_t count);
int chd_data_set_cache_budget(chd_data *disc, size_t bytes);
int chd_data_set_decoded_cache_budget(chd_data *disc, size_t bytes);
int chd_data_set_io_cache_budget(chd_data *disc, size_t bytes);
int chd_data_is_alive(const chd_data *disc);
void chd_data_kernel_shutdown(void);

#endif /* _LIBCHD_H_ */
