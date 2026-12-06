#pragma once

/*
 * The session protocol: between foot's windows and footd (macos/footd.c),
 * over a UNIX socket.
 *
 * A window's terminal doesn't have a PTY of its own: footd has it, and
 * the programs running in it. The window gets a socket instead, that
 * its terminal reads and writes as it would the PTY: what the programs
 * write, and the keyboard's input, as is. The socket is handed over (as
 * a file descriptor) in a message on the control connection, which also
 * carries everything else: creating, attaching to, resizing and ending
 * sessions, and the windows' layout.
 *
 * Messages are a header (type, payload size; 32 bits each, little
 * endian) and a payload of fields: integers (little endian), strings
 * (a 32-bit length, and the bytes) and lists of strings. Fields added
 * later come last, and are optional: whoever doesn't know them ignores
 * them, whoever does reads them if they're there (session_read_more()).
 *
 * Sessions on other machines: footd reaches them over SSH, where
 * `footd --bridge` passes them on to the footd there. That connection
 * is a stream (no file descriptors): what a window's socket would carry
 * goes in messages of its own instead, on a channel per socket.
 *
 * Ports of other machines: footd listens on a port here (FORWARD), and
 * each connection to it is a channel too, which the bridge connects to
 * the port there (CONNECT), for any protocol over TCP. Unlike a
 * window's, such a channel's two directions end one by one (SHUT), and
 * its data is acknowledged (TCP, ACK): only as much of it is under way
 * as arrives without much delay, as what's typed is behind it.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <tllist.h>

/* Different versions don't talk; each has a socket of its own */
#define SESSION_PROTOCOL_VERSION 1

/* Large enough for environments and layouts, but not unbounded */
#define SESSION_MAX_PAYLOAD (16 * 1024 * 1024)

enum session_msg_type {
    /* Window (foot) -> footd */
    SESSION_MSG_HELLO = 1,   /* u32 version, i32 pid, u32 the client's features
                                (optional: SESSION_CLIENT_*) */
    SESSION_MSG_CREATE,      /* u64 id, u64 token, size, str cwd, str config path,
                                str TERM, str shell, u8 login shell, u32 scrollback
                                lines, strv argv, strv envp, str host (optional:
                                where it runs, over SSH; empty: here); + the
                                window's socket */
    SESSION_MSG_ATTACH,      /* u64 id, u64 token, size; + the window's socket */
    SESSION_MSG_RESIZE,      /* u64 id, u64 token, size */
    SESSION_MSG_KILL,        /* u64 id, u64 token (0: not attached; and ID 0: all) */
    SESSION_MSG_LIST,        /* - */
    SESSION_MSG_LAYOUT,      /* blob: the windows' layout, kept for the next one */
    SESSION_MSG_UNINSTALL,   /* str host: footd is removed there (its sessions end);
                                UNINSTALLED answers */
    SESSION_MSG_WATCH,       /* u8 on: REMOTES now, and whenever it changes (until off) */
    SESSION_MSG_ASKPASS,     /* u64 token, str prompt, u8 confirm: ssh asks (footd --askpass,
                                for the ssh with that token); ANSWERED answers */
    SESSION_MSG_ANSWER,      /* u64 id, u8 ok, str answer: to an ASK (ok 0: refused) */
    SESSION_MSG_FORWARD,     /* u64 request, str host, u32 port, u32 local port (0: the
                                same, or else a free one): that machine's port is one
                                of this machine's too; FORWARDED answers */
    SESSION_MSG_UNFORWARD,   /* str host, u32 port: no longer */
    SESSION_MSG_PORTS,       /* u64 request, str host: LISTENING answers (to footd
                                --bridge too, over its stream: without the host) */
    SESSION_MSG_SEEN,        /* u64 id, u64 token: the user has seen what its programs
                                said was done, or failed (macos/status.h): it isn't
                                in the next window's snapshot (a footd that doesn't
                                know the message ignores it) */
    SESSION_MSG_STATUS,      /* u64 id, u64 token, str report: an OSC 7501 report for
                                its terminal that didn't come from its programs
                                (foot @ status): footd's terminal has it too */
    SESSION_MSG_UPLOAD,      /* u64 request, str host, str name, blob data, u8 last:
                                a file for that machine (what's dropped on a window
                                of its; footd-upload.h), in pieces. Its name: with
                                the first one. last 1: that's all of it; 2: it's not
                                to be kept. UPLOADED answers each piece (to footd
                                --bridge too, over its stream: without the host) */

