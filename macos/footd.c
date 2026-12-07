/*
 * footd: foot's sessions.
 *
 * footd has the PTYs of foot's terminals, and the programs running in
 * them. A window attaches to a session (macos/session.c), and detaches
 * when it's gone: when foot quits, or crashes, the programs keep
 * running, and the next foot attaches again. Closing a window (or the
 * program exiting) ends its session.
 *
 * What the programs write goes to the attached window as is, and to a
 * terminal of footd's own (foot's terminal core, without a window: see
 * headless.c), that keeps the session's state: a window that attaches
 * gets it first (snapshot.c), then what follows. While no window is
 * attached, footd's terminal answers the programs' queries; else the
 * window does.
 *
 * foot starts footd when there's none (with the socket already
 * listening), and footd exits once there are neither sessions nor
 * windows left. Nothing wakes it up while idle.
 */

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <inttypes.h>
#include <limits.h>
#include <locale.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <uchar.h>
#include <unistd.h>

/* The system's, not foot's spawn.h (the project's root is an include directory) */
#if defined(__APPLE__)
 #include <sys/../spawn.h>
#else
 #include <linux/../spawn.h>
#endif

#include <sys/epoll.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/timerfd.h>
#include <sys/un.h>
#include <sys/utsname.h>
#include <sys/wait.h>

#if defined(__APPLE__)
 /* The system's, not foot's notify.h (as spawn.h above) */
 #include <sys/../notify.h>
 #include <notify_keys.h>
 #include <libproc.h>
#endif

#include <tllist.h>

#define LOG_MODULE "footd"
#define LOG_ENABLE_DBG 0
#include "log.h"
#include "config.h"
#include "fdm.h"
#include "headless.h"
#include "macros.h"
#include "rlimits.h"
#include "reaper.h"
#include "control.h"
#include "footd-bridge.h"
#include "footd-ports.h"
#include "session-mux.h"
#include "session-protocol.h"
#include "snapshot.h"
#include "status.h"
#include "terminal.h"
#include "user-notification.h"
#include "util.h"
#include "version.h"
#include "xmalloc.h"

/* Writing to a window pauses reading the PTY beyond this */
#define OUTPUT_HIGH_WATER (4 * 1024 * 1024)
#define OUTPUT_LOW_WATER (256 * 1024)

/* At most this much of a PTY is read at once (then others get a turn) */
#define READ_BUDGET (1024 * 1024)

/* Output for a window is sent once there's this much (or the PTY is empty) */
#define FLUSH_THRESHOLD (64 * 1024)

/* An incomplete control sequence is kept up to this size (see feed_output()) */
#define MAX_TAIL (1024 * 1024)

struct bytes {
    uint8_t *data;
    size_t len;
    size_t size;
};

static void
bytes_append(struct bytes *b, const void *data, size_t len)
{
    /* (Nothing to append: there may be no buffer yet, memcpy() takes none) */
    if (len == 0)
        return;

    if (b->len + len > b->size) {
        size_t size = b->size > 0 ? b->size : 16 * 1024;
        while (size < b->len + len)
            size *= 2;
        b->data = xrealloc(b->data, size);
        b->size = size;
    }
    memcpy(&b->data[b->len], data, len);
    b->len += len;
}

static void
bytes_consume(struct bytes *b, size_t len)
{
    memmove(b->data, &b->data[len], b->len - len);
    b->len -= len;
}

static void
bytes_free(struct bytes *b)
{
    free(b->data);
    *b = (struct bytes){0};
}

struct client;
struct session;

/* A window, attached to a session */
struct attachment {
    struct session *session;  /* NULL once it's ended (see drain()) */
    struct client *client;    /* NULL once its connection is gone */
    uint64_t token;
    int fd;                   /* The window's socket */
    struct bytes output;     /* Not yet written to it */
};

struct session {
    uint64_t id;
    struct config *conf;
    struct terminal *term;  /* footd's: NULL once it's gone */
    int pty;                /* The PTY master; -1 once closed */
    bool pty_registered;
    bool pty_paused;        /* Until the window has caught up */
    int replies;            /* The terminal's replies */
    pid_t pid;              /* What runs in it (the shell) */
    struct session_size size;

    /* Input (from the window, or footd's replies) not yet written to the PTY */
    struct bytes input;

    /* The end of the output, if it's an incomplete control sequence */
    struct bytes tail;
    bool tail_overflow;

    struct attachment *attachment;
    bool killed;

    /* Its window is on another machine (footd-bridge.c's $FOOT_REMOTE) */
    bool window_there;

    /* notify(): when the user was last told something of it */
    struct timespec notified;

    /* What ran in it has exited by itself, with this (waitpid()'s) status */
    bool exited;
    int status;

    /*
     * The window that was attached last: it may still end the session,
     * once detached (its socket is closed before it says so)
     */
    struct client *last_client;
    uint64_t last_token;
};

struct client {
    struct session_conn conn;
    pid_t pid;
    bool greeted;
    bool writing;
    bool watching;  /* WATCH: told about the other machines (REMOTES) */
    bool asks;      /* It answers ASK (foot, with windows; HELLO) */
    bool ends;      /* It's told ENDED (HELLO) */
    bool commands;  /* It answers COMMAND (HELLO): foot, or the footd a window is at */
};

/* A session of the footd before, kept (see "the sessions here"): its state is in a file */
struct dormant {
    uint64_t id;
    char *cwd;
    char *title;
};

/* An answer to ssh's prompt, and the ssh (its token) it was given to last */
struct secret {
    char *prompt;
    char *answer;
    uint64_t token;
};

/* Another machine, over SSH (see "Sessions on other machines" below) */
struct remote {
    char *host;
    pid_t ssh;                  /* 0: none */
    int ssh_log;                /* Its stderr; -1: none */
    char ssh_line[1024];        /* A line of it that hasn't ended yet */
    size_t ssh_line_len;
    char *error;                /* Its last line (e.g. why it failed); NULL: none */
    struct session_mux *mux;    /* NULL: not connected */
    uint32_t next_channel;

    bool connected;             /* WELCOME: the other footd is there */
    int64_t connected_at;       /* (now_ms()) */
    int64_t heard_at;           /* When something came from there last */
    bool checking;              /* A LIST was sent: anything from there answers it */
    unsigned tries;             /* To connect again (since it was lost) */
    int64_t tried_at;           /* When it connected last */
    int timer;                  /* A check's timeout, or the next try; -1: none yet */
    bool stuck;                 /* Not tried again before the windows' input */
    int idle_timer;             /* Hung up then, if no window here needs it; -1: none yet */

    /*
     * footd isn't there, or is too old (the remote command says so): it's
     * installed once a window says so, or right away to replace an old one
     */
    char *install;              /* "SYSTEM MACHINE" (uname); NULL: not needed (as far as known) */
    bool outdated;              /* There's one, too old */
    bool asking;                /* The windows ask whether to install it */
    pid_t installer;            /* ssh, installing it; 0: none */

    /* UNINSTALL: ssh removing it, and the window's client that asked (NULL: gone) */
    pid_t uninstaller;
    struct client *uninstalling;

    /*
     * Logging in: ssh asks (SSH_ASKPASS: footd --askpass, with the token
     * of the ssh run last), e.g. for a password. What foot's windows
     * answered is kept, for the next time (reconnecting); refused, it's
     * not tried again before the windows' input.
     */
    uint64_t token;
    tll(struct secret) secrets;
    bool refused;
};

/* ssh's question (footd --askpass), asked in a window (foot) */
struct ask {
    uint64_t id;
    struct remote *remote;
    struct client *helper;      /* footd --askpass, waiting for the answer */
    struct client *window;      /* foot, asked */
    uint64_t token;
    char *prompt;
    bool confirm;               /* Yes or no; else a secret (e.g. a password) */
};

struct remote_session {
    uint64_t id;
    struct remote *remote;
    struct client *client;      /* The window attached to it from here; NULL: none */
    uint64_t token;
    uint32_t channel;           /* Its window's socket's; 0: none */
    int fd;                     /* The window's socket, while disconnected; else -1 */
    struct session_size size;
    bool detached;              /* DETACHED: a window elsewhere has it now */
    bool started;               /* STARTED: it's there */
    struct session_msg create;  /* Its CREATE, until then (sent again if it couldn't connect) */
    bool told;                  /* The window was told it's disconnected (until attached) */
    bool killed;                /* KILL: it's ended, once its window's socket is closed */

    /* The window that was attached last (as for sessions here) */
    struct client *last_client;
    uint64_t last_token;
};

/*
 * foot @ COMMAND from a session's program (COMMAND), passed on to who
 * has its window, until that has answered for the last time
 */
struct command {
    uint64_t id;            /* Ours: what it's passed on with */
    struct client *from;    /* Who asked: a client here (control-client.c); or */
    struct remote *remote;  /* the footd of the machine the session is on */
    uint64_t from_id;       /* Their number for it */
    struct client *to;
};

/* A connection to a port of ours, until footd --bridge is connected to the one there */
struct forward_connection {
    uint32_t channel;
    int fd;
};

/* Another machine's port, as one of this machine's (see "Ports" below) */
struct forward {
    struct remote *remote;
    uint16_t port;              /* There */
    uint16_t local_port;        /* Here */
    int fds[2];                 /* Listening: on 127.0.0.1, and ::1 (-1: not) */
    tll(struct forward_connection) connecting;
    tll(uint32_t) channels;     /* Its connections */
};

/* A FORWARD, until it's known whether something listens there (a probe: 'channel') */
struct forward_request {
    struct client *client;
    uint64_t id;
    struct remote *remote;
    uint32_t channel;
    uint16_t port;
    uint16_t local_port;        /* 0: the same, or a free one */
};

/* A PORTS, until footd --bridge has answered ('sent': our ID for it) */
struct ports_request {
    struct client *client;
    uint64_t id;
    struct remote *remote;
    uint64_t sent;
};

/* A file a window sends to another machine (UPLOAD), until it's all there */
struct upload_request {
    struct client *client;
    uint64_t id;
    struct remote *remote;
    uint64_t sent;
};

static struct {
    struct fdm *fdm;
    struct reaper *reaper;

    int listen_fd;
    char *socket_path;
    char *lock_path;

    tll(struct session *) sessions;
    tll(struct client *) clients;

    /* Of sessions that have ended: their output's last bytes */
    tll(struct attachment *) draining;

    /* Sessions on other machines */
    tll(struct remote *) remotes;
    tll(struct remote_session *) remote_sessions;
    tll(struct dormant *) dormant;
    int network_fd;         /* Its changes (notify(3)); -1: not watched */
    int network_token;
    int network_timer;      /* Until they've settled; -1: none */
    struct session_msg remotes_told;  /* The last REMOTES (to those who WATCH) */
    tll(struct ask *) asks;
    uint64_t next_id;       /* The asks' */

    /* Their ports */
    tll(struct forward *) forwards;
    tll(struct forward_request) forward_requests;
    tll(struct ports_request) ports_requests;
    tll(struct upload_request) upload_requests;

    /* foot @, from the sessions' programs, until answered */
    tll(struct command) commands;
    uint64_t next_command;
    char *stand_in;         /* The folder with `foot` for them (in their PATH); NULL: none */

    /* The windows' layout, from the last window to tell */
    void *layout;
    size_t layout_len;

    /* What's kept for the next footd is written then (see kept_write()); -1: no timer yet */
    int kept_timer;
    bool kept_dirty;
    bool leaving;       /* The sessions on other machines aren't ended: forgotten here */

    bool listen_paused;
    int running_lock;   /* Held while footd runs (see session_running_path()) */

    volatile sig_atomic_t quit;
} footd = {
    .listen_fd = -1, .running_lock = -1, .network_fd = -1, .network_timer = -1, .kept_timer = -1,
};

extern char **environ;

static void session_free(struct session *s);
static void detach(struct attachment *att);
static void listen_pause(bool pause);
struct session_reader;
static bool command_pass_on(struct client *from, struct remote *remote, uint64_t from_id,
                            struct session_reader *r);
static void commands_cancel(const struct client *from, const struct remote *remote,
                            const uint64_t *id);

static bool
set_nonblocking(int fd)
{
    int flags = fcntl(fd, F_GETFL);
    return flags >= 0 && fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0 &&
        fcntl(fd, F_SETFD, FD_CLOEXEC) == 0;
}

static struct session *
session_find(uint64_t id)
{
    tll_foreach(footd.sessions, it) {
        if (it->item->id == id)
            return it->item;
    }
    return NULL;
}

/*
 * Clients (windows' control connections)
 */

static void client_free(struct client *c);

static void
client_send(struct client *c, struct session_msg *msg, int fd)
{
    if (c->conn.fd < 0) {
        if (fd >= 0)
            close(fd);
        return;
    }

    if (!session_conn_send(&c->conn, msg, fd)) {
        LOG_WARN("client (PID=%d): failed to send", c->pid);
        return;
    }

    const bool writing = session_conn_has_output(&c->conn);
    if (writing != c->writing) {
        c->writing = writing;
        if (writing)
            fdm_event_add(footd.fdm, c->conn.fd, EPOLLOUT);
        else
            fdm_event_del(footd.fdm, c->conn.fd, EPOLLOUT);
    }
}

static void
send_failed(struct client *c, uint64_t id, uint64_t token, const char *reason)
{
    LOG_WARN("session %016llx: %s", (unsigned long long)id, reason);

    struct session_msg msg = {0};
    session_msg_begin(&msg, SESSION_MSG_FAILED);
    session_msg_u64(&msg, id);
    session_msg_u64(&msg, token);
    session_msg_str(&msg, reason);
    client_send(c, &msg, -1);
    session_msg_free(&msg);
}

static void
send_started(struct client *c, const struct session *s, uint64_t token)
{
    struct session_msg msg = {0};
    session_msg_begin(&msg, SESSION_MSG_STARTED);
    session_msg_u64(&msg, s->id);
    session_msg_u64(&msg, token);
    session_msg_i32(&msg, s->pid);
    client_send(c, &msg, -1);
    session_msg_free(&msg);
}

/* What ran in a session has exited: for foot @ wait (NULL: there's nobody to tell) */
static void
send_ended(struct client *c, uint64_t id, uint64_t token, int exit_code)
{
    if (c == NULL || !c->ends)
        return;

    struct session_msg msg = {0};
    session_msg_begin(&msg, SESSION_MSG_ENDED);
    session_msg_u64(&msg, id);
    session_msg_u64(&msg, token);
    session_msg_i32(&msg, exit_code);
    client_send(c, &msg, -1);
    session_msg_free(&msg);
}

/*
 * The PTY
 */

static void
pty_pause(struct session *s, bool pause)
{
    if (s->pty < 0 || !s->pty_registered || s->pty_paused == pause)
        return;

    s->pty_paused = pause;
    if (pause)
        fdm_event_del(footd.fdm, s->pty, EPOLLIN);
    else
        fdm_event_add(footd.fdm, s->pty, EPOLLIN);
}

/* Writes what it can of the input to the PTY; the rest when it's writable */
static void
flush_input(struct session *s)
{
    while (s->input.len > 0 && s->pty >= 0) {
        ssize_t n = write(s->pty, s->input.data, s->input.len);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            if (errno == EAGAIN)
                break;

            /* E.g. EIO: what runs in it has exited */
            s->input.len = 0;
            break;
        }
        bytes_consume(&s->input, n);
    }

    if (s->pty < 0 || !s->pty_registered)
        return;

    const bool pending = s->input.len > 0;
    if (pending)
        fdm_event_add(footd.fdm, s->pty, EPOLLOUT);
    else
        fdm_event_del(footd.fdm, s->pty, EPOLLOUT);

    /* The window's input waits, while the program doesn't read it */
    struct attachment *att = s->attachment;
    if (att != NULL) {
        if (pending)
            fdm_event_del(footd.fdm, att->fd, EPOLLIN);
        else
            fdm_event_add(footd.fdm, att->fd, EPOLLIN);
    }
}

static void
write_input(struct session *s, const void *data, size_t len)
{
    bytes_append(&s->input, data, len);
    flush_input(s);
}

/*
 * The end of the output may be the start of a control sequence (its
 * rest comes later), or of a UTF-8 character. A window that attaches
 * gets it after the snapshot: its parser must be in the same state as
 * footd's terminal's.
 *
 * In foot's parser, an ESC always starts a sequence (it ends a string,
 * e.g. an OSC, that's been going on), and nothing else does but UTF-8
 * characters' first bytes. So the tail starts at the last ESC, or at
 * the last first byte after it, if the parser was in its ground state
 * right before that byte. Else, it's what's going on since an earlier
 * chunk. feed_output() feeds footd's terminal in two parts for this,
 * when there's such a byte.
 */
static void
set_tail(struct session *s, const uint8_t *data, size_t len, bool append)
{
    if (!append) {
        s->tail.len = 0;
        s->tail_overflow = false;
    }

    if (s->tail_overflow)
        return;

    if (s->tail.len + len > MAX_TAIL) {
        s->tail.len = 0;
        s->tail_overflow = true;
        return;
    }

    bytes_append(&s->tail, data, len);
}

static void
feed_output(struct session *s, const uint8_t *data, size_t len)
{
    ssize_t esc = -1;
    for (ssize_t i = len - 1; i >= 0; i--) {
        if (data[i] == '\033') {
            esc = i;
            break;
        }
    }

    ssize_t lead = -1;
    for (ssize_t i = len - 1; i > esc; i--) {
        if (data[i] >= 0xc0) {
            lead = i;
            break;
        }
    }

    bool lead_starts = false;
    if (lead >= 0) {
        headless_term_feed(s->term, data, lead);
        lead_starts = s->term->vt.state == 0;
        headless_term_feed(s->term, &data[lead], len - lead);
    } else
        headless_term_feed(s->term, data, len);

    if (s->term->vt.state == 0) {
        /* Ground state: nothing's going on */
        set_tail(s, NULL, 0, false);
    } else if (lead_starts)
        set_tail(s, &data[lead], len - lead, false);
    else if (esc >= 0)
        set_tail(s, &data[esc], len - esc, false);
    else
        set_tail(s, data, len, true);
}

static void flush_output(struct attachment *att);

/* What the programs wrote (sent to the window by read_pty()) */
static void
output(struct session *s, const uint8_t *data, size_t len)
{
    struct attachment *att = s->attachment;
    if (att != NULL)
        bytes_append(&att->output, data, len);

    if (s->term != NULL)
        feed_output(s, data, len);
}

/*
 * Reads what's there; returns false at the end.
 *
 * A PTY hands out (at most) 1 KiB per read(). Each is parsed right
 * away: while footd's terminal parses it, the programs write more (they
 * would wait for footd otherwise, and footd for them). It's sent to the
 * window in larger chunks: once the PTY is empty (right away, when
 * there's little), or there's enough.
 */
static bool
read_pty(struct session *s)
{
    uint8_t buf[64 * 1024];
    size_t total = 0;
    bool open = true;

    while (total < READ_BUDGET && !s->pty_paused) {
        ssize_t n = read(s->pty, buf, sizeof(buf));
        if (n < 0) {
            if (errno == EINTR)
                continue;
            if (errno != EAGAIN) {
                /* EIO: the other end is closed */
                open = false;
            }
            break;
        }

        if (n == 0) {
            open = false;
            break;
        }

        output(s, buf, n);
        total += n;

        if (s->attachment != NULL && s->attachment->output.len >= FLUSH_THRESHOLD)
            flush_output(s->attachment);
    }

    if (s->attachment != NULL)
        flush_output(s->attachment);
    return open;
}

static void
close_pty(struct session *s)
{
    if (s->pty < 0)
        return;

    if (s->pty_registered)
        fdm_del(footd.fdm, s->pty);
    else
        close(s->pty);

    s->pty = -1;
    s->pty_registered = false;
}

static bool
fdm_pty(struct fdm *fdm, int fd, int events, void *data)
{
    struct session *s = data;

    if (events & EPOLLOUT)
        flush_input(s);

    bool open = true;
    if (events & EPOLLIN)
        open = read_pty(s);

    if (!open || ((events & EPOLLHUP) && !(events & EPOLLIN))) {
        /*
         * Nothing more will come (what runs in it has exited, or at
         * least closed it): the session ends when it has exited (see
         * session_terminated()). Until then, it stays as it is.
         */
        LOG_DBG("session %016llx: PTY closed", (unsigned long long)s->id);
        fdm_del_no_close(footd.fdm, s->pty);
        s->pty_registered = false;
    }

    return true;
}

/* footd's terminal's replies: only while no window answers instead */
static bool
fdm_replies(struct fdm *fdm, int fd, int events, void *data)
{
    struct session *s = data;

    if (events & EPOLLIN) {
        uint8_t buf[4096];
        for (;;) {
            ssize_t n = read(fd, buf, sizeof(buf));
            if (n < 0 && errno == EINTR)
                continue;
            if (n <= 0)
                break;
            if (s->attachment == NULL && s->pty >= 0)
                write_input(s, buf, n);
        }
    }

    if (events & EPOLLHUP) {
        fdm_del(fdm, fd);
        s->replies = -1;
    }
    return true;
}

