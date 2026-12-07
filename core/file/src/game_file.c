#define _GNU_SOURCE
#include <pthread.h>
#include <inttypes.h>
#include <sys/statvfs.h>
#include "game_path.h"
#include "game_file.h"
#include "win32_error.h"
#include "patch_diagnostics.h"
#include <stddef.h>
#include <dirent.h>

/* File handles share CloseHandle with the synchronization objects in this module. */
struct guest_file {
    struct guest_file *next;
    uintptr_t id;
    int fd;
};

static pthread_mutex_t file_lock = PTHREAD_MUTEX_INITIALIZER;
static struct guest_file *files;
static uintptr_t next_file_id = 0x10001;

void *PE_MS_ABI CreateFileW(const uint16_t *path, uint32_t access, uint32_t share, void *security, uint32_t disposition, uint32_t attributes, void *template_file)
{
    (void)share;
    (void)security;
    (void)template_file;
    int flags = access & 0x40000000u ? (access & 0x80000000u ? O_RDWR : O_WRONLY) : O_RDONLY;

    if (disposition < 1 || disposition > 5 || (attributes & 0x04000000u)) {
        SetLastError(87);
        PATCH_RETURN_ERROR((void *)UINTPTR_MAX);
    }
    if ((disposition == 2 || disposition == 5) && flags == O_RDONLY) {
        SetLastError(5);
        PATCH_RETURN_ERROR((void *)UINTPTR_MAX);
    }

    static const int creation[] = {0, O_CREAT | O_EXCL, O_CREAT | O_TRUNC, 0, O_CREAT, O_TRUNC};
    if (disposition == 4 && flags == O_RDONLY) {
        int existing = open_game_path(path, O_PATH, 0);
        if (existing >= 0) {
            close(existing);
            disposition = 3;
        }
    }

    int fd = open_game_path(path, flags | creation[disposition], disposition != 3);
    if (fd < 0) {
        SetLastError(win32_from_errno(errno));
        return (void *)UINTPTR_MAX;
    }

    struct guest_file *file = malloc(sizeof(*file));
    if (file == NULL) {
        close(fd);
        SetLastError(8);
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
    errno = EBADF;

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

int close_guest_file(void *handle)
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

int32_t PE_MS_ABI WriteFile(void *handle, const void *buffer, uint32_t size, uint32_t *count, void *overlapped)
{
    if (count == NULL) {
        SetLastError(87);
        PATCH_RETURN_ERROR(0);
    }

    *count = 0;
    if (overlapped != NULL) {
        SetLastError(50);
        PATCH_RETURN_ERROR(0);
    }

    int fd = guest_file_fd(handle);
    if (fd < 0) {
        SetLastError(win32_from_errno(errno));
        PATCH_RETURN_ERROR(0);
    }

    if ((fcntl(fd, F_GETFL) & O_ACCMODE) == O_RDONLY) {
        SetLastError(5);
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
        SetLastError(win32_from_errno(error));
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

int32_t PE_MS_ABI ReadFile(
    void *handle,
    void *buffer,
    uint32_t size,
    uint32_t *count,
    void *overlapped)
{
    struct guest_overlapped *ov = overlapped;

    if (count)
        *count = 0;

    if (!count && !ov) {
        SetLastError(87);
        PATCH_RETURN_ERROR(0);
    }

    int fd = guest_file_fd(handle);
    if (fd < 0) {
        SetLastError(win32_from_errno(errno));
        PATCH_RETURN_ERROR(0);
    }

    uint64_t offset = 0;
    ssize_t result;

    if (ov) {
        offset = ((uint64_t)ov->offset_high << 32) | ov->offset;

        if (offset > INT64_MAX) {
            close(fd);
            SetLastError(87);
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
        SetLastError(win32_from_errno(error));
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
            ov->event);
    } else {
        log_dbg("ReadFile sequential: read=%zd/%u",
                result, size);
    }

    if (result >= 4 && memcmp(buffer, "9FPR", 4) == 0)
        log_dbg("ReadFile delivered RPF9 magic to %p",
                buffer);

    return 1;
}

int32_t PE_MS_ABI GetFileSizeEx(void *handle, int64_t *size)
{
    int fd = guest_file_fd(handle);
    if (fd < 0) {
        SetLastError(win32_from_errno(errno));
        PATCH_RETURN_ERROR(0);
    }

    struct stat info;
    if (!size) {
        close(fd);
        SetLastError(87);
        return 0;
    }
    int ok = fstat(fd, &info) == 0;
    if (ok)
        *size = info.st_size;

    int error = errno;
    close(fd);
    if (!ok)
        SetLastError(win32_from_errno(error));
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

int32_t PE_MS_ABI GetFileTime(void *handle, void *created, void *accessed, void *modified)
{
    int fd = guest_file_fd(handle);
    if (fd < 0) {
        SetLastError(win32_from_errno(errno));
        PATCH_RETURN_ERROR(0);
    }

    struct statx info;
    int ok = statx(fd, "", AT_EMPTY_PATH, STATX_BTIME | STATX_ATIME | STATX_MTIME, &info) == 0;
    int error = errno;
    close(fd);

    if (!ok || (created && !(info.stx_mask & STATX_BTIME))) {
        SetLastError(ok ? 50 : win32_from_errno(error));
        PATCH_RETURN_WARN(0);
    }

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

int32_t PE_MS_ABI GetFileAttributesExW(
    const uint16_t *path,
    uint32_t level,
    struct guest_file_attribute_data *out)
{
    if (!out) {
        SetLastError(87);
        PATCH_RETURN_ERROR(0);
    }

    memset(out, 0, sizeof(*out));

    if (!path || level != 0) {
        SetLastError(87);
        PATCH_RETURN_ERROR(0);
    }

    int fd = open_game_path(path, O_PATH, 0);
    if (fd < 0) {
        SetLastError(win32_from_errno(errno));
        return 0;
    }

    struct statx info = {0};

    int result = statx(
        fd, "", AT_EMPTY_PATH,
        STATX_BASIC_STATS | STATX_BTIME,
        &info);

    int error = errno;
    close(fd);

    if (result < 0) {
        SetLastError(win32_from_errno(error));
        PATCH_RETURN_ERROR(0);
    }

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
        out->attributes);

    return 1;
}

/*
 * Windows x64 UCRT _stat64 (LLP64), not the Linux struct stat ABI.
 * Keep Windows timestamp field names distinct from glibc stat macros.
 */
struct guest_stat64 {
    uint32_t dev;
    uint16_t ino;
    uint16_t mode;
    int16_t nlink;
    int16_t uid;
    int16_t gid;
    uint16_t padding0;
    uint32_t rdev;
    uint32_t padding1;
    int64_t size;
    int64_t atime;
    int64_t mtime;
    int64_t ctime;
};

_Static_assert(sizeof(struct guest_stat64) == 0x38,
               "Invalid Windows _stat64 size");
_Static_assert(offsetof(struct guest_stat64, size) == 0x18,
               "Invalid Windows _stat64 size offset");
_Static_assert(offsetof(struct guest_stat64, atime) == 0x20,
               "Invalid Windows _stat64 atime offset");
_Static_assert(offsetof(struct guest_stat64, mtime) == 0x28,
               "Invalid Windows _stat64 mtime offset");
_Static_assert(offsetof(struct guest_stat64, ctime) == 0x30,
               "Invalid Windows _stat64 ctime offset");

/*
 * Like the other file helpers, this uses host errno. If the CRT runtime
 * has separate guest errno storage, route failures through its shared
 * Windows errno translation/setter as well.
 */
int32_t PE_MS_ABI crt_wstat64(
    const uint16_t *path,
    struct guest_stat64 *out)
{
    void *caller = __builtin_return_address(0);
    int saved_errno = errno;
    int error;
    const char *stage;

    if (!path || !out) {
        error = EINVAL;
        stage = "invalid argument";
        goto fail;
    }

    memset(out, 0, sizeof(*out));

    /* Read-only metadata lookup through the existing guest overlay. */
    errno = 0;
    int fd = open_game_path(path, O_PATH, 0);
    if (fd < 0) {
        error = errno ? errno : ENOENT;
        stage = "open_game_path";
        goto fail;
    }

    struct statx info = {0};
    int result = statx(fd, "", AT_EMPTY_PATH,
                       STATX_BASIC_STATS | STATX_BTIME, &info);
    error = result < 0 ? errno : 0;
    close(fd);

    if (result < 0) {
        stage = "statx";
        goto fail;
    }

    const unsigned required = STATX_TYPE | STATX_MODE |
                              STATX_SIZE | STATX_ATIME | STATX_MTIME;

    if ((info.stx_mask & required) != required) {
        error = EIO;
        stage = "statx missing required metadata";
        goto fail;
    }

    uint16_t mode;

    if (S_ISDIR(info.stx_mode)) {
        mode = 0x4000u | 0111u; /* _S_IFDIR */
    } else if (S_ISREG(info.stx_mode)) {
        mode = 0x8000u; /* _S_IFREG */
    } else if (S_ISCHR(info.stx_mode)) {
        mode = 0x2000u; /* _S_IFCHR */
    } else if (S_ISFIFO(info.stx_mode)) {
        mode = 0x1000u; /* _S_IFIFO */
    } else {
        error = EINVAL;
        stage = "unsupported file type";
        goto fail;
    }

    if (!S_ISDIR(info.stx_mode) && info.stx_size > INT64_MAX) {
        error = EOVERFLOW;
        stage = "file size exceeds INT64_MAX";
        goto fail;
    }

    /* Match the readonly convention used by GetFileAttributesExW. */
    mode |= 0444u;
    if (info.stx_mode & 0222u)
        mode |= 0222u;

    /* Windows inode, uid and gid are unused; drive numbers are provisional. */
    out->mode = mode;
    out->nlink = 1;
    out->size = S_ISDIR(info.stx_mode) ? 0 : (int64_t)info.stx_size;
    out->atime = info.stx_atime.tv_sec;
    out->mtime = info.stx_mtime.tv_sec;
    out->ctime = (info.stx_mask & STATX_BTIME)
                     ? info.stx_btime.tv_sec
                     : out->mtime;

    log_dbg(
        "_wstat64: caller=%p path=%p size=%" PRId64
        " mode=0x%x atime=%" PRId64 " mtime=%" PRId64
        " ctime=%" PRId64 " btime=%u",
        caller, (const void *)path, out->size, (unsigned)out->mode,
        out->atime, out->mtime, out->ctime,
        (unsigned)((info.stx_mask & STATX_BTIME) != 0));

    errno = saved_errno;
    return 0;

fail:
    /*
     * The resolver already prints unmapped guest paths. Include the guest
     * pointer and caller here to correlate the failure with the debugger.
     * ENOENT is a normal result for a metadata existence probe.
     */
    if (error == ENOENT || error == ENOTDIR) {
        PATCH_LOG(warn, "_wstat64: caller=%p path=%p out=%p stage=%s errno=%d (%s)",
                  caller, (const void *)path, (void *)out,
                  stage, error, strerror(error));
    } else {
        PATCH_LOG(err, "_wstat64: caller=%p path=%p out=%p stage=%s errno=%d (%s)",
                  caller, (const void *)path, (void *)out,
                  stage, error, strerror(error));
    }

    errno = error;
    return -1;
}

/* Resolve the parent under the SSD root and mutate only its final directory entry. */
static int local_entry_change(const uint16_t *path, int create, int directory)
{
    char guest[PATH_MAX];
    if (decode_game_path(path, guest) < 0) {
        SetLastError(win32_from_errno(errno));
        PATCH_RETURN_ERROR(0);
    }

    if (!strncasecmp(guest, "D:/", 3)) {
        SetLastError(5);
        return 0;
    }

    log_dbg("local_entry_change: guest=\"%s\" create=%d directory=%d",
            guest, create, directory);

    char *relative = guest + 3;
    while (*relative == '/')
        ++relative;
    int temporary = strncasecmp(guest, "T:/", 3) == 0;
    if (!temporary && !allow_local_change(relative)) {
        SetLastError(win32_from_errno(errno));
        return 0;
    }

    char *leaf = strrchr(relative, '/');
    const char *parent = ".";
    if (leaf != NULL) {
        *leaf++ = 0;
        parent = relative;
    } else {
        leaf = relative;
    }

    if (*leaf == 0 || strcmp(leaf, ".") == 0 || strcmp(leaf, "..") == 0) {
        SetLastError(87);
        PATCH_RETURN_ERROR(0);
    }

    int root = open(temporary ? GAME_TEMP_ROOT : GAME_WRITE_ROOT, O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (root < 0) {
        SetLastError(win32_from_errno(errno));
        PATCH_RETURN_ERROR(0);
    }

    struct open_how how = {.flags = O_PATH | O_DIRECTORY | O_CLOEXEC, .resolve = RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS};
    int dir = syscall(SYS_openat2, root, parent, &how, sizeof(how));
    int open_error = errno;
    close(root);
    if (dir < 0) {
        SetLastError(win32_from_errno(open_error));
        PATCH_RETURN_ERROR(0);
    }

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
    if (result != 0)
        SetLastError(win32_from_errno(error));
    return result == 0;
}

int32_t PE_MS_ABI CreateDirectoryW(const uint16_t *path, void *security)
{
    (void)security;
    return local_entry_change(path, 1, 1);
}

int32_t PE_MS_ABI DeleteFileW(const uint16_t *path)
{
    return local_entry_change(path, 0, 0);
}

int32_t PE_MS_ABI RemoveDirectoryW(const uint16_t *path)
{
    return local_entry_change(path, 0, 1);
}

int32_t PE_MS_ABI SetFilePointerEx(
    void *handle,
    int64_t distance,
    int64_t *new_position,
    uint32_t method)
{
    int whence;

    switch (method) {
    case 0: /* FILE_BEGIN */
        whence = SEEK_SET;
        break;

    case 1: /* FILE_CURRENT */
        whence = SEEK_CUR;
        break;

    case 2: /* FILE_END */
        whence = SEEK_END;
        break;

    default:
        errno = EINVAL;
        PATCH_RETURN_ERROR(0);
    }

    int fd = guest_file_fd(handle);

    if (fd < 0) {
        SetLastError(win32_from_errno(errno));
        PATCH_RETURN_ERROR(0);
    }

    off_t position = lseek(fd, (off_t)distance, whence);

    int error = errno;
    close(fd);

    if (position == (off_t)-1) {
        SetLastError(win32_from_errno(error));
        log_err(
            "SetFilePointerEx: handle=%p distance=%" PRId64
            " method=%u errno=%d (%s)",
            handle, distance, method,
            error, strerror(error));

        errno = error;
        return 0;
    }

    if (new_position != NULL)
        *new_position = (int64_t)position;

    return 1;
}

/* WIN32_FIND_DATAW and directory-search handles (not CloseHandle handles). */
struct guest_find_data {
    uint32_t attributes;
    uint32_t creation_time[2];
    uint32_t access_time[2];
    uint32_t write_time[2];
    uint32_t size_high;
    uint32_t size_low;
    uint32_t reserved0;
    uint32_t reserved1;
    uint16_t filename[260];
    uint16_t alternate_filename[14];
};

_Static_assert(sizeof(struct guest_find_data) == 592, "Invalid WIN32_FIND_DATAW size");
_Static_assert(offsetof(struct guest_find_data, filename) == 44, "Invalid cFileName offset");
_Static_assert(offsetof(struct guest_find_data, alternate_filename) == 564, "Invalid cAlternateFileName offset");

struct guest_find {
    struct guest_find *next;
    uintptr_t id;
    DIR *dirs[2];
    unsigned current;
    uint16_t pattern[PATH_MAX];
    char guest_path[PATH_MAX];
};

static pthread_mutex_t find_lock = PTHREAD_MUTEX_INITIALIZER;
static struct guest_find *finds;

static uint32_t find_error(int error)
{
    switch (error) {
    case ENOENT:
    case ENOTDIR:
        return 3; /* ERROR_PATH_NOT_FOUND */
    case EACCES:
    case EPERM:
    case EXDEV:
    case ELOOP:
        return 5;
    case EBADF:
        return 6;
    case ENOMEM:
        return 8;
    case EMFILE:
    case ENFILE:
        return 4;
    case EINVAL:
        return 87;
    case ENAMETOOLONG:
        return 206;
    case EILSEQ:
        return 1113;
    default:
        return 31;
    }
}

static int find_utf16(const char *text, uint16_t *out, size_t count)
{
    iconv_t cd = iconv_open("UTF-16LE", "UTF-8");
    if (cd == (iconv_t)-1)
        return -1;
    char *src = (char *)text, *dst = (char *)out;
    size_t bytes = strlen(text), space = (count - 1) * sizeof(*out);
    size_t rc = iconv(cd, &src, &bytes, &dst, &space);
    int error = errno;
    iconv_close(cd);
    if (rc == (size_t)-1 || bytes) {
        errno = error == E2BIG ? ENAMETOOLONG : error;
        return -1;
    }
    *(uint16_t *)dst = 0;
    return 0;
}

static uint16_t find_fold(uint16_t c)
{
    return c >= 'A' && c <= 'Z' ? (uint16_t)(c + ('a' - 'A')) : c;
}

/* Basic wildcard rules; Windows DOS wildcard edge cases are not emulated. */
static int find_match(const uint16_t *p, const uint16_t *s)
{
    const uint16_t *star = NULL, *retry = NULL;
    while (*s) {
        if (*p == '*') {
            star = ++p;
            retry = s;
        } else if (*p == '?' || (*p && find_fold(*p) == find_fold(*s))) {
            ++p;
            ++s;
        } else if (star) {
            p = star;
            s = ++retry;
        } else {
            return 0;
        }
    }
    while (*p == '*')
        ++p;
    /* Allow a trailing .* to match names without an extension. */
    return !*p || (*p == '.' && p[1] == '*' && !p[2]);
}

/* Same containment and no-symlink policy as open_game_path(). */
static int find_open_dir(const char *root, const char *relative, DIR **out)
{
    int fd = open(root, O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0)
        return -2;
    struct open_how how = {
        .flags = O_RDONLY | O_DIRECTORY | O_CLOEXEC,
        .resolve = RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS,
    };
    int dir = syscall(SYS_openat2, fd, *relative ? relative : ".", &how, sizeof(how));
    int error = errno;
    close(fd);
    if (dir < 0) {
        errno = error;
        return -1;
    }
    *out = fdopendir(dir);
    if (!*out) {
        error = errno;
        close(dir);
        errno = error;
        return -1;
    }
    return 0;
}

static void find_free(struct guest_find *search)
{
    if (!search)
        return;
    for (unsigned i = 0; i < 2; ++i)
        if (search->dirs[i])
            closedir(search->dirs[i]);
    free(search);
}

/* Return 1 for a match, 0 for exhaustion, -1 on a host error. */
static int find_next_entry(struct guest_find *search, struct guest_find_data *out)
{
    while (search->current < 2) {
        unsigned i = search->current;
        DIR *dir = search->dirs[i];
        if (!dir) {
            ++search->current;
            continue;
        }
        errno = 0;
        struct dirent *entry = readdir(dir);
        if (!entry) {
            if (errno)
                return -1;
            ++search->current;
            continue;
        }
        const char *name = entry->d_name;
        if (!strcmp(name, ".") || !strcmp(name, ".."))
            continue;
        /* G:/ reads prefer original files, not workspace copies. */
        if (i == 1 && search->dirs[0]) {
            struct stat shadow;
            if (!fstatat(dirfd(search->dirs[0]), name, &shadow, AT_SYMLINK_NOFOLLOW))
                continue;
            if (errno != ENOENT)
                return -1;
        }
        struct guest_find_data data = {0};
        if (find_utf16(name, data.filename, 260) < 0) {
            int error = errno;
            if (error != EILSEQ && error != EINVAL && error != ENAMETOOLONG)
                return -1;
            PATCH_LOG(warn, "FindFile: guest=\"%s\" skipped name=\"%s\" errno=%d (%s)",
                      search->guest_path, name, error, strerror(error));
            continue;
        }
        if (!find_match(search->pattern, data.filename))
            continue;
        struct statx info = {0};
        if (statx(dirfd(dir), name, AT_SYMLINK_NOFOLLOW,
                  STATX_BASIC_STATS | STATX_BTIME, &info) < 0) {
            if (errno == ENOENT)
                continue;
            return -1;
        }
        if ((info.stx_mask & (STATX_TYPE | STATX_MODE | STATX_SIZE)) !=
            (STATX_TYPE | STATX_MODE | STATX_SIZE)) {
            errno = EIO;
            return -1;
        }
        if (!S_ISREG(info.stx_mode) && !S_ISDIR(info.stx_mode))
            continue;
        data.attributes = S_ISDIR(info.stx_mode) ? 0x10u : 0x20u;
        if (!(info.stx_mode & 0222))
            data.attributes |= 1u;
        if (!S_ISDIR(info.stx_mode)) {
            data.size_high = (uint32_t)(info.stx_size >> 32);
            data.size_low = (uint32_t)info.stx_size;
        }
        if (info.stx_mask & STATX_BTIME)
            store_file_time(data.creation_time, info.stx_btime);
        if (info.stx_mask & STATX_ATIME)
            store_file_time(data.access_time, info.stx_atime);
        if (info.stx_mask & STATX_MTIME)
            store_file_time(data.write_time, info.stx_mtime);
        *out = data;
        log_dbg("FindFile: guest=\"%s\" root=%u name=\"%s\" size=%llu attributes=0x%x",
                search->guest_path, i, name, (unsigned long long)info.stx_size, data.attributes);
        return 1;
    }
    return 0;
}

void *PE_MS_ABI FindFirstFileW(const uint16_t *path, struct guest_find_data *out)
{
    void *caller = __builtin_return_address(0);
    struct guest_find *search = NULL;
    char guest[PATH_MAX] = {0}, parent[PATH_MAX];
    int error = EINVAL;
    uint32_t win_error = 87;
    const char *stage = "invalid arguments";
    if (!path || !out)
        goto fail;
    stage = "decode_game_path";
    if (decode_game_path(path, guest) < 0) {
        error = errno;
        win_error = find_error(error);
        goto fail;
    }
    strcpy(parent, guest);
    char *leaf = strrchr(parent, '/');
    stage = "invalid search pattern";
    error = EINVAL;
    win_error = 123;
    if (!leaf || !leaf[1] || leaf < parent + 2)
        goto fail;
    search = calloc(1, sizeof(*search));
    if (!search) {
        stage = "allocate search";
        error = ENOMEM;
        win_error = 8;
        goto fail;
    }
    strcpy(search->guest_path, guest);
    if (find_utf16(leaf + 1, search->pattern, PATH_MAX) < 0) {
        stage = "convert wildcard";
        error = errno;
        win_error = find_error(error);
        goto fail;
    }
    if (leaf == parent + 2)
        parent[3] = 0;
    else
        *leaf = 0;
    const char *relative = parent + 3;
    while (*relative == '/')
        ++relative;
    if (strpbrk(relative, "*?"))
        goto fail;
    int temporary = !strncasecmp(guest, "T:/", 3);
    int decoration = !strncasecmp(guest, "D:/", 3);
    stage = "open primary directory";
    int rc = find_open_dir(temporary ? GAME_TEMP_ROOT : decoration ? game_decoration_root()
                                                                   : game_install_root(),
                           relative, &search->dirs[0]);
    if (rc < 0) {
        error = errno;
        if (temporary || decoration || rc == -2 || error != ENOENT) {
            win_error = find_error(error);
            goto fail;
        }
    }
    if (!temporary && !decoration) {
        stage = "open workspace directory";
        rc = find_open_dir(GAME_WRITE_ROOT, relative, &search->dirs[1]);
        if (rc < 0 && errno != ENOENT) {
            error = errno;
            win_error = find_error(error);
            goto fail;
        }
    }
    if (!search->dirs[0] && !search->dirs[1]) {
        stage = "directory absent";
        error = ENOENT;
        win_error = 3;
        goto fail;
    }
    stage = "first matching entry";
    rc = find_next_entry(search, out);
    if (rc <= 0) {
        error = rc < 0 ? errno : ENOENT;
        win_error = rc < 0 ? find_error(error) : 2;
        goto fail;
    }
    /* Share the normal-file ID allocator to avoid handle collisions. */
    pthread_mutex_lock(&file_lock);
    search->id = next_file_id;
    next_file_id += 2;
    pthread_mutex_unlock(&file_lock);
    uintptr_t id = search->id;
    pthread_mutex_lock(&find_lock);
    search->next = finds;
    finds = search;
    pthread_mutex_unlock(&find_lock);
    log_dbg("FindFirstFileW: caller=%p guest=\"%s\" handle=%p", caller, guest, (void *)id);
    return (void *)id;

fail:
    find_free(search);
    if (win_error == 2 || win_error == 3) {
        PATCH_LOG(warn, "FindFirstFileW: caller=%p guest=\"%s\" stage=%s errno=%d (%s) last_error=%u",
                  caller, guest, stage, error, strerror(error), win_error);
    } else {
        PATCH_LOG(err, "FindFirstFileW: caller=%p guest=\"%s\" stage=%s errno=%d (%s) last_error=%u",
                  caller, guest, stage, error, strerror(error), win_error);
    }
    SetLastError(win_error);
    return (void *)UINTPTR_MAX;
}

int32_t PE_MS_ABI FindNextFileW(void *handle, struct guest_find_data *out)
{
    void *caller = __builtin_return_address(0);
    if (!out) {
        PATCH_LOG(err, "FindNextFileW: caller=%p handle=%p NULL output last_error=87", caller, handle);
        SetLastError(87);
        return 0;
    }
    pthread_mutex_lock(&find_lock);
    struct guest_find *search = finds;
    while (search && search->id != (uintptr_t)handle)
        search = search->next;
    if (!search) {
        pthread_mutex_unlock(&find_lock);
        PATCH_LOG(err, "FindNextFileW: caller=%p invalid handle=%p last_error=6", caller, handle);
        SetLastError(6);
        return 0;
    }
    int rc = find_next_entry(search, out);
    int error = rc < 0 ? errno : 0;
    pthread_mutex_unlock(&find_lock);
    if (rc > 0)
        return 1;
    uint32_t win_error = rc == 0 ? 18 : find_error(error);
    if (!rc) {
        log_dbg("FindNextFileW: caller=%p handle=%p exhausted last_error=18", caller, handle);
    } else {
        PATCH_LOG(err, "FindNextFileW: caller=%p handle=%p errno=%d (%s) last_error=%u",
                  caller, handle, error, strerror(error), win_error);
    }
    SetLastError(win_error);
    return 0;
}

int32_t PE_MS_ABI FindClose(void *handle)
{
    void *caller = __builtin_return_address(0);
    pthread_mutex_lock(&find_lock);
    struct guest_find **link = &finds;
    while (*link && (*link)->id != (uintptr_t)handle)
        link = &(*link)->next;
    struct guest_find *search = *link;
    if (search)
        *link = search->next;
    pthread_mutex_unlock(&find_lock);
    if (!search) {
        PATCH_LOG(err, "FindClose: caller=%p invalid handle=%p last_error=6", caller, handle);
        SetLastError(6);
        return 0;
    }
    find_free(search);
    log_dbg("FindClose: caller=%p handle=%p", caller, handle);
    return 1;
}

/* Only guest-owned file handles; duplicated fds survive concurrent CloseHandle. */
int32_t PE_MS_ABI FlushFileBuffers(void *handle)
{
    int fd = guest_file_fd(handle);
    if (fd < 0) {
        SetLastError(win32_from_errno(errno));
        return 0;
    }
    int rc;
    if ((fcntl(fd, F_GETFL) & O_ACCMODE) == O_RDONLY) {
        errno = EACCES;
        rc = -1;
    } else
        do {
            rc = fsync(fd);
        } while (rc < 0 && errno == EINTR);
    int error = errno;
    close(fd);
    if (rc < 0) {
        SetLastError(win32_from_errno(error));
        PATCH_RETURN_ERROR(0);
    }
    return 1;
}
int32_t PE_MS_ABI SetEndOfFile(void *handle)
{
    int fd = guest_file_fd(handle);
    if (fd < 0) {
        SetLastError(win32_from_errno(errno));
        return 0;
    }
    off_t pos = lseek(fd, 0, SEEK_CUR);
    int rc = -1;
    if (pos >= 0) {
        if ((fcntl(fd, F_GETFL) & O_ACCMODE) == O_RDONLY)
            errno = EACCES;
        else
            rc = ftruncate(fd, pos);
    }
    int error = errno;
    close(fd);
    if (rc < 0) {
        SetLastError(win32_from_errno(error));
        PATCH_RETURN_ERROR(0);
    }
    return 1;
}
int32_t PE_MS_ABI GetDiskFreeSpaceExW(const uint16_t *path, uint64_t *available,
                                      uint64_t *total, uint64_t *free_bytes)
{
    int fd = open_game_path(path, O_PATH | O_DIRECTORY, 0);
    if (fd < 0) {
        SetLastError(win32_from_errno(errno));
        return 0;
    }
    struct statvfs info;
    int rc = fstatvfs(fd, &info), error = errno;
    close(fd);
    if (rc < 0) {
        SetLastError(win32_from_errno(error));
        return 0;
    }
    uint64_t a, t, b;
    if (__builtin_mul_overflow((uint64_t)info.f_bavail, (uint64_t)info.f_frsize, &a) ||
        __builtin_mul_overflow((uint64_t)info.f_blocks, (uint64_t)info.f_frsize, &t) ||
        __builtin_mul_overflow((uint64_t)info.f_bfree, (uint64_t)info.f_frsize, &b)) {
        SetLastError(534);
        return 0;
    }
    if (available)
        *available = a;
    if (total)
        *total = t;
    if (free_bytes)
        *free_bytes = b;
    return 1;
}

static int filetime_to_timespec(const void *value, struct timespec *out)
{
    uint64_t ticks = 0;
    if (value)
        memcpy(&ticks, value, sizeof(ticks));
    if (!ticks || ticks == UINT64_MAX) {
        *out = (struct timespec){.tv_nsec = UTIME_OMIT};
        return 1;
    }
    if (ticks > INT64_MAX)
        return 0;
    *out = (struct timespec){.tv_sec = (int64_t)(ticks / 10000000) - INT64_C(11644473600),
                             .tv_nsec = (long)(ticks % 10000000) * 100};
    return 1;
}
int32_t PE_MS_ABI SetFileTime(void *handle, const void *created,
                              const void *accessed, const void *modified)
{
    struct timespec times[2], creation;
    if (!filetime_to_timespec(created, &creation) || !filetime_to_timespec(accessed, &times[0]) ||
        !filetime_to_timespec(modified, &times[1])) {
        SetLastError(87);
        return 0;
    }
    if (creation.tv_nsec != UTIME_OMIT) {
        SetLastError(50);
        PATCH_RETURN_WARN(0);
    }
    int fd = guest_file_fd(handle);
    if (fd < 0) {
        SetLastError(win32_from_errno(errno));
        return 0;
    }
    int rc;
    if ((fcntl(fd, F_GETFL) & O_ACCMODE) == O_RDONLY) {
        errno = EACCES;
        rc = -1;
    } else
        rc = futimens(fd, times);
    int error = errno;
    close(fd);
    if (rc < 0) {
        SetLastError(win32_from_errno(error));
        PATCH_RETURN_ERROR(0);
    }
    return 1;
}

/* Keep both ANSI and wide attribute queries on the same overlay resolver. */
uint32_t PE_MS_ABI GetFileAttributesW(const uint16_t *path)
{
    struct guest_file_attribute_data data;
    return GetFileAttributesExW(path, 0, &data) ? data.attributes : UINT32_MAX;
}
uint32_t PE_MS_ABI GetFileAttributesA(const char *path)
{
    if (!path) {
        SetLastError(87);
        return UINT32_MAX;
    }
    uint16_t wide[PATH_MAX];
    if (find_utf16(path, wide, PATH_MAX) < 0) {
        SetLastError(win32_from_errno(errno));
        return UINT32_MAX;
    }
    return GetFileAttributesW(wide);
}
