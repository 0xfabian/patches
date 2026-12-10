#ifndef __GUID_H__
#define __GUID_H__

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

/*
 * Windows 128-bit globally unique identifier.
 */
struct guid {
    uint32_t data1;
    uint16_t data2;
    uint16_t data3;
    uint8_t data4[8];
};

typedef struct guid GUID;
typedef struct guid IID;
typedef struct guid CLSID;

#define GUID_INIT(a, b, c, d0, d1, d2, d3, d4, d5, d6, d7) \
    {                                                      \
        (a), (b), (c),                                     \
        {                                                  \
            (d0), (d1), (d2), (d3), (d4), (d5), (d6), (d7) \
        }                                                  \
    }

_Static_assert(sizeof(struct guid) == 16, "GUID ABI");

/**
 * @brief Compare two globally unique identifiers.
 *
 * @param a First identifier.
 * @param b Second identifier.
 *
 * @return True if both identifiers are non-NULL and equal.
 */
static inline bool guid_equal(const struct guid *a, const struct guid *b)
{
    if (a == NULL || b == NULL)
        return false;

    return memcmp(a, b, sizeof(*a)) == 0;
}

#endif /* __GUID_H__ */