/*
 * Attachments
 */

static void
flush_output(struct attachment *att)
{
    struct session *s = att->session;

    while (att->output.len > 0) {
        ssize_t n = write(att->fd, att->output.data, att->output.len);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            if (errno == EAGAIN)
                break;

            /* The window is gone; its HUP detaches it */
            att->output.len = 0;
            break;
        }
        bytes_consume(&att->output, n);
    }

    if (att->output.len > 0)
        fdm_event_add(footd.fdm, att->fd, EPOLLOUT);
    else
        fdm_event_del(footd.fdm, att->fd, EPOLLOUT);

    if (s == NULL)
        return;

    /* Without blocking the programs for good, nor buffering without bounds */
    if (att->output.len > OUTPUT_HIGH_WATER)
        pty_pause(s, true);
    else if (att->output.len < OUTPUT_LOW_WATER)
        pty_pause(s, false);
}

static void
drain_done(struct attachment *att)
{
    tll_foreach(footd.draining, it) {
        if (it->item == att) {
            tll_remove(footd.draining, it);
            break;
        }
    }

    fdm_del(footd.fdm, att->fd);
    bytes_free(&att->output);
    free(att);
}

/*
 * The session has ended: once the window has its output's last bytes,
 * its socket is closed (and its terminal ends)
 */
static void
drain(struct attachment *att)
{
    att->session = NULL;
    fdm_event_del(footd.fdm, att->fd, EPOLLIN);
    flush_output(att);

    if (att->output.len == 0) {
        fdm_del(footd.fdm, att->fd);
        bytes_free(&att->output);
        free(att);
        return;
    }

    tll_push_back(footd.draining, att);
}

static bool
fdm_window(struct fdm *fdm, int fd, int events, void *data)
{
    struct attachment *att = data;
    struct session *s = att->session;

    if (s == NULL) {
        /* Draining */
        if (events & EPOLLOUT)
            flush_output(att);
        if (att->output.len == 0 || (events & EPOLLHUP))
            drain_done(att);
        return true;
    }

    if (events & EPOLLOUT)
        flush_output(att);

    bool open = true;
    if (events & EPOLLIN) {
        uint8_t buf[16 * 1024];
        ssize_t n;
        do {
            n = read(fd, buf, sizeof(buf));
        } while (n < 0 && errno == EINTR);

        if (n > 0) {
            if (s->pty >= 0)
                write_input(s, buf, n);
        } else if (n == 0 || errno != EAGAIN)
            open = false;
    }

    if (!open || ((events & EPOLLHUP) && !(events & EPOLLIN))) {
        LOG_DBG("session %016llx: detached", (unsigned long long)s->id);
        detach(att);
    }

    return true;
}

static void
detach(struct attachment *att)
{
    struct session *s = att->session;
    xassert(s->attachment == att);

    fdm_del(footd.fdm, att->fd);
    bytes_free(&att->output);
    free(att);

    s->attachment = NULL;

    /* Nobody's reading: the programs mustn't be blocked by that */
    pty_pause(s, false);

    /* The window's input may have been waiting */
    flush_input(s);
}

static void
resize(struct session *s, const struct session_size *size)
{
    if (size->cols == 0 || size->rows == 0)
        return;

    s->size = *size;

    if (s->term != NULL) {
        headless_term_resize(
            s->term, size->cols, size->rows,
            max(size->cell_width, 1), max(size->cell_height, 1));
    }

    if (s->pty >= 0 &&
        ioctl(s->pty, (unsigned int)TIOCSWINSZ,
              &(struct winsize){
                  .ws_row = size->rows,
                  .ws_col = size->cols,
                  .ws_xpixel = size->cols * size->cell_width,
                  .ws_ypixel = size->rows * size->cell_height}) < 0)
    {
        LOG_ERRNO("session %016llx: TIOCSWINSZ", (unsigned long long)s->id);
    }
}

/* Attaches the window's socket 'fd' (takes it) */
static bool
attach(struct session *s, struct client *c, uint64_t token, int fd,
       const struct session_size *size)
{
    if (!set_nonblocking(fd)) {
        close(fd);
        return false;
    }

    /* (Not too small: a window's output arrives in large chunks) */
    const int buffer_size = 512 * 1024;
    setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &buffer_size, sizeof(buffer_size));
    setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &buffer_size, sizeof(buffer_size));
#if defined(SO_NOSIGPIPE)  /* (Linux has none: SIGPIPE is ignored anyway) */
    const int on = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on));
#endif

    if (s->attachment != NULL) {
        /* Another window: it's no longer attached (its terminal ends) */
        struct attachment *old = s->attachment;
        if (old->client != NULL) {
            struct session_msg msg = {0};
            session_msg_begin(&msg, SESSION_MSG_DETACHED);
            session_msg_u64(&msg, s->id);
            session_msg_u64(&msg, old->token);
            client_send(old->client, &msg, -1);
            session_msg_free(&msg);
        }
        detach(old);
    }

    struct attachment *att = xmalloc(sizeof(*att));
    *att = (struct attachment){
        .session = s,
        .client = c,
        .token = token,
        .fd = fd,
    };

    if (!fdm_add(footd.fdm, fd, EPOLLIN, &fdm_window, att)) {
        close(fd);
        free(att);
        return false;
    }


    s->attachment = att;
    s->last_client = c;
    s->last_token = token;

    /* The window's size, before its state is taken */
    if (size->cols != s->size.cols || size->rows != s->size.rows ||
        size->cell_width != s->size.cell_width ||
        size->cell_height != s->size.cell_height)
    {
        resize(s, size);
    }

    /* The state, then an incomplete control sequence, if any */
    if (s->term != NULL) {
        size_t len;
        char *snapshot = snapshot_create(s->term, &len);
        bytes_append(&att->output, snapshot, len);
        free(snapshot);

        if (s->tail.len > 0)
            bytes_append(&att->output, s->tail.data, s->tail.len);
    }

    flush_output(att);
    flush_input(s);
    return true;
}

/*
 * Sessions
 */

/*
 * Notifications without a window
 *
 * What a session's programs want the user to know (a notification of
 * theirs; one waits for the user, is done, or failed: status.h) is the
 * window's to show. With none (foot has quit while an agent works; the
 * quake terminal that hasn't been shown since foot started), it would
 * be lost when it matters most. footd is no application, and can't
 * show one: foot's binary does (next to footd's, in foot.app:
 * notify-detached.m), as foot's. A click on it opens foot, and the
 * window that shows the session by then.
 *
 * Only on the Mac the user sits at: not for a session whose window is
 * on another machine. $FOOTD_NOTIFY (tests): what's run instead.
 */

#if defined(__APPLE__)
static void
notifier_exited(struct reaper *reaper, pid_t pid, int status, void *data)
{
}
#endif

static void
notify(struct session *s, const char *title, const char *body)
{
#if defined(__APPLE__)
    if (s->attachment != NULL || s->window_there || s->killed)
        return;

    /* Each one is a process: a second apart, at least (a program may send many) */
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    if ((s->notified.tv_sec != 0 || s->notified.tv_nsec != 0) &&
        (now.tv_sec - s->notified.tv_sec) * 1000 +
        (now.tv_nsec - s->notified.tv_nsec) / 1000000 < 1000)
    {
        return;
    }
    s->notified = now;

    const char *program = getenv("SHOED_NOTIFY");
    char *shoe = NULL;
    if (program == NULL || program[0] == '\0') {
        char *own = footd_own_path();
        char *slash = own != NULL ? strrchr(own, '/') : NULL;
        if (slash == NULL) {
            free(own);
            return;
        }

        *slash = '\0';
        program = shoe = xasprintf("%s/shoe", own);
        free(own);
    }

    char id[17];
    snprintf(id, sizeof(id), "%016llx", (unsigned long long)s->id);
    char *const argv[] = {
        (char *)program, "@", "--notify", id, (char *)title, (char *)body, NULL,
    };

    /* Nothing of footd's is its (the sessions' PTYs, the windows' sockets) */
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    for (int fd = STDIN_FILENO; fd <= STDERR_FILENO; fd++)
        posix_spawn_file_actions_addinherit_np(&actions, fd);

    posix_spawnattr_t attr;
    posix_spawnattr_init(&attr);
    posix_spawnattr_setflags(
        &attr, POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_CLOEXEC_DEFAULT);

    sigset_t mask;
    sigemptyset(&mask);
    posix_spawnattr_setsigmask(&attr, &mask);
    sigset_t defaults;
    sigfillset(&defaults);
    posix_spawnattr_setsigdefault(&attr, &defaults);

    pid_t pid;
    const int err = posix_spawn(&pid, program, &actions, &attr, argv, environ);
    posix_spawnattr_destroy(&attr);
    posix_spawn_file_actions_destroy(&actions);

    if (err != 0)
        LOG_WARN("failed to run %s: %s", program, strerror(err));
    else
        reaper_add(footd.reaper, pid, &notifier_exited, NULL);
    free(shoe);
#endif
}

/* headless_on_notification() */
static void
session_notification(struct terminal *term, const char *title, const char *body)
{
    tll_foreach(footd.sessions, it) {
        if (it->item->term == term) {
            notify(it->item, title, body);
            return;
        }
    }
}

/* control-client.c's: foot's (footd shows no notifications itself) */
int
notify_detached(int argc, char *const *argv)
{
    return -1;
}

/* headless_on_exit(): before its terminal is gone */
static void
session_exited(struct terminal *term, int status)
{
    tll_foreach(footd.sessions, it) {
        if (it->item->term == term) {
            it->item->exited = true;
            it->item->status = status;
            return;
        }
    }
}

/* footd's terminal is gone: what ran in it has exited (term_shutdown()) */
static void
session_terminated(void *data, int exit_code)
{
    struct session *s = data;

    LOG_INFO("session %016llx: ended (%d)", (unsigned long long)s->id, exit_code);
    s->term = NULL;

    /*
     * Its window (the one it had last, if that closed it) is told with
     * what, as a shell has it: a signal's number isn't an exit code's
     */
    if (s->exited && WIFSIGNALED(s->status))
        exit_code = 128 + WTERMSIG(s->status);
    send_ended(s->attachment != NULL ? s->attachment->client : s->last_client,
               s->id, s->attachment != NULL ? s->attachment->token : s->last_token,
               exit_code);

    /* What's left in the PTY goes to the window */
    if (s->pty >= 0 && !s->killed) {
        uint8_t buf[64 * 1024];
        for (size_t total = 0; total < READ_BUDGET;) {
            ssize_t n = read(s->pty, buf, sizeof(buf));
            if (n <= 0)
                break;
            if (s->attachment != NULL)
                bytes_append(&s->attachment->output, buf, n);
            total += n;
        }
    }

    tll_foreach(footd.sessions, it) {
        if (it->item == s) {
            tll_remove(footd.sessions, it);
            break;
        }
    }

    session_free(s);
}

static void
session_free(struct session *s)
{
    listen_pause(false);

    struct attachment *att = s->attachment;
    if (att != NULL) {
        /* The rest of its output, and then it's closed: its terminal ends */
        s->attachment = NULL;
        drain(att);
    }

    close_pty(s);

    if (s->replies >= 0)
        fdm_del(footd.fdm, s->replies);

    if (s->term != NULL) {
        /*
         * footd is exiting: not through term_shutdown(), and without
         * waiting for what runs in it (it gets a SIGHUP)
         */
        if (s->term->slave > 0) {
            kill(-s->term->slave, SIGHUP);
            reaper_del(footd.reaper, s->term->slave);
            s->term->slave = -1;
        }
        s->term->shutdown.cb = NULL;
        term_destroy(s->term);
    }

    if (s->conf != NULL) {
        config_free(s->conf);
        free(s->conf);
    }

    bytes_free(&s->input);
    bytes_free(&s->tail);
    free(s);
}

/*
 * What a session's programs get on top of 'envp': which session they're
 * in, and where footd is ($FOOT_SESSION, $FOOTD_SOCKET), for foot @
 * (control-client.c); and `foot` itself in their PATH: this footd by
 * that name (see main()). Last, for a session of a window here: for
 * where there's no foot. First, for one of a window on another machine:
 * a foot that's installed here may be an older one, which would ask
 * the foot here (that runs any other `foot`: foot_stand_in()).
 * Returns a list to free (its strings too).
 */
static char **
session_environment(uint64_t id, char **envp)
{
    size_t count = 0;
    while (envp[count] != NULL)
        count++;

    /* Its window is on another machine (footd-bridge.c's $SHOE_REMOTE) */
    bool remote = false;
    bool browser = false;
    for (size_t i = 0; i < count; i++) {
        remote = remote || strncmp(envp[i], "SHOE_REMOTE=", 12) == 0;
        browser = browser || (strncmp(envp[i], "BROWSER=", 8) == 0 && envp[i][8] != '\0');
    }

    char **env = xcalloc(count + 4, sizeof(env[0]));
    size_t n = 0;
    for (size_t i = 0; i < count; i++) {
        if (strncmp(envp[i], "SHOE_SESSION=", 13) == 0 ||
            strncmp(envp[i], "SHOED_SOCKET=", 13) == 0)
        {
            continue;
        }

        if (footd.stand_in != NULL && strncmp(envp[i], "PATH=", 5) == 0) {
            /* (Not twice: a session started from one) */
            const char *dirs = envp[i] + 5;
            const size_t len = strlen(footd.stand_in);
            const char *found = strstr(dirs, footd.stand_in);
            const bool there = found != NULL && (found == dirs || found[-1] == ':') &&
                               (found[len] == '\0' || found[len] == ':');

            if (dirs[0] == '\0' || (there && (!remote || found == dirs)))
                env[n++] = xstrdup(envp[i]);
            else if (remote)
                env[n++] = xasprintf("PATH=%s:%s", footd.stand_in, dirs);
            else
                env[n++] = xasprintf("PATH=%s:%s", dirs, footd.stand_in);
            continue;
        }
        env[n++] = xstrdup(envp[i]);
    }

    env[n++] = xasprintf("SHOE_SESSION=%016llx", (unsigned long long)id);
    env[n++] = xasprintf("SHOED_SOCKET=%s", footd.socket_path);

    /*
     * A browser, for a program on a machine without a screen: the one
     * where the window is (shoe @ open), unless the user has set one
     */
    if (remote && !browser && footd.stand_in != NULL)
        env[n++] = xasprintf("BROWSER=%s/shoe-open", footd.stand_in);
    return env;
}

/* `shoe`, for the sessions' programs: a link to this shoed, in a folder of its own */
static void
stand_in_create(void)
{
    char *own = footd_own_path();
    const char *slash = strrchr(footd.socket_path, '/');
    if (own == NULL || slash == NULL) {
        free(own);
        return;
    }

    char *dir = xasprintf("%.*s/bin", (int)(slash - footd.socket_path), footd.socket_path);
    bool ok = true;

    /* (shoe-open URL: shoe @ open URL, for $BROWSER, which is a command's name) */
    static const char *const names[] = {"shoe", "shoe-open"};
    for (size_t i = 0; i < ALEN(names) && ok; i++) {
        char *path = xasprintf("%s/%s", dir, names[i]);
        char target[PATH_MAX];
        const ssize_t len = readlink(path, target, sizeof(target) - 1);
        ok = len > 0 && (size_t)len == strlen(own) && memcmp(target, own, len) == 0;
        if (!ok) {
            mkdir(dir, 0700);
            unlink(path);
            ok = symlink(own, path) == 0;
            if (!ok)
                LOG_ERRNO("%s: failed to link to footd", path);
        }
        free(path);
    }

    free(own);
    if (ok)
        footd.stand_in = dir;
    else
        free(dir);
}

static struct session *
session_create(uint64_t id, const char *cwd, const char *conf_path,
               const char *term_env, const char *shell, bool login_shell,
               uint32_t scrollback_lines, char **argv, char **envp,
               const struct session_size *size, const char **error)
{
    struct config *conf = xmalloc(sizeof(*conf));

    /* As foot's windows load it; with what foot was told to use */
    user_notifications_t notifications = tll_init();
    config_override_t overrides = tll_init();
    if (!config_load(conf, conf_path[0] != '\0' ? conf_path : NULL,
                     &notifications, &overrides, false, false))
    {
        LOG_WARN("%s: configuration errors (see foot's)",
                 conf_path[0] != '\0' ? conf_path : "foot.ini");
    }
    user_notifications_free(&notifications);

    if (term_env[0] != '\0') {
        free(conf->term);
        conf->term = xstrdup(term_env);
    }
    if (shell[0] != '\0') {
        free(conf->shell);
        conf->shell = xstrdup(shell);
    }
    conf->login_shell = login_shell;
    if (scrollback_lines > 0)
        conf->scrollback.lines = scrollback_lines;

    /* Nothing is rendered; and holding is the window's business */
    conf->render_worker_count = 0;
    conf->hold_at_exit = false;

    /* What runs in it starts with the window's size (term_init()'s TIOCSWINSZ) */
    if (size->cols > 0 && size->rows > 0) {
        conf->size.type = CONF_SIZE_CELLS;
        conf->size.width = size->cols;
        conf->size.height = size->rows;
    }

    struct session *s = xmalloc(sizeof(*s));
    *s = (struct session){
        .id = id,
        .conf = conf,
        .pty = -1,
        .replies = -1,
    };

    int argc = 0;
    while (argv[argc] != NULL)
        argc++;

    for (size_t i = 0; envp[i] != NULL; i++)
        s->window_there = s->window_there || strncmp(envp[i], "SHOE_REMOTE=", 12) == 0;

    char **env = session_environment(id, envp);
    s->term = headless_term_new(
        conf, cwd[0] != '\0' ? cwd : "/", argc, argv,
        (const char *const *)env, true, &s->pty, &s->replies,
        &session_terminated, s);
    session_strv_free(env);

    if (s->term == NULL) {
        *error = "failed to start";
        config_free(conf);
        free(conf);
        free(s);
        return NULL;
    }

    s->pid = s->term->slave;

    s->pty_registered = fdm_add(footd.fdm, s->pty, EPOLLIN, &fdm_pty, s);
    if (!s->pty_registered ||
        !fdm_add(footd.fdm, s->replies, EPOLLIN, &fdm_replies, s))
    {
        *error = "failed to watch its PTY";
        if (!s->pty_registered) {
            close(s->replies);
            s->replies = -1;
        }

        /* Ends it; then it's freed (session_terminated()) */
        s->killed = true;
        term_shutdown(s->term);
        return NULL;
    }

    resize(s, size);

    tll_push_back(footd.sessions, s);
    LOG_INFO("session %016llx: started (PID=%d)", (unsigned long long)id, s->pid);
    return s;
}

static void
session_kill(struct session *s)
{
    LOG_INFO("session %016llx: closed", (unsigned long long)s->id);

    if (s->attachment != NULL)
        detach(s->attachment);

    s->killed = true;

    /* SIGHUP; later SIGTERM, then SIGKILL (see term_shutdown()) */
    if (s->term != NULL)
        term_shutdown(s->term);
}

/*
 * Sessions on other machines (CREATE's host). They're reached over SSH,
 * where footd --bridge passes them on to the footd there
 * (footd-bridge.h): a connection per machine, the windows' sockets on
 * channels (session-mux.h). They're that footd's sessions: here, only
 * their ID, machine, and window are known.
 *
 * When a connection is lost, its windows stay, and are told so; they're
 * attached again (and get the state anew) once it's connected again:
 * right away, then after a while, a few times; after that, once one of
 * them gets input, or the network changes. A session that couldn't be
 * created (no connection) is, then.
 *
 * A connection that's gone unnoticed (e.g. the Mac slept, or changed
 * networks: SSH's TCP connection hangs) is found by checking it: when
 * the network changes, and when a window's input goes there after
 * nothing came for a while. Nothing is sent while it's idle.
 */

/*
 * Run by ssh on the other machine: footd --bridge, where a user installs
 * footd, unless it's older than this one's bridge (FOOTD_BRIDGE_LEVEL).
 * Else it says so (INSTALL_MARK, uname, and the old one's path or
 * "none"), and fails: footd is installed (remote_install()).
 */
#define INSTALL_MARK "shoed-install: "

static char *
remote_command(void)
{
    return xasprintf(
        "sh -c 'for f in \"$HOME/.local/bin/shoed\" "
        "/Applications/Shoe.app/Contents/MacOS/shoed $(command -v shoed); do "
        "[ -x \"$f\" ] || continue; "
        "[ \"$(\"$f\" --bridge-level 2>/dev/null)\" -ge %d ] 2>/dev/null && exec \"$f\" --bridge; "
        "old=$f; done; "
        "echo \"" INSTALL_MARK "$(uname -s) $(uname -m) ${old:-none}\" >&2; exit 3'",
        FOOTD_BRIDGE_LEVEL);
}

