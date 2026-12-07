#define _GNU_SOURCE

/* Local-only XGameSave discovery backend. */
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <pthread.h>
#include <stdatomic.h>
#include <inttypes.h>
#include <iat_patch.h>
#include <log.h>
#include "patch_diagnostics.h"
#include "guest_thread.h"
#include "xgame.h"
#include "xuser.h"
#include "xgamesave.h"

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <stdio.h>
#include <ctype.h>

static const uint8_t gs_class[16] = {0x58, 0x3f, 0x4c, 0x70, 0x29, 0xe6, 0xc2, 0x4c, 0xb1, 0x97, 0x30, 0x51, 0x1b, 0x99, 0x6f, 0xe2};
static const uint8_t gs_iid[16] = {0xaf, 0xf3, 0xff, 0x1b, 0x4a, 0xf1, 0xa3, 0x40, 0x8e, 0x35, 0x9a, 0xda, 0x90, 0x65, 0x93, 0xf9};
static const uint8_t gs_iunknown_id[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0xc0, 0, 0, 0, 0, 0, 0, 0x46};
#define GS_QUOTA (INT64_C(256) * 1024 * 1024)
#define GS_BAD_NAME UINT32_C(0x80830001)
#define GS_IO_ERROR UINT32_C(0x80004005)
static pthread_mutex_t gs_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t gs_storage_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t gs_cond = PTHREAD_COND_INITIALIZER;
static _Atomic uint32_t gs_refs = 1;
struct gs_provider {
    struct gs_provider *next;
    int fd;
};
static struct gs_provider *gs_providers;
static uint32_t PE_MS_ABI gs_addref(void *self)
{
    (void)self;
    return atomic_fetch_add(&gs_refs, 1) + 1;
}
static uint32_t PE_MS_ABI gs_release(void *self)
{
    (void)self;
    uint32_t n = atomic_load(&gs_refs);
    while (n > 1 && !atomic_compare_exchange_weak(&gs_refs, &n, n - 1)) {
    }
    return n > 1 ? n - 1 : 1;
}
static uint32_t PE_MS_ABI gs_query(void *self, const void *iid, void **out)
{
    if (!out)
        return XGAME_E_INVALIDARG;
    *out = NULL;
    if (!iid || (memcmp(iid, gs_iid, 16) && memcmp(iid, gs_iunknown_id, 16)))
        return XGAME_E_NOINTERFACE;
    *out = self;
    gs_addref(self);
    return 0;
}
static int gs_mkdir_open(int fd, const char *name)
{
    if (mkdirat(fd, name, 0700) && errno != EEXIST)
        return -1;
    return openat(fd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
}
static bool gs_valid_scid(const char *s)
{
    if (!s || strnlen(s, 37) != 36)
        return false;
    for (unsigned i = 0; i < 36; i++) {
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (s[i] != '-')
                return false;
        } else if (!isxdigit((unsigned char)s[i]))
            return false;
    }
    return true;
}
/* Each logical container is a directory. Encode slash to prevent traversal. */
static bool gs_encode(const char *s, char out[256])
{
    if (!s || !*s)
        return false;
    size_t j = 0;
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '/') {
            if (j > 252)
                return false;
            memcpy(out + j, "%2F", 3);
            j += 3;
        } else if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.') {
            if (j == 255)
                return false;
            out[j++] = c;
        } else
            return false;
    }
    out[j] = 0;
    return out[0] != '.';
}
static bool gs_decode(const char *s, char out[256])
{
    size_t j = 0;
    if (!s || !*s || *s == '.')
        return false;
    const char *original = s;
    while (*s && j < 255) {
        if (!strncmp(s, "%2F", 3)) {
            out[j++] = '/';
            s += 3;
        } else
            out[j++] = *s++;
    }
    out[j] = 0;
    char check[256];
    return !*s && gs_encode(out, check) && !strcmp(original, check);
}
static int gs_provider_fd(void *handle)
{
    int fd = -1;
    pthread_mutex_lock(&gs_lock);
    for (struct gs_provider *p = gs_providers; p; p = p->next)
        if (p == handle) {
            fd = openat(p->fd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
            break;
        }
    pthread_mutex_unlock(&gs_lock);
    return fd;
}
static uint32_t gs_open_provider(void *user, const char *scid, void **out)
{
    if (!out)
        return XGAME_E_INVALIDARG;
    *out = NULL;
    uint64_t id;
    uint32_t hr = xuser_get_local_id(user, &id);
    if (hr)
        return hr;
    if (!gs_valid_scid(scid))
        return XGAME_E_INVALIDARG;
    char canonical[37];
    for (unsigned i = 0; i < 37; i++)
        canonical[i] = (char)tolower((unsigned char)scid[i]);
    char user_dir[32];
    snprintf(user_dir, sizeof(user_dir), "user-%" PRIu64, id);
    const char *parts[] = {"guest-files", "xgamesave", canonical, user_dir, "containers"};
    int fd = open("..", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    for (unsigned i = 0; i < 5 && fd >= 0; i++) {
        int next = gs_mkdir_open(fd, parts[i]);
        close(fd);
        fd = next;
    }
    if (fd < 0)
        return GS_IO_ERROR;
    struct gs_provider *p = calloc(1, sizeof(*p));
    if (!p) {
        close(fd);
        return XGAME_E_OUTOFMEMORY;
    }
    p->fd = fd;
    pthread_mutex_lock(&gs_lock);
    p->next = gs_providers;
    gs_providers = p;
    pthread_mutex_unlock(&gs_lock);
    *out = p;
    log_info("XGameSave provider: scid=%s handle=%p root=guest-files/xgamesave/%s/%s/containers", canonical, (void *)p, canonical, user_dir);
    return 0;
}
static void PE_MS_ABI gs_close(void *self, void *handle)
{
    (void)self;
    pthread_mutex_lock(&gs_lock);
    struct gs_provider **p = &gs_providers;
    while (*p && *p != handle)
        p = &(*p)->next;
    struct gs_provider *found = *p;
    if (found)
        *p = found->next;
    pthread_mutex_unlock(&gs_lock);
    if (found) {
        close(found->fd);
        free(found);
    } else if (handle)
        PATCH_LOG(warn, "XGameSave invalid provider close=%p", handle);
}
struct gs_container_info {
    const char *name, *display_name;
    uint32_t blob_count;
    uint64_t total_size;
    int64_t last_modified;
    bool needs_sync;
};
_Static_assert(sizeof(struct gs_container_info) == 48, "XGameSaveContainerInfo ABI");
typedef bool(PE_MS_ABI *gs_enum_cb)(const struct gs_container_info *, void *);
static int gs_container_stat(int parent, const char *name, struct gs_container_info *info)
{
    int fd = openat(parent, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0)
        return -1;
    DIR *d = fdopendir(fd);
    if (!d) {
        close(fd);
        return -1;
    }
    struct stat st;
    if (fstat(fd, &st)) {
        closedir(d);
        return -1;
    }
    info->last_modified = st.st_mtime;
    info->blob_count = 0;
    info->total_size = 0;
    struct dirent *e;
    int error = 0;
    for (;;) {
        errno = 0;
        e = readdir(d);
        if (!e) {
            error = errno;
            break;
        }
        if (e->d_name[0] == '.')
            continue;
        if (fstatat(fd, e->d_name, &st, AT_SYMLINK_NOFOLLOW)) {
            error = errno;
            break;
        }
        if (!S_ISREG(st.st_mode))
            continue;
        info->blob_count++;
        info->total_size += (uint64_t)st.st_size;
        if (st.st_mtime > info->last_modified)
            info->last_modified = st.st_mtime;
    }
    closedir(d);
    return error ? -1 : 0;
}
static uint32_t gs_scan(int fd, const char *prefix, void *ctx, gs_enum_cb cb, uint64_t *used)
{
    int scan = openat(fd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (scan < 0)
        return GS_IO_ERROR;
    DIR *d = fdopendir(scan);
    if (!d) {
        close(scan);
        return GS_IO_ERROR;
    }
    uint32_t hr = 0;
    struct dirent *e;
    for (;;) {
        errno = 0;
        e = readdir(d);
        if (!e) {
            if (errno)
                hr = GS_IO_ERROR;
            break;
        }
        char logical[256];
        if (!gs_decode(e->d_name, logical))
            continue;
        if (prefix && strncmp(logical, prefix, strlen(prefix)))
            continue;
        struct stat st;
        if (fstatat(fd, e->d_name, &st, AT_SYMLINK_NOFOLLOW)) {
            hr = GS_IO_ERROR;
            break;
        }
        if (!S_ISDIR(st.st_mode))
            continue;
        struct gs_container_info info = {.name = logical, .display_name = logical};
        if (gs_container_stat(fd, e->d_name, &info)) {
            hr = GS_IO_ERROR;
            break;
        }
        if (used)
            *used += info.total_size;
        if (cb && !cb(&info, ctx))
            break;
    }
    closedir(d);
    return hr;
}
static uint32_t PE_MS_ABI gs_enumerate(void *self, void *provider, const char *prefix, void *ctx, gs_enum_cb cb)
{
    (void)self;
    if (!cb)
        return XGAME_E_INVALIDARG;
    int fd = gs_provider_fd(provider);
    if (fd < 0)
        return XGAME_E_HANDLE;
    uint32_t hr = gs_scan(fd, prefix, ctx, cb, NULL);
    close(fd);
    log_info("XGameSave slot 13 Enumerate: provider=%p prefix=%s hr=%#x", provider, prefix ? prefix : "(all)", hr);
    return hr;
}
static uint32_t gs_quota(int fd, int64_t *out)
{
    uint64_t used = 0;
    uint32_t hr = gs_scan(fd, NULL, NULL, NULL, &used);
    if (hr)
        return hr;
    uint64_t rem = used >= GS_QUOTA ? 0 : GS_QUOTA - used;
    struct statvfs st;
    if (fstatvfs(fd, &st) == 0) {
        uint64_t avail = (uint64_t)st.f_bavail * st.f_frsize;
        if (avail < rem)
            rem = avail;
    }
    *out = (int64_t)rem;
    return 0;
}
/* Delete from the visible namespace atomically, preserving old data in a hidden
 * tombstone for discovery builds. No recursive deletion of user files. */
static _Atomic unsigned gs_delete_serial;
static uint32_t gs_delete(int fd, const char *name)
{
    char encoded[256];
    if (!gs_encode(name, encoded))
        return GS_BAD_NAME;
    struct stat st;
    if (fstatat(fd, encoded, &st, AT_SYMLINK_NOFOLLOW))
        return errno == ENOENT ? 0 : GS_IO_ERROR;
    if (!S_ISDIR(st.st_mode))
        return GS_IO_ERROR;
    char tomb[100];
    for (unsigned i = 0; i < 100; i++) {
        snprintf(tomb, sizeof(tomb), ".deleted-%ld-%u", (long)getpid(), atomic_fetch_add(&gs_delete_serial, 1));
        if (renameat2(fd, encoded, fd, tomb, RENAME_NOREPLACE) == 0)
            return 0;
        if (errno != EEXIST)
            return errno == ENOENT ? 0 : GS_IO_ERROR;
    }
    return GS_IO_ERROR;
}
/* Host-side blob storage. The guest ABI adapters will call these functions once
 * the read/update vtable slots have been identified. No guest ABI is guessed. */
#define GS_MAX_BLOB (16u * 1024u * 1024u)
#define GS_NOT_FOUND UINT32_C(0x80070002)
#define GS_DISK_FULL UINT32_C(0x80070070)

static int gs_open_container(int parent, const char *encoded)
{
    return openat(parent, encoded, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
}

static uint32_t gs_read_one(int fd, const char *name, struct xgamesave_blob *out)
{
    char encoded[256];
    if (!gs_encode(name, encoded))
        return GS_BAD_NAME;
    int file = openat(fd, encoded, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (file < 0)
        return errno == ENOENT ? GS_NOT_FOUND : GS_IO_ERROR;
    struct stat st;
    if (fstat(file, &st) || !S_ISREG(st.st_mode) || st.st_size < 0 ||
        (uint64_t)st.st_size > GS_MAX_BLOB) {
        close(file);
        return GS_IO_ERROR;
    }
    size_t size = (size_t)st.st_size;
    unsigned char *data = malloc(size ? size : 1);
    if (!data) {
        close(file);
        return XGAME_E_OUTOFMEMORY;
    }
    for (size_t pos = 0; pos < size;) {
        ssize_t n = read(file, data + pos, size - pos);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0) {
            free(data);
            close(file);
            return GS_IO_ERROR;
        }
        pos += (size_t)n;
    }
    close(file);
    out->data = data;
    out->size = size;
    return 0;
}

void xgamesave_free_blobs(struct xgamesave_blob *blobs, size_t count)
{
    if (!blobs)
        return;
    for (size_t i = 0; i < count; ++i) {
        free(blobs[i].data);
        blobs[i] = (struct xgamesave_blob){0};
    }
}

uint32_t xgamesave_read_blobs(void *provider, const char *container,
                              const char *const *names, size_t count,
                              struct xgamesave_blob *out)
{
    if (!names || !out || !count || count > SIZE_MAX / sizeof(*out))
        return XGAME_E_INVALIDARG;
    memset(out, 0, count * sizeof(*out));
    char encoded[256];
    if (!gs_encode(container, encoded))
        return GS_BAD_NAME;
    int parent = gs_provider_fd(provider);
    if (parent < 0)
        return XGAME_E_HANDLE;
    pthread_mutex_lock(&gs_storage_lock);
    int fd = gs_open_container(parent, encoded);
    uint32_t hr = fd < 0 ? (errno == ENOENT ? GS_NOT_FOUND : GS_IO_ERROR) : 0;
    for (size_t i = 0; i < count && !hr; ++i)
        hr = gs_read_one(fd, names[i], &out[i]);
    if (fd >= 0)
        close(fd);
    pthread_mutex_unlock(&gs_storage_lock);
    close(parent);
    if (hr)
        xgamesave_free_blobs(out, count);
    return hr;
}

/* Stage unchanged blobs using hard links. Modified blobs are unlinked in the
 * staging directory before writing, so the live version is never modified. */
static int gs_link_blobs(int old, int stage)
{
    int scan = openat(old, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (scan < 0)
        return -1;
    DIR *d = fdopendir(scan);
    if (!d) {
        close(scan);
        return -1;
    }
    int error = 0;
    for (;;) {
        errno = 0;
        struct dirent *e = readdir(d);
        if (!e) {
            error = errno;
            break;
        }
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
            continue;
        struct stat st;
        char logical[256];
        if (!gs_decode(e->d_name, logical) ||
            fstatat(old, e->d_name, &st, AT_SYMLINK_NOFOLLOW) || !S_ISREG(st.st_mode)) {
            error = EINVAL;
            break;
        }
        if (linkat(old, e->d_name, stage, e->d_name, 0)) {
            error = errno;
            break;
        }
    }
    closedir(d);
    return error ? -1 : 0;
}

static void gs_remove_stage(int parent, const char *name, int fd)
{
    /* Only remove regular files from a directory we own; never recurse. */
    int scan = openat(fd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (scan < 0)
        return;
    DIR *d = fdopendir(scan);
    if (!d) {
        close(scan);
        return;
    }
    struct dirent *e;
    while ((e = readdir(d))) {
        struct stat st;
        if (!fstatat(fd, e->d_name, &st, AT_SYMLINK_NOFOLLOW) && S_ISREG(st.st_mode))
            (void)unlinkat(fd, e->d_name, 0);
    }
    closedir(d);
    (void)unlinkat(parent, name, AT_REMOVEDIR);
}

static uint32_t gs_apply_change(int fd, const struct xgamesave_change *change)
{
    char encoded[256];
    if (!gs_encode(change->name, encoded))
        return GS_BAD_NAME;
    if (unlinkat(fd, encoded, 0) && errno != ENOENT)
        return GS_IO_ERROR;
    if (change->remove)
        return 0;
    int file = openat(fd, encoded, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (file < 0)
        return GS_IO_ERROR;
    uint32_t hr = 0;
    const unsigned char *data = change->data;
    for (size_t pos = 0; pos < change->size;) {
        ssize_t n = write(file, data + pos, change->size - pos);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0) {
            hr = errno == ENOSPC ? GS_DISK_FULL : GS_IO_ERROR;
            break;
        }
        pos += (size_t)n;
    }
    if (!hr && fsync(file))
        hr = GS_IO_ERROR;
    if (close(file) && !hr)
        hr = GS_IO_ERROR;
    return hr;
}

uint32_t xgamesave_commit_blobs(void *provider, const char *container,
                                const struct xgamesave_change *changes, size_t count)
{
    char encoded[256];
    if (!gs_encode(container, encoded))
        return GS_BAD_NAME;
    if (!changes || !count)
        return XGAME_E_INVALIDARG;
    size_t bytes = 0;
    for (size_t i = 0; i < count; ++i) {
        char blob[256];
        if (!gs_encode(changes[i].name, blob))
            return GS_BAD_NAME;
        if (!changes[i].remove) {
            if ((changes[i].size && !changes[i].data) || changes[i].size > GS_MAX_BLOB - bytes)
                return XGAME_E_INVALIDARG;
            bytes += changes[i].size;
        }
        for (size_t j = 0; j < i; ++j)
            if (!strcmp(changes[i].name, changes[j].name))
                return XGAME_E_INVALIDARG;
    }
    int parent = gs_provider_fd(provider);
    if (parent < 0)
        return XGAME_E_HANDLE;
    pthread_mutex_lock(&gs_storage_lock);
    uint32_t hr = 0;
    int old = gs_open_container(parent, encoded), stage = -1;
    char temp[96];
    if (old < 0 && errno != ENOENT) {
        hr = GS_IO_ERROR;
        goto done;
    }
    for (unsigned i = 0; i < 100; ++i) {
        snprintf(temp, sizeof(temp), ".update-%ld-%u", (long)getpid(), atomic_fetch_add(&gs_delete_serial, 1));
        if (!mkdirat(parent, temp, 0700)) {
            stage = gs_open_container(parent, temp);
            if (stage < 0)
                (void)unlinkat(parent, temp, AT_REMOVEDIR);
            break;
        }
        if (errno != EEXIST)
            break;
    }
    if (stage < 0) {
        hr = GS_IO_ERROR;
        goto done;
    }
    if (old >= 0 && gs_link_blobs(old, stage))
        hr = GS_IO_ERROR;
    for (size_t i = 0; i < count && !hr; ++i)
        hr = gs_apply_change(stage, &changes[i]);
    if (!hr) {
        uint64_t used = 0;
        struct gs_container_info before = {0}, after = {0};
        hr = gs_scan(parent, NULL, NULL, NULL, &used);
        if (!hr && ((old >= 0 && gs_container_stat(parent, encoded, &before)) ||
                    gs_container_stat(parent, temp, &after)))
            hr = GS_IO_ERROR;
        if (!hr && (used < before.total_size || used - before.total_size > GS_QUOTA ||
                    after.total_size > GS_QUOTA - (used - before.total_size)))
            hr = GS_DISK_FULL;
    }
    if (!hr && fsync(stage))
        hr = GS_IO_ERROR;
    if (!hr && renameat2(parent, temp, parent, encoded, old >= 0 ? RENAME_EXCHANGE : RENAME_NOREPLACE))
        hr = GS_IO_ERROR;
    if (hr)
        gs_remove_stage(parent, temp, stage);
    else {
        /* The rename is the commit point. Do not report rollback after it. */
        if (fsync(parent))
            PATCH_LOG(warn, "XGameSave committed but directory fsync failed: %d", errno);
        if (old >= 0)
            gs_remove_stage(parent, temp, old);
        (void)fsync(parent);
    }
    close(stage);
done:
    if (old >= 0)
        close(old);
    pthread_mutex_unlock(&gs_storage_lock);
    close(parent);
    return hr;
}

enum gs_op { GS_INIT,
             GS_GET_QUOTA,
             GS_DELETE };
struct gs_request {
    struct gs_request *next;
    struct xgame_async_block *async;
    xgame_completion_fn callback;
    struct guest_thread_environment env;
    enum gs_op op;
    void *provider;
    int fd;
    char *name;
    int64_t quota;
    uint32_t hr;
    bool started, ok, published, ready, consumed;
};
static struct gs_request *gs_requests;
static struct gs_request *gs_find(struct xgame_async_block *a)
{
    for (struct gs_request *r = gs_requests; r; r = r->next)
        if (r->async == a && !r->consumed)
            return r;
    return NULL;
}
static void gs_remove(struct gs_request *r)
{
    struct gs_request **p = &gs_requests;
    while (*p && *p != r)
        p = &(*p)->next;
    if (*p)
        *p = r->next;
}
static void gs_destroy(struct gs_request *r)
{
    if (r->provider)
        gs_close(NULL, r->provider);
    if (r->fd >= 0)
        close(r->fd);
    free(r->name);
    guest_thread_environment_destroy(&r->env);
    free(r);
}
static void *gs_worker(void *arg)
{
    struct gs_request *r = arg;
    unsigned long old = 0;
    bool ok = guest_thread_environment_enter(&r->env, &old) == 0;
    pthread_mutex_lock(&gs_lock);
    r->ok = ok;
    r->started = true;
    pthread_cond_broadcast(&gs_cond);
    if (!ok) {
        pthread_mutex_unlock(&gs_lock);
        return NULL;
    }
    while (!r->published)
        pthread_cond_wait(&gs_cond, &gs_lock);
    pthread_mutex_unlock(&gs_lock);
    pthread_mutex_lock(&gs_storage_lock);
    if (r->op == GS_GET_QUOTA)
        r->hr = gs_quota(r->fd, &r->quota);
    else if (r->op == GS_DELETE)
        r->hr = gs_delete(r->fd, r->name);
    pthread_mutex_unlock(&gs_storage_lock);
    /* No XUser-specific gate. Observed save callbacks take the guest manager lock. */
    pthread_mutex_lock(&gs_lock);
    r->ready = true;
    pthread_mutex_unlock(&gs_lock);
    log_info("XGameSave completion: op=%d async=%p hr=%#x", r->op, (void *)r->async, r->hr);
    r->callback(r->async);
    guest_thread_environment_leave(old);
    pthread_mutex_lock(&gs_lock);
    gs_remove(r);
    pthread_mutex_unlock(&gs_lock);
    gs_destroy(r);
    return NULL;
}
static struct gs_request *gs_new(enum gs_op op, struct xgame_async_block *a)
{
    struct gs_request *r = calloc(1, sizeof(*r));
    if (r) {
        r->op = op;
        r->async = a;
        r->fd = -1;
    }
    return r;
}
static uint32_t gs_submit(struct gs_request *r)
{
    if (!r->async || !r->async->callback || r->async->queue) {
        gs_destroy(r);
        return XGAME_E_NOTIMPL;
    }
    r->callback = r->async->callback;
    if (guest_thread_environment_initialize(&r->env)) {
        gs_destroy(r);
        return GS_IO_ERROR;
    }
    pthread_mutex_lock(&gs_lock);
    if (gs_find(r->async)) {
        pthread_mutex_unlock(&gs_lock);
        gs_destroy(r);
        return XGAME_E_INVALIDARG;
    }
    r->next = gs_requests;
    gs_requests = r;
    pthread_t t;
    if (pthread_create(&t, NULL, gs_worker, r)) {
        gs_remove(r);
        pthread_mutex_unlock(&gs_lock);
        gs_destroy(r);
        return GS_IO_ERROR;
    }
    while (!r->started)
        pthread_cond_wait(&gs_cond, &gs_lock);
    if (!r->ok) {
        gs_remove(r);
        pthread_mutex_unlock(&gs_lock);
        pthread_join(t, NULL);
        gs_destroy(r);
        return GS_IO_ERROR;
    }
    pthread_detach(t);
    r->published = true;
    pthread_cond_broadcast(&gs_cond);
    pthread_mutex_unlock(&gs_lock);
    return 0;
}
static uint32_t PE_MS_ABI gs_init_async(void *self, void *user, const char *scid, bool sync, struct xgame_async_block *a)
{
    (void)self;
    (void)sync;
    struct gs_request *r = gs_new(GS_INIT, a);
    if (!r)
        return XGAME_E_OUTOFMEMORY;
    r->hr = gs_open_provider(user, scid, &r->provider);
    log_info("XGameSave slot 4 InitializeProviderAsync: user=%p async=%p hr=%#x", user, (void *)a, r->hr);
    return gs_submit(r);
}
static uint32_t gs_result(enum gs_op op, struct xgame_async_block *a, void *out)
{
    pthread_mutex_lock(&gs_lock);
    struct gs_request *r = gs_find(a);
    uint32_t hr = XGAME_E_INVALIDARG;
    if (r && r->op == op) {
        if (!r->ready)
            hr = XGAME_E_PENDING;
        else {
            hr = r->hr;
            r->consumed = true;
            if (!hr) {
                if (op == GS_INIT) {
                    *(void **)out = r->provider;
                    r->provider = NULL;
                } else if (op == GS_GET_QUOTA)
                    *(int64_t *)out = r->quota;
            }
        }
    }
    pthread_mutex_unlock(&gs_lock);
    return hr;
}
static uint32_t PE_MS_ABI gs_init_result(void *self, struct xgame_async_block *a, void **out)
{
    (void)self;
    if (!out)
        return XGAME_E_INVALIDARG;
    *out = NULL;
    uint32_t hr = gs_result(GS_INIT, a, out);
    log_info("XGameSave slot 5 InitializeProviderResult: provider=%p hr=%#x", *out, hr);
    return hr;
}
static uint32_t PE_MS_ABI gs_quota_async(void *self, void *provider, struct xgame_async_block *a)
{
    (void)self;
    struct gs_request *r = gs_new(GS_GET_QUOTA, a);
    if (!r)
        return XGAME_E_OUTOFMEMORY;
    r->fd = gs_provider_fd(provider);
    if (r->fd < 0) {
        gs_destroy(r);
        return XGAME_E_HANDLE;
    }
    return gs_submit(r);
}
static uint32_t PE_MS_ABI gs_quota_result(void *self, struct xgame_async_block *a, int64_t *out)
{
    (void)self;
    if (!out)
        return XGAME_E_INVALIDARG;
    *out = 0;
    uint32_t hr = gs_result(GS_GET_QUOTA, a, out);
    log_info("XGameSave slot 9 GetRemainingQuotaResult: bytes=%" PRId64 " hr=%#x", *out, hr);
    return hr;
}
static uint32_t PE_MS_ABI gs_delete_async(void *self, void *provider, const char *name, struct xgame_async_block *a)
{
    (void)self;
    char encoded[256];
    if (!gs_encode(name, encoded))
        return GS_BAD_NAME;
    struct gs_request *r = gs_new(GS_DELETE, a);
    if (!r)
        return XGAME_E_OUTOFMEMORY;
    r->fd = gs_provider_fd(provider);
    if (r->fd < 0) {
        gs_destroy(r);
        return XGAME_E_HANDLE;
    }
    r->name = strdup(name);
    if (!r->name) {
        gs_destroy(r);
        return XGAME_E_OUTOFMEMORY;
    }
    return gs_submit(r);
}
static uint32_t PE_MS_ABI gs_delete_result(void *self, struct xgame_async_block *a)
{
    (void)self;
    return gs_result(GS_DELETE, a, NULL);
}
#define GS_UNKNOWN(X) X(3) X(7) X(10) X(14) X(15) X(16) X(17) X(18) X(19) X(20) X(21) X(22) X(23) X(24) X(25) X(26) X(27) X(28) X(29) X(30) X(31) X(32) X(33) X(34) X(35) X(36) X(37) X(38) X(39) X(40) X(41) X(42) X(43) X(44) X(45) X(46) X(47) X(48) X(49) X(50) X(51) X(52) X(53) X(54) X(55) X(56) X(57) X(58) X(59) X(60) X(61) X(62) X(63)
#define GS_STUB(n)                                                                                                                                         \
    static uint32_t PE_MS_ABI gs_unknown_##n(void *self, uintptr_t a, uintptr_t b, uintptr_t c)                                                            \
    {                                                                                                                                                      \
        (void)self;                                                                                                                                        \
        (void)a;                                                                                                                                           \
        (void)b;                                                                                                                                           \
        (void)c;                                                                                                                                           \
        PATCH_LOG(warn, "XGameSave unimplemented slot=%d caller=%p args=%#" PRIxPTR ",%#" PRIxPTR ",%#" PRIxPTR, n, __builtin_return_address(0), a, b, c); \
        return XGAME_E_NOTIMPL;                                                                                                                            \
    }
GS_UNKNOWN(GS_STUB)
#undef GS_STUB
#define GS_ENTRY(n) [n] = (uintptr_t)gs_unknown_##n,
static const uintptr_t gs_vtable[64] = {[0] = (uintptr_t)gs_query, [1] = (uintptr_t)gs_addref, [2] = (uintptr_t)gs_release, [4] = (uintptr_t)gs_init_async, [5] = (uintptr_t)gs_init_result, [6] = (uintptr_t)gs_close, [8] = (uintptr_t)gs_quota_async, [9] = (uintptr_t)gs_quota_result, [11] = (uintptr_t)gs_delete_async, [12] = (uintptr_t)gs_delete_result, [13] = (uintptr_t)gs_enumerate, GS_UNKNOWN(GS_ENTRY)};
#undef GS_ENTRY
#undef GS_UNKNOWN
static struct {
    const uintptr_t *vtable;
} gs_object = {gs_vtable};

bool xgamesave_query_api(const void *class_id, const void *interface_id, void **out)
{
    if (!class_id || !interface_id || !out ||
        memcmp(class_id, gs_class, sizeof(gs_class)) ||
        memcmp(interface_id, gs_iid, sizeof(gs_iid)))
        return false;

    *out = &gs_object;
    gs_addref(*out);
    return true;
}
