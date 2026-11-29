#include "patch_diagnostics.h"

/* File handles share CloseHandle with the synchronization objects in this module. */
struct guest_file {
    struct guest_file *next;
    uintptr_t id;
    int fd;
};

static pthread_mutex_t file_lock = PTHREAD_MUTEX_INITIALIZER;
static struct guest_file *files;
static uintptr_t next_file_id = 0x10001;

static void *PE_MS_ABI CreateFileW(const uint16_t *path, uint32_t access, uint32_t share, void *security, uint32_t disposition, uint32_t attributes, void *template_file)
{
    (void)share;
    (void)security;
    (void)template_file;
    int flags = access & 0x40000000u ? (access & 0x80000000u ? O_RDWR : O_WRONLY) : O_RDONLY;

    if (disposition < 1 || disposition > 5 || (attributes & 0x04000000u))
        PATCH_RETURN_ERROR((void *)UINTPTR_MAX);

    static const int creation[] = {0, O_CREAT | O_EXCL, O_CREAT | O_TRUNC, 0, O_CREAT, O_TRUNC};
    if (disposition == 4 && flags == O_RDONLY) {
        int existing = open_game_path(path, O_PATH, 0);
        if (existing >= 0) {
            close(existing);
            disposition = 3;
        }
    }

    int fd = open_game_path(path, flags | creation[disposition], disposition != 3);
    if (fd < 0)
        return (void *)UINTPTR_MAX;

    struct guest_file *file = malloc(sizeof(*file));
    if (file == NULL) {
        close(fd);
        PATCH_RETURN_ERROR((void *)UINTPTR_MAX);
    }

    pthread_mutex_lock(&file_lock);
    file->id = next_file_id;
    next_file_id += 2;
    file->fd = fd;
    file->next = files;
    files = file;
    uintptr_t id = file->id;
    pthread_mutex_unlock(&file_lock);
    return (void *)id;
}

static int guest_file_fd(void *handle)
{
    int fd = -1;

    pthread_mutex_lock(&file_lock);
    for (struct guest_file *file = files; file; file = file->next) {
        if (file->id == (uintptr_t)handle) {
            fd = fcntl(file->fd, F_DUPFD_CLOEXEC, 0);
            break;
        }
    }
    pthread_mutex_unlock(&file_lock);
    return fd;
}

static int close_guest_file(void *handle)
{
    pthread_mutex_lock(&file_lock);
    for (struct guest_file **link = &files; *link; link = &(*link)->next) {
        struct guest_file *file = *link;
        if (file->id == (uintptr_t)handle) {
            *link = file->next;
            close(file->fd);
            free(file);
            pthread_mutex_unlock(&file_lock);
            return 1;
        }
    }
    pthread_mutex_unlock(&file_lock);
    return 0;
}

static int32_t PE_MS_ABI WriteFile(void *handle, const void *buffer, uint32_t size, uint32_t *count, void *overlapped)
{
    if (count == NULL)
        PATCH_RETURN_ERROR(0);

    *count = 0;
    if (overlapped != NULL)
        PATCH_RETURN_ERROR(0);

    int fd = guest_file_fd(handle);
    if (fd < 0)
        PATCH_RETURN_ERROR(0);

    if ((fcntl(fd, F_GETFL) & O_ACCMODE) == O_RDONLY) {
        log_err("WriteFile blocked on read-only guest file handle %p", handle);
        close(fd);
        PATCH_RETURN_ERROR(0);
    }

    ssize_t result;
    do {
        result = write(fd, buffer, size);
    } while (result < 0 && errno == EINTR);
    int error = errno;
    close(fd);

    if (result < 0) {
        PATCH_LOG(err, "WriteFile: caller=%p handle=%p bytes=%u failed errno=%d (%s)",
                  __builtin_return_address(0), handle, size, error, strerror(error));
        return 0;
    }

    *count = (uint32_t)result;
    return 1;
}

struct guest_overlapped {
    uint64_t internal;
    uint64_t internal_high;
    uint32_t offset;
    uint32_t offset_high;
    void *event;
};

_Static_assert(sizeof(struct guest_overlapped) == 32,
               "Invalid OVERLAPPED layout");