/*
 * shoed (stdin; %lld: its size) to ~/.local/bin/shoed, if all of it
 * arrived (a connection that's lost on the way ends it like its end,
 * and the part that's there may well run), and it runs there
 */
static const char install_command[] =
    "sh -c 'umask 022; d=\"$HOME/.local/bin\"; mkdir -p \"$d\" && "
    "cat >\"$d/shoed.new\" && "
    "{ [ $(($(wc -c <\"$d/shoed.new\"))) -eq %lld ] || "
    "{ echo \"only a part of shoed arrived\" >&2; false; }; } && "
    "chmod 755 \"$d/shoed.new\" && "
    "\"$d/shoed.new\" --bridge-level >/dev/null && mv -f \"$d/shoed.new\" \"$d/shoed\" || "
    "{ rm -f \"$d/shoed.new\"; exit 1; }'";

/*
 * ~/.local/bin/shoed is removed, and its sessions end (shoed's, and the
 * bridges'); and the shells' integration scripts (shell-integration.h)
 */
static const char uninstall_command[] =
    "sh -c 'f=\"$HOME/.local/bin/shoed\"; "
    "[ -e \"$f\" ] || { echo \"there is no ~/.local/bin/shoed\" >&2; exit 1; }; "
    "pkill -TERM -u \"$(id -u)\" -f \"/[.]local/bin/shoed( |$)\"; rm -f \"$f\"; "
    "s=\"${XDG_STATE_HOME:-$HOME/.local/state}/shoe\"; rm -rf \"$s\"/sessions-*; "
    "rm -rf \"$s/shell-integration\" \"$s/bin\" \"$s/dropped\"; "
    "rmdir \"$s\" 2>/dev/null; exit 0'";

/* A check is answered within this (milliseconds), or the connection is lost */
#define CHECK_TIMEOUT 5000

/* Connecting takes at most this (milliseconds; ssh's ConnectTimeout is for the TCP connection only) */
#define CONNECT_TIMEOUT 30000

/*
 * Connecting again: after these (milliseconds); then on input, or a
 * network change. Not more often: servers limit how often one may
 * connect (e.g. ufw's limit: 6 in 30 seconds), and refuse for longer
 * then.
 */
static const int retry_after[] = {1000, 4000, 10000, 20000, 30000, 60000};

/* Tries to connect (again) are at least this far apart (milliseconds; at most 5 in 30 seconds) */
#define MIN_GAP 7000

/* A connection that lasted this long was fine: once lost, it's tried anew (milliseconds) */
#define LASTED 30000

/* The network's changes come in bursts: it's checked once they've settled (milliseconds) */
#define NETWORK_SETTLE 1500

/*
 * A connection no window here needs (any more) is kept this long
 * (milliseconds): a window opened meanwhile uses it. Then it's hung up
 * (the sessions there run on).
 */
#define LINGER 30000

/*
 * At exit, ssh has this long (milliseconds) to pass on what it hasn't
 * yet, and to hang up; then it's ended
 */
#define HANG_UP 2000

static void remote_disconnected(struct remote *r);
static bool remote_connect(struct remote *r);
static void remote_install_needed(struct remote *r);
static void asks_withdraw(struct remote *r, struct client *gone);

static int64_t
now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* $FOOTD_CHECK_TIMEOUT (milliseconds): e.g. tests' */
/* $NAME (milliseconds; e.g. shorter, for tests), or else 'ms' */
static int
ms_from_env(const char *name, int ms)
{
    const char *value = getenv(name);
    const int from_env = value != NULL ? atoi(value) : 0;
    return from_env > 0 ? from_env : ms;
}

static int
check_timeout(void)
{
    return ms_from_env("SHOED_CHECK_TIMEOUT", CHECK_TIMEOUT);
}

/* Arms 'timer' (a timerfd) to expire in 'ms'; 0: disarms it */
static void
timer_set(int timer, int ms)
{
    if (timer < 0)
        return;
    struct itimerspec spec = {
        .it_value = {.tv_sec = ms / 1000, .tv_nsec = (long)(ms % 1000) * 1000000},
    };
    if (timerfd_settime(timer, 0, &spec, NULL) < 0)
        LOG_ERRNO("failed to set a timer");
}

/* A timerfd, in the FDM; -1: failed */
static int
timer_new(fdm_fd_handler_t handler, void *data)
{
    int timer = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    if (timer < 0) {
        LOG_ERRNO("failed to create a timer");
        return -1;
    }
    if (!fdm_add(footd.fdm, timer, EPOLLIN, handler, data)) {
        close(timer);
        return -1;
    }
    return timer;
}

/* Whether it expired (rather than being read in vain) */
static bool
timer_expired(int timer)
{
    uint64_t expirations;
    return timerfd_read(timer, &expirations) > 0 && expirations > 0;
}

static struct remote_session *
remote_session_find(uint64_t id)
{
    tll_foreach(footd.remote_sessions, it) {
        if (it->item->id == id)
            return it->item;
    }
    return NULL;
}

static struct remote_session *
remote_session_on(const struct remote *r, uint32_t channel)
{
    tll_foreach(footd.remote_sessions, it) {
        if (it->item->remote == r && it->item->channel == channel)
            return it->item;
    }
    return NULL;
}

/* Its window's socket is closed (its terminal ends) */
static void
remote_session_close_window(struct remote_session *rs)
{
    if (rs->channel != 0 && rs->remote->mux != NULL) {
        int fd = session_mux_take(rs->remote->mux, rs->channel);
        if (fd >= 0)
            close(fd);
    }
    rs->channel = 0;

    if (rs->fd >= 0)
        fdm_del(footd.fdm, rs->fd);
    rs->fd = -1;
    rs->client = NULL;
}

static void remotes_changed(void);
static void kept_changed(void);

static void remote_maybe_idle(struct remote *r);
static void remote_forwards_close(struct remote *r);

static void
remote_session_free(struct remote_session *rs)
{
    struct remote *r = rs->remote;
    const bool kept = rs->started;
    remote_session_close_window(rs);
    tll_foreach(footd.remote_sessions, it) {
        if (it->item == rs) {
            tll_remove(footd.remote_sessions, it);
            break;
        }
    }
    session_msg_free(&rs->create);
    free(rs);
    remote_maybe_idle(r);
    remotes_changed();
    if (kept)
        kept_changed();
}

/* Windows wait for it (disconnected): it's connected again for them */
static bool
remote_awaited(const struct remote *r)
{
    tll_foreach(footd.remote_sessions, it) {
        if (it->item->remote == r && it->item->fd >= 0)
            return true;
    }
    return false;
}

/* No window here has a session there open, nor waits for one */
static bool
remote_unused(const struct remote *r)
{
    tll_foreach(footd.remote_sessions, it) {
        const struct remote_session *rs = it->item;
        if (rs->remote == r && (rs->channel != 0 || rs->fd >= 0))
            return false;
    }

    /* Nor is anything connected to its ports */
    tll_foreach(footd.forwards, it) {
        const struct forward *f = it->item;
        if (f->remote == r && (tll_length(f->channels) > 0 || tll_length(f->connecting) > 0))
            return false;
    }

    /* Nor is a file being uploaded to it */
    tll_foreach(footd.upload_requests, it) {
        if (it->item.remote == r)
            return false;
    }
    return true;
}

/* No window here needs it any more: hung up (the sessions there run on) */
static bool
fdm_remote_idle(struct fdm *fdm, int fd, int events, void *data)
{
    struct remote *r = data;
    if (!timer_expired(fd) || r->mux == NULL || !remote_unused(r))
        return true;

    LOG_INFO("%s: no window needs it: disconnecting", r->host);
    timer_set(r->timer, 0);
    remote_forwards_close(r);
    session_mux_destroy(r->mux);
    r->mux = NULL;
    if (r->ssh > 0)
        kill(r->ssh, SIGTERM);
    r->connected = r->checking = false;
    r->tries = 0;
    remotes_changed();
    return true;
}

/* Hung up after a while (LINGER), unless a window needs it again meanwhile */
static void
remote_maybe_idle(struct remote *r)
{
    /* Not connected, and no window waits for it: its ports are closed with it */
    if (r->mux == NULL && !remote_awaited(r)) {
        remote_forwards_close(r);
        return;
    }

    if (r->mux == NULL || !remote_unused(r))
        return;
    if (r->idle_timer < 0 && (r->idle_timer = timer_new(&fdm_remote_idle, r)) < 0)
        return;
    timer_set(r->idle_timer, ms_from_env("SHOED_LINGER", LINGER));
}

/* How it is, for REMOTES */
static bool
remote_asks(const struct remote *r)
{
    tll_foreach(footd.asks, it) {
        if (it->item->remote == r)
            return true;
    }
    return false;
}

static enum session_remote_state
remote_state(const struct remote *r)
{
    if (remote_asks(r))
        return SESSION_REMOTE_LOGIN;
    if (r->uninstaller > 0)
        return SESSION_REMOTE_REMOVING;
    if (r->installer > 0)
        return SESSION_REMOTE_INSTALLING;
    if (r->asking)
        return SESSION_REMOTE_ASKING;
    if (r->mux != NULL)
        return r->connected ? SESSION_REMOTE_CONNECTED : SESSION_REMOTE_CONNECTING;
    if (!remote_awaited(r))
        return SESSION_REMOTE_IDLE;
    return r->stuck ? SESSION_REMOTE_FAILED : SESSION_REMOTE_RETRYING;
}

/*
 * The other machines changed (how they're connected, their sessions):
 * those who WATCH are told, if it's not what they were told last
 */
static void
remotes_changed(void)
{
    bool watched = false;
    tll_foreach(footd.clients, it)
        watched |= it->item->watching;
    if (!watched)
        return;

    struct session_msg msg = {0};
    session_msg_begin(&msg, SESSION_MSG_REMOTES);
    session_msg_u32(&msg, tll_length(footd.remotes));
    tll_foreach(footd.remotes, it) {
        const struct remote *r = it->item;
        const enum session_remote_state state = remote_state(r);

        uint32_t sessions = 0;
        tll_foreach(footd.remote_sessions, rs) {
            if (rs->item->remote == r)
                sessions++;
        }

        session_msg_str(&msg, r->host);
        session_msg_u8(&msg, state);
        session_msg_u32(&msg, sessions);
        session_msg_str(&msg, state == SESSION_REMOTE_ASKING ? r->install
                              : state == SESSION_REMOTE_RETRYING ||
                                state == SESSION_REMOTE_FAILED ? r->error : NULL);
    }

    session_msg_u32(&msg, tll_length(footd.forwards));
    tll_foreach(footd.forwards, it) {
        session_msg_str(&msg, it->item->remote->host);
        session_msg_u32(&msg, it->item->port);
        session_msg_u32(&msg, it->item->local_port);
    }

    /* (The header's payload size is set when it's sent) */
    const struct session_msg *told = &footd.remotes_told;
    if (told->len == msg.len && memcmp(told->data + 8, msg.data + 8, msg.len - 8) == 0) {
        session_msg_free(&msg);
        return;
    }

    tll_foreach(footd.clients, it) {
        if (it->item->watching)
            client_send(it->item, &msg, -1);
    }
    session_msg_free(&footd.remotes_told);
    footd.remotes_told = msg;
}

static bool
remote_send(struct remote *r, struct session_msg *msg)
{
    return r->mux != NULL && session_mux_send(r->mux, msg);
}

static uint32_t
remote_next_channel(struct remote *r)
{
    if (++r->next_channel == 0)
        r->next_channel = 1;
    return r->next_channel;
}

/*
 * Ports: another machine's, as ports of this one (FORWARD;
 * footd-ports.h). We listen here, on the same port if it's free, for
 * this machine only. Each connection is a channel to footd --bridge
 * there, which connects to the port (CONNECT). A port is opened once
 * something listens on it there (a probe says); otherwise, the window
 * is told. It's closed with the connection to its machine: when no
 * window needs that any more, and nothing is connected to its ports.
 * While the connection is lost, its ports stay (they refuse).
 */

static struct remote *
remote_find(const char *host)
{
    tll_foreach(footd.remotes, it) {
        if (strcmp(it->item->host, host) == 0)
            return it->item;
    }
    return NULL;
}

static struct forward *
forward_find(const struct remote *r, uint16_t port)
{
    tll_foreach(footd.forwards, it) {
        if (it->item->remote == r && it->item->port == port)
            return it->item;
    }
    return NULL;
}

static void
send_connect(struct remote *r, uint32_t channel, uint16_t port, bool probe)
{
    struct session_msg msg = {0};
    session_msg_begin(&msg, SESSION_MSG_CONNECT);
    session_msg_u32(&msg, channel);
    session_msg_str(&msg, "localhost");
    session_msg_u32(&msg, port);
    session_msg_u8(&msg, probe);
    remote_send(r, &msg);
    session_msg_free(&msg);
}

/* A channel we have no socket for (any more): the one there is closed */
static void
send_channel_eof(struct remote *r, uint32_t channel)
{
    struct session_msg msg = {0};
    session_msg_begin(&msg, SESSION_MSG_EOF);
    session_msg_u32(&msg, channel);
    remote_send(r, &msg);
    session_msg_free(&msg);
}

static void
send_forwarded(struct client *c, uint64_t request, uint16_t local_port, const char *error)
{
    struct session_msg msg = {0};
    session_msg_begin(&msg, SESSION_MSG_FORWARDED);
    session_msg_u64(&msg, request);
    session_msg_u32(&msg, local_port);
    session_msg_str(&msg, error);
    client_send(c, &msg, -1);
    session_msg_free(&msg);
}

static void
send_listening_error(struct client *c, uint64_t request, const char *error)
{
    struct session_msg msg = {0};
    session_msg_begin(&msg, SESSION_MSG_LISTENING);
    session_msg_u64(&msg, request);
    session_msg_str(&msg, error);
    session_msg_u32(&msg, 0);
    client_send(c, &msg, -1);
    session_msg_free(&msg);
}

static void
send_uploaded_error(struct client *c, uint64_t request, const char *error)
{
    struct session_msg msg = {0};
    session_msg_begin(&msg, SESSION_MSG_UPLOADED);
    session_msg_u64(&msg, request);
    session_msg_u8(&msg, 0);
    session_msg_str(&msg, NULL);
    session_msg_str(&msg, error);
    client_send(c, &msg, -1);
    session_msg_free(&msg);
}

static void
send_upload(struct remote *remote, uint64_t sent, const char *name, const void *data,
            size_t len, uint8_t last)
{
    struct session_msg msg = {0};
    session_msg_begin(&msg, SESSION_MSG_UPLOAD);
    session_msg_u64(&msg, sent);
    session_msg_str(&msg, name);
    session_msg_blob(&msg, data, len);
    session_msg_u8(&msg, last);
    remote_send(remote, &msg);
    session_msg_free(&msg);
}

/*
 * A piece of a file for another machine (footd-upload.h): passed on to
 * footd --bridge there, which writes and answers it (UPLOADED)
 */
static bool
handle_upload(struct client *c, struct session_reader *r)
{
    const uint64_t request = session_read_u64(r);
    char *host = session_read_str(r);
    char *name = session_read_str(r);
    size_t len;
    const void *data = session_read_blob(r, &len);
    const uint8_t last = session_read_u8(r);
    if (!r->ok || host == NULL) {
        free(host);
        free(name);
        return false;
    }

    struct upload_request *known = NULL;
    tll_foreach(footd.upload_requests, it) {
        if (it->item.client == c && it->item.id == request) {
            known = &it->item;

            /* (That's the last of it to pass on) */
            if (last == 2) {
                send_upload(known->remote, known->sent, NULL, NULL, 0, 2);
                tll_remove(footd.upload_requests, it);
                known = NULL;
            }
            break;
        }
    }

    const bool first = name != NULL && name[0] != '\0';
    if (last == 2) {
        /* (Given up) */
    } else if (known != NULL) {
        send_upload(known->remote, known->sent, name, data, len, last);
    } else if (first) {
        struct remote *remote = remote_find(host);
        if (remote == NULL || remote->mux == NULL || !remote->connected)
            send_uploaded_error(c, request, "the machine isn't connected");
        else if (tll_length(footd.upload_requests) >= 32)
            send_uploaded_error(c, request, "too many uploads at once");
        else {
            const uint64_t sent = ++footd.next_id;
            tll_push_back(footd.upload_requests, ((struct upload_request){
                .client = c, .id = request, .remote = remote, .sent = sent,
            }));
            send_upload(remote, sent, name, data, len, last);
        }
    } else {
        send_uploaded_error(c, request, "no file name");
    }

    free(host);
    free(name);
    return true;
}

static void forward_close(struct forward *f);

/* A program here connects to the port */
static bool
fdm_forward(struct fdm *fdm, int fd, int events, void *data)
{
    struct forward *f = data;
    struct remote *r = f->remote;

    int conn;
    while ((conn = ports_accept(fd)) >= 0) {
        /* Not connected (again, yet): there's nobody to pass it on to */
        if (r->mux == NULL || !r->connected) {
            close(conn);
            continue;
        }

        const uint32_t channel = remote_next_channel(r);
        send_connect(r, channel, f->port, false);
        tll_push_back(f->connecting,
                      ((struct forward_connection){.channel = channel, .fd = conn}));
    }

    /*
     * No file descriptor for it (or the like): the connection stays in
     * the port's queue, which would wake footd up for ever. The port
     * is closed (it can be opened again)
     */
    if (errno == EMFILE || errno == ENFILE || errno == ENOBUFS || errno == ENOMEM) {
        LOG_ERRNO("%s: its port %u can't take a connection here", r->host, f->port);
        forward_close(f);
        remote_maybe_idle(r);
        remotes_changed();
    }
    return true;
}

/* NULL: no port could be opened here */
static struct forward *
forward_open(struct remote *r, uint16_t port, uint16_t local_port)
{
    int fds[2];
    uint16_t bound = ports_listen(local_port != 0 ? local_port : port, fds);
    if (bound == 0)
        bound = ports_listen(0, fds);
    if (bound == 0)
        return NULL;

    struct forward *f = xmalloc(sizeof(*f));
    *f = (struct forward){
        .remote = r, .port = port, .local_port = bound, .fds = {fds[0], fds[1]},
    };

    for (size_t i = 0; i < 2; i++) {
        if (f->fds[i] >= 0 && !fdm_add(footd.fdm, f->fds[i], EPOLLIN, &fdm_forward, f)) {
            close(f->fds[i]);
            f->fds[i] = -1;
        }
    }
    if (f->fds[0] < 0) {
        if (f->fds[1] >= 0)
            fdm_del(footd.fdm, f->fds[1]);
        free(f);
        return NULL;
    }

    LOG_INFO("%s: its port %u is port %u here", r->host, port, bound);
    tll_push_back(footd.forwards, f);
    return f;
}

static void
forward_close(struct forward *f)
{
    struct remote *r = f->remote;
    LOG_INFO("%s: its port %u is closed here", r->host, f->port);

    for (size_t i = 0; i < 2; i++) {
        if (f->fds[i] >= 0)
            fdm_del(footd.fdm, f->fds[i]);
    }

    tll_foreach(f->connecting, it) {
        close(it->item.fd);
        tll_remove(f->connecting, it);
    }
    tll_foreach(f->channels, it) {
        const int fd = r->mux != NULL ? session_mux_take(r->mux, it->item) : -1;
        if (fd >= 0)
            close(fd);
        tll_remove(f->channels, it);
    }

    tll_foreach(footd.forwards, it) {
        if (it->item == f) {
            tll_remove(footd.forwards, it);
            break;
        }
    }
    free(f);
}

/* What windows asked about its ports isn't answered from there any more: they're told */
static void
remote_requests_fail(struct remote *r, const char *why)
{
    tll_foreach(footd.forward_requests, it) {
        if (it->item.remote != r)
            continue;
        send_forwarded(it->item.client, it->item.id, 0, why);
        tll_remove(footd.forward_requests, it);
    }
    tll_foreach(footd.ports_requests, it) {
        if (it->item.remote != r)
            continue;
        send_listening_error(it->item.client, it->item.id, why);
        tll_remove(footd.ports_requests, it);
    }
    tll_foreach(footd.upload_requests, it) {
        if (it->item.remote != r)
            continue;
        send_uploaded_error(it->item.client, it->item.id, why);
        tll_remove(footd.upload_requests, it);
    }
}

/* Its ports are closed here */
static void
remote_forwards_close(struct remote *r)
{
    remote_requests_fail(r, "the machine isn't connected");

    bool closed = false;
    tll_foreach(footd.forwards, it) {
        if (it->item->remote == r) {
            forward_close(it->item);
            closed = true;
        }
    }
    if (closed)
        remotes_changed();
}

