/* Redirect libchdr dynamic allocations to the caller-configured kernel heap. */
#include <stdlib.h>
#include "chd_port.h"

#define malloc(...) chd_port_malloc(__VA_ARGS__)
#define calloc(...) chd_port_calloc(__VA_ARGS__)
#define realloc(...) chd_port_realloc(__VA_ARGS__)
#define free chd_port_free

#include "unity.c"

#undef malloc
#undef calloc
#undef realloc
#undef free
