#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <iat_patch.h>

typedef int(PE_MS_ABI *pe_compare_fn)(const void *left, const void *right);

static _Thread_local uint32_t random_seed = 1;

static void swap_elements(unsigned char *left, unsigned char *right, size_t size)
{
    for (size_t index = 0; index < size; ++index) {
        unsigned char temporary = left[index];
        left[index] = right[index];
        right[index] = temporary;
    }
}

static void sift_down(unsigned char *base, size_t root, size_t count, size_t size, pe_compare_fn compare)
{
    while (root < count / 2) {
        size_t child = root * 2 + 1;

        if (child + 1 < count && compare(base + child * size, base + (child + 1) * size) < 0)
            ++child;

        if (compare(base + root * size, base + child * size) >= 0)
            return;

        swap_elements(base + root * size, base + child * size, size);
        root = child;
    }
}

static void PE_MS_ABI runtime_qsort(void *array, size_t count, size_t size, pe_compare_fn compare)
{
    if (array == NULL || compare == NULL || size == 0 || count > SIZE_MAX / size || count < 2)
        return;

    unsigned char *base = array;

    for (size_t start = count / 2; start > 0; --start)
        sift_down(base, start - 1, count, size, compare);

    for (size_t end = count; end > 1; --end) {
        swap_elements(base, base + (end - 1) * size, size);
        sift_down(base, 0, end - 1, size, compare);
    }
}

static void *PE_MS_ABI runtime_bsearch(const void *key, const void *array, size_t count, size_t size, pe_compare_fn compare)
{
    if (key == NULL || array == NULL || compare == NULL || size == 0 || count > SIZE_MAX / size)
        return NULL;

    const unsigned char *base = array;
    size_t first = 0;

    while (first < count) {
        size_t middle = first + (count - first) / 2;
        const void *element = base + middle * size;
        int result = compare(key, element);

        if (result == 0)
            return (void *)element;

        if (result < 0)
            count = middle;
        else
            first = middle + 1;
    }

    return NULL;
}

static __attribute__((sysv_abi, noipa)) int32_t host_rand(void)
{
    random_seed = random_seed * 214013u + 2531011u;

    return (int32_t)((random_seed >> 16) & 0x7fffu);
}

static int32_t PE_MS_ABI runtime_rand(void)
{
    return host_rand();
}

/*
 * Accessing host TLS directly from an ms_abi function compiled
 * with -fPIC may generate an implicit call to __tls_get_addr
 * without preserving Microsoft ABI nonvolatile registers
 * (RSI, RDI, XMM6-XMM15).
 *
 * Isolate TLS access in a non-inlined sysv_abi helper to make
 * the ABI transition explicit and ensure correct register
 * preservation.
 *
 * https://gcc.gnu.org/bugzilla/show_bug.cgi?id=125436
 */
static __attribute__((sysv_abi, noipa)) void host_srand(uint32_t seed)
{
    random_seed = seed;
}

static void PE_MS_ABI runtime_srand(uint32_t seed)
{
    host_srand(seed);
}

static const struct iat_patch_export exports[] = {
    IAT_PATCH_EXPORT("api-ms-win-crt-utility-l1-1-0.dll", "bsearch", runtime_bsearch, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT("api-ms-win-crt-utility-l1-1-0.dll", "qsort", runtime_qsort, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT("api-ms-win-crt-utility-l1-1-0.dll", "rand", runtime_rand, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT("api-ms-win-crt-utility-l1-1-0.dll", "srand", runtime_srand, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT_END,
};

IAT_PATCH_MODULE(exports);