/* The connection is lost: its ports' connections are (their sockets are the connection's: closed with it) */
static void
remote_forwards_lost(struct remote *r)
{
    remote_requests_fail(r, "the connection to the machine was lost");

    tll_foreach(footd.forwards, it) {
        struct forward *f = it->item;
        if (f->remote != r)
            continue;

        tll_foreach(f->connecting, conn) {
            close(conn->item.fd);
            tll_remove(f->connecting, conn);
        }
        tll_free(f->channels);
    }
}

/* One of its ports' connections is closed */
static void
forward_channel_closed(struct remote *r, uint32_t channel)
{
    tll_foreach(footd.forwards, it) {
        struct forward *f = it->item;
        if (f->remote != r)
            continue;

        tll_foreach(f->channels, ch) {
            if (ch->item == channel) {
                tll_remove(f->channels, ch);
                remote_maybe_idle(r);
                return;
            }
        }
    }
}

/* footd --bridge's answer to a piece of a file: for the window that sends it. False: malformed */
static bool
remote_uploaded(struct remote *remote, struct session_reader *r)
{
    const uint64_t sent = session_read_u64(r);
    struct session_reader rest = *r;
    const bool done = session_read_u8(r);
    free(session_read_str(r));
    char *error = session_read_str(r);
    if (!r->ok) {
        free(error);
        return false;
    }

    tll_foreach(footd.upload_requests, it) {
        if (it->item.remote != remote || it->item.sent != sent)
            continue;

        struct session_msg msg = {0};
        session_msg_begin(&msg, SESSION_MSG_UPLOADED);
        session_msg_u64(&msg, it->item.id);
        session_msg_raw(&msg, rest.p, rest.end - rest.p);
        client_send(it->item.client, &msg, -1);
        session_msg_free(&msg);

        /* That's all of it, or all there'll be */
        if (done || (error != NULL && error[0] != '\0'))
            tll_remove(footd.upload_requests, it);
        break;
    }

    free(error);
    return true;
}

/* footd --bridge's answers: CONNECTED, REFUSED, LISTENING. False: malformed */
static bool
remote_ports_message(struct remote *remote, uint32_t type, struct session_reader *r)
{
    if (type == SESSION_MSG_LISTENING) {
        const uint64_t sent = session_read_u64(r);
        if (!r->ok)
            return false;

        tll_foreach(footd.ports_requests, it) {
            if (it->item.remote != remote || it->item.sent != sent)
                continue;

            /* As it is, for the window's request */
            struct session_msg msg = {0};
            session_msg_begin(&msg, SESSION_MSG_LISTENING);
            session_msg_u64(&msg, it->item.id);
            session_msg_raw(&msg, r->p, r->end - r->p);
            client_send(it->item.client, &msg, -1);
            session_msg_free(&msg);

            tll_remove(footd.ports_requests, it);
            break;
        }
        return true;
    }

    const bool connected = type == SESSION_MSG_CONNECTED;
    const uint32_t channel = session_read_u32(r);
    char *reason = connected ? NULL : session_read_str(r);
    if (!r->ok) {
        free(reason);
        return false;
    }

    /* A probe: something listens there, so the port is opened here */
    tll_foreach(footd.forward_requests, it) {
        if (it->item.remote != remote || it->item.channel != channel)
            continue;

        const struct forward_request request = it->item;
        tll_remove(footd.forward_requests, it);

        if (!connected) {
            send_forwarded(request.client, request.id, 0,
                           reason != NULL && reason[0] != '\0' ? reason : "it can't be reached");
        } else {
            struct forward *f = forward_find(remote, request.port);
            if (f == NULL)
                f = forward_open(remote, request.port, request.local_port);

            if (f != NULL)
                send_forwarded(request.client, request.id, f->local_port, NULL);
            else {
                send_forwarded(request.client, request.id, 0,
                               "no port of this machine could be opened for it");
            }
            remotes_changed();
        }

        free(reason);
        return true;
    }

    /* A connection to a port here: its socket is the channel's now */
    tll_foreach(footd.forwards, it) {
        struct forward *f = it->item;
        if (f->remote != remote)
            continue;

        tll_foreach(f->connecting, conn) {
            if (conn->item.channel != channel)
                continue;

            const int fd = conn->item.fd;
            tll_remove(f->connecting, conn);
            free(reason);

            if (!connected) {
                close(fd);
                remote_maybe_idle(remote);
            } else if (session_mux_add_tcp(remote->mux, channel, fd))
                tll_push_back(f->channels, channel);
            else
                send_channel_eof(remote, channel);
            return true;
        }
    }

    /* Closed here meanwhile: the connection there is, too */
    if (connected)
        send_channel_eof(remote, channel);
    free(reason);
    return true;
}

static void
handle_forward(struct client *c, uint64_t request, const char *host, uint16_t port,
               uint16_t local_port)
{
    struct remote *remote = remote_find(host);
    if (remote == NULL || remote->mux == NULL || !remote->connected) {
        send_forwarded(c, request, 0, "the machine isn't connected");
        return;
    }

    /* Open already (on whichever port here) */
    const struct forward *f = forward_find(remote, port);
    if (f != NULL) {
        send_forwarded(c, request, f->local_port, NULL);
        return;
    }

    const uint32_t channel = remote_next_channel(remote);
    send_connect(remote, channel, port, true);
    tll_push_back(footd.forward_requests, ((struct forward_request){
        .client = c, .id = request, .remote = remote, .channel = channel,
        .port = port, .local_port = local_port,
    }));
}

static void
handle_unforward(const char *host, uint16_t port)
{
    struct remote *remote = remote_find(host);
    struct forward *f = remote != NULL ? forward_find(remote, port) : NULL;
    if (f == NULL)
        return;

    forward_close(f);
    remote_maybe_idle(remote);
    remotes_changed();
}

static void
handle_ports(struct client *c, uint64_t request, const char *host)
{
    struct remote *remote = remote_find(host);
    if (remote == NULL || remote->mux == NULL || !remote->connected) {
        send_listening_error(c, request, "the machine isn't connected");
        return;
    }

    const uint64_t sent = ++footd.next_id;
    struct session_msg msg = {0};
    session_msg_begin(&msg, SESSION_MSG_PORTS);
    session_msg_u64(&msg, sent);
    remote_send(remote, &msg);
    session_msg_free(&msg);

    tll_push_back(footd.ports_requests, ((struct ports_request){
        .client = c, .id = request, .remote = remote, .sent = sent,
    }));
}

static bool fdm_disconnected_window(struct fdm *fdm, int fd, int events, void *data);
static void notify_disconnected(struct remote_session *rs);
static void ssh_log_read(struct remote *r);
static void ask_install(struct remote_session *rs);
static void remote_install(struct remote *r);

/* The window's socket 'fd' (taken) is kept, until it's connected again */
static void
keep_disconnected(struct remote_session *rs, int fd)
{
    rs->channel = 0;
    rs->fd = fd;
    notify_disconnected(rs);
    if (rs->remote->asking)
        ask_install(rs);
    if (!fdm_add(footd.fdm, fd, EPOLLIN, &fdm_disconnected_window, rs)) {
        close(fd);
        rs->fd = -1;
        rs->client = NULL;
    }
}

/* The window's socket 'fd' (taken) goes with 'msg' (a CREATE or ATTACH) */
static void
remote_send_with_window(struct remote_session *rs, struct session_msg *msg, int fd)
{
    struct remote *r = rs->remote;
    const uint32_t channel = remote_next_channel(r);

    if (r->mux == NULL || !session_mux_announce(r->mux, channel) || !remote_send(r, msg)) {
        /* Lost meanwhile: attached again, once connected. (Why, if ssh said so already) */
        ssh_log_read(r);
        keep_disconnected(rs, fd);
        return;
    }

    /* (It's closed if that fails: the window's terminal ends) */
    if (session_mux_add(r->mux, channel, fd))
        rs->channel = channel;
}

static void
attach_msg(struct session_msg *msg, const struct remote_session *rs)
{
    session_msg_begin(msg, SESSION_MSG_ATTACH);
    session_msg_u64(msg, rs->id);
    session_msg_u64(msg, rs->token);
    session_msg_size(msg, &rs->size);
}

/* Connects again (for the windows that wait): now, unless it was tried just before; then soon */
static void
remote_reconnect(struct remote *r)
{
    if (r->mux != NULL)
        return;
    r->stuck = false;
    const int64_t wait = r->tried_at + ms_from_env("SHOED_MIN_GAP", MIN_GAP) - now_ms();
    if (wait > 0)
        timer_set(r->timer, (int)wait);
    else
        remote_connect(r);
    remotes_changed();
}

/* A window that's disconnected: its input connects again */
static bool
fdm_disconnected_window(struct fdm *fdm, int fd, int events, void *data)
{
    struct remote_session *rs = data;

    uint8_t buf[1024];
    ssize_t n = read(fd, buf, sizeof(buf));
    if (n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR) ||
        ((events & EPOLLHUP) && !(events & EPOLLIN)))
    {
        /* The window is gone: the session runs on, there (if it was created) */
        if (!rs->started) {
            remote_session_free(rs);
            return true;
        }
        fdm_del(footd.fdm, rs->fd);
        rs->fd = -1;
        rs->client = NULL;
        return true;
    }

    /* (Nothing was typed after all) */
    if (n < 0)
        return true;

    /* Installing footd there: Enter, once asked; meanwhile, nothing */
    struct remote *r = rs->remote;
    if (r->asking) {
        if (memchr(buf, '\r', n) != NULL || memchr(buf, '\n', n) != NULL)
            remote_install(r);
        return true;
    }
    if (r->installer > 0 || r->uninstaller > 0)
        return true;

    r->tries = 0;
    remote_reconnect(r);
    return true;
}

/* Tells a window that's disconnected (a line of its own) */
static void PRINTF(2)
tell_window(struct remote_session *rs, const char *fmt, ...)
{
    va_list va;
    va_start(va, fmt);
    char *what = xvasprintf(fmt, va);
    va_end(va);

    char *text = xasprintf("\r\n\033[0;7m shoe: %s \033[m\r\n", what);
    if (write(rs->fd, text, strlen(text)) < 0)
        LOG_ERRNO("%s: failed to tell a window", rs->remote->host);
    free(text);
    free(what);
}

/* Tells the windows that wait for it */
static void PRINTF(2)
tell_windows(struct remote *r, const char *fmt, ...)
{
    va_list va;
    va_start(va, fmt);
    char *what = xvasprintf(fmt, va);
    va_end(va);

    tll_foreach(footd.remote_sessions, it) {
        if (it->item->remote == r && it->item->fd >= 0)
            tell_window(it->item, "%s", what);
    }
    free(what);
}

/* Why it can't connect, as ssh said: ": ERROR", or "" (for "%s%s") */
#define WHY(r) (r)->error != NULL ? ": " : "", (r)->error != NULL ? (r)->error : ""

/* Once, until it's attached again (not while footd is to be installed there: that's asked) */
static void
notify_disconnected(struct remote_session *rs)
{
    const struct remote *r = rs->remote;
    if (rs->told || r->install != NULL || r->installer > 0)
        return;
    rs->told = true;

    if (rs->started)
        tell_window(rs, "the connection to %s is lost; connecting again…", r->host);
    else
        tell_window(rs, "can't connect to %s%s%s; trying again…", r->host, WHY(r));
}

/* From the other footd */
static bool
remote_message(struct session_mux *mux, uint32_t type, struct session_reader *r,
               void *data)
{
    struct remote *remote = data;

    if (type == SESSION_MSG_WELCOME) {
        LOG_INFO("%s: connected", remote->host);
        remote->connected = true;
        remote->connected_at = remote->heard_at = now_ms();
        free(remote->error);
        remote->error = NULL;
        remote_maybe_idle(remote);
        remotes_changed();
        return true;
    }

    if (type == SESSION_MSG_CONNECTED || type == SESSION_MSG_REFUSED ||
        type == SESSION_MSG_LISTENING)
    {
        return remote_ports_message(remote, type, r);
    }

    if (type == SESSION_MSG_UPLOADED)
        return remote_uploaded(remote, r);

    if (type == SESSION_MSG_COMMAND || type == SESSION_MSG_CANCEL) {
        /* foot @, from a program in a session there: for foot here */
        const uint64_t id = session_read_u64(r);
        if (!r->ok)
            return false;
        if (type == SESSION_MSG_CANCEL) {
            commands_cancel(NULL, remote, &id);
            return true;
        }
        return command_pass_on(NULL, remote, id, r);
    }

    if (type == SESSION_MSG_ENDED) {
        /*
         * What ran in a session there has exited. Its window's socket
         * is closed around now: before that, or after (it's another
         * socket there), when the session is known here no more. Then
         * all are told; a session's ID is one's only.
         */
        const uint64_t id = session_read_u64(r);
        const uint64_t token = session_read_u64(r);
        const int exit_code = session_read_i32(r);
        if (!r->ok)
            return false;

        const struct remote_session *rs = remote_session_find(id);
        if (rs != NULL && rs->remote == remote) {
            send_ended(rs->client != NULL ? rs->client : rs->last_client, id, token, exit_code);
            return true;
        }

        tll_foreach(footd.clients, it)
            send_ended(it->item, id, token, exit_code);
        return true;
    }

    if (type != SESSION_MSG_STARTED && type != SESSION_MSG_FAILED &&
        type != SESSION_MSG_DETACHED)
    {
        return true;
    }

    const uint64_t id = session_read_u64(r);
    const uint64_t token = session_read_u64(r);
    if (!r->ok)
        return false;

    struct remote_session *rs = remote_session_find(id);
    if (rs == NULL || rs->remote != remote || rs->token != token)
        return true;

    switch (type) {
    case SESSION_MSG_STARTED:
        if (!rs->started) {
            rs->started = true;
            kept_changed();
        }
        rs->told = false;
        session_msg_free(&rs->create);

        /* Its PID is the other machine's: none here */
        if (rs->client != NULL) {
            struct session_msg msg = {0};
            session_msg_begin(&msg, SESSION_MSG_STARTED);
            session_msg_u64(&msg, id);
            session_msg_u64(&msg, token);
            session_msg_i32(&msg, 0);
            session_msg_str(&msg, remote->host);
            client_send(rs->client, &msg, -1);
            session_msg_free(&msg);
        }
        break;

    case SESSION_MSG_FAILED: {
        /* It isn't there (any more) */
        char *reason = session_read_str(r);
        LOG_WARN("%s: session %016llx: %s", remote->host, (unsigned long long)id,
                 reason != NULL ? reason : "failed");
        if (rs->client != NULL)
            send_failed(rs->client, id, token, reason != NULL ? reason : "failed");
        free(reason);
        remote_session_free(rs);
        break;
    }

    case SESSION_MSG_DETACHED:
        /* A window elsewhere has it; its socket is closed next */
        rs->detached = true;
        if (rs->client != NULL) {
            struct session_msg msg = {0};
            session_msg_begin(&msg, SESSION_MSG_DETACHED);
            session_msg_u64(&msg, id);
            session_msg_u64(&msg, token);
            client_send(rs->client, &msg, -1);
            session_msg_free(&msg);
        }
        rs->client = NULL;
        break;
    }

    return true;
}

static void
remote_channel_closed(struct session_mux *mux, uint32_t channel, bool theirs, void *data)
{
    struct remote_session *rs = remote_session_on(data, channel);
    if (rs == NULL) {
        forward_channel_closed(data, channel);
        return;
    }

    rs->channel = 0;
    rs->client = NULL;

    /*
     * There: the session has ended, unless a window elsewhere has it.
     * Here (the window closed): if it was ended (its KILL came first)
     */
    if ((theirs && !rs->detached) || rs->killed)
        remote_session_free(rs);
    else
        remote_maybe_idle(data);
}

static void
remote_closed(struct session_mux *mux, void *data)
{
    remote_disconnected(data);
}

/* Is it still there? Anything that comes answers (a LIST); nothing, in time: it's lost */
static void
remote_check(struct remote *r)
{
    if (r->mux == NULL || !r->connected || r->checking)
        return;

    LOG_INFO("%s: checking the connection", r->host);
    struct session_msg msg = {0};
    session_msg_begin(&msg, SESSION_MSG_LIST);
    remote_send(r, &msg);
    session_msg_free(&msg);

    r->checking = true;
    timer_set(r->timer, check_timeout());
}

/* Something came from there */
static void
remote_received(struct session_mux *mux, void *data)
{
    struct remote *r = data;
    r->heard_at = now_ms();
    if (r->checking) {
        r->checking = false;
        timer_set(r->timer, 0);
    }
}

/* A window's input goes there: if nothing came for a while, is it still there? */
static void
remote_input(struct session_mux *mux, uint32_t channel, void *data)
{
    struct remote *r = data;
    if (r->connected && !r->checking && now_ms() - r->heard_at >= 2 * check_timeout())
        remote_check(r);
}

static const struct session_mux_callbacks remote_callbacks = {
    .message = &remote_message,
    .channel_closed = &remote_channel_closed,
    .closed = &remote_closed,
    .received = &remote_received,
    .input = &remote_input,
};

/* A check wasn't answered, or it's time to connect again */
static bool
fdm_remote_timer(struct fdm *fdm, int fd, int events, void *data)
{
    struct remote *r = data;
    if (!timer_expired(fd))
        return true;

    if (r->checking) {
        LOG_WARN("%s: not answering", r->host);
        r->checking = false;
        remote_disconnected(r);
    } else if (remote_awaited(r))
        remote_reconnect(r);
    return true;
}

/* Connecting again, for the windows: after a while; then they're told it's up to them */
static void
remote_retry(struct remote *r)
{
    timer_set(r->timer, 0);
    if (remote_awaited(r)) {
        if (r->refused) {
            r->stuck = true;
            tell_windows(r, "logging in to %s was canceled; type to try again", r->host);
        } else if (r->tries < sizeof(retry_after) / sizeof(retry_after[0]))
            timer_set(r->timer, retry_after[r->tries++]);
        else {
            r->stuck = true;
            tell_windows(r, "can't connect to %s%s%s; type to try again", r->host, WHY(r));
        }
    }
    remotes_changed();
}

/* The connection is lost (or couldn't be made): its windows are told, and kept */
static void
remote_disconnected(struct remote *r)
{
    /* (Why, if ssh said so) */
    ssh_log_read(r);
    asks_withdraw(r, NULL);

    if (r->connected) {
        LOG_WARN("%s: disconnected", r->host);
        if (now_ms() - r->connected_at >= LASTED)
            r->tries = 0;
    } else
        LOG_WARN("%s: failed to connect", r->host);
    r->connected = r->checking = false;

    tll_foreach(footd.remote_sessions, it) {
        struct remote_session *rs = it->item;
        if (rs->remote != r)
            continue;

        if (rs->channel != 0) {
            const int fd = session_mux_take(r->mux, rs->channel);
            rs->channel = 0;
            if (fd >= 0)
                keep_disconnected(rs, fd);
        }

        /* Not created there, and its window is gone: nobody wants it */
        if (!rs->started && rs->fd < 0)
            remote_session_free(rs);
    }

    remote_forwards_lost(r);
    commands_cancel(NULL, r, NULL);
    session_mux_destroy(r->mux);
    r->mux = NULL;

    if (r->ssh > 0)
        kill(r->ssh, SIGTERM);

    /* footd isn't there (or is too old): not tried again, but installed */
    if (r->install != NULL)
        remote_install_needed(r);
    else
        remote_retry(r);

    /* Its ports are for when it's connected again: for the windows that wait for it */
    if (!remote_awaited(r))
        remote_forwards_close(r);
    remotes_changed();
}

static void
ssh_exited(struct reaper *reaper, pid_t pid, int status, void *data)
{
    struct remote *r = data;
    if (r->ssh != pid)
        return;

    /* (What it asked isn't to be answered any more) */
    r->ssh = 0;
    asks_withdraw(r, NULL);
}

/*
 * Installing footd there (the remote command said it isn't, or is too
 * old: 'install'). It's copied over SSH, to ~/.local/bin/footd: foot.app
 * has it for Linux (x86_64, aarch64; linked statically), and for macOS
 * (this footd, which is universal). Replacing an old one isn't asked;
 * else the windows ask first.
 */

