/*
 * Persistent sessions: the windows' side. See session.h, and footd.c.
 *
 * foot has one control connection to footd, and each terminal a socket
 * of its own (one end is the terminal's, the other footd's). footd is
 * started when there's none; the connection is kept while foot runs,
 * which keeps footd running too.
 */

#include "session.h"

#include <errno.h>
#include <fcntl.h>
#include <libproc.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <mach-o/dyld.h>
#include <sys/epoll.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>

#include <tllist.h>

#define LOG_MODULE "session"
#define LOG_ENABLE_DBG 0
#include "log.h"
#include "config.h"
#include "control.h"
#include "fdm.h"
#include "render.h"
#include "session-protocol.h"
#include "terminal.h"
#include "util.h"
#include "xmalloc.h"

extern char **environ;

/* How long foot waits for footd's answer, when it has to */
#define LIST_TIMEOUT_MS 3000

struct session_link {
    struct terminal *term;
    uint64_t id;
    uint64_t token;         /* This attachment's, for footd to tell windows apart */

    char pty_path[32];      /* The terminal's end, to open: /dev/fd/N */
    int window_fd;          /* Until the terminal has opened it */
    int footd_fd;           /* footd's end: until footd has answered */

    bool attach;            /* To an existing session, not a new one */
    bool held;              /* Not attached before sessions_release() */
    bool sent;              /* CREATE or ATTACH */
    bool started;           /* footd answered */
    bool detached;          /* It ended, or another window took over */
    bool kept;              /* Closed, but not ended yet (Edit > Undo Close) */
    bool lost;              /* footd's FAILED, or DETACHED: its end isn't this window's to hear of */

    struct session_size size;
    pid_t pid;

    /* What runs in it (CREATE) */
    char *cwd;
    char **argv;
    char **envp;
    char *conf_path;
    char *term_env;
    char *shell;
    bool login_shell;
    uint32_t scrollback_lines;

    char *host;             /* On another machine (over SSH); NULL: here */
    char *host_cwd;         /* In this directory there; NULL: its user's home */
};

/* What was asked about another machine's ports, until footd has answered */
struct port_request {
    uint64_t id;
    struct session_link *link;
    sessions_port_cb opened;    /* sessions_open_port() */
    sessions_ports_cb listed;   /* sessions_list_ports() */
    void *data;
};

/* A file that's being sent to another machine, until it's all there */
/* A session of the footd before (session.h: 'kept') */
struct dormant {
    uint64_t id;
    char *cwd;
};

struct upload_request {
    uint64_t id;
    char *host;
    char *name;     /* Until its first piece is sent */
    sessions_upload_cb answered;
    void *data;
};

static struct {
    bool enabled;
    struct fdm *fdm;

    struct session_conn conn;   /* conn.fd < 0: not connected */
    bool writing;

    tll(struct session_link *) links;
    bool detaching;

    /* sessions_attach_next() */
    uint64_t attach_id;
    bool attach_hold;

    /* sessions_create_next_on(), sessions_create_next_there() */
    char *next_host;
    char *next_host_cwd;
    bool next_only_there;

    uint32_t features;      /* footd's (WELCOME) */
    bool welcomed;

    /* sessions_watch_remotes() */
    void (*remotes_changed)(const struct session_remote *remotes, size_t count, void *data);
    void *remotes_data;

    /* sessions_set_login() */
    void (*ask)(uint64_t id, const char *host, const char *prompt, bool confirm, bool again,
                void *data);
    void (*asked)(uint64_t id, void *data);
    void *login_data;

    /* sessions_uninstall(): told once footd has answered */
    void (*uninstalled)(const char *host, const char *error, void *data);
    void *uninstalled_data;

    /* sessions_list(), waiting for footd's answer */
    struct session_list *list;
    bool list_done;

    /* sessions_open_port(), sessions_list_ports() */
    tll(struct port_request) port_requests;
    tll(struct upload_request) uploads;
    sessions_kept_cb kept;

    /* Sessions footd listed as kept, not running: created again by who attaches to them */
    tll(struct dormant) dormant;
    uint64_t next_request;
} client = {.conn = {.fd = -1}};

void
sessions_enable(bool enable)
{
    client.enabled = enable;
}

static struct session_link *
find_link(uint64_t id, uint64_t token)
{
    tll_foreach(client.links, it) {
        if (it->item->id == id && it->item->token == token)
            return it->item;
    }
    return NULL;
}

static char **
strv_dup(char *const *strv)
{
    size_t count = 0;
    while (strv != NULL && strv[count] != NULL)
        count++;

    char **copy = xcalloc(count + 1, sizeof(copy[0]));
    for (size_t i = 0; i < count; i++)
        copy[i] = xstrdup(strv[i]);
    return copy;
}

static void
close_footd_fd(struct session_link *link)
{
    if (link->footd_fd >= 0)
        close(link->footd_fd);
    link->footd_fd = -1;
}

/*
 * The connection
 */

static void disconnect(void);

static void
update_writing(void)
{
    const bool writing = client.conn.fd >= 0 && session_conn_has_output(&client.conn);
    if (writing == client.writing)
        return;

    client.writing = writing;
    if (writing)
        fdm_event_add(client.fdm, client.conn.fd, EPOLLOUT);
    else
        fdm_event_del(client.fdm, client.conn.fd, EPOLLOUT);
}

static bool
send_msg(struct session_msg *msg, int fd)
{
    if (client.conn.fd < 0)
        return false;

    if (!session_conn_send(&client.conn, msg, fd)) {
        disconnect();
        return false;
    }

    update_writing();
    return true;
}

/* WATCH (if footd can) */
static void
send_watch(bool on)
{
    if (!client.welcomed || !(client.features & SESSION_FEATURE_WATCH))
        return;

    struct session_msg msg = {0};
    session_msg_begin(&msg, SESSION_MSG_WATCH);
    session_msg_u8(&msg, on);
    send_msg(&msg, -1);
    session_msg_free(&msg);
}

