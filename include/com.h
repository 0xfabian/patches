#ifndef PATCH_COM_H
#define PATCH_COM_H

#include <stddef.h>
#include <stdint.h>
#include <iat_patch.h>

struct guid {
    uint32_t a;
    uint16_t b, c;
    uint8_t d[8];
};
_Static_assert(sizeof(struct guid) == 16, "GUID ABI");

/* The COM ABI exposes the vtable pointer first. Reference counts and other
 * host metadata are deliberately owned by each concrete implementation. */
struct com_interface {
    const void *vtable;
};
_Static_assert(offsetof(struct com_interface, vtable) == 0, "COM vtable ABI");

#endif
