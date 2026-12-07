/*
 * footd --bridge; see footd-bridge.h.
 */

#include "footd-bridge.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pwd.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/stat.h>

#if defined(__APPLE__)
 #include <mach-o/dyld.h>
#endif

#include <tllist.h>

#define LOG_MODULE "bridge"
#define LOG_ENABLE_DBG 0
#include "log.h"
#include "fdm.h"
#include "footd-ports.h"
#include "footd-upload.h"
#include "session-mux.h"
#include "session-protocol.h"
#include "xmalloc.h"

extern char **environ;

/* A window's socket handed to footd: kept until footd has answered */
struct pending {
    uint64_t id;
    uint64_t token;
    int fd;
};

/* A port here the other footd wants to reach (CONNECT), until it's connected */
/* A file that's being written (UPLOAD) */
struct uploading {
    uint64_t request;
    struct upload *upload;
};

struct connect {
    uint32_t channel;
    bool probe;
};

static struct {
    struct fdm *fdm;
    struct session_mux *mux;     /* To the other footd (stdin, stdout) */
    struct session_conn footd;   /* To ours */
    bool footd_writing;

    int announced;               /* The announced channel's socket (footd's end) */
    tll(struct pending) pending;
    tll(struct connect *) connects;

    /* Files for this machine (UPLOAD), and the folder they're written to */
    tll(struct uploading) uploads;
    char *dropped;

    bool done;
} bridge = {.announced = -1};

/*
 * Starting footd
 */

char *
footd_own_path(void)
{
#if defined(__APPLE__)
    char buf[PATH_MAX];
    uint32_t size = sizeof(buf);
    if (_NSGetExecutablePath(buf, &size) != 0)
        return NULL;
    return realpath(buf, NULL);
#else
    return realpath("/proc/self/exe", NULL);
#endif
}

/* footd, as a daemon: it outlives the bridge (and the SSH connection) */
static bool
spawn_footd(int listen_fd, const char *socket_path, void *data)
{
    char *path = footd_own_path();
    if (path == NULL) {
        LOG_ERRNO("failed to find footd's executable");
        return false;
    }

    const bool ok = session_footd_spawn(path, listen_fd, socket_path, environ);
    free(path);
    return ok;
}

/*
 * A session for another machine: it gets this one's environment, its
 * user's shell, configuration and home, not the window's (they're the
 * other machine's)
 */

/* Whether there's a terminfo entry for 'term' here */
static bool
have_terminfo(const char *term)
{
    if (term[0] == '\0' || strchr(term, '/') != NULL)
        return false;

    const char *home = getenv("HOME");
    const char *env = getenv("TERMINFO");
    const char *dirs[] = {
        env != NULL ? env : "",
        home != NULL ? home : "",
        "/etc/terminfo", "/lib/terminfo", "/usr/share/terminfo", "/usr/lib/terminfo",
    };

    for (size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
        if (dirs[i][0] == '\0')
            continue;

        const char *sub = i == 1 ? "/.terminfo" : "";
        char path[PATH_MAX];

        /* By first letter, or (macOS) its hex code */
        snprintf(path, sizeof(path), "%s%s/%c/%s", dirs[i], sub, term[0], term);
        if (access(path, R_OK) == 0)
            return true;
        snprintf(path, sizeof(path), "%s%s/%02x/%s", dirs[i], sub, (unsigned char)term[0], term);
        if (access(path, R_OK) == 0)
            return true;
    }
    return false;
}

static void
add_create(struct session_msg *out, struct session_reader *r)
{
    const uint64_t id = session_read_u64(r);
    const uint64_t token = session_read_u64(r);
    const struct session_size size = session_read_size(r);
    char *cwd = session_read_str(r);
    char *conf_path = session_read_str(r);
    char *term = session_read_str(r);
    char *shell = session_read_str(r);
    const bool login_shell = session_read_u8(r);
    const uint32_t scrollback = session_read_u32(r);
    char **argv = session_read_strv(r);
    char **envp = session_read_strv(r);

    /* Without terminfo for foot here, programs would be lost */
    const char *term_here =
        term != NULL && have_terminfo(term) ? term : "xterm-256color";

    const char *home = getenv("HOME");
    if (home == NULL) {
        const struct passwd *pw = getpwuid(getuid());
        home = pw != NULL ? pw->pw_dir : "/";
    }

    /* A directory here that's asked for (foot @ launch, from a program here) */
    struct stat st;
    const bool there = cwd != NULL && cwd[0] == '/' && stat(cwd, &st) == 0 &&
                       S_ISDIR(st.st_mode);

    /* $FOOT_REMOTE: the session's window is on another machine (control-client.c) */
    size_t count = 0;
    while (environ[count] != NULL)
        count++;
    const char **env = xcalloc(count + 2, sizeof(env[0]));
    size_t n = 0;
    for (size_t i = 0; i < count; i++) {
        if (strncmp(environ[i], "SHOE_REMOTE=", 12) != 0)
            env[n++] = environ[i];
    }
    env[n++] = "SHOE_REMOTE=1";

    session_msg_u64(out, id);
    session_msg_u64(out, token);
    session_msg_size(out, &size);
    session_msg_str(out, there ? cwd : home);
    session_msg_str(out, NULL);          /* This user's foot.ini */
    session_msg_str(out, term_here);
    session_msg_str(out, NULL);          /* This user's shell */
    session_msg_u8(out, login_shell);
    session_msg_u32(out, scrollback);
    session_msg_strv(out, (const char *const *)argv);
    session_msg_strv(out, env);
    free(env);

    free(cwd);
    free(conf_path);
    free(term);
    free(shell);
    session_strv_free(argv);
    session_strv_free(envp);
}

