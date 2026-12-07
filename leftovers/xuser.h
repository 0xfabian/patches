#ifndef XUSER_H
#define XUSER_H

#include <stdint.h>

/* Host ABI; validates the handle against the local XUser registry. */
uint32_t xuser_get_local_id(void *handle, uint64_t *out);

#endif
