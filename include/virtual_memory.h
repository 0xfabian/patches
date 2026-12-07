#ifndef PATCH_VIRTUAL_MEMORY_H
#define PATCH_VIRTUAL_MEMORY_H
#include <stddef.h>
#include <stdint.h>
#include <iat_patch.h>
void *PE_MS_ABI VirtualAlloc(void *address, size_t size, uint32_t flags, uint32_t protection);
int32_t PE_MS_ABI VirtualFree(void *address, size_t size, uint32_t flags);
#endif