/*
 * Messages
 */

static void
footd_update(void)
{
    const bool writing = session_conn_has_output(&bridge.footd);
    if (writing != bridge.footd_writing) {
        bridge.footd_writing = writing;
        if (writing)
            fdm_event_add(bridge.fdm, bridge.footd.fd, EPOLLOUT);
        else
            fdm_event_del(bridge.fdm, bridge.footd.fd, EPOLLOUT);
    }
}

static bool
to_footd(struct session_msg *msg, int fd)
{
    if (!session_conn_send(&bridge.footd, msg, fd))
        return false;
    footd_update();
    return true;
}

/*
 * This machine's ports, for the other one (footd-ports.h): they're
 * ours to answer, footd has no part in it
 */

static void
connected(int fd, const char *error, void *data)
{
    struct connect *c = data;
    tll_foreach(bridge.connects, it) {
        if (it->item == c) {
            tll_remove(bridge.connects, it);
            break;
        }
    }

    struct session_msg msg = {0};
    session_msg_begin(&msg, fd >= 0 ? SESSION_MSG_CONNECTED : SESSION_MSG_REFUSED);
    session_msg_u32(&msg, c->channel);
    if (fd < 0)
        session_msg_str(&msg, error);
    session_mux_send(bridge.mux, &msg);
    session_msg_free(&msg);

    if (fd >= 0 && c->probe)
        close(fd);
    else if (fd >= 0 && !session_mux_add_tcp(bridge.mux, c->channel, fd)) {
        /* (The other side has its socket on the channel by now) */
        session_msg_begin(&msg, SESSION_MSG_EOF);
        session_msg_u32(&msg, c->channel);
        session_mux_send(bridge.mux, &msg);
        session_msg_free(&msg);
    }
    free(c);
}

static bool
handle_connect(struct session_reader *r)
{
    const uint32_t channel = session_read_u32(r);
    char *host = session_read_str(r);
    const uint32_t port = session_read_u32(r);
    const bool probe = session_read_u8(r);

    if (!r->ok || port == 0 || port > UINT16_MAX) {
        free(host);
        return false;
    }

    struct connect *c = xmalloc(sizeof(*c));
    *c = (struct connect){.channel = channel, .probe = probe};
    tll_push_back(bridge.connects, c);
    ports_connect(bridge.fdm, host, port, &connected, c);
    free(host);
    return true;
}

static bool
handle_ports(struct session_reader *r)
{
    const uint64_t request = session_read_u64(r);
    if (!r->ok)
        return false;

    size_t count;
    struct listening_port *ports = ports_listening(&count);

    struct session_msg msg = {0};
    session_msg_begin(&msg, SESSION_MSG_LISTENING);
    session_msg_u64(&msg, request);
    session_msg_str(&msg, NULL);
    session_msg_u32(&msg, count);
    for (size_t i = 0; i < count; i++) {
        session_msg_u32(&msg, ports[i].port);
        session_msg_str(&msg, ports[i].program);
        session_msg_u8(&msg, ports[i].own);
    }
    const bool ok = session_mux_send(bridge.mux, &msg);
    session_msg_free(&msg);

    ports_listening_free(ports, count);
    return ok;
}

static bool
send_uploaded(uint64_t request, bool done, const char *path, const char *error)
{
    struct session_msg msg = {0};
    session_msg_begin(&msg, SESSION_MSG_UPLOADED);
    session_msg_u64(&msg, request);
    session_msg_u8(&msg, done);
    session_msg_str(&msg, path);
    session_msg_str(&msg, error);
    const bool ok = session_mux_send(bridge.mux, &msg);
    session_msg_free(&msg);
    return ok;
}