/*
 * Those of 'link' (NULL: all) aren't answered any more: they're told
 * why, or ('gone') that the link's terminal is gone
 */
static void
port_requests_end(const struct session_link *link, bool gone, const char *error)
{
    tll_foreach(client.port_requests, it) {
        const struct port_request request = it->item;
        if (link != NULL && request.link != link)
            continue;

        tll_remove(client.port_requests, it);
        struct terminal *term = gone ? NULL : request.link->term;
        if (request.opened != NULL)
            request.opened(term, 0, error, request.data);
        else
            request.listed(term, NULL, 0, error, request.data);
    }
}

/* footd's answer to the request 'id' (taken); false: there's none */
static bool
port_request_take(uint64_t id, struct port_request *request)
{
    tll_foreach(client.port_requests, it) {
        if (it->item.id == id) {
            *request = it->item;
            tll_remove(client.port_requests, it);
            return true;
        }
    }
    return false;
}

static void
handle_forwarded(struct session_reader *r)
{
    const uint64_t id = session_read_u64(r);
    const uint32_t port = session_read_u32(r);
    char *error = session_read_str(r);

    struct port_request request;
    if (r->ok && port_request_take(id, &request) && request.opened != NULL) {
        const bool failed = port == 0 || port > UINT16_MAX || (error != NULL && error[0] != '\0');
        request.opened(request.link->term, failed ? 0 : port,
                       !failed ? NULL : error != NULL && error[0] != '\0' ? error : "it failed",
                       request.data);
    }
    free(error);
}

/* None of them is answered any more: they're told why */
static void
uploads_end(const char *error)
{
    tll_foreach(client.uploads, it) {
        const struct upload_request upload = it->item;
        tll_remove(client.uploads, it);
        upload.answered(upload.id, false, NULL, error, upload.data);
        free(upload.host);
        free(upload.name);
    }
}

static void
handle_uploaded(struct session_reader *r)
{
    const uint64_t id = session_read_u64(r);
    const bool done = session_read_u8(r);
    char *path = session_read_str(r);
    char *error = session_read_str(r);
    const bool failed = error != NULL && error[0] != '\0';

    tll_foreach(client.uploads, it) {
        if (!r->ok || it->item.id != id)
            continue;

        const struct upload_request upload = it->item;
        if (done || failed) {
            tll_remove(client.uploads, it);
            free(upload.host);
            free(upload.name);
        }

        upload.answered(id, done && !failed && path != NULL, path, failed ? error : NULL,
                        upload.data);
        break;
    }

    free(path);
    free(error);
}

bool
sessions_upload_supported(void)
{
    return client.conn.fd >= 0 && (client.features & SESSION_FEATURE_UPLOAD);
}

uint64_t
sessions_upload_begin(struct session_link *link, const char *name,
                      sessions_upload_cb answered, void *data)
{
    if (link == NULL || link->host == NULL || !sessions_upload_supported())
        return 0;

    const uint64_t id = ++client.next_request;
    tll_push_back(client.uploads, ((struct upload_request){
        .id = id, .host = xstrdup(link->host), .name = xstrdup(name),
        .answered = answered, .data = data,
    }));
    return id;
}

static bool
upload_send(struct upload_request *upload, const void *data, size_t len, uint8_t last)
{
    struct session_msg msg = {0};
    session_msg_begin(&msg, SESSION_MSG_UPLOAD);
    session_msg_u64(&msg, upload->id);
    session_msg_str(&msg, upload->host);
    session_msg_str(&msg, upload->name);
    session_msg_blob(&msg, data, len);
    session_msg_u8(&msg, last);

    /* Free before send_msg(): a disconnect() inside it frees *upload */
    free(upload->name);
    upload->name = NULL;

    const bool ok = send_msg(&msg, -1);
    session_msg_free(&msg);
    return ok;
}

bool
sessions_upload_send(uint64_t id, const void *data, size_t len, bool last)
{
    tll_foreach(client.uploads, it) {
        if (it->item.id != id)
            continue;

        if (upload_send(&it->item, data, len, last))
            return true;

        /* disconnect() may have removed all uploads already */
        tll_foreach(client.uploads, rem) {
            if (rem->item.id == id) {
                free(rem->item.host);
                free(rem->item.name);
                tll_remove(client.uploads, rem);
                break;
            }
        }
        return false;
    }
    return false;
}

void
sessions_upload_cancel(uint64_t id)
{
    tll_foreach(client.uploads, it) {
        if (it->item.id != id)
            continue;

        struct upload_request upload = it->item;
        tll_remove(client.uploads, it);

        /* (Nothing to give up, if nothing of it was sent) */
        if (upload.name == NULL && client.conn.fd >= 0)
            upload_send(&upload, NULL, 0, 2);
        free(upload.host);
        free(upload.name);
        return;
    }
}

static void
handle_listening(struct session_reader *r)
{
    const uint64_t id = session_read_u64(r);
    char *error = session_read_str(r);
    const uint32_t count = session_read_u32(r);
    if (!r->ok || count > SESSION_MAX_PAYLOAD / 8) {
        free(error);
        return;
    }

    struct session_port *ports = xcalloc(count > 0 ? count : 1, sizeof(ports[0]));
    size_t n = 0;
    for (uint32_t i = 0; i < count && r->ok; i++) {
        const uint32_t port = session_read_u32(r);
        char *program = session_read_str(r);
        const bool own = session_read_u8(r);

        if (r->ok && port > 0 && port <= UINT16_MAX) {
            const bool named = program != NULL && program[0] != '\0';
            ports[n++] = (struct session_port){
                .port = port, .program = named ? program : NULL, .own = own,
            };
            if (named)
                continue;
        }
        free(program);
    }

    struct port_request request;
    if (r->ok && port_request_take(id, &request) && request.listed != NULL) {
        const bool failed = error != NULL && error[0] != '\0';
        request.listed(request.link->term, failed ? NULL : ports, failed ? 0 : n,
                       failed ? error : NULL, request.data);
    }

    for (size_t i = 0; i < n; i++)
        free(ports[i].program);
    free(ports);
    free(error);
}

