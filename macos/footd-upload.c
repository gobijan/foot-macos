#include "footd-upload.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <sys/stat.h>

#define LOG_MODULE "footd-upload"
#define LOG_ENABLE_DBG 0
#include "log.h"
#include "xmalloc.h"

struct upload {
    char *folder;
    char *name;     /* As it's to be called */
    char *partial;  /* What's written, until it's all there */
    int fd;
    size_t size;
};

/* A file's name, of what was given as one: no path, nothing hidden, nothing to end a line */
static char *
name_of(const char *given)
{
    const char *slash = strrchr(given, '/');
    const char *base = slash != NULL ? slash + 1 : given;

    size_t max = NAME_MAX - 16;
    size_t len = strlen(base);
    if (len > max) {
        len = max;
        /* Don't split a multi-byte UTF-8 sequence */
        while (len > 0 && ((unsigned char)base[len] & 0xc0) == 0x80)
            len--;
    }

    char *name = xstrndup(base, len);
    for (char *c = name; *c != '\0'; c++) {
        if ((unsigned char)*c < 0x20 || *c == 0x7f)
            *c = '_';
    }

    if (name[0] == '.')
        name[0] = '_';
    if (name[0] == '\0') {
        free(name);
        name = xstrdup("file");
    }
    return name;
}

/* Created with its parents (for the user only). False: it isn't there */
static bool
make_folder(const char *folder)
{
    if (folder == NULL || folder[0] == '\0') {
        errno = EINVAL;
        return false;
    }

    char *path = xstrdup(folder);
    for (char *slash = strchr(path + 1, '/');; slash = strchr(slash + 1, '/')) {
        if (slash != NULL)
            *slash = '\0';
        if (mkdir(path, 0700) < 0 && errno != EEXIST) {
            free(path);
            return false;
        }
        if (slash == NULL)
            break;
        *slash = '/';
    }
    free(path);

    /* Never follow a symlink, and require it to be our own directory */
    struct stat st;
    if (lstat(folder, &st) < 0)
        return false;
    if (!S_ISDIR(st.st_mode)) {
        errno = ENOTDIR;
        return false;
    }
    if (st.st_uid != geteuid()) {
        errno = EACCES;
        return false;
    }
    return true;
}

/* What was dropped long ago, and what was never finished */
static void
remove_old(const char *folder)
{
    DIR *dir = opendir(folder);
    if (dir == NULL)
        return;

    const time_t now = time(NULL);
    for (struct dirent *e; (e = readdir(dir)) != NULL;) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
            continue;

        const bool partial = e->d_name[0] == '.';
        const time_t kept = partial ? 24 * 60 * 60 : (time_t)UPLOAD_KEPT_DAYS * 24 * 60 * 60;

        struct stat st;
        if (fstatat(dirfd(dir), e->d_name, &st, AT_SYMLINK_NOFOLLOW) == 0 &&
            S_ISREG(st.st_mode) && now - st.st_mtime > kept)
        {
            unlinkat(dirfd(dir), e->d_name, 0);
        }
    }
    closedir(dir);
}

struct upload *
upload_begin(const char *folder, const char *name, const char **error)
{
    if (!make_folder(folder)) {
        *error = strerror(errno);
        return NULL;
    }
    remove_old(folder);

    char *partial = xasprintf("%s/.partial-XXXXXX", folder);
    const int fd = mkstemp(partial);
    if (fd < 0) {
        *error = strerror(errno);
        free(partial);
        return NULL;
    }
    fcntl(fd, F_SETFD, FD_CLOEXEC);

    struct upload *upload = xmalloc(sizeof(*upload));
    *upload = (struct upload){
        .folder = xstrdup(folder),
        .name = name_of(name),
        .partial = partial,
        .fd = fd,
    };
    return upload;
}

bool
upload_write(struct upload *upload, const void *data, size_t len, const char **error)
{
    if (len > UPLOAD_MAX_SIZE - upload->size) {
        *error = "the file is too large (4 GB at most)";
        return false;
    }

    for (size_t done = 0; done < len;) {
        const ssize_t n = write(upload->fd, (const char *)data + done, len - done);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0) {
            *error = n < 0 ? strerror(errno) : "nothing more could be written";
            return false;
        }
        done += n;
    }

    upload->size += len;
    return true;
}

static void
upload_free(struct upload *upload)
{
    if (upload->fd >= 0)
        close(upload->fd);
    free(upload->folder);
    free(upload->name);
    free(upload->partial);
    free(upload);
}

char *
upload_finish(struct upload *upload, const char **error)
{
    char *path = NULL;

    if (close(upload->fd) < 0) {
        *error = strerror(errno);
        upload->fd = -1;
        goto out;
    }
    upload->fd = -1;

    /* "name.png", or else "name-2.png", ...: a link doesn't replace what's there */
    const char *dot = strrchr(upload->name, '.');
    const size_t stem = dot != NULL && dot != upload->name ? (size_t)(dot - upload->name)
                                                           : strlen(upload->name);

    for (int n = 1; n < 10000; n++) {
        char *candidate = n == 1
            ? xasprintf("%s/%s", upload->folder, upload->name)
            : xasprintf("%s/%.*s-%d%s", upload->folder, (int)stem, upload->name, n,
                        upload->name + stem);

        if (link(upload->partial, candidate) == 0) {
            path = candidate;
            break;
        }

        const int why = errno;
        free(candidate);
        if (why != EEXIST) {
            *error = strerror(why);
            goto out;
        }
    }

    if (path == NULL)
        *error = "too many files of that name";

out:
    unlink(upload->partial);
    upload_free(upload);
    return path;
}

void
upload_cancel(struct upload *upload)
{
    if (upload == NULL)
        return;

    unlink(upload->partial);
    upload_free(upload);
}