/* footd for 'install' ("SYSTEM MACHINE", as uname says), or NULL ('*error') */
static char *
footd_for(const char *install, const char **error)
{
    char system[32], machine[32];
    if (sscanf(install, "%31s %31s", system, machine) != 2) {
        *error = "unknown system";
        return NULL;
    }

    const char *arch =
        strcmp(machine, "x86_64") == 0 || strcmp(machine, "amd64") == 0 ? "x86_64" :
        strcmp(machine, "aarch64") == 0 || strcmp(machine, "arm64") == 0 ? "aarch64" : NULL;
    if (arch == NULL || (strcmp(system, "Linux") != 0 && strcmp(system, "Darwin") != 0)) {
        *error = "Shoe has no shoed for it";
        return NULL;
    }

    char *self = footd_own_path();
    if (self == NULL) {
        *error = "this shoed's executable isn't found";
        return NULL;
    }

    /* This one, for a machine like this one (on macOS: universal) */
    struct utsname here;
    if (uname(&here) == 0 && strcmp(here.sysname, system) == 0 &&
        (strcmp(system, "Darwin") == 0 ||
         strcmp(here.machine, machine) == 0 ||
         (strcmp(arch, "aarch64") == 0 && strcmp(here.machine, "arm64") == 0)))
    {
        return self;
    }

    /* Shoe.app's: Contents/Resources (this one is in Contents/MacOS) */
    char *slash = strrchr(self, '/');
    if (slash != NULL)
        *slash = '\0';
    char *path = xasprintf("%s/../Resources/shoed-%s-%s", self,
                           strcmp(system, "Linux") == 0 ? "linux" : "macos", arch);
    free(self);

    if (access(path, R_OK) < 0) {
        *error = "this Shoe has no shoed for it (Shoe.app has, when built with Docker)";
        free(path);
        return NULL;
    }
    return path;
}

/* The windows ask (Enter installs it: fdm_disconnected_window()) */
static void
ask_install(struct remote_session *rs)
{
    const struct remote *r = rs->remote;
    tell_window(rs, "Shoe's shoed isn't on %s (%s) yet. Press Enter to install it: "
                "one file, ~/.local/bin/shoed, no sudo. Or close this window.",
                r->host, r->install);
}

static void
remote_install_needed(struct remote *r)
{
    timer_set(r->timer, 0);

    /* Nobody waits for it (any more) */
    if (!remote_awaited(r)) {
        free(r->install);
        r->install = NULL;
        remotes_changed();
        return;
    }

    if (r->outdated) {
        remote_install(r);
        return;
    }

    r->asking = true;
    tll_foreach(footd.remote_sessions, it) {
        if (it->item->remote == r && it->item->fd >= 0)
            ask_install(it->item);
    }
    remotes_changed();
}

static pid_t spawn_ssh(struct remote *r, int in, int out, const char *command,
                       reaper_cb exited);

/* ssh has installed it (or failed to): connected, for the windows */
static void
installer_exited(struct reaper *reaper, pid_t pid, int status, void *data)
{
    struct remote *r = data;
    if (r->installer != pid)
        return;

    r->installer = 0;
    ssh_log_read(r);
    asks_withdraw(r, NULL);
    free(r->install);
    r->install = NULL;

    if (WIFEXITED(status) && WEXITSTATUS(status) == 0) {
        LOG_INFO("%s: footd installed", r->host);
        if (remote_awaited(r))
            remote_connect(r);
        return;
    }

    LOG_WARN("%s: failed to install footd", r->host);
    r->stuck = true;
    tell_windows(r, "failed to install shoed on %s%s%s; type to try again", r->host, WHY(r));
    remotes_changed();
}

static void
remote_install(struct remote *r)
{
    r->asking = false;

    const char *error = NULL;
    char *path = footd_for(r->install, &error);
    int fd = path != NULL ? open(path, O_RDONLY | O_CLOEXEC) : -1;

    struct stat st;
    if (fd >= 0 && fstat(fd, &st) < 0) {
        error = strerror(errno);
        close(fd);
        fd = -1;
    }

    if (fd < 0) {
        if (error == NULL)
            error = strerror(errno);
        LOG_ERR("%s: can't install footd (%s): %s", r->host, r->install, error);
        tell_windows(r, "can't install shoed on %s (%s): %s; type to try again",
                     r->host, r->install, error);
        free(path);
        free(r->install);
        r->install = NULL;
        r->stuck = true;
        remotes_changed();
        return;
    }

    LOG_INFO("%s: installing %s", r->host, path);
    r->refused = false;
    tell_windows(r, "%s shoed on %s…", r->outdated ? "updating" : "installing", r->host);

    free(r->error);
    r->error = NULL;
    const int null = open("/dev/null", O_WRONLY | O_CLOEXEC);
    char *command = xasprintf(install_command, (long long)st.st_size);
    r->installer = spawn_ssh(r, fd, null, command, &installer_exited);
    free(command);
    close(fd);
    if (null >= 0)
        close(null);
    free(path);

    if (r->installer == 0) {
        free(r->install);
        r->install = NULL;
        r->stuck = true;
        tell_windows(r, "failed to install shoed on %s; type to try again", r->host);
    }
    remotes_changed();
}

/* UNINSTALL's answer ('error' NULL: it's removed) */
static void
send_uninstalled(struct client *c, const char *host, const char *error)
{
    struct session_msg msg = {0};
    session_msg_begin(&msg, SESSION_MSG_UNINSTALLED);
    session_msg_str(&msg, host);
    session_msg_str(&msg, error);
    client_send(c, &msg, -1);
    session_msg_free(&msg);
}

static void
uninstaller_exited(struct reaper *reaper, pid_t pid, int status, void *data)
{
    struct remote *r = data;
    if (r->uninstaller != pid)
        return;

    r->uninstaller = 0;
    ssh_log_read(r);
    asks_withdraw(r, NULL);

    const bool ok = WIFEXITED(status) && WEXITSTATUS(status) == 0;
    if (ok)
        LOG_INFO("%s: footd removed", r->host);
    else
        LOG_WARN("%s: failed to remove footd", r->host);

    if (r->uninstalling != NULL) {
        send_uninstalled(r->uninstalling, r->host,
                         ok ? NULL : r->error != NULL ? r->error : "failed");
    }
    r->uninstalling = NULL;

    /* Windows opened there meanwhile: connected (footd is installed again, once asked) */
    if (remote_awaited(r))
        remote_connect(r);
    remotes_changed();
}

/* UNINSTALL: footd is removed there, its sessions end, and their windows here close */
static void
remote_uninstall(struct remote *r, struct client *c)
{
    if (r->uninstaller > 0) {
        send_uninstalled(c, r->host, "it's being removed already");
        return;
    }

    LOG_INFO("%s: removing footd", r->host);
    asks_withdraw(r, NULL);
    r->refused = false;

    tll_foreach(footd.remote_sessions, it) {
        struct remote_session *rs = it->item;
        if (rs->remote != r)
            continue;
        if (rs->client != NULL)
            send_failed(rs->client, rs->id, rs->token, "shoed was removed there");
        remote_session_free(rs);
    }

    /* Nothing goes on there any more; its ports here lead nowhere */
    timer_set(r->timer, 0);
    remote_forwards_close(r);
    session_mux_destroy(r->mux);
    r->mux = NULL;
    if (r->ssh > 0)
        kill(r->ssh, SIGTERM);
    if (r->installer > 0)
        kill(r->installer, SIGTERM);
    r->connected = r->checking = r->asking = false;
    free(r->install);
    r->install = NULL;
    free(r->error);
    r->error = NULL;

    const int null = open("/dev/null", O_RDWR | O_CLOEXEC);
    r->uninstaller = spawn_ssh(r, null, null, uninstall_command, &uninstaller_exited);
    if (null >= 0)
        close(null);

    if (r->uninstaller > 0)
        r->uninstalling = c;
    else
        send_uninstalled(c, r->host, "failed to run ssh");
    remotes_changed();
}

/* The remote command says footd isn't there, or is too old: "SYSTEM MACHINE OLD" (or "none") */
static void
install_mark(struct remote *r, const char *what)
{
    LOG_INFO("%s: footd: %s", r->host, what);

    const char *old = strrchr(what, ' ');
    free(r->install);
    r->install = old != NULL ? xstrndup(what, old - what) : xstrdup(what);
    r->outdated = old != NULL && strcmp(old + 1, "none") != 0;

    /* (Said after the connection was gone) */
    if (r->mux == NULL && r->installer == 0 && !r->asking)
        remote_install_needed(r);
}

static void
ssh_log_line(struct remote *r)
{
    char *line = r->ssh_line;
    line[r->ssh_line_len] = '\0';
    r->ssh_line_len = 0;

    if (line[0] == '\0')
        return;

    if (strncmp(line, INSTALL_MARK, strlen(INSTALL_MARK)) == 0) {
        install_mark(r, line + strlen(INSTALL_MARK));
        return;
    }

    LOG_WARN("%s: %s", r->host, line);
    free(r->error);
    r->error = xstrdup(line);
}

/*
 * ssh's errors, in the log; the last one is kept (e.g. why it couldn't
 * connect). Line by line: a line comes in as many parts as it was
 * written in, over the network.
 */
static void
ssh_log_read(struct remote *r)
{
    if (r->ssh_log < 0)
        return;

    char buf[1024];
    ssize_t n;
    while ((n = read(r->ssh_log, buf, sizeof(buf))) > 0 || (n < 0 && errno == EINTR)) {
        for (ssize_t i = 0; i < n; i++) {
            const bool end = buf[i] == '\r' || buf[i] == '\n';

            /* (One that's longer than this: in parts) */
            if (end || r->ssh_line_len == sizeof(r->ssh_line) - 1)
                ssh_log_line(r);
            if (!end)
                r->ssh_line[r->ssh_line_len++] = buf[i];
        }
    }

    if (n == 0 || errno != EAGAIN) {
        /* Its last line may have no end */
        ssh_log_line(r);
        fdm_del(footd.fdm, r->ssh_log);
        r->ssh_log = -1;
    }
}

static bool
fdm_ssh_log(struct fdm *fdm, int fd, int events, void *data)
{
    ssh_log_read(data);
    return true;
}

/*
 * ssh to the other machine, running 'command' with 'in' and 'out' (its
 * stderr is logged: ssh_log_read()). New hosts are trusted the first
 * time (their key is added to ~/.ssh/known_hosts), as ssh asks then;
 * not if their key has changed. 0: failed.
 */
/*
 * Logging in: ssh asks (e.g. for a password) with SSH_ASKPASS, which is
 * footd (footd-askpass.c): it asks here. What's been answered for that
 * machine before (for the same prompt) is the answer, unless the same
 * ssh asks again (then it was wrong); else foot (a window there) asks.
 * While it does, connecting isn't given up on (CONNECT_TIMEOUT).
 *
 * Only that ssh is answered: other programs of the user's can connect
 * here too, and aren't to be told a password. Who asks must run in the
 * ssh footd has run for that machine (runs_in_ssh()), and say its
 * token, which can't be guessed.
 */

/* A token for an ssh; 0: none (who asks with it isn't answered) */
static uint64_t
ssh_token(void)
{
    uint64_t token;
    if (getentropy(&token, sizeof(token)) < 0) {
        LOG_ERRNO("failed to get random bytes");
        return 0;
    }
    return token;
}

/* A process' parent; -1: unknown (e.g. it's gone) */
static pid_t
parent_of(pid_t pid)
{
#if defined(__APPLE__)
    struct proc_bsdinfo info;
    if (proc_pidinfo(pid, PROC_PIDTBSDINFO, 0, &info, sizeof(info)) != (int)sizeof(info))
        return -1;
    return (pid_t)info.pbi_ppid;
#else
    /* "PID (NAME) STATE PPID ...": the name may have spaces and parentheses */
    char path[32];
    snprintf(path, sizeof(path), "/proc/%d/stat", (int)pid);
    const int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return -1;

    char stat[512];
    const ssize_t n = read(fd, stat, sizeof(stat) - 1);
    close(fd);
    if (n <= 0)
        return -1;
    stat[n] = '\0';

    const char *name_end = strrchr(stat, ')');
    int parent;
    if (name_end == NULL || sscanf(name_end + 1, " %*c %d", &parent) != 1)
        return -1;
    return parent;
#endif
}

/*
 * Whether 'pid' is an ssh footd has run for 'r', or runs in one: its
 * helper does (footd --askpass: ssh's child; a jump host's ssh in
 * between, with ProxyJump)
 */
static bool
runs_in_ssh(const struct remote *r, pid_t pid)
{
    for (int depth = 0; pid > 1 && depth < 16; depth++) {
        if (pid == r->ssh || pid == r->installer || pid == r->uninstaller)
            return true;
        pid = parent_of(pid);
    }
    return false;
}

/* ssh's environment: for footd --askpass, with a token for that ssh (it's run anew) */
static char **
ssh_environment(struct remote *r)
{
    size_t count = 0;
    while (environ[count] != NULL)
        count++;

    char **env = xcalloc(count + 5, sizeof(env[0]));
    size_t n = 0;
    for (size_t i = 0; i < count; i++) {
        if (strncmp(environ[i], "SSH_ASKPASS", 11) != 0 &&
            strncmp(environ[i], "SHOED_ASKPASS", 13) != 0)
        {
            env[n++] = xstrdup(environ[i]);
        }
    }

    r->token = ssh_token();
    char *self = footd_own_path();
    if (self != NULL && footd.socket_path != NULL) {
        env[n++] = xasprintf("SSH_ASKPASS=%s", self);
        env[n++] = xstrdup("SSH_ASKPASS_REQUIRE=force");
        env[n++] = xasprintf("SHOED_ASKPASS=%s", footd.socket_path);
        env[n++] = xasprintf("SHOED_ASKPASS_TOKEN=%" PRIx64, r->token);
    }
    free(self);
    return env;
}

/* ASKPASS's answer ('ok' false: none) */
static void
send_answered(struct client *helper, bool ok, const char *answer)
{
    struct session_msg msg = {0};
    session_msg_begin(&msg, SESSION_MSG_ANSWERED);
    session_msg_u8(&msg, ok);
    session_msg_str(&msg, ok ? answer : NULL);
    client_send(helper, &msg, -1);

    /* (The password, in the message) */
    memset(msg.data, 0, msg.len);
    session_msg_free(&msg);
}

/* Connecting waits for the answers; then, it's given up on in time again */
static void
connect_timeout(struct remote *r)
{
    if (r->mux != NULL && r->checking && !r->connected)
        timer_set(r->timer, remote_asks(r) ? 0 : CONNECT_TIMEOUT);
}

static void
ask_free(struct ask *ask)
{
    tll_foreach(footd.asks, it) {
        if (it->item == ask) {
            tll_remove(footd.asks, it);
            break;
        }
    }
    free(ask->prompt);
    free(ask);
}

/*
 * Not to be answered any more: 'r''s ssh is gone (NULL: any), or a
 * client is ('gone': the asking footd --askpass, or the window's foot)
 */
static void
asks_withdraw(struct remote *r, struct client *gone)
{
    bool withdrawn = false;
    tll_foreach(footd.asks, it) {
        struct ask *ask = it->item;
        if (ask->remote != r && ask->helper != gone && ask->window != gone)
            continue;

        if (ask->helper != gone)
            send_answered(ask->helper, false, NULL);
        if (ask->window != gone) {
            struct session_msg msg = {0};
            session_msg_begin(&msg, SESSION_MSG_ASKED);
            session_msg_u64(&msg, ask->id);
            client_send(ask->window, &msg, -1);
            session_msg_free(&msg);
        }

        struct remote *remote = ask->remote;
        ask_free(ask);
        connect_timeout(remote);
        withdrawn = true;
    }
    if (withdrawn)
        remotes_changed();
}

/* foot, to ask: the one with a window there, else any (NULL: none) */
static struct client *
asking_window(const struct remote *r)
{
    tll_foreach(footd.remote_sessions, it) {
        const struct remote_session *rs = it->item;
        struct client *c = rs->client != NULL ? rs->client : rs->last_client;
        if (rs->remote == r && c != NULL && c->asks)
            return c;
    }
    tll_foreach(footd.clients, it) {
        if (it->item->asks)
            return it->item;
    }
    return NULL;
}

/* ASKPASS: ssh (that with 'token') asks, through footd --askpass ('helper') */
static void
handle_askpass(struct client *helper, uint64_t token, const char *prompt, bool confirm)
{
    struct remote *r = NULL;
    tll_foreach(footd.remotes, it) {
        if (token != 0 && it->item->token == token)
            r = it->item;
    }
    if (r != NULL && !runs_in_ssh(r, helper->pid)) {
        LOG_WARN("%s: asked by a program that isn't its ssh's (PID=%d): not answered",
                 r->host, helper->pid);
        r = NULL;
    }
    if (r == NULL) {
        send_answered(helper, false, NULL);
        return;
    }

    /* Answered before: once for each ssh (asked again, it was wrong; not a code that's good once) */
    bool again = false;
    tll_foreach(r->secrets, it) {
        struct secret *secret = &it->item;
        if (confirm || strcmp(secret->prompt, prompt) != 0)
            continue;

        if (secret->token != token) {
            LOG_INFO("%s: answered as before: %s", r->host, prompt);
            secret->token = token;
            send_answered(helper, true, secret->answer);
            return;
        }

        LOG_WARN("%s: asked again: %s", r->host, prompt);
        free(secret->prompt);
        session_erase(secret->answer);
        tll_remove(r->secrets, it);
        again = true;
    }

    struct client *window = asking_window(r);
    if (window == NULL) {
        LOG_WARN("%s: %s: no window to ask", r->host, prompt);
        send_answered(helper, false, NULL);
        return;
    }

    struct ask *ask = xmalloc(sizeof(*ask));
    *ask = (struct ask){
        .id = ++footd.next_id, .remote = r, .helper = helper, .window = window,
        .token = token, .prompt = xstrdup(prompt), .confirm = confirm,
    };
    tll_push_back(footd.asks, ask);
    LOG_INFO("%s: asking: %s", r->host, prompt);

    struct session_msg msg = {0};
    session_msg_begin(&msg, SESSION_MSG_ASK);
    session_msg_u64(&msg, ask->id);
    session_msg_str(&msg, r->host);
    session_msg_str(&msg, prompt);
    session_msg_u8(&msg, confirm);
    session_msg_u8(&msg, again);
    client_send(window, &msg, -1);
    session_msg_free(&msg);

    connect_timeout(r);
    remotes_changed();
}

/* ANSWER, from foot: to ssh; and kept (a secret), or else (refused) not tried again */
static void
handle_answer(struct client *window, uint64_t id, bool ok, const char *answer)
{
    struct ask *ask = NULL;
    tll_foreach(footd.asks, it) {
        if (it->item->id == id && it->item->window == window)
            ask = it->item;
    }
    if (ask == NULL)
        return;

    struct remote *r = ask->remote;
    send_answered(ask->helper, ok, answer);

    if (!ok) {
        LOG_INFO("%s: refused: %s", r->host, ask->prompt);
        r->refused = true;
    } else if (!ask->confirm && !session_prompt_is_one_time(ask->prompt)) {
        tll_foreach(r->secrets, it) {
            if (strcmp(it->item.prompt, ask->prompt) == 0) {
                free(it->item.prompt);
                session_erase(it->item.answer);
                tll_remove(r->secrets, it);
            }
        }
        tll_push_back(r->secrets, ((struct secret){
            .prompt = xstrdup(ask->prompt), .answer = xstrdup(answer != NULL ? answer : ""),
            .token = ask->token}));
    }

    ask_free(ask);
    connect_timeout(r);
    remotes_changed();
}

static pid_t
spawn_ssh(struct remote *r, int in, int out, const char *command, reaper_cb exited)
{
    if (in < 0 || out < 0)
        return 0;

    int log[2];
    if (pipe(log) < 0) {
        LOG_ERRNO("%s: failed to create a pipe", r->host);
        return 0;
    }
    fcntl(log[0], F_SETFD, FD_CLOEXEC);
    fcntl(log[1], F_SETFD, FD_CLOEXEC);

    /* $FOOTD_SSH: instead of ssh (e.g. tests) */
    const char *ssh = getenv("SHOED_SSH");
    if (ssh == NULL || ssh[0] == '\0')
        ssh = "ssh";

    char *const argv[] = {
        (char *)ssh, "-T", "-o", "ConnectTimeout=10",
        "-o", "StrictHostKeyChecking=accept-new", "--", r->host, (char *)command, NULL,
    };
    char **env = ssh_environment(r);

    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, in, STDIN_FILENO);
    posix_spawn_file_actions_adddup2(&actions, out, STDOUT_FILENO);
    posix_spawn_file_actions_adddup2(&actions, log[1], STDERR_FILENO);

    posix_spawnattr_t attr;
    posix_spawnattr_init(&attr);
    short flags = POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF;
#if defined(POSIX_SPAWN_CLOEXEC_DEFAULT)
    flags |= POSIX_SPAWN_CLOEXEC_DEFAULT;