static void
handle_remotes(struct session_reader *r)
{
    const uint32_t count = session_read_u32(r);
    if (!r->ok || count > SESSION_MAX_PAYLOAD / 8 || client.remotes_changed == NULL)
        return;

    struct session_remote *remotes = xcalloc(count > 0 ? count : 1, sizeof(remotes[0]));
    size_t n = 0;
    for (uint32_t i = 0; i < count && r->ok; i++) {
        struct session_remote *remote = &remotes[n];
        remote->host = session_read_str(r);
        remote->state = session_read_u8(r);
        remote->sessions = session_read_u32(r);
        remote->detail = session_read_str(r);
        if (remote->detail != NULL && remote->detail[0] == '\0') {
            free(remote->detail);
            remote->detail = NULL;
        }
        if (r->ok)
            n++;
        else {
            free(remote->host);
            free(remote->detail);
        }
    }

    /* Their ports that are open here (not from an older footd) */
    const uint32_t ports = r->ok && session_read_more(r) ? session_read_u32(r) : 0;
    for (uint32_t i = 0; i < ports && r->ok && ports <= SESSION_MAX_PAYLOAD / 8; i++) {
        char *host = session_read_str(r);
        const uint32_t port = session_read_u32(r);
        const uint32_t local_port = session_read_u32(r);

        for (size_t j = 0; r->ok && j < n; j++) {
            struct session_remote *remote = &remotes[j];
            if (strcmp(remote->host, host) != 0)
                continue;

            remote->ports = xreallocarray(remote->ports, remote->port_count + 1,
                                          sizeof(remote->ports[0]));
            remote->ports[remote->port_count++] = (struct session_remote_port){
                .port = port, .local_port = local_port,
            };
            break;
        }
        free(host);
    }

    if (r->ok)
        client.remotes_changed(remotes, n, client.remotes_data);

    for (size_t i = 0; i < n; i++) {
        free(remotes[i].host);
        free(remotes[i].detail);
        free(remotes[i].ports);
    }
    free(remotes);
}

static void
handle_message(uint32_t type, struct session_reader *r)
{
    switch (type) {
    case SESSION_MSG_WELCOME: {
        const uint32_t version = session_read_u32(r);
        const pid_t pid = session_read_i32(r);
        client.features = session_read_more(r) ? session_read_u32(r) : 0;
        client.welcomed = true;
        LOG_INFO("footd (PID=%d, protocol %u, features %#x)", pid, version, client.features);

        if (client.remotes_changed != NULL)
            send_watch(true);
        break;
    }

    case SESSION_MSG_REMOTES:
        handle_remotes(r);
        break;

    case SESSION_MSG_FORWARDED:
        handle_forwarded(r);
        break;

    case SESSION_MSG_LISTENING:
        handle_listening(r);
        break;

    case SESSION_MSG_UPLOADED:
        handle_uploaded(r);
        break;

    case SESSION_MSG_ASK: {
        const uint64_t id = session_read_u64(r);
        char *host = session_read_str(r);
        char *prompt = session_read_str(r);
        const bool confirm = session_read_u8(r);
        const bool again = session_read_u8(r);
        if (r->ok && client.ask != NULL)
            client.ask(id, host, prompt, confirm, again, client.login_data);
        else if (r->ok)
            sessions_answer(id, false, NULL);
        free(host);
        free(prompt);
        break;
    }

    case SESSION_MSG_ASKED: {
        const uint64_t id = session_read_u64(r);
        if (r->ok && client.asked != NULL)
            client.asked(id, client.login_data);
        break;
    }

    case SESSION_MSG_STARTED: {
        const uint64_t id = session_read_u64(r);
        const uint64_t token = session_read_u64(r);
        const pid_t pid = session_read_i32(r);
        char *host = session_read_more(r) ? session_read_str(r) : NULL;

        struct session_link *link = r->ok ? find_link(id, token) : NULL;
        if (link != NULL) {
            /* footd has its end of the socket now */
            link->started = true;
            link->pid = pid;
            close_footd_fd(link);

            /* Where it runs: e.g. one that's restored, its title says so */
            if (link->host == NULL && host != NULL && host[0] != '\0') {
                link->host = host;
                host = NULL;
                if (link->term != NULL)
                    render_refresh_title(link->term);
            }
        }
        free(host);
        break;
    }

    case SESSION_MSG_FAILED: {
        const uint64_t id = session_read_u64(r);
        const uint64_t token = session_read_u64(r);
        char *reason = session_read_str(r);

        struct session_link *link = r->ok ? find_link(id, token) : NULL;
        LOG_WARN("session %016llx: %s", (unsigned long long)id,
                 reason != NULL ? reason : "failed");
        free(reason);

        if (link != NULL) {
            /* The terminal's socket is at its end now: the window closes */
            link->detached = true;
            link->lost = true;
            close_footd_fd(link);
        } else if (r->ok) {
            control_session_lost(id);
        }
        break;
    }

    case SESSION_MSG_DETACHED: {
        const uint64_t id = session_read_u64(r);
        const uint64_t token = session_read_u64(r);

        /* Another window attached; footd closes this one's socket */
        struct session_link *link = r->ok ? find_link(id, token) : NULL;
        if (link != NULL) {
            link->detached = true;
            link->lost = true;
        }
        break;
    }

    case SESSION_MSG_COMMAND: {
        /* foot @, from a program in a session (control-client.c, through footd) */
        const uint64_t request = session_read_u64(r);
        const uint64_t session = session_read_u64(r);
        char **argv = session_read_strv(r);
        size_t len;
        const void *data = session_read_blob(r, &len);
        if (r->ok)
            control_session_command(request, session, argv, data, len);
        session_strv_free(argv);
        break;
    }

    case SESSION_MSG_CANCEL: {
        const uint64_t request = session_read_u64(r);
        if (r->ok)
            control_session_command_cancelled(request);
        break;
    }

    case SESSION_MSG_ENDED: {
        const uint64_t id = session_read_u64(r);
        const uint64_t token = session_read_u64(r);
        const int exit_code = session_read_i32(r);
        if (!r->ok)
            break;

        /*
         * What ran in it has exited. Its terminal's socket is closed
         * around now, and the window with it, unless it stays
         * (--hold): there may be no terminal any more
         */
        struct session_link *link = find_link(id, token);
        control_session_ended(link != NULL ? link->term : NULL, id, exit_code);
        break;
    }

    case SESSION_MSG_UNINSTALLED: {
        char *host = session_read_str(r);
        char *error = session_read_str(r);
        if (r->ok && client.uninstalled != NULL) {
            client.uninstalled(host, error != NULL && error[0] != '\0' ? error : NULL,
                               client.uninstalled_data);
        }
        free(host);
        free(error);
        break;
    }

    case SESSION_MSG_SESSIONS: {
        struct session_list *list = client.list;
        if (list == NULL)
            break;

        const uint32_t count = session_read_u32(r);
        if (!r->ok || count > SESSION_MAX_PAYLOAD / 8) {
            client.list_done = true;
            break;
        }

        list->sessions = xcalloc(count > 0 ? count : 1, sizeof(list->sessions[0]));
        for (uint32_t i = 0; i < count && r->ok; i++) {
            struct session_info *info = &list->sessions[list->count];
            info->id = session_read_u64(r);
            const uint8_t attached = session_read_u8(r);
            info->attached = attached == 1;
            info->kept = attached == 2;
            info->pid = session_read_i32(r);
            info->title = session_read_str(r);
            char *cwd = session_read_str(r);  /* The working directory */
            if (r->ok)
                list->count++;
            else
                free(info->title);

            /* One that isn't running any more: where its new shell starts */
            if (r->ok && info->kept) {
                tll_foreach(client.dormant, it) {
                    if (it->item.id == info->id) {
                        free(it->item.cwd);
                        tll_remove(client.dormant, it);
                    }
                }
                tll_push_back(client.dormant, ((struct dormant){.id = info->id, .cwd = cwd}));
                cwd = NULL;
            }
            free(cwd);
        }

        size_t len;
        const void *layout = session_read_blob(r, &len);
        if (r->ok && len > 0) {
            list->layout = xmemdup(layout, len);
            list->layout_len = len;
        }

        client.list_done = true;
        break;
    }

    default:
        LOG_WARN("unknown message from footd: %u", type);
        break;
    }
}