    /* footd -> window */
    SESSION_MSG_WELCOME = 100,  /* u32 version, i32 pid, u32 features (optional) */
    SESSION_MSG_STARTED,        /* u64 id, u64 token, i32 shell PID (0: on another
                                   machine), str host (optional: that one) */
    SESSION_MSG_FAILED,         /* u64 id, u64 token, str reason */
    SESSION_MSG_DETACHED,       /* u64 id, u64 token: another window attached */
    SESSION_MSG_SESSIONS,       /* u32 count, {u64 id, u8 attached, i32 shell PID,
                                   str title, str cwd} * count, blob layout */
    SESSION_MSG_UNINSTALLED,    /* str host, str error (empty: removed) */
    SESSION_MSG_REMOTES,        /* u32 count, {str host, u8 state (session_remote_state),
                                   u32 sessions, str detail} * count: the other
                                   machines footd has had sessions on; u32 count,
                                   {str host, u32 port, u32 local port} * count
                                   (optional): their ports that are open here */
    SESSION_MSG_ASK,            /* u64 id, str host, str prompt, u8 confirm (else: a secret,
                                   e.g. a password), u8 again (the last answer was
                                   wrong): ssh asks; ANSWER answers */
    SESSION_MSG_ASKED,          /* u64 id: the ASK isn't to be answered any more */
    SESSION_MSG_ANSWERED,       /* u8 ok, str answer: to ASKPASS */
    SESSION_MSG_FORWARDED,      /* u64 request, u32 local port, str error (empty: it's
                                   open): to FORWARD */
    SESSION_MSG_LISTENING,      /* u64 request, str error (empty: none), u32 count,
                                   {u32 port, str program (empty: unknown), u8 the
                                   user's own} * count: the TCP ports programs
                                   listen on there; to PORTS */
    SESSION_MSG_ENDED,          /* u64 id, u64 token (the window's that was attached
                                   last), i32 exit code: what ran in the session has
                                   exited (its window's socket is closed next); for a
                                   client with SESSION_CLIENT_ENDED */
    SESSION_MSG_UPLOADED,       /* u64 request, u8 done, str path, str error (empty:
                                   none): a piece of an UPLOAD is written; done: all
                                   of it, the file is at that path there. With an
                                   error, nothing of it is kept */

    /*
     * foot @ COMMAND, from a program in a session (on another machine,
     * there's no foot to ask but through footd: control-client.c).
     * footd passes it on to who has the session's window (a client with
     * SESSION_CLIENT_COMMAND: foot; or the footd of the machine the
     * window is on, through its bridge), with a number of its own, and
     * the answers back. Each footd on the way only passes on what's
     * asked for a session of the one who asks.
     */
    SESSION_MSG_COMMAND = 150,  /* u64 request, u64 session (the one it's called in),
                                   strv argv, blob data: as control.h's request;
                                   COMMANDED answers */
    SESSION_MSG_COMMANDED,      /* u64 request, u8 last, i32 exit status, blob output,
                                   str error. Not the last: more of its output
                                   follows (foot @ events) */
    SESSION_MSG_CANCEL,         /* u64 request: who asked is gone (it waited) */

    /*
     * Over a stream (footd --bridge), both ways: the windows' sockets, as
     * channels. A CREATE or ATTACH has the channel announced before it,
     * instead of a socket.
     */
    SESSION_MSG_CHANNEL = 200,  /* u32 channel: the next CREATE or ATTACH's socket */
    SESSION_MSG_DATA,           /* u32 channel, blob: written to the socket */
    SESSION_MSG_EOF,            /* u32 channel: the socket is closed */
    SESSION_MSG_FLOW,           /* u32 channel, u8 paused: (not) to be read for now */
    SESSION_MSG_SHUT,           /* u32 channel: nothing more comes from its socket
                                   (a TCP connection's: it may still be written to) */

    /*
     * Another machine's ports (FORWARD): a channel is a TCP connection to
     * one. footd --bridge connects, and answers CONNECTED or REFUSED.
     */
    SESSION_MSG_CONNECT,        /* u32 channel, str host ("localhost", or an address),
                                   u32 port, u8 probe (it's closed again at once:
                                   whether something listens there) */
    SESSION_MSG_CONNECTED,      /* u32 channel */
    SESSION_MSG_REFUSED,        /* u32 channel, str reason */

