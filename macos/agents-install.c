#include "agents-install.h"

#include <errno.h>
#include <fcntl.h>
#include <pwd.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <sys/stat.h>

#define LOG_MODULE "agents"
#define LOG_ENABLE_DBG 0
#include "log.h"
#include "xmalloc.h"

#include "agents-skill.h"

static const char marker[] = "<!-- foot for macOS:";

enum outcome { WRITTEN, FOREIGN, FAILED };

static bool
exists(const char *path)
{
    struct stat st;
    return lstat(path, &st) == 0;
}

/* 'path', and the folders it's in */
static bool
make_folders(const char *path)
{
    char *copy = xstrdup(path);
    for (char *slash = strchr(copy + 1, '/'); slash != NULL; slash = strchr(slash + 1, '/')) {
        *slash = '\0';
        mkdir(copy, 0777);
        *slash = '/';
    }
    const bool ok = mkdir(copy, 0777) == 0 || errno == EEXIST;
    free(copy);
    return ok;
}

/* Whether 'path' is a skill of ours, written before */
static bool
is_ours(const char *path)
{
    struct stat st;
    if (lstat(path, &st) < 0 || !S_ISREG(st.st_mode))
        return false;

    const int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0)
        return false;

    FILE *f = fdopen(fd, "r");
    if (f == NULL) {
        close(fd);
        return false;
    }

    char text[16 * 1024];
    const size_t len = fread(text, 1, sizeof(text) - 1, f);
    fclose(f);
    text[len] = '\0';
    return strstr(text, marker) != NULL;
}

/* 'skills'/foot/SKILL.md */
static enum outcome
install(const char *skills)
{
    char *dir = xasprintf("%s/foot", skills);
    char *path = xasprintf("%s/SKILL.md", dir);
    char *tmp = xasprintf("%s.new-XXXXXX", path);
    enum outcome ret = FAILED;

    /* Somebody else's (or the user's own): theirs */
    if (exists(dir) && !is_ours(path)) {
        ret = FOREIGN;
        goto out;
    }

    /* All of it, or the one of before */
    int fd = make_folders(dir) ? mkstemp(tmp) : -1;
    FILE *f = fd >= 0 ? fdopen(fd, "w") : NULL;
    if (fd >= 0 && f == NULL) {
        close(fd);
        unlink(tmp);
    }
    if (f != NULL) {
        const mode_t mask = umask(0);
        umask(mask);
        fchmod(fileno(f), 0666 & ~mask);
        const bool written = fputs(agents_skill, f) >= 0;
        if (fclose(f) == 0 && written && rename(tmp, path) == 0)
            ret = WRITTEN;
        else
            unlink(tmp);
    }
    if (ret != WRITTEN)
        LOG_ERRNO("%s: failed to write", path);

out:
    free(tmp);
    free(path);
    free(dir);
    return ret;
}

/* An agent's own folder: where its variable says, else in the home directory */
static char *
folder(const char *variable, const char *home, const char *name)
{
    const char *env = variable != NULL ? getenv(variable) : NULL;
    return env != NULL && env[0] == '/' ? xstrdup(env) : xasprintf("%s/%s", home, name);
}

void
agents_install(struct agents_set_up *result)
{
    *result = (struct agents_set_up){0};

    const char *test_home = getenv("FOOT_AGENTS_HOME");
    const bool test = test_home != NULL && test_home[0] == '/';

    const char *home = test ? test_home : getenv("HOME");
    if (home == NULL || home[0] != '/') {
        const struct passwd *pw = getpwuid(getuid());
        home = pw != NULL ? pw->pw_dir : NULL;
    }
    if (home == NULL || home[0] != '/')
        return;

    char *claude = folder(test ? NULL : "CLAUDE_CONFIG_DIR", home, ".claude");
    char *codex = folder(test ? NULL : "CODEX_HOME", home, ".codex");
    char *opencode = folder(NULL, home, ".config/opencode");
    char *pi = folder(NULL, home, ".pi");

    const char *names[AGENTS_MAX];
    size_t count;

    for (int shared = 0; shared <= 1; shared++) {
        count = 0;
        if (!shared) {
            if (exists(claude))
                names[count++] = "Claude Code";
        } else {
            /* Those that share ~/.agents/skills */
            if (exists(codex))
                names[count++] = "Codex";
            if (exists(opencode))
                names[count++] = "opencode";
            if (exists(pi))
                names[count++] = "Pi";
        }
        if (count == 0)
            continue;

        char *skills = shared
            ? xasprintf("%s/.agents/skills", home) : xasprintf("%s/skills", claude);
        const enum outcome outcome = install(skills);

        for (size_t i = 0; i < count; i++) {
            if (outcome == WRITTEN)
                result->ready[result->ready_count++] = names[i];
            else if (outcome == FOREIGN)
                result->foreign[result->foreign_count++] = names[i];
            else
                result->failed[result->failed_count++] = names[i];
        }

        if (outcome == WRITTEN) {
            size_t home_len = strlen(home);
            while (home_len > 1 && home[home_len - 1] == '/')
                home_len--;
            const bool in_home = !test && strncmp(skills, home, home_len) == 0 &&
                skills[home_len] == '/';
            char *shown = in_home
                ? xasprintf("~%s/foot", skills + home_len) : xasprintf("%s/foot", skills);
            bool seen = false;
            for (size_t i = 0; i < result->where_count; i++)
                seen = seen || strcmp(result->where[i], shown) == 0;
            if (!seen)
                result->where[result->where_count++] = shown;
            else
                free(shown);
        }
        free(skills);
    }

    free(claude);
    free(codex);
    free(opencode);
    free(pi);
}

void
agents_install_free(struct agents_set_up *result)
{
    for (size_t i = 0; i < result->where_count; i++)
        free(result->where[i]);
    *result = (struct agents_set_up){0};
}
