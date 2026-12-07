#define _GNU_SOURCE

#include <sys/syscall.h>
#include <asm/prctl.h>
#include <pthread.h>
#include <sys/mman.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>
#include <errno.h>
#include <sched.h>
#include <inttypes.h>
#include <time.h>
#include <unistd.h>
#include <stdatomic.h>

#include <iat_patch.h>
#include <log.h>
#include "patch_diagnostics.h"
#include "win32_error.h"
#include "guest_thread.h"
#include "thread_registry.h"

static int32_t PE_MS_ABI GetThreadGroupAffinity(void *handle, struct windows_group_affinity *affinity)
{
    if (thread_find(handle) == NULL || affinity == NULL)
        PATCH_RETURN_ERROR(0);

    /* The harness currently models a single processor group without pinning host threads. */
    affinity->mask = UINT64_MAX;
    affinity->group = 0;
    memset(affinity->reserved, 0, sizeof(affinity->reserved));

    return 1;
}

static int32_t PE_MS_ABI SetThreadGroupAffinity(void *handle, const struct windows_group_affinity *affinity, struct windows_group_affinity *previous_affinity)
{
    if (thread_find(handle) == NULL || affinity == NULL || affinity->group != 0)
        PATCH_RETURN_ERROR(0);

    if (affinity->mask == 0) {
        log_dbg("SetThreadGroupAffinity: empty affinity mask");
        return 0;
    }

    if (previous_affinity != NULL && GetThreadGroupAffinity(handle, previous_affinity) == 0)
        PATCH_RETURN_ERROR(0);

    /* Preserve guest startup flow; host CPU topology is deliberately left unchanged. */
    return 1;
}

static const struct iat_patch_export exports[] = {
    IAT_PATCH_EXPORT("api-ms-win-core-processtopology-l1-1-0.dll", "GetThreadGroupAffinity", GetThreadGroupAffinity, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-processtopology-l1-1-0.dll", "SetThreadGroupAffinity", SetThreadGroupAffinity, IAT_PATCH_STUB),
    IAT_PATCH_EXPORT_END,
};

IAT_PATCH_MODULE(exports);
