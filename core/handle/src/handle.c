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
#include "game_file.h"
#include "thread_registry.h"
#include "synch_registry.h"

static int32_t PE_MS_ABI CloseHandle(void *handle)
{
    if (close_guest_file(handle))
        return 1;

    int32_t thread_result = thread_close(handle);

    if (thread_result != 0)
        return thread_result;

    int32_t mutex_result = mutex_close(handle);

    if (mutex_result != 0)
        return mutex_result;
    if (semaphore_close(handle))
        return 1;

    int result = event_close(handle);
    if (!result)
        SetLastError(6);
    if (!result)
        PATCH_LOG(err, "CloseHandle: caller=%p unknown handle=%p", __builtin_return_address(0), handle);
    return result;
}

static const struct iat_patch_export exports[] = {
    IAT_PATCH_EXPORT("api-ms-win-core-handle-l1-1-0.dll", "CloseHandle", CloseHandle, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT_END,
};

IAT_PATCH_MODULE(exports);