/* Reads, and handles, what footd sent. Returns false if it's gone */
static bool
receive(void)
{
    bool eof;
    const bool ok = session_conn_read(&client.conn, &eof);

    uint32_t type;
    struct session_reader r;
    bool error;
    while (session_conn_next(&client.conn, &type, &r, &error))
        handle_message(type, &r);

    if (!ok || error) {
        if (!eof)
            LOG_ERR("the connection to footd failed");
        else
            LOG_WARN("footd is gone");
        return false;
    }
    return true;
}

static bool
fdm_footd(struct fdm *fdm, int fd, int events, void *data)
{
    if (events & EPOLLOUT) {
        if (!session_conn_flush(&client.conn)) {
            disconnect();
            return true;
        }
        update_writing();
    }

    if ((events & (EPOLLIN | EPOLLHUP)) && !receive())
        disconnect();

    return true;
}

/* footd is gone: so are the sessions (their windows' sockets are at their end) */
static void
disconnect(void)
{
    if (client.conn.fd < 0)
        return;

    fdm_del_no_close(client.fdm, client.conn.fd);
    session_conn_close(&client.conn);
    client.writing = false;
    client.welcomed = false;

    /* (Its connections to other machines are gone with it) */
    if (client.remotes_changed != NULL)
        client.remotes_changed(NULL, 0, client.remotes_data);
    port_requests_end(NULL, false, "footd is gone");
    uploads_end("footd is gone");

    tll_foreach(client.links, it) {
        struct session_link *link = it->item;
        if (link->sent) {
            link->detached = true;
            link->lost = true;
            close_footd_fd(link);
        }
    }

    tll_foreach(client.dormant, it) {
        free(it->item.cwd);
        tll_remove(client.dormant, it);
    }

    /* Nor is it heard with what their programs exit */
    control_sessions_lost();
}

/* footd: next to foot */
static char *
footd_path(void)
{
    char exe[PATH_MAX];
    uint32_t size = sizeof(exe);
    if (_NSGetExecutablePath(exe, &size) != 0)
        return NULL;

    char real[PATH_MAX];
    if (realpath(exe, real) == NULL)
        return NULL;

    char *slash = strrchr(real, '/');
    if (slash == NULL)
        return NULL;
    *slash = '\0';

    return xasprintf("%s/footd", real);
}

/* footd gets foot's environment, but not what's injected into foot */
static char **
footd_environment(void)
{
    size_t count = 0;
    for (char **e = environ; *e != NULL; e++)
        count++;

    char **envp = xcalloc(count + 1, sizeof(envp[0]));
    size_t n = 0;
    for (char **e = environ; *e != NULL; e++) {
        if (strncmp(*e, "DYLD_", 5) == 0)
            continue;
        envp[n++] = *e;
    }
    return envp;
}

