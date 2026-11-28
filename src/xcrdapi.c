#define _GNU_SOURCE

#include <stdatomic.h>
#include <stdint.h>
#include <string.h>

#include <iat_patch.h>
#include <log.h>

#include "game_path.h"

static const uint8_t factory_iid[16] = {
    0x11, 0x9d, 0x95, 0x62, 0x5f, 0xd4, 0x84, 0x48,
    0xa0, 0xa3, 0xf7, 0x86, 0x2e, 0xa2, 0x43, 0xae,
};

static const uint8_t file_iid[16] = {
    0x9f, 0x4f, 0x70, 0x43, 0xc6, 0x27, 0x9f, 0x4a,
    0x88, 0x15, 0xd1, 0x65, 0x27, 0x89, 0x4d, 0xf4,
};

struct storage_file {
    const struct storage_file_methods *methods;
    atomic_uint refs;
    atomic_int fd;
};

static uint32_t PE_MS_ABI file_add_ref(struct storage_file *file)
{
    return atomic_fetch_add(&file->refs, 1) + 1;
}

static int32_t PE_MS_ABI file_query(struct storage_file *file, const void *iid, void **out)
{
    static const uint8_t unknown_iid[16] = {[8] = 0xc0, [15] = 0x46};
    if (out == NULL)
        return (int32_t)0x80004003u;

    *out = NULL;
    if (!iid || (memcmp(iid, file_iid, 16) && memcmp(iid, unknown_iid, 16)))
        return (int32_t)0x80004002u;

    file_add_ref(file);
    *out = file;
    return 0;
}

static void PE_MS_ABI file_close(struct storage_file *file)
{
    int fd = atomic_exchange(&file->fd, -1);
    if (fd >= 0)
        close(fd);
}

static uint32_t PE_MS_ABI file_release(struct storage_file *file)
{
    unsigned refs = atomic_fetch_sub(&file->refs, 1) - 1;
    if (refs == 0) {
        file_close(file);
        free(file);
    }
    return refs;
}

static const struct storage_file_methods {
    int32_t (PE_MS_ABI *query)(struct storage_file *, const void *, void **);
    uint32_t (PE_MS_ABI *retain)(struct storage_file *);
    uint32_t (PE_MS_ABI *release)(struct storage_file *);
    void (PE_MS_ABI *close)(struct storage_file *);
} file_methods = {file_query, file_add_ref, file_release, file_close};

static int32_t PE_MS_ABI storage_open(void *self, const uint16_t *path, const void *iid, struct storage_file **out)
{
    (void)self;
    if (out == NULL)
        return (int32_t)0x80004003u;

    *out = NULL;
    if (!iid || memcmp(iid, file_iid, sizeof(file_iid)))
        return (int32_t)0x80004002u;

    int fd = open_game_path(path, O_RDONLY, 0);
    if (fd < 0)
        return (int32_t)(errno == ENOENT ? 0x80070002u : 0x80070005u);

    struct storage_file *file = malloc(sizeof(*file));
    if (file == NULL) {
        close(fd);
        return (int32_t)0x8007000eu;
    }

    file->methods = &file_methods;
    atomic_init(&file->refs, 1);
    atomic_init(&file->fd, fd);
    *out = file;
    return 0;
}

static int32_t PE_MS_ABI configure_size(void *self, uint32_t bytes)
{
    (void)self;
    log_dbg("DirectStorage factory configuration requested %u bytes", bytes);

    return 0;
}

static const struct {
    iat_patch_target slots[4];
    int32_t (PE_MS_ABI *open_file)(void *, const uint16_t *, const void *, struct storage_file **);
    iat_patch_target reserved[3];
    int32_t (PE_MS_ABI *configure_size)(void *, uint32_t);
} factory_methods = {.open_file = storage_open, .configure_size = configure_size};

static const void *const factory = &factory_methods;

static int32_t PE_MS_ABI DStorageGetFactory(const void *iid, const void **out)
{
    if (out == NULL)
        return (int32_t)0x80004003u;

    *out = NULL;

    if (iid == NULL || memcmp(iid, factory_iid, sizeof(factory_iid)) != 0)
        return (int32_t)0x80004002u;

    *out = &factory;
    return 0;
}

static const struct iat_patch_export exports[] = {
    IAT_PATCH_EXPORT("XCRDAPI.dll", "DStorageGetFactory", DStorageGetFactory, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT_END,
};

IAT_PATCH_MODULE(exports);