/* A piece of a file for this machine (footd-upload.h): written, and answered */
static bool
handle_upload(struct session_reader *r)
{
    const uint64_t request = session_read_u64(r);
    char *name = session_read_str(r);
    size_t len;
    const void *data = session_read_blob(r, &len);
    const uint8_t last = session_read_u8(r);
    if (!r->ok) {
        free(name);
        return false;
    }

    struct upload *upload = NULL;
    tll_foreach(bridge.uploads, it) {
        if (it->item.request == request) {
            upload = it->item.upload;
            tll_remove(bridge.uploads, it);
            break;
        }
    }

    bool ok = true;
    const char *error = NULL;
    const bool first = name != NULL && name[0] != '\0';

    if (last == 2) {
        upload_cancel(upload);
    } else if (upload == NULL && !first) {
        /* (More of one that has failed: that's been said) */
    } else {
        if (upload == NULL) {
            if (tll_length(bridge.uploads) >= 32)
                error = "too many uploads at once";
            else
                upload = upload_begin(bridge.dropped, name, &error);
        }

        if (upload == NULL || !upload_write(upload, data, len, &error)) {
            upload_cancel(upload);
            ok = send_uploaded(request, false, NULL, error);
        } else if (last == 1) {
            char *path = upload_finish(upload, &error);
            ok = send_uploaded(request, path != NULL, path, path != NULL ? NULL : error);
            free(path);
        } else {
            tll_push_back(bridge.uploads, ((struct uploading){request, upload}));
            ok = send_uploaded(request, false, NULL, NULL);
        }
    }

    free(name);
    return ok;
}

/* From the other footd: on to ours */
static bool
mux_message(struct session_mux *mux, uint32_t type, struct session_reader *r, void *data)
{
    if (type == SESSION_MSG_CONNECT)
        return handle_connect(r);
    if (type == SESSION_MSG_PORTS)
        return handle_ports(r);
    if (type == SESSION_MSG_UPLOAD)
        return handle_upload(r);

    struct session_msg msg = {0};
    session_msg_begin(&msg, type);

    if (type == SESSION_MSG_CREATE || type == SESSION_MSG_ATTACH) {
        struct session_reader peek = *r;
        const uint64_t id = session_read_u64(&peek);
        const uint64_t token = session_read_u64(&peek);

        const int fd = bridge.announced;
        bridge.announced = -1;
        if (!peek.ok || fd < 0) {
            LOG_ERR("CREATE/ATTACH without a channel");
            session_msg_free(&msg);
            if (fd >= 0)
                close(fd);
            return false;
        }

        if (type == SESSION_MSG_CREATE)
            add_create(&msg, r);
        else
            session_msg_raw(&msg, r->p, r->end - r->p);

        const bool ok = r->ok && to_footd(&msg, fd);
        session_msg_free(&msg);
        if (!ok) {
            close(fd);
            return false;
        }

        /* Until footd has answered (session_conn_send()) */
        tll_push_back(bridge.pending, ((struct pending){.id = id, .token = token, .fd = fd}));
        return true;
    }

    session_msg_raw(&msg, r->p, r->end - r->p);
    const bool ok = to_footd(&msg, -1);
    session_msg_free(&msg);
    return ok;
}

/* A channel for the next CREATE or ATTACH: a socket, its other end for footd */
static void
mux_announced(struct session_mux *mux, uint32_t channel, void *data)
{
    int fds[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, fds) < 0) {
        LOG_ERRNO("channel %u: failed to create a socket", channel);
        return;
    }

    const int buffer_size = 512 * 1024;
    for (size_t i = 0; i < 2; i++) {
        fcntl(fds[i], F_SETFD, FD_CLOEXEC);
        setsockopt(fds[i], SOL_SOCKET, SO_SNDBUF, &buffer_size, sizeof(buffer_size));
        setsockopt(fds[i], SOL_SOCKET, SO_RCVBUF, &buffer_size, sizeof(buffer_size));
    }

    if (bridge.announced >= 0)
        close(bridge.announced);
    bridge.announced = fds[1];

    session_mux_add(mux, channel, fds[0]);
}

static void
mux_closed(struct session_mux *mux, void *data)
{
    LOG_INFO("the other footd is gone");
    bridge.done = true;
}

static const struct session_mux_callbacks mux_callbacks = {
    .message = &mux_message,
    .announced = &mux_announced,
    .closed = &mux_closed,
};

/* footd has answered: the window's socket is its own now */
static void
answered(uint64_t id, uint64_t token)
{
    tll_foreach(bridge.pending, it) {
        if (it->item.id == id && it->item.token == token) {
            close(it->item.fd);
            tll_remove(bridge.pending, it);
            return;
        }
    }
}