/* Starts footd, listening on 'listen_fd' (it's a daemon: foot doesn't wait) */
static bool
spawn_footd(int listen_fd, const char *socket_path, void *data)
{
    char *path = footd_path();
    if (path == NULL) {
        LOG_ERR("footd: not found");
        return false;
    }

    char **envp = footd_environment();
    const bool ok = session_footd_spawn(path, listen_fd, socket_path, envp);
    free(envp);
    free(path);
    return ok;
}

/*
 * Connects to footd; with 'start', starting it if there's none. Under a
 * lock, that footd also takes when it exits: either it's there (and
 * stays), or it's gone (and the socket with it).
 */
static bool
connect_footd(bool start)
{
    if (client.conn.fd >= 0)
        return true;

    char *path = session_socket_path();
    if (path == NULL)
        return false;

    int fd = session_footd_connect(path, start ? &spawn_footd : NULL, NULL);
    if (fd < 0) {
        if (start)
            LOG_ERRNO("%s: no sessions (footd)", path);
        free(path);
        return false;
    }
    free(path);

    int flags = fcntl(fd, F_GETFL);
    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0 ||
        fcntl(fd, F_SETFD, FD_CLOEXEC) < 0)
    {
        close(fd);
        return false;
    }

    session_conn_init(&client.conn, fd);
    if (!fdm_add(client.fdm, fd, EPOLLIN, &fdm_footd, NULL)) {
        session_conn_close(&client.conn);
        return false;
    }

    struct session_msg msg = {0};
    session_msg_begin(&msg, SESSION_MSG_HELLO);
    session_msg_u32(&msg, SESSION_PROTOCOL_VERSION);
    session_msg_i32(&msg, getpid());
    session_msg_u32(&msg, SESSION_CLIENT_ASK | SESSION_CLIENT_ENDED | SESSION_CLIENT_COMMAND);
    const bool ok = send_msg(&msg, -1);
    session_msg_free(&msg);
    return ok;
}

/*
 * Links
 */

struct session_link *
session_link_new(struct fdm *fdm, const struct config *conf, const char *cwd,
                 int argc, char *const *argv, const char *const *envp,
                 const char **pty_path)
{
    const uint64_t attach_id = client.attach_id;
    const bool attach_hold = client.attach_hold;
    client.attach_id = 0;
    client.attach_hold = false;

    char *host = client.next_host;
    client.next_host = NULL;
    char *host_cwd = client.next_host_cwd;
    client.next_host_cwd = NULL;

    /*
     * Asked for by a program there: there, or not at all. Without a
     * session, the terminal would run it here (a PTY of its own): one
     * that can't be opened is no terminal (term_init())
     */
    const bool only_there = client.next_only_there;
    client.next_only_there = false;
    static const char no_pty[] = "/dev/null/not-on-this-mac";
    if (only_there && host == NULL) {
        free(host_cwd);
        *pty_path = no_pty;
        return NULL;
    }

    /* (A session that's restored is attached to, also without macos-sessions) */
    if (!client.enabled || (!conf->macos.sessions && attach_id == 0 && host == NULL)) {
        free(host);
        free(host_cwd);
        if (only_there)
            *pty_path = no_pty;
        return NULL;
    }

    client.fdm = fdm;
    if (!connect_footd(true) || (only_there && !sessions_remote_supported())) {
        free(host);
        free(host_cwd);
        if (only_there)
            *pty_path = no_pty;
        return NULL;
    }

    int fds[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, fds) < 0) {
        LOG_ERRNO("failed to create a socket for a session");
        free(host);
        free(host_cwd);
        if (only_there)
            *pty_path = no_pty;
        return NULL;
    }

    /* Large: footd's output arrives in large chunks */
    const int buffer_size = 512 * 1024;
    for (size_t i = 0; i < 2; i++) {
        fcntl(fds[i], F_SETFD, FD_CLOEXEC);
        setsockopt(fds[i], SOL_SOCKET, SO_SNDBUF, &buffer_size, sizeof(buffer_size));
        setsockopt(fds[i], SOL_SOCKET, SO_RCVBUF, &buffer_size, sizeof(buffer_size));
    }

    /*
     * One that was kept, and isn't running: created again (footd has
     * what it showed), in the directory its shell was in
     */
    char *kept_cwd = NULL;
    bool kept = false;
    tll_foreach(client.dormant, it) {
        if (attach_id != 0 && it->item.id == attach_id) {
            kept = true;
            kept_cwd = it->item.cwd;
            tll_remove(client.dormant, it);
        }
    }
    if (kept) {
        if (kept_cwd == NULL || kept_cwd[0] != '/' || access(kept_cwd, X_OK) < 0) {
            const char *home = getenv("HOME");
            free(kept_cwd);
            kept_cwd = xstrdup(home != NULL && home[0] == '/' ? home : "/");
        }
        cwd = kept_cwd;
    }

    struct session_link *link = xcalloc(1, sizeof(*link));
    *link = (struct session_link){
        .window_fd = fds[0],
        .footd_fd = fds[1],
        .attach = attach_id != 0 && !kept,
        .held = attach_id != 0 && attach_hold,
        .id = attach_id,
        .login_shell = conf->login_shell,
        .scrollback_lines = conf->scrollback.lines,
        .host = host,
        .host_cwd = host != NULL ? host_cwd : NULL,
    };
    if (host == NULL)
        free(host_cwd);

    while (link->id == 0)
        arc4random_buf(&link->id, sizeof(link->id));
    arc4random_buf(&link->token, sizeof(link->token));

    snprintf(link->pty_path, sizeof(link->pty_path), "/dev/fd/%d", fds[0]);
    *pty_path = link->pty_path;

    link->cwd = xstrdup(cwd != NULL ? cwd : "/");
    free(kept_cwd);
    link->argv = strv_dup(argc > 0 ? argv : NULL);
    link->envp = strv_dup(envp != NULL ? (char *const *)envp : environ);
    link->conf_path = xstrdup(conf->conf_path != NULL ? conf->conf_path : "");
    link->term_env = xstrdup(conf->term != NULL ? conf->term : "");
    link->shell = xstrdup(conf->shell != NULL ? conf->shell : "");

    tll_push_back(client.links, link);
    return link;
}

