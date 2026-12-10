#ifndef __COM_H__
#define __COM_H__

#include <stdatomic.h>
#include <stddef.h>

struct com_object {
    const void *vtable;
    atomic_uint refs;
};

_Static_assert(offsetof(struct com_object, vtable) == 0, "COM vtable ABI");

/**
 * @brief Initialize a COM object with one reference.
 *
 * @param object Object to initialize.
 * @param vtable Shared vtable.
 */
static inline void com_object_init(struct com_object *object, const void *vtable)
{
    object->vtable = vtable;
    atomic_init(&object->refs, 1);
}

/**
 * @brief Acquire an object reference.
 *
 * @param object Object with a valid reference.
 *
 * @return Updated reference count.
 */
static inline unsigned int com_object_add_ref(struct com_object *object)
{
    return atomic_fetch_add_explicit(&object->refs, 1, memory_order_relaxed) + 1;
}

/**
 * @brief Release an object reference.
 *
 * @param object Object with an owned reference.
 *
 * @return Remaining reference count.
 *
 * @note The caller must destroy the object when the count reaches zero.
 */
static inline unsigned int com_object_release(struct com_object *object)
{
    return atomic_fetch_sub_explicit(&object->refs, 1, memory_order_acq_rel) - 1;
}

#endif /* __COM_H__ */
