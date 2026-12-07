#ifndef XGAMESAVE_H
#define XGAMESAVE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Host ABI. Returns true and acquires an interface reference for matching IDs.
 * On a mismatch, leaves the output untouched. */
bool xgamesave_query_api(const void *class_id, const void *interface_id, void **out);

/* Host-only storage API. Not Xbox ABI; guest adapters will marshal to it. */
struct xgamesave_blob {
    void *data;
    size_t size;
};
struct xgamesave_change {
    const char *name;
    const void *data;
    size_t size;
    bool remove;
};
uint32_t xgamesave_read_blobs(void *provider, const char *container,
                              const char *const *names, size_t count,
                              struct xgamesave_blob *out);
void xgamesave_free_blobs(struct xgamesave_blob *blobs, size_t count);
uint32_t xgamesave_commit_blobs(void *provider, const char *container,
                                const struct xgamesave_change *changes, size_t count);
#endif