void
session_link_set_term(struct session_link *link, struct terminal *term)
{
    if (link == NULL)
        return;

    link->term = term;

    /* The terminal has its own (it opened /dev/fd/N) */
    if (link->window_fd >= 0)
        close(link->window_fd);
    link->window_fd = -1;

    /*
     * Not for what foot starts (e.g. what opens URLs): footd would see
     * the session as attached while that runs, after a crash
     */
    if (term->ptmx >= 0 && fcntl(term->ptmx, F_SETFD, FD_CLOEXEC) < 0)
        LOG_ERRNO("failed to configure the session's socket");
}

bool
session_link_write_failed(struct terminal *term)
{
    if (term->session == NULL)
        return false;

    tll_foreach(term->ptmx_buffers, it) {
        free(it->item.data);
        tll_remove(term->ptmx_buffers, it);
    }
    tll_foreach(term->ptmx_paste_buffers, it) {
        free(it->item.data);
        tll_remove(term->ptmx_paste_buffers, it);
    }

    fdm_event_del(term->fdm, term->ptmx, EPOLLOUT);
    return true;
}

/* Creates the session, or attaches to it */
static void
open_session(struct session_link *link)
{
    if (link->footd_fd < 0 || client.conn.fd < 0) {
        link->detached = true;
        close_footd_fd(link);
        return;
    }

    struct session_msg msg = {0};

    if (link->attach) {
        session_msg_begin(&msg, SESSION_MSG_ATTACH);
        session_msg_u64(&msg, link->id);
        session_msg_u64(&msg, link->token);
        session_msg_size(&msg, &link->size);
    } else {
        session_msg_begin(&msg, SESSION_MSG_CREATE);
        session_msg_u64(&msg, link->id);
        session_msg_u64(&msg, link->token);
        session_msg_size(&msg, &link->size);
        session_msg_str(&msg, link->cwd);
        session_msg_str(&msg, link->conf_path);
        session_msg_str(&msg, link->term_env);
        session_msg_str(&msg, link->shell);
        session_msg_u8(&msg, link->login_shell);
        session_msg_u32(&msg, link->scrollback_lines);
        session_msg_strv(&msg, (const char *const *)link->argv);
        session_msg_strv(&msg, (const char *const *)link->envp);
        session_msg_str(&msg, link->host);
        session_msg_str(&msg, link->host_cwd);
    }

    link->sent = true;

    /* footd's end stays open here, until footd has answered */
    if (!send_msg(&msg, link->footd_fd)) {
        link->detached = true;
        close_footd_fd(link);
    }
    session_msg_free(&msg);

    /* Not needed any more */
    session_strv_free(link->argv);
    session_strv_free(link->envp);
    link->argv = link->envp = NULL;
}

void
session_link_resize(struct session_link *link, int cols, int rows,
                    int cell_width, int cell_height)
{
    const struct session_size size = {
        .cols = min(max(cols, 1), UINT16_MAX),
        .rows = min(max(rows, 1), UINT16_MAX),
        .cell_width = min(max(cell_width, 1), UINT16_MAX),
        .cell_height = min(max(cell_height, 1), UINT16_MAX),
    };

    const bool changed = memcmp(&size, &link->size, sizeof(size)) != 0;
    link->size = size;

    if (link->detached)
        return;

    if (!link->sent) {
        if (!link->held)
            open_session(link);
        return;
    }

    if (!changed)
        return;

    struct session_msg msg = {0};
    session_msg_begin(&msg, SESSION_MSG_RESIZE);
    session_msg_u64(&msg, link->id);
    session_msg_u64(&msg, link->token);
    session_msg_size(&msg, &link->size);
    send_msg(&msg, -1);
    session_msg_free(&msg);
}

void
sessions_on_kept(sessions_kept_cb kept)
{
    client.kept = kept;
}

void
session_link_keep(struct session_link *link)
{
    if (link != NULL)
        link->kept = true;
}

void
sessions_end(uint64_t id, uint64_t token)
{
    if (client.conn.fd < 0)
        return;

    struct session_msg msg = {0};
    session_msg_begin(&msg, SESSION_MSG_KILL);
    session_msg_u64(&msg, id);
    session_msg_u64(&msg, token);
    send_msg(&msg, -1);
    session_msg_free(&msg);
}

void
session_link_seen(struct session_link *link)
{
    if (link == NULL || !link->sent || link->detached)
        return;

    struct session_msg msg = {0};
    session_msg_begin(&msg, SESSION_MSG_SEEN);
    session_msg_u64(&msg, link->id);
    session_msg_u64(&msg, link->token);
    send_msg(&msg, -1);
    session_msg_free(&msg);
}

void
session_link_status(struct session_link *link, const char *report)
{
    if (link == NULL || !link->sent || link->detached)
        return;

    struct session_msg msg = {0};
    session_msg_begin(&msg, SESSION_MSG_STATUS);
    session_msg_u64(&msg, link->id);
    session_msg_u64(&msg, link->token);
    session_msg_str(&msg, report);
    send_msg(&msg, -1);
    session_msg_free(&msg);
}

