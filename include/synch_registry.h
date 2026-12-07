#ifndef PATCH_SYNCH_REGISTRY_H
#define PATCH_SYNCH_REGISTRY_H
#include <stdint.h>
#include <iat_patch.h>
struct windows_critical_section;
int32_t PE_MS_ABI SetEvent(void *handle);
int32_t PE_MS_ABI ResetEvent(void *handle);
int32_t mutex_close(void *handle);
int32_t event_close(void *handle);
int32_t semaphore_close(void *handle);
int32_t PE_MS_ABI SleepConditionVariableCS(const void *guest_condition, struct windows_critical_section *guest_lock, uint32_t milliseconds);
void PE_MS_ABI WakeAllConditionVariable(const void *guest_condition);
#endif