#endif
    posix_spawnattr_setflags(&attr, flags);

    sigset_t mask;
    sigemptyset(&mask);
    posix_spawnattr_setsigmask(&attr, &mask);
    sigset_t defaults;
    sigfillset(&defaults);
    posix_spawnattr_setsigdefault(&attr, &defaults);

    pid_t pid;
    const int err = posix_spawnp(&pid, ssh, &actions, &attr, argv, env);

    session_strv_free(env);
    posix_spawnattr_destroy(&attr);
    posix_spawn_file_actions_destroy(&actions);
    close(log[1]);

    if (err != 0) {
        errno = err;
        LOG_ERRNO("%s: failed to run %s", r->host, ssh);
        close(log[0]);
        return 0;
    }

    reaper_add(footd.reaper, pid, exited, r);

    if (r->ssh_log >= 0)
        fdm_del(footd.fdm, r->ssh_log);
    r->ssh_log = log[0];
    r->ssh_line_len = 0;
    if (!set_nonblocking(log[0]) || !fdm_add(footd.fdm, log[0], EPOLLIN, &fdm_ssh_log, r)) {
        close(log[0]);
        r->ssh_log = -1;
    }
    return pid;
}

/* Connects (if it isn't), and attaches the windows that were disconnected */
static bool
remote_connect(struct remote *r)
{
    if (r->mux != NULL)
        return true;

    /* footd is being installed there (or the windows ask), or removed: later */
    if (r->asking || r->installer > 0 || r->uninstaller > 0)
        return true;

    LOG_INFO("%s: connecting", r->host);
    r->tried_at = now_ms();
    r->stuck = r->refused = false;
    free(r->error);
    r->error = NULL;
    free(r->install);
    r->install = NULL;
    if (r->timer < 0)
        r->timer = timer_new(&fdm_remote_timer, r);
    timer_set(r->timer, 0);

    int fds[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, fds) < 0) {
        LOG_ERRNO("%s: failed to create a socket", r->host);
        remote_retry(r);
        return false;
    }
    fcntl(fds[0], F_SETFD, FD_CLOEXEC);
    fcntl(fds[1], F_SETFD, FD_CLOEXEC);

    char *command = remote_command();
    r->ssh = spawn_ssh(r, fds[1], fds[1], command, &ssh_exited);
    free(command);
    close(fds[1]);
    if (r->ssh == 0) {
        close(fds[0]);
        remote_retry(r);
        return false;
    }

    r->mux = session_mux_new(footd.fdm, fds[0], fds[0], &remote_callbacks, r);
    if (r->mux == NULL) {
        remote_retry(r);
        return false;
    }

    /* (As a check: the other footd's WELCOME answers it) */
    r->checking = true;
    timer_set(r->timer, CONNECT_TIMEOUT);

    struct session_msg msg = {0};
    session_msg_begin(&msg, SESSION_MSG_HELLO);
    session_msg_u32(&msg, SESSION_PROTOCOL_VERSION);
    session_msg_i32(&msg, getpid());
    session_msg_u32(&msg, SESSION_CLIENT_ENDED | SESSION_CLIENT_COMMAND);
    remote_send(r, &msg);
    session_msg_free(&msg);

    tll_foreach(footd.remote_sessions, it) {
        struct remote_session *rs = it->item;
        if (rs->remote != r || rs->fd < 0 || r->mux == NULL)
            continue;

        const int fd = rs->fd;
        rs->fd = -1;
        fdm_del_no_close(footd.fdm, fd);

        /* (Created, if it couldn't be) */
        if (!rs->started && rs->create.len > 0)
            remote_send_with_window(rs, &rs->create, fd);
        else {
            attach_msg(&msg, rs);
            remote_send_with_window(rs, &msg, fd);
            session_msg_free(&msg);
        }
    }

    remotes_changed();
    return r->mux != NULL;
}

/*
 * The network changed (e.g. another Wi-Fi, or the Mac woke up): the
 * connections are checked, and those lost are tried again (macOS; a
 * notify(3) file descriptor). Watched once there are sessions on other
 * machines.
 */
#if defined(__APPLE__)
static bool
fdm_network_settled(struct fdm *fdm, int fd, int events, void *data)
{
    if (!timer_expired(fd))
        return true;

    LOG_INFO("the network changed");
    tll_foreach(footd.remotes, it) {
        struct remote *r = it->item;
        r->tries = 0;
        if (r->mux != NULL)
            remote_check(r);
        else if (remote_awaited(r))
            remote_reconnect(r);
    }
    return true;
}

static bool
fdm_network(struct fdm *fdm, int fd, int events, void *data)
{
    int token;
    while (read(fd, &token, sizeof(token)) == sizeof(token))
        ;
    timer_set(footd.network_timer, NETWORK_SETTLE);
    return true;
}
#endif

static void
network_watch(void)
{
#if defined(__APPLE__)
    if (footd.network_fd >= 0)
        return;

    int fd = -1;
    if (notify_register_file_descriptor(kNotifySCNetworkChange, &fd, 0,
                                        &footd.network_token) != NOTIFY_STATUS_OK)
    {
        LOG_WARN("failed to watch the network");
        return;
    }
    if (!set_nonblocking(fd) ||
        (footd.network_timer = timer_new(&fdm_network_settled, NULL)) < 0 ||
        !fdm_add(footd.fdm, fd, EPOLLIN, &fdm_network, NULL))
    {
        LOG_WARN("failed to watch the network");
        notify_cancel(footd.network_token);
        return;
    }
    footd.network_fd = fd;
#endif
}

static void
network_unwatch(void)
{
#if defined(__APPLE__)
    if (footd.network_fd >= 0) {
        fdm_del_no_close(footd.fdm, footd.network_fd);
        notify_cancel(footd.network_token);
        footd.network_fd = -1;
    }
#endif
    if (footd.network_timer >= 0)
        fdm_del(footd.fdm, footd.network_timer);
    footd.network_timer = -1;
}

static struct remote *
remote_get(const char *host)
{
    tll_foreach(footd.remotes, it) {
        if (strcmp(it->item->host, host) == 0)
            return it->item;
    }

    network_watch();

    struct remote *r = xmalloc(sizeof(*r));
    *r = (struct remote){.host = xstrdup(host), .ssh_log = -1, .timer = -1, .idle_timer = -1};
    tll_push_back(footd.remotes, r);
    return r;
}

/* At exit: its connection is closed; its ssh is returned, to hang up (remotes_hang_up()) */
static pid_t
remote_free(struct remote *r)
{
    remote_forwards_close(r);
    commands_cancel(NULL, r, NULL);
    session_mux_destroy(r->mux);
    const pid_t ssh = r->ssh;
    if (ssh > 0)
        reaper_del(footd.reaper, ssh);
    /* (Installing or removing footd there goes on) */
    if (r->installer > 0)
        reaper_del(footd.reaper, r->installer);
    if (r->uninstaller > 0)
        reaper_del(footd.reaper, r->uninstaller);
    if (r->ssh_log >= 0)
        fdm_del(footd.fdm, r->ssh_log);
    if (r->timer >= 0)
        fdm_del(footd.fdm, r->timer);
    if (r->idle_timer >= 0)
        fdm_del(footd.fdm, r->idle_timer);
    tll_foreach(r->secrets, it) {
        free(it->item.prompt);
        session_erase(it->item.answer);
        tll_remove(r->secrets, it);
    }
    free(r->install);
    free(r->error);
    free(r->host);
    free(r);
    return ssh;
}

/*
 * At exit: the connections to the other machines are closed. ssh
 * passes on what it hasn't yet (a window's KILL, just before), and
 * exits once the other footd's bridge has had it, and our EOF. It's
 * waited for, a while; then ended (a SIGTERM right away lost the KILL).
 */
static void
remotes_hang_up(void)
{
    tll(pid_t) ssh = tll_init();
    tll_foreach(footd.remotes, it) {
        const pid_t pid = remote_free(it->item);
        if (pid > 0)
            tll_push_back(ssh, pid);
        tll_remove(footd.remotes, it);
    }

    const int64_t until = now_ms() + HANG_UP;
    while (tll_length(ssh) > 0) {
        tll_foreach(ssh, it) {
            /* (Exited, or not ours any more) */
            const pid_t pid = waitpid(it->item, NULL, WNOHANG);
            if (pid > 0 || (pid < 0 && errno != EINTR))
                tll_remove(ssh, it);
        }

        if (tll_length(ssh) > 0 && now_ms() >= until) {
            tll_foreach(ssh, it) {
                kill(it->item, SIGTERM);
                tll_remove(ssh, it);
            }
        }

        if (tll_length(ssh) > 0)
            nanosleep(&(struct timespec){.tv_nsec = 10 * 1000 * 1000}, NULL);
    }
}

/*
 * A window wants 'rs': it's attached there, with its socket 'fd' (or
 * it's created there: its CREATE is kept, until it's started)
 */
static void
remote_attach_window(struct remote_session *rs, struct client *c, uint64_t token,
                     const struct session_size *size, int fd)
{
    /* Another window here had it: it's no longer attached (its terminal ends) */
    if (rs->client != NULL && (rs->client != c || rs->token != token)) {
        struct session_msg detached = {0};
        session_msg_begin(&detached, SESSION_MSG_DETACHED);
        session_msg_u64(&detached, rs->id);
        session_msg_u64(&detached, rs->token);
        client_send(rs->client, &detached, -1);
        session_msg_free(&detached);
    }
    remote_session_close_window(rs);

    rs->client = rs->last_client = c;
    rs->token = rs->last_token = token;
    rs->size = *size;
    rs->detached = false;

    if (!remote_connect(rs->remote)) {
        send_failed(c, rs->id, token, "failed to connect");
        close(fd);
        remote_session_free(rs);
        return;
    }

    if (!rs->started && rs->create.len > 0)
        remote_send_with_window(rs, &rs->create, fd);
    else {
        struct session_msg attach = {0};
        attach_msg(&attach, rs);
        remote_send_with_window(rs, &attach, fd);
        session_msg_free(&attach);
    }
}

/* Ends what's left of it, as it would end there: those no window here has (KILL 0) */
static void
remote_kill(struct remote_session *rs, uint64_t token)
{
    /* Never created there (it couldn't connect): nothing to end */
    if (!rs->started && rs->remote->mux == NULL)
        return;

    struct session_msg msg = {0};
    session_msg_begin(&msg, SESSION_MSG_KILL);
    session_msg_u64(&msg, rs->id);
    session_msg_u64(&msg, token);
    if (remote_connect(rs->remote))
        remote_send(rs->remote, &msg);
    session_msg_free(&msg);
}

/*
 * foot @, from the sessions' programs
 */

/* To who asked: a client here, or the other machine's footd */
static void
command_answer(const struct command *cmd, bool last, int status, const void *output,
               size_t len, const char *error)
{
    struct session_msg msg = {0};
    session_msg_begin(&msg, SESSION_MSG_COMMANDED);
    session_msg_u64(&msg, cmd->from_id);
    session_msg_u8(&msg, last);
    session_msg_i32(&msg, status);
    session_msg_blob(&msg, output, len);
    session_msg_str(&msg, error);
    if (cmd->from != NULL)
        client_send(cmd->from, &msg, -1);
    else if (cmd->remote != NULL)
        remote_send(cmd->remote, &msg);
    session_msg_free(&msg);
}

/*
 * COMMAND: 'r' is after its number. For a session of who asks only: a
 * client here, for those here ('remote' NULL); another machine's footd,
 * for those there.
 */
static bool
command_pass_on(struct client *from, struct remote *remote, uint64_t from_id,
                struct session_reader *r)
{
    struct session_reader rest = *r;
    const uint64_t session = session_read_u64(r);
    if (!r->ok)
        return false;

    struct command cmd = {.from = from, .remote = remote, .from_id = from_id};
    const char *error = NULL;

    if (remote != NULL) {
        const struct remote_session *rs = remote_session_find(session);
        if (rs == NULL || rs->remote != remote)
            error = "not in a terminal of Shoe's";
        else
            cmd.to = rs->client;
    } else {
        const struct session *s = session_find(session);
        if (s == NULL)
            error = "not in a terminal of Shoe's";
        else
            cmd.to = s->attachment != NULL ? s->attachment->client : NULL;
    }

    if (error == NULL && cmd.to == NULL)
        error = "no window of Shoe's shows this terminal now";
    else if (error == NULL && !cmd.to->commands)
        error = "the Shoe that shows this terminal is an older one: it's not to be asked";

    if (error != NULL) {
        command_answer(&cmd, true, EXIT_FAILURE, NULL, 0, error);
        return true;
    }

    cmd.id = ++footd.next_command;
    tll_push_back(footd.commands, cmd);

    struct session_msg msg = {0};
    session_msg_begin(&msg, SESSION_MSG_COMMAND);
    session_msg_u64(&msg, cmd.id);
    session_msg_raw(&msg, rest.p, rest.end - rest.p);
    client_send(cmd.to, &msg, -1);
    session_msg_free(&msg);
    return true;
}

/* COMMANDED, from who it was passed on to */
static bool
command_answered(struct client *c, struct session_reader *r)
{
    const uint64_t id = session_read_u64(r);
    const bool last = session_read_u8(r);
    const int status = session_read_i32(r);
    size_t len;
    const void *output = session_read_blob(r, &len);
    char *error = session_read_str(r);
    if (!r->ok) {
        free(error);
        return false;
    }

    tll_foreach(footd.commands, it) {
        if (it->item.id == id && it->item.to == c) {
            command_answer(&it->item, last, status, output, len, error);
            if (last)
                tll_remove(footd.commands, it);
            break;
        }
    }
    free(error);
    return true;
}

/* Who asked is gone (or says so: 'id', its number): who was asked needn't answer */
static void
commands_cancel(const struct client *from, const struct remote *remote, const uint64_t *id)
{
    tll_foreach(footd.commands, it) {
        const struct command *cmd = &it->item;
        if (cmd->from != from || cmd->remote != remote || (id != NULL && cmd->from_id != *id))
            continue;

        struct session_msg msg = {0};
        session_msg_begin(&msg, SESSION_MSG_CANCEL);
        session_msg_u64(&msg, cmd->id);
        client_send(cmd->to, &msg, -1);
        session_msg_free(&msg);
        tll_remove(footd.commands, it);
    }
}

/* Who was asked is gone: it won't answer */
static void
commands_unanswered(const struct client *to)
{
    tll_foreach(footd.commands, it) {
        if (it->item.to == to) {
            command_answer(&it->item, true, EXIT_FAILURE, NULL, 0,
                           "Shoe is gone (or the connection to it)");
            tll_remove(footd.commands, it);
        }
    }
}

/*
 * Messages
 */

/*
 * Kept for the next footd: the sessions on other machines
 *
 * They run on when this footd is gone (the Mac restarts, or footd is
 * replaced). Which ones there are, and the windows' layout, is in a
 * file next to the socket: the next footd lists them, and foot's
 * windows attach to them as to any (one that has ended meanwhile isn't
 * there any more: FAILED, and it's forgotten).
 */

#define KEPT_VERSION 1

/* The layout changes with each of a window's moves: written once they've settled */
#define KEPT_DELAY 300

static char *
kept_path(void)
{
    return footd.socket_path != NULL ? xasprintf("%s.kept", footd.socket_path) : NULL;
}

/*
 * Sessions that were created there (not those that are about to be),
 * and the ones here that aren't running any more ("the sessions here",
 * below): the layout is theirs too
 */
static bool
kept_any(void)
{
    tll_foreach(footd.remote_sessions, it) {
        if (it->item->started)
            return true;
    }
    return tll_length(footd.dormant) > 0;
}

/* All of it, or the file of before */
static bool
write_whole(const char *path, const uint8_t *data, size_t len)
{
    char *tmp = xasprintf("%s.new", path);
    const int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    bool ok = fd >= 0;
    for (size_t done = 0; ok && done < len;) {
        const ssize_t n = write(fd, data + done, len - done);
        if (n < 0 && errno == EINTR)
            continue;
        ok = n > 0;
        done += ok ? (size_t)n : 0;
    }
    if (fd >= 0)
        ok = close(fd) == 0 && ok;
    if (!ok || rename(tmp, path) < 0) {
        LOG_ERRNO("%s: failed to write", path);
        unlink(tmp);
        ok = false;
    }
    free(tmp);
    return ok;
}

/* A file's first 'max' bytes (to free); NULL: there's none, or it's empty */
static uint8_t *
read_file(const char *path, size_t max, size_t *len)
{
    const int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return NULL;

    struct stat st;
    uint8_t *data = NULL;
    *len = 0;
    if (fstat(fd, &st) == 0 && st.st_size > 0) {
        const size_t size = (uintmax_t)st.st_size < max ? (size_t)st.st_size : max;
        data = xmalloc(size);
        while (*len < size) {
            const ssize_t n = read(fd, data + *len, size - *len);
            if (n < 0 && errno == EINTR)
                continue;
            if (n <= 0)
                break;
            *len += n;
        }
    }
    close(fd);
    return data;
}

static void
kept_write(void)
{
    footd.kept_dirty = false;
    timer_set(footd.kept_timer, 0);

    char *path = kept_path();
    if (path == NULL)
        return;

    if (!kept_any()) {
        unlink(path);
        free(path);
        return;
    }

    uint32_t count = 0;
    tll_foreach(footd.remote_sessions, it)
        count += it->item->started;

    /* A message's payload (without its header) */
    struct session_msg msg = {0};
    session_msg_begin(&msg, SESSION_MSG_SESSIONS);
    const size_t header = msg.len;
    session_msg_u32(&msg, KEPT_VERSION);
    session_msg_u32(&msg, count);
    tll_foreach(footd.remote_sessions, it) {
        if (!it->item->started)
            continue;
        session_msg_u64(&msg, it->item->id);
        session_msg_str(&msg, it->item->remote->host);
    }
    session_msg_blob(&msg, footd.layout, footd.layout_len);

    write_whole(path, msg.data + header, msg.len - header);
    session_msg_free(&msg);
    free(path);
}

static bool
fdm_kept_timer(struct fdm *fdm, int fd, int events, void *data)
{
    if (timer_expired(fd) && footd.kept_dirty)
        kept_write();
    return true;
}

static void
kept_changed(void)
{
    if (footd.leaving)
        return;

    footd.kept_dirty = true;
    if (footd.kept_timer < 0)
        footd.kept_timer = timer_new(&fdm_kept_timer, NULL);
    if (footd.kept_timer >= 0)
        timer_set(footd.kept_timer, KEPT_DELAY);
    else
        kept_write();
}

/* When footd starts: what the one before kept */
static void
kept_read(void)
{
    char *path = kept_path();
    size_t len = 0;
    uint8_t *data = path != NULL ? read_file(path, SESSION_MAX_PAYLOAD, &len) : NULL;
    free(path);
    if (data == NULL)
        return;

    struct session_reader r = {.p = data, .end = data + len, .ok = true};
    if (session_read_u32(&r) != KEPT_VERSION || !r.ok) {
        LOG_WARN("the sessions on other machines, of before: not read");
        free(data);
        return;
    }

    const uint32_t count = session_read_u32(&r);
    for (uint32_t i = 0; i < count && r.ok; i++) {
        const uint64_t id = session_read_u64(&r);
        char *host = session_read_str(&r);

        if (r.ok && id != 0 && host != NULL && host[0] != '\0' && host[0] != '-' &&
            session_find(id) == NULL && remote_session_find(id) == NULL)
        {
            struct remote_session *rs = xmalloc(sizeof(*rs));
            *rs = (struct remote_session){
                .id = id, .remote = remote_get(host), .fd = -1, .started = true};
            tll_push_back(footd.remote_sessions, rs);
            LOG_INFO("session %016llx: on %s, from before", (unsigned long long)id, host);
        }
        free(host);
    }

    size_t layout_len;
    const void *layout = session_read_blob(&r, &layout_len);
    if (r.ok && layout_len > 0 && footd.layout == NULL && kept_any()) {
        footd.layout = xmemdup(layout, layout_len);
        footd.layout_len = layout_len;
    }
    if (!r.ok)
        LOG_WARN("the sessions on other machines, of before: not all read");
    free(data);
}

/*
 * Kept for the next footd: the sessions here
 *
 * When footd is told to quit (SIGTERM: the user logs out, the Mac
 * restarts), what runs in its sessions ends. What they showed doesn't
 * have to be gone with it: each session's state (its snapshot, with
 * the scrollback) and its shell's directory are written to a folder
 * next to the socket, for the user only. The next footd lists them as
 * sessions that aren't running any more (SESSIONS: attached is 2),
 * with the windows' layout of before. foot opens its windows for them,
 * and creates each one again (CREATE, with its ID): a new shell in that
 * directory, below what was there.
 *
 * Not kept: one whose window is on another machine (it's that
 * machine's footd that lists it, and it would find it gone), and
 * nothing when footd ends otherwise (a crash, the power): then, it's
 * as before.
 */

#define STATE_VERSION 1

