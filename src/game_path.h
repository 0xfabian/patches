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

static int decode_game_path(const uint16_t *path, char guest[PATH_MAX])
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
        O_PATH | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW
    );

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
        sizeof(how)
    );

    int failure = errno;

    close(root);

    if (existing >= 0) {
        close(existing);

        log_err(
            "blocked change to original game path G:/%s",
            relative
        );

        errno = EACCES;
        return 0;
    }

    if (failure != ENOENT) {
        log_err(
            "cannot verify original game path G:/%s: %s",
            relative,
            strerror(failure)
        );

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

    if (decode_game_path(path, guest) < 0) {
        int error = errno;

        log_err(
            "failed to decode guest path: %s",
            strerror(error)
        );

        errno = error;
        return -1;
    }

    log_dbg(
        "open game path: guest=\"%s\" flags=0x%x create=%d",
        guest,
        flags,
        create
    );

    const char *relative = guest + 3;

    while (*relative == '/')
        ++relative;

    int temporary = strncasecmp(guest, "T:/", 3) == 0;

    int writing =
        create ||
        (flags & (O_ACCMODE | O_TRUNC | O_CREAT));

    const char *roots[2];
    int root_count = 0;

    if (temporary) {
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
            O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC
        );

        if (dir < 0) {
            int error = errno;

            log_err(
                "cannot open guest mount root \"%s\": %s",
                roots[i],
                strerror(error)
            );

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
            sizeof(how)
        );

        int error = errno;

        close(dir);

        if (fd >= 0) {
            log_dbg(
                "guest file %s -> %s/%s",
                guest,
                roots[i],
                relative
            );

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
        strerror(error)
    );

    errno = error;
    return -1;
}

#endif /* PATCH_GAME_PATH_H */
