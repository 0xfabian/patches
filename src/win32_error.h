#ifndef PATCH_WIN32_ERROR_H
#define PATCH_WIN32_ERROR_H
#include <stdint.h>
#include <errno.h>
#include <iat_patch.h>
/* Shared implementation in sysinfo.so. No direct access to host TLS here. */
void PE_MS_ABI SetLastError(uint32_t code);
uint32_t PE_MS_ABI GetLastError(void);
static inline uint32_t win32_from_errno(int error)
{
    switch (error) {
    case ENOENT: return 2; case ENOTDIR: return 3;
    case EMFILE: case ENFILE: return 4;
    case EACCES: case EPERM: case EROFS: case ELOOP: case EXDEV: return 5;
    case EBADF: return 6; case ENOMEM: return 8;
    case EEXIST: return 183; case EINVAL: return 87;
    case ENOSPC: return 112; case ENOTEMPTY: return 145;
    case ENAMETOOLONG: return 206; case EILSEQ: return 1113;
    default: return 31;
    }
}
#endif
