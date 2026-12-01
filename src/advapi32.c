#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <uchar.h>

#include <iat_patch.h>

#define ERROR_SUCCESS           0
#define ERROR_FILE_NOT_FOUND    2
#define ERROR_INVALID_HANDLE    6
#define ERROR_INVALID_PARAMETER 87
#define ERROR_MORE_DATA         234

#define REG_DWORD 4

#define HKEY_LOCAL_MACHINE \
    ((uintptr_t)0xffffffff80000002ULL)

#define CONSOLE_MODE_SERIES_S 0x60u /* Xbox Series S */
#define CONSOLE_MODE_SERIES_X 0x64u /* Xbox Series X */

static uint8_t oem_key;

static uint16_t ascii_lower(uint16_t c)
{
    if (c >= 'A' && c <= 'Z')
        return c + ('a' - 'A');

    return c;
}

static int utf16_equal(
    const uint16_t *a,
    const char16_t *b)
{
    if (!a || !b)
        return 0;

    while (*a && *b) {
        if (ascii_lower(*a++) != ascii_lower(*b++))
            return 0;
    }

    return *a == *b;
}

static int32_t PE_MS_ABI RegOpenKeyW(
    void *key,
    const uint16_t *sub_key,
    void **result)
{
    if (!result)
        return ERROR_INVALID_PARAMETER;

    *result = NULL;

    if ((uintptr_t)key != HKEY_LOCAL_MACHINE &&
        (uintptr_t)key != 0x80000002ULL)
        return ERROR_INVALID_HANDLE;

    if (!utf16_equal(
            sub_key,
            u"Software\\Microsoft\\Windows NT\\CurrentVersion\\OEM"))
        return ERROR_FILE_NOT_FOUND;

    *result = &oem_key;

    return ERROR_SUCCESS;
}

static int32_t PE_MS_ABI RegQueryValueExW(
    void *key,
    const uint16_t *value_name,
    uint32_t *reserved,
    uint32_t *type,
    uint8_t *data,
    uint32_t *size)
{
    if (key != &oem_key)
        return ERROR_INVALID_HANDLE;

    if (reserved || !size)
        return ERROR_INVALID_PARAMETER;

    if (!utf16_equal(value_name, u"ConsoleMode"))
        return ERROR_FILE_NOT_FOUND;

    if (type)
        *type = REG_DWORD;

    uint32_t capacity = data ? *size : 0;
    *size = sizeof(uint32_t);

    if (!data)
        return ERROR_SUCCESS;

    if (capacity < sizeof(uint32_t))
        return ERROR_MORE_DATA;

    const uint32_t mode = CONSOLE_MODE_SERIES_X;
    memcpy(data, &mode, sizeof(mode));

    return ERROR_SUCCESS;
}

static int32_t PE_MS_ABI RegCloseKey(void *key)
{
    if (key != &oem_key &&
        (uintptr_t)key != HKEY_LOCAL_MACHINE &&
        (uintptr_t)key != 0x80000002ULL)
        return ERROR_INVALID_HANDLE;

    return ERROR_SUCCESS;
}

static const struct iat_patch_export exports[] = {
    IAT_PATCH_EXPORT("ADVAPI32.dll", "RegOpenKeyW", RegOpenKeyW, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("ADVAPI32.dll", "RegQueryValueExW", RegQueryValueExW, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("ADVAPI32.dll", "RegCloseKey", RegCloseKey, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT_END,
};

IAT_PATCH_MODULE(exports);