static int32_t PE_MS_ABI ReadFile(
    void *handle,
    void *buffer,
    uint32_t size,
    uint32_t *count,
    void *overlapped)
{
    struct guest_overlapped *ov = overlapped;

    if (count)
        *count = 0;

    if (!count && !ov)
        PATCH_RETURN_ERROR(0);

    int fd = guest_file_fd(handle);
    if (fd < 0)
        PATCH_RETURN_ERROR(0);

    uint64_t offset = 0;
    ssize_t result;

    if (ov) {
        offset = ((uint64_t)ov->offset_high << 32)
               | ov->offset;

        if (offset > INT64_MAX) {
            close(fd);
            PATCH_RETURN_ERROR(0);
        }

        ov->internal_high = 0;

        if (ov->event)
            ResetEvent(ov->event);

        do {
            result = pread(fd, buffer, size, (off_t)offset);
        } while (result < 0 && errno == EINTR);
    } else {
        do {
            result = read(fd, buffer, size);
        } while (result < 0 && errno == EINTR);
    }

    int error = result < 0 ? errno : 0;
    close(fd);

    if (result < 0) {
        log_err("ReadFile failed: handle=%p errno=%d",
                handle, error);

        if (ov)
            ov->internal = 0xC0000001u; // STATUS_UNSUCCESSFUL

        PATCH_RETURN_ERROR(0);
    }

    if (count)
        *count = (uint32_t)result;

    if (ov) {
        ov->internal_high = (uint64_t)result;
        ov->internal = 0; // STATUS_SUCCESS

        if (ov->event)
            SetEvent(ov->event);

        log_dbg(
            "ReadFile overlapped: offset=0x%lx "
            "read=%zd/%u event=%p",
            (unsigned long)offset,
            result,
            size,
            ov->event
        );
    } else {
        log_dbg("ReadFile sequential: read=%zd/%u",
                result, size);
    }

    if (result >= 4 && memcmp(buffer, "9FPR", 4) == 0)
        log_dbg("ReadFile delivered RPF9 magic to %p",
                buffer);

    return 1;
}

static int32_t PE_MS_ABI GetFileSizeEx(void *handle, int64_t *size)
{
    int fd = guest_file_fd(handle);
    if (fd < 0)
        PATCH_RETURN_ERROR(0);

    struct stat info;
    int ok = size && fstat(fd, &info) == 0;
    if (ok)
        *size = info.st_size;

    int error = errno;
    close(fd);
    if (!ok)
        PATCH_LOG(err, "GetFileSizeEx: caller=%p handle=%p output=%p fstat errno=%d",
                  __builtin_return_address(0), handle, (void *)size, error);
    return ok;
}

static void store_file_time(void *out, struct statx_timestamp time)
{
    uint64_t ticks = ((uint64_t)time.tv_sec + UINT64_C(11644473600)) * UINT64_C(10000000) + time.tv_nsec / 100;
    memcpy(out, &ticks, sizeof(ticks));
}

static int32_t PE_MS_ABI GetFileTime(void *handle, void *created, void *accessed, void *modified)
{
    int fd = guest_file_fd(handle);
    if (fd < 0)
        PATCH_RETURN_ERROR(0);

    struct statx info;
    int ok = statx(fd, "", AT_EMPTY_PATH, STATX_BTIME | STATX_ATIME | STATX_MTIME, &info) == 0;
    close(fd);

    if (!ok || (created && !(info.stx_mask & STATX_BTIME)))
        PATCH_RETURN_WARN(0);

    if (created)
        store_file_time(created, info.stx_btime);
    if (accessed)
        store_file_time(accessed, info.stx_atime);
    if (modified)
        store_file_time(modified, info.stx_mtime);
    return 1;
}

struct guest_file_attribute_data {
    uint32_t attributes;
    uint32_t creation_time[2];
    uint32_t access_time[2];
    uint32_t write_time[2];
    uint32_t size_high;
    uint32_t size_low;
};

_Static_assert(sizeof(struct guest_file_attribute_data) == 36,
               "Invalid WIN32_FILE_ATTRIBUTE_DATA layout");