void
session_link_destroy(struct session_link *link)
{
    if (link == NULL)
        return;

    /*
     * Closing the window ends its session; quitting foot doesn't. One
     * that's kept ends later (sessions_end()), unless the close is undone
     */
    if (link->sent && !link->detached && !client.detaching) {
        if (link->kept && client.kept != NULL)
            client.kept(link->id, link->token);
        else
            sessions_end(link->id, link->token);
    }

    close_footd_fd(link);
    if (link->window_fd >= 0)
        close(link->window_fd);
    port_requests_end(link, true, NULL);

    tll_foreach(client.links, it) {
        if (it->item == link) {
            tll_remove(client.links, it);
            break;
        }
    }

    free(link->cwd);
    session_strv_free(link->argv);
    session_strv_free(link->envp);
    free(link->conf_path);
    free(link->term_env);
    free(link->shell);
    free(link->host);
    free(link->host_cwd);
    free(link);
}

bool
session_link_end_awaited(const struct session_link *link)
{
    return link != NULL && link->sent && !link->lost && client.conn.fd >= 0 &&
        client.welcomed && (client.features & SESSION_FEATURE_ENDED);
}

const char *
session_link_host(const struct session_link *link)
{
    return link != NULL ? link->host : NULL;
}

void
sessions_create_next_on(const char *host)
{
    free(client.next_host);
    client.next_host = host != NULL && host[0] != '\0' ? xstrdup(host) : NULL;
    free(client.next_host_cwd);
    client.next_host_cwd = NULL;
    client.next_only_there = false;
}

void
sessions_create_next_there(const char *host, const char *cwd)
{
    sessions_create_next_on(host);
    free(client.next_host_cwd);
    client.next_host_cwd = cwd != NULL && cwd[0] != '\0' ? xstrdup(cwd) : NULL;
    client.next_only_there = host != NULL;
}

struct terminal *
sessions_terminal(uint64_t id)
{
    tll_foreach(client.links, it) {
        const struct session_link *link = it->item;
        if (link->id == id && link->term != NULL && link->started && !link->detached &&
            link->term->window != NULL && !link->term->shutdown.in_progress)
        {
            return link->term;
        }
    }
    return NULL;
}

bool
sessions_command_answer(uint64_t request, bool last, int status,
                        const void *output, size_t len, const char *error)
{
    struct session_msg msg = {0};
    session_msg_begin(&msg, SESSION_MSG_COMMANDED);
    session_msg_u64(&msg, request);
    session_msg_u8(&msg, last);
    session_msg_i32(&msg, status);
    session_msg_blob(&msg, output, len);
    session_msg_str(&msg, error);
    const bool ok = send_msg(&msg, -1);
    session_msg_free(&msg);
    return ok;
}

bool
sessions_uninstall(const char *host,
                   void (*done)(const char *host, const char *error, void *data),
                   void *data)
{
    if (client.conn.fd < 0 || !(client.features & SESSION_FEATURE_UNINSTALL))
        return false;

    client.uninstalled = done;
    client.uninstalled_data = data;

    struct session_msg msg = {0};
    session_msg_begin(&msg, SESSION_MSG_UNINSTALL);
    session_msg_str(&msg, host);
    const bool ok = send_msg(&msg, -1);
    session_msg_free(&msg);
    return ok;
}

void
sessions_watch_remotes(
    struct fdm *fdm,
    void (*changed)(const struct session_remote *remotes, size_t count, void *data),
    void *data)
{
    const bool watching = client.remotes_changed != NULL;
    client.remotes_changed = changed;
    client.remotes_data = data;

    if (changed == NULL) {
        if (watching)
            send_watch(false);
        return;
    }
    if (!client.enabled)
        return;

    /* Without footd, there's nothing yet: told once it's started (WELCOME) */
    if (client.fdm == NULL)
        client.fdm = fdm;
    if (client.conn.fd < 0 && !connect_footd(false))
        return;
    send_watch(true);
}

void
sessions_set_login(
    void (*ask)(uint64_t id, const char *host, const char *prompt, bool confirm, bool again,
                void *data),
    void (*asked)(uint64_t id, void *data),
    void *data)
{
    client.ask = ask;
    client.asked = asked;
    client.login_data = data;
}

void
sessions_answer(uint64_t id, bool ok, const char *answer)
{
    struct session_msg msg = {0};
    session_msg_begin(&msg, SESSION_MSG_ANSWER);
    session_msg_u64(&msg, id);
    session_msg_u8(&msg, ok);
    session_msg_str(&msg, ok ? answer : NULL);
    send_msg(&msg, -1);

    /* (The password, in the message) */
    memset(msg.data, 0, msg.len);
    session_msg_free(&msg);
}

bool
sessions_ports_supported(void)
{
    return client.conn.fd >= 0 && (client.features & SESSION_FEATURE_PORTS);
}

/* Asks footd about a port, or the ports, of 'link's machine */
static bool
port_request(struct session_link *link, uint16_t port, sessions_port_cb opened,
             sessions_ports_cb listed, void *data)
{
    if (link == NULL || link->host == NULL || !sessions_ports_supported())
        return false;

    const uint64_t id = ++client.next_request;

    struct session_msg msg = {0};
    session_msg_begin(&msg, opened != NULL ? SESSION_MSG_FORWARD : SESSION_MSG_PORTS);
    session_msg_u64(&msg, id);
    session_msg_str(&msg, link->host);
    if (opened != NULL) {
        session_msg_u32(&msg, port);
        session_msg_u32(&msg, 0);
    }
    const bool ok = send_msg(&msg, -1);
    session_msg_free(&msg);
    if (!ok)
        return false;

    tll_push_back(client.port_requests, ((struct port_request){
        .id = id, .link = link, .opened = opened, .listed = listed, .data = data,
    }));
    return true;
}

bool
sessions_open_port(struct session_link *link, uint16_t port, sessions_port_cb done, void *data)
{
    return port != 0 && port_request(link, port, done, NULL, data);
}

