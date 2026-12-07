#ifndef PATCH_GAME_PATH_H
#define PATCH_GAME_PATH_H

#include <linux/openat2.h>
#include <sys/syscall.h>
#include <sys/stat.h>
#include <strings.h>
#include <limits.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <iconv.h>
#include <fcntl.h>
#include <errno.h>
#include <log.h>

/* Environment variables are host configuration, not guest paths. */
static inline const char *game_write_root(void)
{
    const char *root = getenv("LOADER_GAME_WRITE_ROOT");
    return root && *root ? root : "/home/fabi/gta6/guest-files";
}
static inline const char *game_temp_root(void)
{
    const char *root = getenv("LOADER_GAME_TEMP_ROOT");
    return root && *root ? root : "/home/fabi/gta6/guest-files/tmp";
}
#define GAME_WRITE_ROOT game_write_root()
#define GAME_TEMP_ROOT game_temp_root()

static int decode_guest_utf16_path(const uint16_t *path, char guest[PATH_MAX])
{
    size_t length = 0;

    if (path == NULL || path[0] == 0) {
        errno = EINVAL;
        return -1;
    }

    while (length < PATH_MAX && path[length] != 0)
        ++length;

    char *source = (char *)path;
    size_t bytes = length * sizeof(*path);
    char *dest = guest;
    size_t space = PATH_MAX - 1;

    iconv_t converter = iconv_open("UTF-8", "UTF-16LE");

    if (converter == (iconv_t)-1)
        return -1;

    int converted =
        length < PATH_MAX &&
        iconv(converter, &source, &bytes, &dest, &space) != (size_t)-1;

    iconv_close(converter);

    if (!converted) {
        errno = EINVAL;
        return -1;
    }

    *dest = 0;

    for (char *c = guest; *c != 0; ++c) {
        if (*c == '\\')
            *c = '/';
    }

    return 0;
}

/* Only a configured D: mount is exposed. It is read-only. */
static inline const char *game_decoration_root(void)
{
    const char *root = getenv("LOADER_GAME_DECORATION_ROOT");
    return root && *root ? root : NULL;
}

static int validate_game_mount(const char *guest)
{
    if (!strncasecmp(guest, "D:/", 3)) {
        if (game_decoration_root())
            return 0;
        log_dbg("guest D: mount not configured: \"%s\"", guest);
        errno = ENOENT;
        return -1;
    }
    /* Supported Xbox mount points:
     * G:/ - Game installation and writable overlay.
     * T:/ - Local temporary storage.
     */
    if (strncasecmp(guest, "G:/", 3) != 0 &&
        strncasecmp(guest, "T:/", 3) != 0) {
        log_err("unmapped guest path: \"%s\"", guest);
        errno = ENOENT;
        return -1;
    }

    log_dbg("successfully decoded guest path: \"%s\"", guest);

    return 0;
}

static inline int decode_game_path(const uint16_t *path, char guest[PATH_MAX])
{
    if (decode_guest_utf16_path(path, guest) < 0)
        return -1;
    return validate_game_mount(guest);
}

/* Trust only the executable path supplied by the loader. Do not resolve an
 * arbitrary guest path through realpath() or open it outside the mounts. */
static inline int guest_executable_alias(const char *guest, int flags, int create,
                                         int *matched)
{
    *matched = 0;
    const char *configured = getenv("PE_LOADER_ARGV0");
    if (!configured || !*configured)
        return -1;
    int literal = strcmp(guest, configured) == 0;
    /* Match the PE at the root of G:, as reported by GetModuleFileName.
     * No arbitrary relative/absolute guest path is resolved on the host. */
    const char *base = strrchr(configured, '/');
    base = base ? base + 1 : configured;
    if (!strncasecmp(guest, "G:/", 3)) {
        const char *relative = guest + 3;
        while (*relative == '/' || (relative[0] == '.' && relative[1] == '/'))
            relative += *relative == '/' ? 1 : 2;
        if (*base && !strcasecmp(relative, base))
            literal = 1;
    }
    if (!literal && guest[0] != '/')
        return -1;
    char *absolute = realpath(configured, NULL);
    if (!literal && (!absolute || strcmp(guest, absolute))) {
        free(absolute);
        return -1;
    }
    *matched = 1;
    if (create || (flags & (O_ACCMODE | O_TRUNC | O_CREAT | O_APPEND))) {
        free(absolute);
        errno = EACCES;
        return -1;
    }
    int fd = open(absolute ? absolute : configured, flags | O_CLOEXEC | O_NOFOLLOW);
    int failure = errno;
    free(absolute);
    if (fd >= 0) {
        struct stat st;
        if (fstat(fd, &st) < 0 || !S_ISREG(st.st_mode)) {
            close(fd);
            errno = EACCES;
            return -1;
        }
        log_dbg("guest executable alias: %s (read-only)", guest);
    }
    errno = failure;
    return fd;
}

