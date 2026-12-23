#ifndef CHD_PORT_H
#define CHD_PORT_H

#include <stddef.h>

/* A caller-supplied allocator for an independent decoder. Supply aligned
 * storage (malloc-equivalent alignment). Configure only when no allocations
 * remain; the instance is not intended for concurrent reconfiguration. */
typedef void *(*chd_port_alloc_fn)(void *context, size_t bytes);
typedef void (*chd_port_free_fn)(void *context, void *ptr);

int chd_port_configure(chd_port_alloc_fn alloc, chd_port_free_fn release, void *context);
size_t chd_port_live_bytes(void);
size_t chd_port_peak_bytes(void);

void *chd_port_malloc(size_t bytes);
void *chd_port_calloc(size_t count, size_t bytes);
void *chd_port_realloc(void *ptr, size_t bytes);
void chd_port_free(void *ptr);

#endif