static int32_t PE_MS_ABI GetFileAttributesExW(
    const uint16_t *path,
    uint32_t level,
    struct guest_file_attribute_data *out)
{
    if (!out)
        PATCH_RETURN_ERROR(0);

    memset(out, 0, sizeof(*out));

    if (!path || level != 0)
        PATCH_RETURN_ERROR(0);

    int fd = open_game_path(path, O_PATH, 0);
    if (fd < 0)
        return 0;

    struct statx info = {0};

    int result = statx(
        fd, "", AT_EMPTY_PATH,
        STATX_BASIC_STATS | STATX_BTIME,
        &info
    );

    close(fd);

    if (result < 0)
        PATCH_RETURN_ERROR(0);

    if (S_ISDIR(info.stx_mode)) {
        out->attributes = 0x10; /* FILE_ATTRIBUTE_DIRECTORY */
    } else {
        out->attributes = 0x20; /* FILE_ATTRIBUTE_ARCHIVE */
        out->size_high = (uint32_t)(info.stx_size >> 32);
        out->size_low = (uint32_t)info.stx_size;
    }

    if (!(info.stx_mode & 0222))
        out->attributes |= 0x01; /* FILE_ATTRIBUTE_READONLY */

    if (info.stx_mask & STATX_BTIME)
        store_file_time(out->creation_time, info.stx_btime);

    if (info.stx_mask & STATX_ATIME)
        store_file_time(out->access_time, info.stx_atime);

    if (info.stx_mask & STATX_MTIME)
        store_file_time(out->write_time, info.stx_mtime);

    log_info(
        "GetFileAttributesExW: caller=%p "
        "size=%llu attributes=0x%x",
        __builtin_return_address(0),
        (unsigned long long)info.stx_size,
        out->attributes
    );

    return 1;
}

/* Resolve the parent under the SSD root and mutate only its final directory entry. */
static int local_entry_change(const uint16_t *path, int create, int directory)
{
    char guest[PATH_MAX];
    if (decode_game_path(path, guest) < 0)
        PATCH_RETURN_ERROR(0);

    log_dbg("local_entry_change: guest=\"%s\" create=%d directory=%d",
            guest, create, directory);

    char *relative = guest + 3;
    if (!allow_local_change(relative))
        return 0;

    char *leaf = strrchr(relative, '/');
    const char *parent = ".";
    if (leaf != NULL) {
        *leaf++ = 0;
        parent = relative;
    } else {
        leaf = relative;
    }

    if (*leaf == 0 || strcmp(leaf, ".") == 0 || strcmp(leaf, "..") == 0)
        PATCH_RETURN_ERROR(0);

    int root = open(GAME_WRITE_ROOT, O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (root < 0)
        PATCH_RETURN_ERROR(0);

    struct open_how how = {.flags = O_PATH | O_DIRECTORY | O_CLOEXEC, .resolve = RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS};
    int dir = syscall(SYS_openat2, root, parent, &how, sizeof(how));
    close(root);
    if (dir < 0)
        PATCH_RETURN_ERROR(0);

    int result = create ? mkdirat(dir, leaf, 0700) : unlinkat(dir, leaf, directory ? AT_REMOVEDIR : 0);
    int error = errno;
    close(dir);
    if (result != 0) {
        if (error == ENOENT || error == EEXIST)
            PATCH_LOG(warn, "local_entry_change: parent=%s leaf=%s create=%d directory=%d errno=%d (%s)",
                      parent, leaf, create, directory, error, strerror(error));
        else
            PATCH_LOG(err, "local_entry_change: parent=%s leaf=%s create=%d directory=%d errno=%d (%s)",
                      parent, leaf, create, directory, error, strerror(error));
    }
    return result == 0;
}

static int32_t PE_MS_ABI CreateDirectoryW(const uint16_t *path, void *security)
{
    (void)security;
    return local_entry_change(path, 1, 1);
}

static int32_t PE_MS_ABI DeleteFileW(const uint16_t *path)
{
    return local_entry_change(path, 0, 0);
}

static int32_t PE_MS_ABI RemoveDirectoryW(const uint16_t *path)
{
    return local_entry_change(path, 0, 1);
}