static const char *game_install_root(void)
{
    const char *root = getenv("LOADER_GAME_ROOT");

    return root && *root
               ? root
               : "/mnt/storage/gta6/GTA6.Xbox.v1.0.2.1-CYBERLEEK";
}

/* Only a confirmed absent entry is eligible for a workspace mutation. */
static int allow_local_change(const char *relative)
{
    int root = open(
        game_install_root(),
        O_PATH | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);

    if (root < 0) {
        int error = errno;
        log_err("cannot check game install root: %s", strerror(error));
        errno = error;
        return 0;
    }

    struct open_how how = {
        .flags = O_PATH | O_CLOEXEC,
        .resolve = RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS,
    };

    int existing = syscall(
        SYS_openat2,
        root,
        *relative ? relative : ".",
        &how,
        sizeof(how));

    int failure = errno;

    close(root);

    if (existing >= 0) {
        close(existing);

        log_err(
            "blocked change to original game path G:/%s",
            relative);

        errno = EACCES;
        return 0;
    }

    if (failure != ENOENT) {
        log_err(
            "cannot verify original game path G:/%s: %s",
            relative,
            strerror(failure));

        errno = failure;
        return 0;
    }

    return 1;
}

/*
 * G:/ reads consult the original installation first,
 * followed by the writable workspace.
 *
 * G:/ writes are restricted to the workspace and cannot
 * modify existing entries in the original installation.
 *
 * T:/ reads and writes operate exclusively within the
 * local temporary storage directory.
 */
static int open_game_path(const uint16_t *path, int flags, int create)
{
    char guest[PATH_MAX];

    if (decode_guest_utf16_path(path, guest) < 0) {
        int error = errno;

        log_err(
            "failed to decode guest path: %s",
            strerror(error));

        errno = error;
        return -1;
    }

    log_dbg(
        "open game path: guest=\"%s\" flags=0x%x create=%d",
        guest,
        flags,
        create);

    int executable_matched;
    int executable_fd = guest_executable_alias(guest, flags, create, &executable_matched);
    if (executable_matched)
        return executable_fd;
    if (validate_game_mount(guest) < 0)
        return -1;

    const char *relative = guest + 3;

    while (*relative == '/')
        ++relative;

    int temporary = strncasecmp(guest, "T:/", 3) == 0;

    int writing =
        create ||
        (flags & (O_ACCMODE | O_TRUNC | O_CREAT));

    const char *roots[2];
    int root_count = 0;

    if (!strncasecmp(guest, "D:/", 3)) {
        if (writing) {
            errno = EACCES;
            return -1;
        }
        const char *root = game_decoration_root();
        if (!root) {
            errno = ENOENT;
            return -1;
        }
        roots[root_count++] = root;
    } else if (temporary) {
        /*
         * Temporary storage is independent of the game
         * installation. Both reads and writes are allowed.
         */
        roots[root_count++] = GAME_TEMP_ROOT;
    } else if (writing) {
        /*
         * Never allow modifications to an existing entry
         * in the original installation.
         */
        if (!allow_local_change(relative))
            return -1;

        roots[root_count++] = GAME_WRITE_ROOT;
    } else {
        /*
         * Search the original installation first, then
         * fall back to files created in the workspace.
         */
        roots[root_count++] = game_install_root();
        roots[root_count++] = GAME_WRITE_ROOT;
    }

    for (int i = 0; i < root_count; ++i) {
        int dir = open(
            roots[i],
            O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);

        if (dir < 0) {
            int error = errno;

            log_err(
                "cannot open guest mount root \"%s\": %s",
                roots[i],
                strerror(error));

            errno = error;
            return -1;
        }

        struct open_how how = {
            .flags = (unsigned)(flags | O_CLOEXEC),
            .mode = flags & O_CREAT ? 0600 : 0,
            .resolve = RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS,
        };

        int fd = syscall(
            SYS_openat2,
            dir,
            *relative ? relative : ".",
            &how,
            sizeof(how));

        int error = errno;

        close(dir);

        if (fd >= 0) {
            log_dbg(
                "guest file %s -> %s/%s",
                guest,
                roots[i],
                relative);

            return fd;
        }

        errno = error;

        if (error != ENOENT)
            break;
    }

    int error = errno;

    if (temporary && error == ENOENT && !writing) {
        log_warn("guest temporary file absent: path=\"%s\" flags=0x%x errno=%d (%s)",
                 guest, flags, error, strerror(error));
        errno = error;
        return -1;
    }

    log_err(
        "guest file open failed: path=\"%s\" flags=0x%x "
        "create=%d errno=%d (%s)",
        guest,
        flags,
        create,
        error,
        strerror(error));

    errno = error;
    return -1;
}

#endif /* PATCH_GAME_PATH_H */