/* One that nobody opened again is forgotten (and its file removed) */
#define STATE_DAYS 30

/* What's read of a file to list it, and all of it at most */
#define STATE_HEAD (64 * 1024)
#define STATE_MAX ((size_t)1 << 30)

static char *
state_folder(void)
{
    return footd.socket_path != NULL ? xasprintf("%s.state", footd.socket_path) : NULL;
}

static char *
state_path(uint64_t id)
{
    return xasprintf("%s.state/%016llx", footd.socket_path, (unsigned long long)id);
}

static struct dormant *
dormant_find(uint64_t id)
{
    tll_foreach(footd.dormant, it) {
        if (it->item->id == id)
            return it->item;
    }
    return NULL;
}

/* It's running again, or not wanted any more */
static void
dormant_forget(struct dormant *d)
{
    char *path = state_path(d->id);
    unlink(path);
    free(path);

    tll_foreach(footd.dormant, it) {
        if (it->item == d) {
            tll_remove(footd.dormant, it);
            break;
        }
    }
    free(d->cwd);
    free(d->title);
    free(d);

    if (tll_length(footd.dormant) == 0) {
        char *folder = state_folder();
        rmdir(folder);
        free(folder);
    }
    kept_changed();
}

/* The directory a process is in */
static bool
pid_cwd(pid_t pid, char cwd[static PATH_MAX])
{
    if (pid <= 0)
        return false;

#if defined(__APPLE__)
    struct proc_vnodepathinfo info;
    if (proc_pidinfo(pid, PROC_PIDVNODEPATHINFO, 0, &info, sizeof(info)) != sizeof(info))
        return false;
    strlcpy(cwd, info.pvi_cdir.vip_path, PATH_MAX);
#else
    char link[64];
    snprintf(link, sizeof(link), "/proc/%d/cwd", (int)pid);
    const ssize_t len = readlink(link, cwd, PATH_MAX - 1);
    if (len <= 0)
        return false;
    cwd[len] = '\0';
#endif
    return cwd[0] == '/';
}

/* footd quits: what its sessions show, for the next one */
static void
state_save(void)
{
    char *folder = state_folder();
    if (folder == NULL)
        return;

    tll_foreach(footd.sessions, it) {
        struct session *s = it->item;
        if (s->killed || s->exited || s->term == NULL || s->window_there ||
            dormant_find(s->id) != NULL)
        {
            continue;
        }

        if (mkdir(folder, 0700) < 0 && errno != EEXIST) {
            LOG_ERRNO("%s: failed to create", folder);
            break;
        }

        /* Its shell's directory; else, what a program said it was in (OSC 7) */
        char cwd[PATH_MAX];
        if (!pid_cwd(s->pid, cwd))
            snprintf(cwd, sizeof(cwd), "%s", s->term->cwd != NULL ? s->term->cwd : "");

        size_t len;
        char *snapshot = snapshot_create(s->term, &len);

        /* A message's payload (without its header) */
        struct session_msg msg = {0};
        session_msg_begin(&msg, SESSION_MSG_SESSIONS);
        const size_t header = msg.len;
        session_msg_u32(&msg, STATE_VERSION);
        session_msg_u64(&msg, s->id);
        session_msg_size(&msg, &s->size);
        session_msg_str(&msg, cwd);
        session_msg_str(&msg, s->term->window_title);
        session_msg_blob(&msg, snapshot, len);
        free(snapshot);

        char *path = state_path(s->id);
        if (write_whole(path, msg.data + header, msg.len - header)) {
            struct dormant *d = xmalloc(sizeof(*d));
            *d = (struct dormant){
                .id = s->id,
                .cwd = xstrdup(cwd),
                .title = xstrdup(s->term->window_title != NULL ? s->term->window_title : ""),
            };
            tll_push_back(footd.dormant, d);
            footd.kept_dirty = true;
            LOG_INFO("session %016llx: kept for the next footd", (unsigned long long)s->id);
        }
        free(path);
        session_msg_free(&msg);
    }
    free(folder);
}

/* What a file says: false if it isn't one of ours (or more than 'data' has, for the state) */
static bool
state_parse(const uint8_t *data, size_t len, uint64_t *id, struct session_size *size,
            char **cwd, char **title, const void **state, size_t *state_len)
{
    struct session_reader r = {.p = data, .end = data + len, .ok = true};
    if (session_read_u32(&r) != STATE_VERSION || !r.ok)
        return false;

    *id = session_read_u64(&r);
    *size = session_read_size(&r);
    *cwd = session_read_str(&r);
    *title = session_read_str(&r);
    if (!r.ok || *id == 0) {
        free(*cwd);
        free(*title);
        return false;
    }

    if (state != NULL) {
        *state = session_read_blob(&r, state_len);
        if (!r.ok) {
            free(*cwd);
            free(*title);
            return false;
        }
    }
    return true;
}

/* When footd starts: the sessions the one before kept */
static void
state_read(void)
{
    char *folder = state_folder();
    DIR *dir = folder != NULL ? opendir(folder) : NULL;
    if (dir == NULL) {
        free(folder);
        return;
    }

    const time_t now = time(NULL);
    const struct dirent *entry;
    while ((entry = readdir(dir)) != NULL) {
        if (entry->d_name[0] == '.')
            continue;

        char *path = xasprintf("%s/%s", folder, entry->d_name);
        struct stat st;
        size_t len = 0;
        uint8_t *data = NULL;
        if (stat(path, &st) == 0 && S_ISREG(st.st_mode) &&
            now - st.st_mtime < (time_t)STATE_DAYS * 24 * 60 * 60)
        {
            data = read_file(path, STATE_HEAD, &len);
        }

        uint64_t id;
        struct session_size size;
        char *cwd = NULL, *title = NULL;
        char name[17];
        const bool parsed = data != NULL &&
            state_parse(data, len, &id, &size, &cwd, &title, NULL, NULL);
        if (parsed &&
            snprintf(name, sizeof(name), "%016llx", (unsigned long long)id) == 16 &&
            strcmp(name, entry->d_name) == 0 && dormant_find(id) == NULL)
        {
            struct dormant *d = xmalloc(sizeof(*d));
            *d = (struct dormant){.id = id, .cwd = cwd, .title = title};
            tll_push_back(footd.dormant, d);
            LOG_INFO("session %016llx: kept, from before", (unsigned long long)id);
        } else {
            /* Old, or not one (a half-written one too) */
            free(cwd);
            free(title);
            unlink(path);
        }
        free(data);
        free(path);
    }
    closedir(dir);

    if (tll_length(footd.dormant) == 0)
        rmdir(folder);
    free(folder);
}

/*
 * A session that was kept is created again: its new terminal starts
 * with what the old one showed. What ran there is gone, and so is what
 * it had set (modes, the alternate screen, colors): the shell that
 * starts has a terminal as new, below a line that says so.
 */
static void
state_restore(struct session *s, const void *state, size_t len)
{
    static const char restored[] =
        "\033[!p\033]104\033\\\033]110\033\\\033]111\033\\\033]112\033\\\033[0m"
        "\r\n\033[2m[Restored: what ran here has ended]\033[22m\r\n";

    headless_term_feed(s->term, state, len);
    headless_term_feed(s->term, restored, sizeof(restored) - 1);

    /* (What worked, or waited for the user: not any more) */
    status_exited(s->term);
}

static bool
handle_create(struct client *c, struct session_reader *r)
{
    uint64_t id = session_read_u64(r);
    uint64_t token = session_read_u64(r);
    struct session_size size = session_read_size(r);
    char *cwd = session_read_str(r);
    char *conf_path = session_read_str(r);
    char *term_env = session_read_str(r);
    char *shell = session_read_str(r);
    bool login_shell = session_read_u8(r);
    uint32_t scrollback = session_read_u32(r);
    char **argv = session_read_strv(r);
    char **envp = session_read_strv(r);
    char *host = session_read_more(r) ? session_read_str(r) : NULL;
    char *there_cwd = session_read_more(r) ? session_read_str(r) : NULL;
    int fd = session_conn_take_fd(&c->conn);

    bool ok = r->ok && fd >= 0;
    if (!ok)
        LOG_ERR("client (PID=%d): malformed CREATE", c->pid);
    else if (session_find(id) != NULL || remote_session_find(id) != NULL)
        send_failed(c, id, token, "already exists");
    else if (host != NULL && host[0] != '\0') {
        /*
         * On another machine: there, it's created as here (but for the
         * host). What's this machine's isn't sent: the directory, the
         * configuration file, the shell and the environment are that
         * machine's there (its bridge's, footd-bridge.c), and this
         * environment may have what's for nobody else (tokens, keys).
         * Unless a directory there is asked for (foot @ launch, from a
         * program there).
         */
        struct session_msg msg = {0};
        session_msg_begin(&msg, SESSION_MSG_CREATE);
        session_msg_u64(&msg, id);
        session_msg_u64(&msg, token);
        session_msg_size(&msg, &size);
        session_msg_str(&msg, there_cwd);
        session_msg_str(&msg, NULL);
        session_msg_str(&msg, term_env);
        session_msg_str(&msg, NULL);
        session_msg_u8(&msg, login_shell);
        session_msg_u32(&msg, scrollback);
        session_msg_strv(&msg, (const char *const *)argv);
        session_msg_strv(&msg, NULL);

        struct remote_session *rs = xmalloc(sizeof(*rs));
        *rs = (struct remote_session){
            .id = id, .remote = remote_get(host), .fd = -1, .create = msg};
        tll_push_back(footd.remote_sessions, rs);
        LOG_INFO("session %016llx: on %s", (unsigned long long)id, host);
        remotes_changed();

        remote_attach_window(rs, c, token, &size, fd);
        fd = -1;
    } else {
        /* One that was kept (see "the sessions here"): in the size its state is of, first */
        struct dormant *kept = dormant_find(id);
        uint8_t *file = NULL;
        const void *state = NULL;
        size_t state_len = 0;
        struct session_size first = size;
        if (kept != NULL) {
            char *path = state_path(id);
            size_t len = 0;
            file = read_file(path, STATE_MAX, &len);
            free(path);

            uint64_t kept_id;
            struct session_size kept_size;
            char *kept_cwd, *kept_title;
            if (file != NULL && state_parse(file, len, &kept_id, &kept_size, &kept_cwd,
                                            &kept_title, &state, &state_len))
            {
                if (kept_size.cols > 0 && kept_size.rows > 0)
                    first = kept_size;
                free(kept_cwd);
                free(kept_title);
            } else
                state = NULL;
        }

        const char *error = NULL;
        struct session *s = session_create(
            id, cwd, conf_path, term_env, shell, login_shell, scrollback,
            argv, envp, &first, &error);

        if (s != NULL && state != NULL)
            state_restore(s, state, state_len);
        if (s != NULL && kept != NULL)
            dormant_forget(kept);
        free(file);

        if (s == NULL)
            send_failed(c, id, token, error);
        else if (attach(s, c, token, fd, &size)) {
            send_started(c, s, token);
            fd = -1;
        } else {
            /* Nobody would ever see it */
            fd = -1;
            send_failed(c, id, token, "failed to attach");
            session_kill(s);
        }
    }

    if (fd >= 0)
        close(fd);

    free(cwd);
    free(conf_path);
    free(term_env);
    free(shell);
    free(host);
    free(there_cwd);
    session_strv_free(argv);
    session_strv_free(envp);
    return ok;
}

static bool
handle_attach(struct client *c, struct session_reader *r)
{
    uint64_t id = session_read_u64(r);
    uint64_t token = session_read_u64(r);
    struct session_size size = session_read_size(r);
    int fd = session_conn_take_fd(&c->conn);

    if (!r->ok || fd < 0) {
        LOG_ERR("client (PID=%d): malformed ATTACH", c->pid);
        if (fd >= 0)
            close(fd);
        return false;
    }

    struct session *s = session_find(id);
    struct remote_session *rs = s == NULL ? remote_session_find(id) : NULL;
    if (rs != NULL) {
        remote_attach_window(rs, c, token, &size, fd);
        return true;
    }

    if (s == NULL || s->killed) {
        /* It ended meanwhile: closing the socket ends the window's terminal */
        send_failed(c, id, token, "no such session");
        close(fd);
        return true;
    }

    if (attach(s, c, token, fd, &size)) {
        LOG_INFO("session %016llx: attached", (unsigned long long)id);
        send_started(c, s, token);
    } else
        send_failed(c, id, token, "failed to attach");
    return true;
}

/* Only the window that's attached */
static struct session *
attached_session(struct client *c, uint64_t id, uint64_t token)
{
    struct session *s = session_find(id);
    if (s == NULL || s->attachment == NULL ||
        s->attachment->client != c || s->attachment->token != token)
    {
        return NULL;
    }
    return s;
}

static void
handle_list(struct client *c)
{
    struct session_msg msg = {0};
    session_msg_begin(&msg, SESSION_MSG_SESSIONS);

    uint32_t count = tll_length(footd.remote_sessions) + tll_length(footd.dormant);
    tll_foreach(footd.sessions, it) {
        if (!it->item->killed)
            count++;
    }
    session_msg_u32(&msg, count);

    tll_foreach(footd.sessions, it) {
        const struct session *s = it->item;
        if (s->killed)
            continue;

        session_msg_u64(&msg, s->id);
        session_msg_u8(&msg, s->attachment != NULL);
        session_msg_i32(&msg, s->pid);
        session_msg_str(&msg, s->term != NULL ? s->term->window_title : NULL);
        session_msg_str(&msg, s->term != NULL ? s->term->cwd : NULL);
    }

    /* On other machines: their title, directory and PID are theirs */
    tll_foreach(footd.remote_sessions, it) {
        const struct remote_session *rs = it->item;
        session_msg_u64(&msg, rs->id);
        session_msg_u8(&msg, rs->client != NULL);
        session_msg_i32(&msg, 0);
        session_msg_str(&msg, NULL);
        session_msg_str(&msg, NULL);
    }

    /* Kept by the footd before: not running (attached: 2), until created again */
    tll_foreach(footd.dormant, it) {
        const struct dormant *d = it->item;
        session_msg_u64(&msg, d->id);
        session_msg_u8(&msg, 2);
        session_msg_i32(&msg, 0);
        session_msg_str(&msg, d->title);
        session_msg_str(&msg, d->cwd);
    }

    session_msg_blob(&msg, footd.layout, footd.layout_len);
    client_send(c, &msg, -1);
    session_msg_free(&msg);
}

/* Returns false if the client must go */
static bool
handle_message(struct client *c, uint32_t type, struct session_reader *r)
{
    if (!c->greeted && type != SESSION_MSG_HELLO) {
        LOG_ERR("client (PID=%d): no HELLO", c->pid);
        return false;
    }

    switch (type) {
    case SESSION_MSG_HELLO: {
        uint32_t version = session_read_u32(r);
        session_read_i32(r);
        const uint32_t features = session_read_more(r) ? session_read_u32(r) : 0;
        c->asks = features & SESSION_CLIENT_ASK;
        c->ends = features & SESSION_CLIENT_ENDED;
        c->commands = features & SESSION_CLIENT_COMMAND;
        if (!r->ok || version != SESSION_PROTOCOL_VERSION) {
            LOG_ERR("client (PID=%d): protocol version %u (expected %d)",
                    c->pid, version, SESSION_PROTOCOL_VERSION);
            return false;
        }

        c->greeted = true;

        struct session_msg msg = {0};
        session_msg_begin(&msg, SESSION_MSG_WELCOME);
        session_msg_u32(&msg, SESSION_PROTOCOL_VERSION);
        session_msg_i32(&msg, getpid());
        session_msg_u32(&msg, SESSION_FEATURE_REMOTE | SESSION_FEATURE_UNINSTALL |
                              SESSION_FEATURE_WATCH | SESSION_FEATURE_PORTS |
                              SESSION_FEATURE_ENDED | SESSION_FEATURE_COMMAND |
                              SESSION_FEATURE_UPLOAD);
        client_send(c, &msg, -1);
        session_msg_free(&msg);
        return true;
    }

    case SESSION_MSG_COMMAND: {
        const uint64_t id = session_read_u64(r);
        return r->ok && command_pass_on(c, NULL, id, r);
    }

    case SESSION_MSG_COMMANDED:
        return command_answered(c, r);

    case SESSION_MSG_CANCEL: {
        const uint64_t id = session_read_u64(r);
        if (r->ok)
            commands_cancel(c, NULL, &id);
        return r->ok;
    }

    case SESSION_MSG_CREATE:
        return handle_create(c, r);

    case SESSION_MSG_ATTACH:
        return handle_attach(c, r);

    case SESSION_MSG_RESIZE: {
        uint64_t id = session_read_u64(r);
        uint64_t token = session_read_u64(r);
        struct session_size size = session_read_size(r);
        if (!r->ok)
            return false;

        struct session *s = attached_session(c, id, token);
        if (s != NULL)
            resize(s, &size);

        struct remote_session *rs = s == NULL ? remote_session_find(id) : NULL;
        if (rs != NULL && rs->client == c && rs->token == token) {
            rs->size = size;
            struct session_msg msg = {0};
            session_msg_begin(&msg, SESSION_MSG_RESIZE);
            session_msg_u64(&msg, id);
            session_msg_u64(&msg, token);
            session_msg_size(&msg, &size);
            remote_send(rs->remote, &msg);
            session_msg_free(&msg);
        }
        return true;
    }

    case SESSION_MSG_UPLOAD:
        return handle_upload(c, r);

    case SESSION_MSG_SEEN: {
        uint64_t id = session_read_u64(r);
        uint64_t token = session_read_u64(r);
        if (!r->ok)
            return false;

        struct session *s = attached_session(c, id, token);
        if (s != NULL && s->term != NULL)
            status_seen(s->term);

        struct remote_session *rs = s == NULL ? remote_session_find(id) : NULL;
        if (rs != NULL && rs->client == c && rs->token == token) {
            struct session_msg msg = {0};
            session_msg_begin(&msg, SESSION_MSG_SEEN);
            session_msg_u64(&msg, id);
            session_msg_u64(&msg, token);
            remote_send(rs->remote, &msg);
            session_msg_free(&msg);
        }
        return true;
    }

    case SESSION_MSG_STATUS: {
        uint64_t id = session_read_u64(r);
        uint64_t token = session_read_u64(r);
        char *report = session_read_str(r);
        if (!r->ok || report == NULL) {
            free(report);
            return false;
        }

        struct session *s = attached_session(c, id, token);
        if (s != NULL && s->term != NULL)
            wayl_program_status(s->term, report);

        struct remote_session *rs = s == NULL ? remote_session_find(id) : NULL;
        if (rs != NULL && rs->client == c && rs->token == token) {
            struct session_msg msg = {0};
            session_msg_begin(&msg, SESSION_MSG_STATUS);
            session_msg_u64(&msg, id);
            session_msg_u64(&msg, token);
            session_msg_str(&msg, report);
            remote_send(rs->remote, &msg);
            session_msg_free(&msg);
        }
        free(report);
        return true;
    }

    case SESSION_MSG_KILL: {
        uint64_t id = session_read_u64(r);
        uint64_t token = session_read_u64(r);
        if (!r->ok)
            return false;

        /*
         * Not if another window has attached to it meanwhile. Token 0:
         * one that no window is attached to; ID 0 too: all of them
         * (foot quits ending its sessions, and its windows end theirs)
         */
        if (id == 0 && token == 0) {
            tll_foreach(footd.sessions, it) {
                if (!it->item->killed && it->item->attachment == NULL)
                    session_kill(it->item);
            }

            /* Those that were kept, and aren't running: not kept any longer */
            while (tll_length(footd.dormant) > 0)
                dormant_forget(tll_front(footd.dormant));

            /* On other machines, only those of windows here (not all there) */
            tll_foreach(footd.remote_sessions, it) {
                struct remote_session *rs = it->item;
                if (rs->client == NULL && !rs->detached) {
                    remote_kill(rs, 0);
                    remote_session_free(rs);
                }
            }
            return true;
        }

        struct dormant *kept = token == 0 ? dormant_find(id) : NULL;
        if (kept != NULL) {
            dormant_forget(kept);
            return true;
        }

        struct remote_session *rs = remote_session_find(id);
        if (rs != NULL) {
            if (token == 0 ? rs->client == NULL
                           : rs->last_client == c && rs->last_token == token)
            {
                /*
                 * Once it's ended there, or its window's socket is closed.
                 * When no channel is open (e.g. after a bridge reconnect),
                 * the remote footd has no last_client for us, so pass 0.
                 */
                remote_kill(rs, rs->channel == 0 ? 0 : token);
                rs->killed = true;
                if (rs->channel == 0)
                    remote_session_free(rs);
            }
            return true;
        }

        struct session *s = session_find(id);
        if (s != NULL && !s->killed &&
            (token == 0 ? s->attachment == NULL
                        : s->last_client == c && s->last_token == token))
        {
            session_kill(s);
        }
        return true;
    }

    case SESSION_MSG_LIST:
        handle_list(c);
        return true;

    case SESSION_MSG_LAYOUT: {
        size_t len;
        const void *layout = session_read_blob(r, &len);
        if (!r->ok)
            return false;

        free(footd.layout);
        footd.layout = len > 0 ? xmemdup(layout, len) : NULL;
        footd.layout_len = len;
        if (kept_any())
            kept_changed();
        return true;
    }

    case SESSION_MSG_UNINSTALL: {
        char *host = session_read_str(r);
        if (!r->ok || host == NULL || host[0] == '\0') {
            free(host);
            return false;
        }
        remote_uninstall(remote_get(host), c);
        free(host);
        return true;
    }

    case SESSION_MSG_ASKPASS: {
        const uint64_t token = session_read_u64(r);
        char *prompt = session_read_str(r);
        const bool confirm = session_read_u8(r);
        if (r->ok)
            handle_askpass(c, token, prompt != NULL ? prompt : "", confirm);
        free(prompt);
        return r->ok;
    }

    case SESSION_MSG_ANSWER: {
        const uint64_t id = session_read_u64(r);
        const bool ok = session_read_u8(r);
        char *answer = session_read_str(r);
        if (r->ok)
            handle_answer(c, id, ok, answer);
        session_erase(answer);
        return r->ok;
    }

    case SESSION_MSG_FORWARD: {
        const uint64_t request = session_read_u64(r);
        char *host = session_read_str(r);
        const uint32_t port = session_read_u32(r);
        const uint32_t local_port = session_read_u32(r);
        const bool ok = r->ok && host != NULL && port > 0 && port <= UINT16_MAX &&
                        local_port <= UINT16_MAX;
        if (ok)
            handle_forward(c, request, host, port, local_port);
        free(host);
        return ok;
    }

    case SESSION_MSG_UNFORWARD: {
        char *host = session_read_str(r);
        const uint32_t port = session_read_u32(r);
        const bool ok = r->ok && host != NULL && port <= UINT16_MAX;
        if (ok)
            handle_unforward(host, port);
        free(host);
        return ok;
    }

    case SESSION_MSG_PORTS: {
        const uint64_t request = session_read_u64(r);
        char *host = session_read_str(r);
        const bool ok = r->ok && host != NULL;
        if (ok)
            handle_ports(c, request, host);
        free(host);
        return ok;
    }

    case SESSION_MSG_WATCH: {
        const bool on = session_read_u8(r);
        if (!r->ok)
            return false;

        /* Told now, even if it's what the others were told last */
        c->watching = false;
        if (on) {
            session_msg_free(&footd.remotes_told);
            c->watching = true;
            remotes_changed();
        }
        return true;
    }
    }

    LOG_WARN("client (PID=%d): unknown message type %u", c->pid, type);
    return true;
}