    /*
     * A TCP connection's data, as DATA: but all of it is counted, and
     * the count is sent back (ACK). No more of it is sent ahead than
     * gets there without much delay (session-mux.c): it shares the
     * stream with what's typed.
     */
    SESSION_MSG_TCP,            /* u32 channel, blob: written to the socket */
    SESSION_MSG_ACK,            /* u64 bytes: of TCP received so far, on all channels */
};

/* WELCOME's features */
#define SESSION_FEATURE_REMOTE (1u << 0)     /* CREATE's host */
#define SESSION_FEATURE_UNINSTALL (1u << 1)  /* UNINSTALL */
#define SESSION_FEATURE_WATCH (1u << 2)      /* WATCH */
#define SESSION_FEATURE_PORTS (1u << 3)      /* FORWARD, UNFORWARD, PORTS */
#define SESSION_FEATURE_ENDED (1u << 4)      /* ENDED */
#define SESSION_FEATURE_COMMAND (1u << 5)    /* COMMAND */
#define SESSION_FEATURE_UPLOAD (1u << 6)     /* UPLOAD */

/* HELLO's client features */
#define SESSION_CLIENT_ASK (1u << 0)         /* It answers ASK */
#define SESSION_CLIENT_ENDED (1u << 1)       /* It's told ENDED */
#define SESSION_CLIENT_COMMAND (1u << 2)     /* It answers COMMAND (foot: its windows) */

/* REMOTES: how footd's connection to another machine is */
enum session_remote_state {
    SESSION_REMOTE_IDLE,        /* Not connected: no window waits for it */
    SESSION_REMOTE_CONNECTING,
    SESSION_REMOTE_CONNECTED,
    SESSION_REMOTE_RETRYING,    /* Lost, or it couldn't connect: tried again soon (detail: why) */
    SESSION_REMOTE_FAILED,      /* Not tried again before the windows' input (detail: why) */
    SESSION_REMOTE_ASKING,      /* footd isn't there: the windows ask (detail: its uname) */
    SESSION_REMOTE_INSTALLING,
    SESSION_REMOTE_REMOVING,
    SESSION_REMOTE_LOGIN,       /* ssh asks (e.g. for a password): foot's windows do */
};

/* A terminal's size: what the PTY gets (TIOCSWINSZ) */
struct session_size {
    uint16_t cols;
    uint16_t rows;
    uint16_t cell_width;    /* Pixels */
    uint16_t cell_height;
};

/*
 * Building a message
 */

struct session_msg {
    uint8_t *data;
    size_t len;
    size_t size;
};

void session_msg_begin(struct session_msg *msg, enum session_msg_type type);
void session_msg_u8(struct session_msg *msg, uint8_t value);
void session_msg_u32(struct session_msg *msg, uint32_t value);
void session_msg_i32(struct session_msg *msg, int32_t value);
void session_msg_u64(struct session_msg *msg, uint64_t value);
void session_msg_size(struct session_msg *msg, const struct session_size *size);

/* NULL is sent as an empty string */
void session_msg_str(struct session_msg *msg, const char *s);

/* A NULL terminated list (NULL: an empty one) */
void session_msg_strv(struct session_msg *msg, const char *const *strv);
void session_msg_blob(struct session_msg *msg, const void *data, size_t len);

/* Bytes as they are: another message's payload, passed on */
void session_msg_raw(struct session_msg *msg, const void *data, size_t len);
void session_msg_free(struct session_msg *msg);

/*
 * Reading a message's payload. Reading past its end, or malformed
 * fields, make the reader fail: 'ok' is false then (and the values
 * read are zeroes, empty).
 */

struct session_reader {
    const uint8_t *p;
    const uint8_t *end;
    bool ok;
};

uint8_t session_read_u8(struct session_reader *r);
uint32_t session_read_u32(struct session_reader *r);
int32_t session_read_i32(struct session_reader *r);
uint64_t session_read_u64(struct session_reader *r);
struct session_size session_read_size(struct session_reader *r);

/* malloc:ed (and NUL terminated); NULL if it failed */
char *session_read_str(struct session_reader *r);

/* malloc:ed, NULL terminated (free with session_strv_free()) */
char **session_read_strv(struct session_reader *r);
void session_strv_free(char **strv);