bool
sessions_list_ports(struct session_link *link, sessions_ports_cb done, void *data)
{
    return port_request(link, 0, NULL, done, data);
}

void
sessions_close_port(const char *host, uint16_t port)
{
    if (!sessions_ports_supported())
        return;

    struct session_msg msg = {0};
    session_msg_begin(&msg, SESSION_MSG_UNFORWARD);
    session_msg_str(&msg, host);
    session_msg_u32(&msg, port);
    send_msg(&msg, -1);
    session_msg_free(&msg);
}

bool
sessions_remote_supported(void)
{
    /* Not connected yet: the footd that's started will be ours */
    return client.enabled &&
        (client.conn.fd < 0 || (client.features & SESSION_FEATURE_REMOTE));
}

pid_t
session_link_pid(const struct session_link *link)
{
    return link != NULL ? link->pid : 0;
}

pid_t
session_link_foreground_pgrp(const struct session_link *link)
{
    return link != NULL ? session_foreground_pgrp(link->pid) : 0;
}

pid_t
session_foreground_pgrp(pid_t pid)
{
    if (pid <= 0)
        return 0;

    /* The process group its terminal's foreground is (tcgetpgrp(), from footd's PTY) */
    struct proc_bsdinfo info;
    if (proc_pidinfo(pid, PROC_PIDTBSDINFO, 0, &info, sizeof(info)) != sizeof(info))
        return 0;

    return info.e_tpgid > 0 ? (pid_t)info.e_tpgid : 0;
}

uint64_t
session_link_id(const struct session_link *link)
{
    return link != NULL && link->sent ? link->id : 0;
}

bool
session_link_has_command(const struct session_link *link)
{
    /* argv is freed once the session is created; it's not new then */
    return link != NULL && (link->sent || (link->argv != NULL && link->argv[0] != NULL));
}

pid_t
terminal_pid(const struct terminal *term)
{
    return term->session != NULL ? session_link_pid(term->session) : term->slave;
}

pid_t
terminal_foreground_pgrp(const struct terminal *term)
{
    if (term->session != NULL)
        return session_link_foreground_pgrp(term->session);
    if (term->ptmx < 0)
        return 0;

    const pid_t pgrp = tcgetpgrp(term->ptmx);
    return pgrp > 0 ? pgrp : 0;
}

void
sessions_detach_all(void)
{
    client.detaching = true;
}

void
sessions_end_detached(void)
{
    if (client.conn.fd < 0)
        return;

    struct session_msg msg = {0};
    session_msg_begin(&msg, SESSION_MSG_KILL);
    session_msg_u64(&msg, 0);
    session_msg_u64(&msg, 0);
    send_msg(&msg, -1);
    session_msg_free(&msg);
}

void
sessions_fini(void)
{
    client.detaching = true;
    if (client.conn.fd >= 0) {
        /* What's queued (e.g. the layout) */
        int flags = fcntl(client.conn.fd, F_GETFL);
        if (flags >= 0)
            fcntl(client.conn.fd, F_SETFL, flags & ~O_NONBLOCK);
        session_conn_flush(&client.conn);
    }
    disconnect();
    tll_foreach(client.dormant, it) {
        free(it->item.cwd);
        tll_remove(client.dormant, it);
    }
    free(client.next_host);
    client.next_host = NULL;
    free(client.next_host_cwd);
    client.next_host_cwd = NULL;
}

/*
 * Restoring
 */

void
sessions_attach_next(uint64_t id, bool hold)
{
    client.attach_id = id;
    client.attach_hold = hold;
}

void
sessions_release(void)
{
    tll_foreach(client.links, it) {
        struct session_link *link = it->item;
        if (!link->held)
            continue;

        link->held = false;
        if (link->size.cols > 0 && !link->sent && !link->detached)
            open_session(link);
    }
}

static int64_t
now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

bool
sessions_list(struct fdm *fdm, struct session_list *list)
{
    *list = (struct session_list){0};

    if (!client.enabled)
        return false;

    /* Without footd, there's nothing to restore */
    client.fdm = fdm;
    if (!connect_footd(false))
        return true;

    struct session_msg msg = {0};
    session_msg_begin(&msg, SESSION_MSG_LIST);
    const bool sent = send_msg(&msg, -1);
    session_msg_free(&msg);
    if (!sent)
        return false;

    /* Waits for the answer (anything else that comes is handled) */
    client.list = list;
    client.list_done = false;

    const int64_t deadline = now_ms() + LIST_TIMEOUT_MS;
    while (!client.list_done && client.conn.fd >= 0) {
        if (session_conn_has_output(&client.conn) && !session_conn_flush(&client.conn))
            break;

        const int64_t left = deadline - now_ms();
        if (left <= 0) {
            LOG_WARN("footd didn't answer");
            break;
        }

        struct pollfd pfd = {
            .fd = client.conn.fd,
            .events = POLLIN | (session_conn_has_output(&client.conn) ? POLLOUT : 0),
        };
        if (poll(&pfd, 1, (int)left) < 0 && errno != EINTR)
            break;

        if ((pfd.revents & (POLLIN | POLLHUP)) && !receive()) {
            disconnect();
            break;
        }
    }

    update_writing();
    client.list = NULL;

    const bool done = client.list_done;
    if (!done)
        session_list_free(list);
    return done;
}

void
session_list_free(struct session_list *list)
{
    for (size_t i = 0; i < list->count; i++)
        free(list->sessions[i].title);
    free(list->sessions);
    free(list->layout);
    *list = (struct session_list){0};
}

void
sessions_set_layout(const void *layout, size_t len)
{
    if (client.conn.fd < 0)
        return;

    struct session_msg msg = {0};
    session_msg_begin(&msg, SESSION_MSG_LAYOUT);
    session_msg_blob(&msg, layout, len);
    send_msg(&msg, -1);
    session_msg_free(&msg);
}