static bool
fdm_client(struct fdm *fdm, int fd, int events, void *data)
{
    struct client *c = data;

    if (events & EPOLLOUT) {
        if (!session_conn_flush(&c->conn)) {
            client_free(c);
            return true;
        }
        if (!session_conn_has_output(&c->conn)) {
            c->writing = false;
            fdm_event_del(fdm, fd, EPOLLOUT);
        }
    }

    if (events & (EPOLLIN | EPOLLHUP)) {
        bool eof;
        bool ok = session_conn_read(&c->conn, &eof);

        uint32_t type;
        struct session_reader r;
        bool error;
        while (session_conn_next(&c->conn, &type, &r, &error)) {
            if (!handle_message(c, type, &r)) {
                client_free(c);
                return true;
            }
        }

        if (!ok || error) {
            if (!eof)
                LOG_WARN("client (PID=%d): connection error", c->pid);
            client_free(c);
            return true;
        }
    }

    return true;
}

static void
client_free(struct client *c)
{
    LOG_DBG("client (PID=%d): gone", c->pid);
    listen_pause(false);

    /* Its windows' sockets detach them, when they're closed */
    tll_foreach(footd.sessions, it) {
        if (it->item->attachment != NULL && it->item->attachment->client == c)
            it->item->attachment->client = NULL;
        if (it->item->last_client == c)
            it->item->last_client = NULL;
    }
    tll_foreach(footd.remote_sessions, it) {
        if (it->item->client == c)
            it->item->client = NULL;
        if (it->item->last_client == c)
            it->item->last_client = NULL;
    }
    tll_foreach(footd.remotes, it) {
        if (it->item->uninstalling == c)
            it->item->uninstalling = NULL;
    }
    asks_withdraw(NULL, c);
    commands_cancel(c, NULL, NULL);
    commands_unanswered(c);

    /* What it asked about ports isn't answered (a probe's answer is ignored, then) */
    tll_foreach(footd.forward_requests, it) {
        if (it->item.client == c)
            tll_remove(footd.forward_requests, it);
    }
    tll_foreach(footd.ports_requests, it) {
        if (it->item.client == c)
            tll_remove(footd.ports_requests, it);
    }

    /* (A file it was sending isn't kept there) */
    tll_foreach(footd.upload_requests, it) {
        if (it->item.client == c) {
            send_upload(it->item.remote, it->item.sent, NULL, NULL, 0, 2);
            tll_remove(footd.upload_requests, it);
        }
    }

    tll_foreach(footd.clients, it) {
        if (it->item == c) {
            tll_remove(footd.clients, it);
            break;
        }
    }

    if (c->conn.fd >= 0) {
        fdm_del_no_close(footd.fdm, c->conn.fd);
        session_conn_close(&c->conn);
    }
    free(c);
}

/*
 * Without file descriptors left, nobody is accepted (the socket isn't
 * watched) until some are closed: when a session or client is gone.
 */
static void
listen_pause(bool pause)
{
    if (footd.listen_paused == pause || footd.listen_fd < 0)
        return;

    footd.listen_paused = pause;
    if (pause)
        fdm_event_del(footd.fdm, footd.listen_fd, EPOLLIN);
    else
        fdm_event_add(footd.fdm, footd.listen_fd, EPOLLIN);
}

/* Never fails: nobody else's sessions depend on one connection */
static bool
accept_client(void)
{
    int fd = accept(footd.listen_fd, NULL, NULL);
    if (fd < 0) {
        if (errno == EMFILE || errno == ENFILE || errno == ENOBUFS || errno == ENOMEM) {
            LOG_ERRNO("failed to accept a connection; waiting for file descriptors");
            listen_pause(true);
        } else if (errno != EAGAIN && errno != EINTR && errno != ECONNABORTED)
            LOG_ERRNO("failed to accept a connection");
        return true;
    }

    /* Only the user's own */
    uid_t uid = (uid_t)-1;
    pid_t pid = -1;
#if defined(__APPLE__)
    gid_t gid;
    if (getpeereid(fd, &uid, &gid) < 0)
        uid = (uid_t)-1;
    socklen_t len = sizeof(pid);
    getsockopt(fd, SOL_LOCAL, LOCAL_PEERPID, &pid, &len);
#else
    struct ucred cred;
    socklen_t len = sizeof(cred);
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &len) == 0) {
        uid = cred.uid;
        pid = cred.pid;
    }
#endif
    if (uid != getuid()) {
        LOG_WARN("refusing a connection from another user (UID=%d)", (int)uid);
        close(fd);
        return true;
    }

    if (!set_nonblocking(fd)) {
        close(fd);
        return true;
    }

    struct client *c = xmalloc(sizeof(*c));
    *c = (struct client){.pid = pid};
    session_conn_init(&c->conn, fd);

    if (!fdm_add(footd.fdm, fd, EPOLLIN, &fdm_client, c)) {
        close(fd);
        free(c);
        return true;
    }

    tll_push_back(footd.clients, c);
    LOG_DBG("client (PID=%d): connected", pid);
    return true;
}

static bool
fdm_listen(struct fdm *fdm, int fd, int events, void *data)
{
    if (events & EPOLLHUP) {
        LOG_ERR("the socket is gone");
        return false;
    }
    return accept_client();
}

/*
 * Exiting
 */

static bool
fdm_signal_quit(struct fdm *fdm, int signo, void *data)
{
    footd.quit = true;
    return true;
}

/* Once footd doesn't accept connections any more */
static void
release_running_lock(void)
{
    if (footd.running_lock >= 0) {
        close(footd.running_lock);
        footd.running_lock = -1;
    }
}

/*
 * Without sessions, and windows: exit. Under the lock foot takes while
 * connecting, so that it either connects before this, or starts a new
 * footd after it.
 */
static bool
idle_exit(void)
{
    /* (Those on other machines too: their windows are laid out here) */
    if (tll_length(footd.sessions) > 0 || tll_length(footd.clients) > 0 ||
        tll_length(footd.remote_sessions) > 0)
    {
        return false;
    }

    int lock = footd.lock_path != NULL
        ? open(footd.lock_path, O_RDWR | O_CREAT | O_CLOEXEC, 0600) : -1;
    if (lock >= 0 && flock(lock, LOCK_EX) < 0) {
        close(lock);
        lock = -1;
    }

    /* Someone connected meanwhile */
    accept_client();
    if (tll_length(footd.clients) > 0) {
        if (lock >= 0)
            close(lock);
        return false;
    }

    if (footd.socket_path != NULL)
        unlink(footd.socket_path);

    /* A footd foot starts now takes over (the lock is released when we're gone) */
    release_running_lock();
    return true;
}

/*
 * A UTF-8 one, as foot's (main.c): the terminals check titles, app IDs
 * etc with its character classes (widths are utf8proc's)
 */
static void
set_locale(void)
{
    static const char *const locales[] = {"", "C.UTF-8", "en_US.UTF-8"};

    for (size_t i = 0; i < ALEN(locales); i++) {
        char32_t c;
        if (setlocale(LC_CTYPE, locales[i]) != NULL &&
            mbrtoc32(&c, u8"ö", 2, &(mbstate_t){0}) == 2 && c == U'ö')
        {
            return;
        }
    }

    LOG_WARN("no UTF-8 locale: titles with other than ASCII characters are ignored");
}

static void
print_usage(const char *prog)
{
    printf(
        "Usage: %s [OPTIONS...]\n"
        "\n"
        "Shoe's sessions (Shoe starts it when needed).\n"
        "\n"
        "Options:\n"
        "  -s,--socket=PATH         the socket to listen on (default: Shoe's)\n"
        "  -f,--listen-fd=FD        listen on this socket (already bound)\n"
        "  -d,--log-level={info|warning|error|none}  log level (warning)\n"
        "  -l,--log-to-stderr       log to stderr, not the system log\n"
        "  -b,--bridge              for shoed on another machine, over SSH: its\n"
        "                           sessions on the shoed here (stdin, stdout)\n"
        "     --bridge-level        what --bridge can do (a number), for that shoed\n"
        "  -v,--version             show the version number and quit\n",
        prog);
}

/*
 * footd as `foot`, called for anything but foot @: that's for a foot
 * that's installed here, the next one in PATH (see
 * session_environment()); or else, there's none
 */
static int
foot_stand_in(char *const *argv)
{
    char *own = footd_own_path();
    const char *path = getenv("PATH");
    char *dirs = xstrdup(path != NULL ? path : "");

    char *rest = dirs;
    for (const char *dir = strsep(&rest, ":"); dir != NULL; dir = strsep(&rest, ":")) {
        if (dir[0] != '/')
            continue;

        char *candidate = xasprintf("%s/shoe", dir);
        char *real = realpath(candidate, NULL);
        if (real != NULL && (own == NULL || strcmp(real, own) != 0) &&
            access(candidate, X_OK) == 0)
        {
            execv(candidate, argv);
        }
        free(real);
        free(candidate);
    }

    free(dirs);
    free(own);
    fprintf(stderr, "shoe: this is shoed, for Shoe's windows on other machines: "
                    "there's shoe @ COMMAND here (shoe @ --help)\n");
    return EXIT_FAILURE;
}

int
main(int argc, char *const *argv)
{
    static const struct option longopts[] = {
        {"socket",        required_argument, NULL, 's'},
        {"listen-fd",     required_argument, NULL, 'f'},
        {"log-level",     required_argument, NULL, 'd'},
        {"log-to-stderr", no_argument,       NULL, 'l'},
        {"bridge",        no_argument,       NULL, 'b'},
        {"bridge-level",  no_argument,       NULL, 'L'},
        {"version",       no_argument,       NULL, 'v'},
        {"help",          no_argument,       NULL, 'h'},
        {NULL,            no_argument,       NULL, 0},
    };

    /*
     * shoe @ COMMAND, for a session's programs: where there's no shoe
     * (another machine), shoed is `shoe` for them (see
     * session_environment()), and asks the one whose window it is
     */
    const char *name = strrchr(argv[0], '/');
    name = name != NULL ? name + 1 : argv[0];
    if (strcmp(name, "shoe-open") == 0) {
        /* $BROWSER (see session_environment()): never dispatch arbitrary `@` commands */
        char *const open[] = {"open", argc >= 2 ? argv[1] : NULL, NULL};
        return control_client_via_footd(argc >= 2 ? 2 : 1, open);
    }
    if (argc >= 2 && strcmp(argv[1], "@") == 0)
        return control_client_via_footd(argc - 2, argv + 2);
    if (strcmp(name, "shoe") == 0)
        return foot_stand_in(argv);

    /* ssh's SSH_ASKPASS (see spawn_ssh()): shoed PROMPT */
    const char *askpass = getenv("SHOED_ASKPASS");
    if (askpass != NULL && argc == 2 && argv[1][0] != '-')
        return footd_askpass(askpass, getenv("SHOED_ASKPASS_TOKEN"), argv[1]);

    const char *socket_path = NULL;
    int listen_fd = -1;
    enum log_class log_level = LOG_CLASS_WARNING;
    bool log_to_stderr = false;
    bool bridge = false;

    int c;
    while ((c = getopt_long(argc, argv, "s:f:d:lbvh", longopts, NULL)) != -1) {
        switch (c) {
        case 's':
            socket_path = optarg;
            break;

        case 'f':
            listen_fd = atoi(optarg);
            break;

        case 'd': {
            int lvl = log_level_from_string(optarg);
            if (lvl < 0) {
                fprintf(stderr, "-d,--log-level: %s: invalid log level\n", optarg);
                return EXIT_FAILURE;
            }
            log_level = lvl;
            break;
        }

        case 'l':
            log_to_stderr = true;
            break;

        case 'b':
            bridge = true;
            break;

        case 'L':
            printf("%d\n", FOOTD_BRIDGE_LEVEL);
            return EXIT_SUCCESS;

        case 'v':
            printf("shoed %s (foot %s)\n", SHOE_VERSION, FOOT_VERSION);
            return EXIT_SUCCESS;

        case 'h':
            print_usage(argv[0]);
            return EXIT_SUCCESS;

        default:
            print_usage(argv[0]);
            return EXIT_FAILURE;
        }
    }

    log_init(LOG_COLORIZE_AUTO, !log_to_stderr, LOG_FACILITY_DAEMON, log_level);
    set_locale();

    /* Never from (or on to) a terminal */
    struct sigaction ignore = {.sa_handler = SIG_IGN};
    sigemptyset(&ignore.sa_mask);
    sigaction(SIGHUP, &ignore, NULL);
    sigaction(SIGPIPE, &ignore, NULL);

    if (bridge)
        return footd_bridge(socket_path);

    char *path = socket_path != NULL ? xstrdup(socket_path) : session_socket_path();
    if (path == NULL) {
        LOG_ERR("no socket path (HOME not set?)");
        return EXIT_FAILURE;
    }

    footd.socket_path = path;
    footd.lock_path = session_lock_path(path);

    /*
     * As long as it runs: foot tells a footd that's busy from one
     * that's gone (and left its socket behind) by it
     */
    char *running_path = session_running_path(path);
    footd.running_lock = open(running_path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (footd.running_lock < 0 || flock(footd.running_lock, LOCK_EX | LOCK_NB) < 0) {
        LOG_ERRNO("%s: another footd is running", running_path);
        free(running_path);
        return EXIT_FAILURE;
    }
    free(running_path);

    /*
     * Each session takes a dozen file descriptors (its PTY, sockets,
     * and its terminal's timers); applications start with a limit of
     * 256. What runs in the sessions gets the usual one
     * (slave_exec()).
     */
    rlimits_raise_open_files();

    if (listen_fd < 0) {
        /* Standalone (foot hands over a listening socket otherwise) */
        struct sockaddr_un addr = {.sun_family = AF_UNIX};
        if (strlen(path) >= sizeof(addr.sun_path)) {
            LOG_ERR("%s: socket path too long", path);
            return EXIT_FAILURE;
        }
        strcpy(addr.sun_path, path);

        listen_fd = socket(AF_UNIX, SOCK_STREAM, 0);
        unlink(path);
        if (listen_fd < 0 ||
            bind(listen_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0 ||
            chmod(path, 0600) < 0 || listen(listen_fd, 16) < 0)
        {
            LOG_ERRNO("%s: failed to listen", path);
            return EXIT_FAILURE;
        }
    }

    if (!set_nonblocking(listen_fd)) {
        LOG_ERRNO("failed to configure the socket");
        return EXIT_FAILURE;
    }
    footd.listen_fd = listen_fd;

    int ret = EXIT_FAILURE;

    if ((footd.fdm = fdm_init()) == NULL ||
        (footd.reaper = reaper_init(footd.fdm)) == NULL ||
        !headless_init(footd.fdm, footd.reaper) ||
        !fdm_add(footd.fdm, listen_fd, EPOLLIN, &fdm_listen, NULL) ||
        !fdm_signal_add(footd.fdm, SIGTERM, &fdm_signal_quit, NULL) ||
        !fdm_signal_add(footd.fdm, SIGINT, &fdm_signal_quit, NULL))
    {
        goto out;
    }

    headless_on_exit(&session_exited);
    headless_on_notification(&session_notification);
    stand_in_create();
    state_read();
    kept_read();

    LOG_INFO("footd %s: listening on %s", FOOT_VERSION, path);

    for (;;) {
        if (!fdm_poll(footd.fdm)) {
            LOG_ERR("FDM failure");
            break;
        }

        if (footd.quit) {
            LOG_INFO("quitting");
            ret = EXIT_SUCCESS;
            break;
        }

        if (idle_exit()) {
            LOG_INFO("no sessions left");
            ret = EXIT_SUCCESS;
            break;
        }
    }

out:
    /*
     * Serialize shutdown state writes against a new footd starting
     * (idle_exit() already holds the lock and released running_lock).
     */
    {
        int shutdown_lock = -1;
        if (footd.running_lock >= 0 && footd.lock_path != NULL) {
            shutdown_lock = open(footd.lock_path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
            if (shutdown_lock >= 0 && flock(shutdown_lock, LOCK_EX) < 0) {
                close(shutdown_lock);
                shutdown_lock = -1;
            }
        }

        if (footd.fdm != NULL) {
            fdm_del(footd.fdm, listen_fd);
            fdm_signal_del(footd.fdm, SIGTERM);
            fdm_signal_del(footd.fdm, SIGINT);
        } else
            close(listen_fd);
        footd.listen_fd = -1;

        /* Told to quit (the Mac restarts): what the sessions show is kept for the next footd */
        if (footd.quit && footd.fdm != NULL)
            state_save();

        /* The sessions' programs get a SIGHUP, as the PTYs are closed */
        tll_foreach(footd.sessions, it) {
            session_free(it->item);
            tll_remove(footd.sessions, it);
        }
        tll_foreach(footd.clients, it)
            client_free(it->item);
        tll_foreach(footd.draining, it)
            drain_done(it->item);

        /* Those on other machines run on, there: the next footd finds them again */
        if (footd.kept_dirty)
            kept_write();

        /* Connections are refused and state is on disk: foot may start another footd now */
        release_running_lock();
        if (shutdown_lock >= 0)
            close(shutdown_lock);
    }
    footd.leaving = true;
    if (footd.kept_timer >= 0 && footd.fdm != NULL)
        fdm_del(footd.fdm, footd.kept_timer);
    footd.kept_timer = -1;
    tll_foreach(footd.remote_sessions, it)
        remote_session_free(it->item);
    remotes_hang_up();
    network_unwatch();

    headless_fini();
    reaper_destroy(footd.reaper);
    fdm_destroy(footd.fdm);

    /* (Their files stay: they're the next footd's) */
    tll_foreach(footd.dormant, it) {
        free(it->item->cwd);
        free(it->item->title);
        free(it->item);
        tll_remove(footd.dormant, it);
    }

    tll_free(footd.commands);
    free(footd.stand_in);
    free(footd.layout);
    session_msg_free(&footd.remotes_told);
    free(footd.lock_path);
    free(footd.socket_path);
    log_deinit();
    return ret;
}