/* From ours: on to the other footd */
static bool
fdm_footd(struct fdm *fdm, int fd, int events, void *data)
{
    if (events & EPOLLOUT) {
        if (!session_conn_flush(&bridge.footd)) {
            bridge.done = true;
            return true;
        }
        footd_update();
    }

    if (events & (EPOLLIN | EPOLLHUP)) {
        bool eof;
        bool ok = session_conn_read(&bridge.footd, &eof);

        uint32_t type;
        struct session_reader r;
        bool error;
        while (session_conn_next(&bridge.footd, &type, &r, &error)) {
            if (type == SESSION_MSG_STARTED || type == SESSION_MSG_FAILED) {
                struct session_reader peek = r;
                const uint64_t id = session_read_u64(&peek);
                const uint64_t token = session_read_u64(&peek);
                if (peek.ok)
                    answered(id, token);
            }

            struct session_msg msg = {0};
            session_msg_begin(&msg, type);
            session_msg_raw(&msg, r.p, r.end - r.p);
            session_mux_send(bridge.mux, &msg);
            session_msg_free(&msg);
        }

        if (!ok || error) {
            LOG_INFO("footd is gone");
            bridge.done = true;
        }
    }

    return true;
}

int
footd_bridge(const char *socket_path)
{
    int ret = EXIT_FAILURE;

    char *path = socket_path != NULL ? xstrdup(socket_path) : session_socket_path();
    if (path == NULL) {
        LOG_ERR("no socket for footd");
        return ret;
    }

    int fd = session_footd_connect(path, &spawn_footd, NULL);
    if (fd < 0) {
        LOG_ERRNO("%s: failed to connect to footd", path);
        free(path);
        return ret;
    }

    /* Files for this machine: in a folder next to the socket (always absolute) */
    char *slash = strrchr(path, '/');
    if (slash != NULL)
        *slash = '\0';
    const char *dir = slash != NULL ? path : ".";
    if (dir[0] == '/') {
        bridge.dropped = xasprintf("%s/dropped", dir);
    } else {
        char *cwd = getcwd(NULL, 0);
        bridge.dropped = cwd != NULL
            ? xasprintf("%s/%s/dropped", cwd, dir) : xasprintf("%s/dropped", dir);
        free(cwd);
    }
    free(path);

    int flags = fcntl(fd, F_GETFL);
    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0 ||
        fcntl(fd, F_SETFD, FD_CLOEXEC) < 0)
    {
        LOG_ERRNO("failed to configure the connection to footd");
        close(fd);
        return ret;
    }
    session_conn_init(&bridge.footd, fd);

    if ((bridge.fdm = fdm_init()) == NULL)
        goto out;

    if (!fdm_add(bridge.fdm, fd, EPOLLIN, &fdm_footd, NULL))
        goto out;

    /* stdin, stdout: SSH's (dup:ed: what's logged mustn't end up in the stream) */
    const int in = fcntl(STDIN_FILENO, F_DUPFD_CLOEXEC, 3);
    const int out = fcntl(STDOUT_FILENO, F_DUPFD_CLOEXEC, 3);
    if (in < 0 || out < 0) {
        LOG_ERRNO("failed to take over stdin/stdout");
        goto out;
    }
    const int null = open("/dev/null", O_RDWR);
    if (null >= 0) {
        dup2(null, STDIN_FILENO);
        dup2(null, STDOUT_FILENO);
        close(null);
    }

    bridge.mux = session_mux_new(bridge.fdm, in, out, &mux_callbacks, NULL);
    if (bridge.mux == NULL)
        goto out;

    while (!bridge.done) {
        if (!fdm_poll(bridge.fdm))
            break;
    }
    ret = EXIT_SUCCESS;

out:
    ports_connect_cancel(NULL);
    tll_free_and_free(bridge.connects, free);

    /* (Files that aren't all there aren't kept) */
    tll_foreach(bridge.uploads, it) {
        upload_cancel(it->item.upload);
        tll_remove(bridge.uploads, it);
    }
    free(bridge.dropped);
    bridge.dropped = NULL;
    session_mux_destroy(bridge.mux);
    tll_foreach(bridge.pending, it) {
        close(it->item.fd);
        tll_remove(bridge.pending, it);
    }
    if (bridge.announced >= 0)
        close(bridge.announced);
    if (bridge.fdm != NULL) {
        fdm_del_no_close(bridge.fdm, bridge.footd.fd);
        fdm_destroy(bridge.fdm);
    }
    session_conn_close(&bridge.footd);
    return ret;
}
