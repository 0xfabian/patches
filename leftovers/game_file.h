#ifndef PATCH_GAME_FILE_H
#define PATCH_GAME_FILE_H
#include <stdint.h>
#include <iat_patch.h>
struct guest_file_attribute_data;
struct guest_find_data;
struct guest_stat64;
void *PE_MS_ABI CreateFileW(const uint16_t *path, uint32_t access, uint32_t share, void *security, uint32_t disposition, uint32_t attributes, void *template_file);
__attribute__((visibility("hidden"))) int32_t PE_MS_ABI WriteFile(void *handle, const void *buffer, uint32_t size, uint32_t *count, void *overlapped);
__attribute__((visibility("hidden"))) int32_t PE_MS_ABI ReadFile(
    void *handle,
    void *buffer,
    uint32_t size,
    uint32_t *count,
    void *overlapped);
__attribute__((visibility("hidden"))) int32_t PE_MS_ABI GetFileSizeEx(void *handle, int64_t *size);
__attribute__((visibility("hidden"))) int32_t PE_MS_ABI GetFileTime(void *handle, void *created, void *accessed, void *modified);
__attribute__((visibility("hidden"))) int32_t PE_MS_ABI GetFileAttributesExW(
    const uint16_t *path,
    uint32_t level,
    struct guest_file_attribute_data *out);
__attribute__((visibility("hidden"))) int32_t PE_MS_ABI crt_wstat64(
    const uint16_t *path,
    struct guest_stat64 *out);
__attribute__((visibility("hidden"))) int32_t PE_MS_ABI CreateDirectoryW(const uint16_t *path, void *security);
__attribute__((visibility("hidden"))) int32_t PE_MS_ABI DeleteFileW(const uint16_t *path);
__attribute__((visibility("hidden"))) int32_t PE_MS_ABI RemoveDirectoryW(const uint16_t *path);
__attribute__((visibility("hidden"))) int32_t PE_MS_ABI SetFilePointerEx(
    void *handle,
    int64_t distance,
    int64_t *new_position,
    uint32_t method);
void *PE_MS_ABI FindFirstFileW(const uint16_t *path, struct guest_find_data *out);
__attribute__((visibility("hidden"))) int32_t PE_MS_ABI FindNextFileW(void *handle, struct guest_find_data *out);
__attribute__((visibility("hidden"))) int32_t PE_MS_ABI FindClose(void *handle);
__attribute__((visibility("hidden"))) int close_guest_file(void *handle);
__attribute__((visibility("hidden"))) int32_t PE_MS_ABI SetEvent(void *handle);
__attribute__((visibility("hidden"))) int32_t PE_MS_ABI ResetEvent(void *handle);
__attribute__((visibility("hidden"))) int32_t PE_MS_ABI FlushFileBuffers(void *handle);
__attribute__((visibility("hidden"))) int32_t PE_MS_ABI SetEndOfFile(void *handle);
__attribute__((visibility("hidden"))) int32_t PE_MS_ABI GetDiskFreeSpaceExW(const uint16_t *, uint64_t *, uint64_t *, uint64_t *);
__attribute__((visibility("hidden"))) int32_t PE_MS_ABI SetFileTime(void *, const void *, const void *, const void *);
__attribute__((visibility("hidden"))) uint32_t PE_MS_ABI GetFileAttributesW(const uint16_t *);
__attribute__((visibility("hidden"))) uint32_t PE_MS_ABI GetFileAttributesA(const char *);
#endif
