#define _GNU_SOURCE

#include <stddef.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include "win32_error.h"
#include <stdint.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include <iat_patch.h>
#include <log.h>
#include "patch_diagnostics.h"

/* Host tracer information is not the PE debugger/PEB flag. */
static int32_t PE_MS_ABI IsDebuggerPresent(void)
{
    FILE *fp = fopen("/proc/self/status", "r");
    unsigned pid = 0;
    char line[128];
    if (fp) {
        while (fgets(line, sizeof(line), fp))
            if (sscanf(line, "TracerPid: %u", &pid) == 1)
                break;
        fclose(fp);
    }
    return pid != 0;
}
static void PE_MS_ABI OutputDebugStringA(const char *message)
{
    if (message)
        PATCH_LOG(info, "guest debug: %.*s", 4096, message);
}

static const struct iat_patch_export exports[] = {
    IAT_PATCH_EXPORT("api-ms-win-core-debug-l1-1-0.dll", "IsDebuggerPresent", IsDebuggerPresent, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-debug-l1-1-0.dll", "OutputDebugStringA", OutputDebugStringA, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT_END,
};

IAT_PATCH_MODULE(exports);
