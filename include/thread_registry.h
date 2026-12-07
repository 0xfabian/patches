#ifndef PATCH_THREAD_REGISTRY_H
#define PATCH_THREAD_REGISTRY_H
#include <stdint.h>
#include <iat_patch.h>
struct windows_thread_record;
struct windows_group_affinity {
    uint64_t mask;
    uint16_t group;
    uint16_t reserved[3];
};
struct windows_thread_record *thread_find(void *handle);
int32_t thread_close(void *handle);
uint32_t thread_wait(void *handle, uint32_t milliseconds, int *recognized);
#endif