/* Points into the message (not copied) */
const void *session_read_blob(struct session_reader *r, size_t *len);

/* Overwrites 's' (e.g. a password), and frees it (NULL: nothing) */
void session_erase(char *s);

/*
 * Whether what ssh asks for with 'prompt' is good once only (a code of
 * an authenticator, or one that was sent): not to be kept, and not the
 * answer the next time. By the prompt's words: there's nothing else to
 * go by.
 */
bool session_prompt_is_one_time(const char *prompt);

/* Whether there's more: optional fields, added later (see above) */
bool session_read_more(const struct session_reader *r);

/*
 * A connection: buffered, non-blocking, passing file descriptors
 */

struct session_out_fd {
    size_t offset;  /* With the byte at this offset (of the output) */
    int fd;
};

struct session_conn {
    int fd;
    int out_fd;   /* The same, unless it's a stream */
    bool stream;  /* Pipes (e.g. SSH's): no file descriptors */

    struct {
        uint8_t *data;
        size_t len;
        size_t size;
        size_t consumed;  /* The last message returned, until the next call */
        tll(int) fds;     /* Received, in order */
    } in;

    struct {
        uint8_t *data;
        size_t len;
        size_t size;
        tll(struct session_out_fd) fds;
    } out;
};

void session_conn_init(struct session_conn *conn, int fd);

/* Over pipes, or any stream: read from 'in_fd', written to 'out_fd' */
void session_conn_init_stream(struct session_conn *conn, int in_fd, int out_fd);

/* Closes the connection, and any file descriptors not passed on */
void session_conn_close(struct session_conn *conn);

/*
 * Queues a message (with 'fd', unless -1; not on a stream), and sends
 * what can be sent right away. Returns false on errors.
 *
 * 'fd' remains the caller's: it must stay open until the other end has
 * answered. macOS' UNIX socket garbage collection may flush a socket in
 * flight (that's then at its end at once) if nobody else has it open.
 */
bool session_conn_send(struct session_conn *conn, struct session_msg *msg, int fd);

/* Sends what's queued. Returns false on errors */
bool session_conn_flush(struct session_conn *conn);
bool session_conn_has_output(const struct session_conn *conn);

/*
 * Reads what's there. Returns false on errors, and at the end ('*eof'
 * is set then).
 */
bool session_conn_read(struct session_conn *conn, bool *eof);

/*
 * The next complete message, if any: its type, and payload (valid
 * until the next call). Returns false if there's none (yet); '*error'
 * is set if the input is malformed.
 */
bool session_conn_next(struct session_conn *conn, uint32_t *type,
                       struct session_reader *payload, bool *error);

/* A file descriptor that came with a message (in order), or -1 */
int session_conn_take_fd(struct session_conn *conn);

/*
 * Where footd listens: $FOOT_SESSIONS_SOCKET, or else in the user's
 * Application Support folder (the temporary folder, if that's too long
 * a path for a socket); on Linux, in the state folder
 * ($XDG_STATE_HOME/foot, ~/.local/state/foot). malloc:ed.
 */
char *session_socket_path(void);

/* The lock taken while connecting to footd, or starting it (and while it exits) */
char *session_lock_path(const char *socket_path);

/*
 * Connects to the footd listening on 'path' (creating its folder). With
 * 'spawn', starting one if there's none: 'spawn' gets a socket that
 * listens on 'path', for footd's --listen-fd, and returns whether it's
 * started. Under the lock above. Returns the connection (blocking), or
 * -1 (errno set).
 */
int session_footd_connect(const char *path,
                          bool (*spawn)(int listen_fd, const char *path, void *data),
                          void *data);

/*
 * Starts the footd at 'footd' (its executable) for the above's 'spawn':
 * with 'listen_fd' as its socket (and no other descriptor of ours,
 * which its sessions' programs would have), the environment 'envp',
 * and a session of its own (no terminal, and none of our signals'
 * dispositions). Returns whether it's started.
 */
bool session_footd_spawn(const char *footd, int listen_fd, const char *socket_path,
                         char *const envp[]);

/*
 * The lock footd holds while it runs: a socket that refuses connections
 * is left behind by a footd that's gone, unless that's locked (its
 * backlog is full then)
 */
char *session_running_path(const char *socket_path);
