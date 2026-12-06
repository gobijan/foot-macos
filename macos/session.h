#pragma once

/*
 * Persistent sessions: the windows' side (macos/session.c).
 *
 * A window's terminal is a session of footd's (macos/footd.c): the PTY
 * and the programs running in it are footd's, and keep running when
 * foot quits (or crashes). The terminal gets a socket instead of a PTY,
 * through term_init()'s --pty path: it's opened as /dev/fd/N (a dup()
 * of it, on macOS), and nothing is spawned.
 *
 * The session is created (or attached to, see sessions_restore()) once
 * the terminal knows its size: the first TIOCSWINSZ (render.c).
 * Closing the window ends the session; quitting foot only detaches it
 * (sessions_detach_all()).
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

struct config;
struct fdm;
struct session_link;
struct terminal;

/*
 * Whether this foot's terminals are sessions: when it's the
 * application (or $FOOT_SESSIONS_SOCKET is set), unless it's a server
 * (footclient's terminals are footclient's), and not with
 * macos-sessions=no.
 */
void sessions_enable(bool enable);

/*
 * term_init(): with a PTY of footd's, sets '*pty_path' (to open) and
 * returns the link to the session. NULL: the terminal has a PTY of its
 * own (not a session, or footd failed).
 */
struct session_link *session_link_new(
    struct fdm *fdm, const struct config *conf, const char *cwd,
    int argc, char *const *argv, const char *const *envp,
    const char **pty_path);

/* term_init(): the terminal has opened the PTY (or failed to) */
void session_link_set_term(struct session_link *link, struct terminal *term);

/*
 * fdm_ptmx(): writing to the terminal's PTY failed. A session's is
 * footd's socket: footd has closed it (e.g. another window has taken
 * the session over), and the window still reads what's left. Drops
 * what's queued; false if it isn't a session's.
 */
bool session_link_write_failed(struct terminal *term);

/* render.c's TIOCSWINSZ */
void session_link_resize(struct session_link *link, int cols, int rows,
                         int cell_width, int cell_height);

/*
 * term_destroy(): the window is gone. Its session ends, unless foot is
 * quitting, or another window has taken over.
 */
void session_link_destroy(struct session_link *link);

/*
 * Edit > Undo Close (session-layout.h): session_link_destroy() doesn't
 * end the session of a link that's kept. 'kept' is told instead, with
 * what sessions_end() takes to end it later: not if a window has
 * attached to it again by then.
 */
typedef void (*sessions_kept_cb)(uint64_t id, uint64_t token);
void sessions_on_kept(sessions_kept_cb kept);
void session_link_keep(struct session_link *link);
void sessions_end(uint64_t id, uint64_t token);

/*
 * For footd's terminal too (NULL: not a session's): status_seen(), and
 * a report that's not its programs' (foot @ status; OSC 7501's text)
 */
void session_link_seen(struct session_link *link);
void session_link_status(struct session_link *link, const char *report);

/*
 * What runs in the terminal: footd's session's process (its shell),
 * and its terminal's foreground process group. 0 while unknown.
 */
pid_t session_link_pid(const struct session_link *link);
pid_t session_link_foreground_pgrp(const struct session_link *link);

/* The session's ID (0 while it's not created) */
uint64_t session_link_id(const struct session_link *link);

/*
 * Whether footd will say with what status its program has exited
 * (control_session_ended()): not an older footd, and not for a session
 * another window has taken over, or that footd is gone for
 */
bool session_link_end_awaited(const struct session_link *link);

/* Whether it runs a command of its own (not just the shell) */
bool session_link_has_command(const struct session_link *link);

/*
 * What runs in a terminal, a session's or not: its first process (the
 * shell), and its foreground process group (0 if unknown)
 */
pid_t terminal_pid(const struct terminal *term);
pid_t terminal_foreground_pgrp(const struct terminal *term);

/* A session's terminal's foreground process group, from its first process (0 if unknown) */
pid_t session_foreground_pgrp(pid_t pid);

/* foot is quitting (or exiting): its windows' sessions keep running */
void sessions_detach_all(void);

/*
 * foot quits ending its sessions: those no window is attached to (e.g.
 * the quake terminal's, until it's shown); windows end theirs
 */
void sessions_end_detached(void);

/*
 * Sessions on other machines (over SSH; footd-bridge.h). The next
 * session_link_new() runs on 'host' (NULL: here); a window's: where it
 * runs (NULL: here). An older footd can't have them (it was started by
 * an older foot, and runs until its sessions have ended).
 */
void sessions_create_next_on(const char *host);

/*
 * The same, for what a program on 'host' asks for (foot @ launch,
 * there): in 'cwd' there (NULL: its user's home), and there only. If
 * there's no session to be had, there's no terminal either: never one
 * that runs it on this Mac instead.
 */
void sessions_create_next_there(const char *host, const char *cwd);

/*
 * foot @ from a session's program, through footd (COMMAND): the
 * terminal that shows the session, or NULL; and the answer to it
 * ('last': else, more of its output follows). control.m's.
 */
struct terminal *sessions_terminal(uint64_t id);
bool sessions_command_answer(uint64_t request, bool last, int status,
                             const void *output, size_t len, const char *error);
const char *session_link_host(const struct session_link *link);
bool sessions_remote_supported(void);

/*
 * footd is removed from 'host' (where foot installed it, when a window
 * was opened there): its sessions there end, and their windows close.
 * 'done' is called once it's done ('error' NULL: removed). False:
 * footd can't (an older one), or isn't connected.
 */
bool sessions_uninstall(const char *host,
                        void (*done)(const char *host, const char *error, void *data),
                        void *data);

/*
 * The other machines footd has had sessions on, and how its connections
 * to them are (Shell > Connections)
 */
struct session_remote_port {
    uint16_t port;          /* There */
    uint16_t local_port;    /* Here */
};

struct session_remote {
    char *host;
    uint8_t state;      /* enum session_remote_state (session-protocol.h) */
    uint32_t sessions;
    char *detail;       /* Why it can't connect, or the machine's system; NULL: none */

    /* Its ports that are open here (sessions_open_port()) */
    struct session_remote_port *ports;
    size_t port_count;
};

/*
 * 'changed' gets them now (if footd runs), and whenever they change;
 * none once footd is gone. NULL: no longer. Not with an older footd.
 */
void sessions_watch_remotes(
    struct fdm *fdm,
    void (*changed)(const struct session_remote *remotes, size_t count, void *data),
    void *data);

/*
 * Another machine's ports, as ports of this Mac (footd-ports.h): a web
 * server started in a window there is opened in the browser here, its
 * database is reached by the programs here. footd listens here (for
 * this Mac only), until nothing needs the connection to the machine
 * any more. Not with an older footd.
 */
bool sessions_ports_supported(void);

/*
 * 'port' of the machine 'link's session runs on is opened here. 'done'
 * gets the port it is here (the same, if that was free), or 0 and why
 * not. 'term': the link's terminal; NULL if it's gone meanwhile (all
 * that's left to do then is to free 'data'). False: it can't be asked
 * for (a session here, or an older footd); 'done' isn't called.
 */
typedef void (*sessions_port_cb)(struct terminal *term, uint16_t port, const char *error,
                                 void *data);
bool sessions_open_port(struct session_link *link, uint16_t port, sessions_port_cb done,
                        void *data);

/* No longer (it's closed by itself with the connection to the machine) */
void sessions_close_port(const char *host, uint16_t port);

/* A port a program listens on, there */
struct session_port {
    uint16_t port;
    char *program;      /* NULL: unknown (another user's) */
    bool own;           /* The user's own program */
};

/*
 * The ports programs listen on, on the machine 'link's session runs on
 * (the user's own first), or why they aren't known. As above.
 */
typedef void (*sessions_ports_cb)(struct terminal *term, const struct session_port *ports,
                                  size_t count, const char *error, void *data);
bool sessions_list_ports(struct session_link *link, sessions_ports_cb done, void *data);

/*
 * A file for the machine 'link's session runs on (footd-upload.h; for
 * upload.m), in pieces: sessions_upload_begin() says its name there
 * (0: it can't be sent), sessions_upload_send() sends a piece ('last':
 * that's all of it; false: it's given up), and 'answered' is called
 * for each one that's written: at the end ('done') with where the file
 * is there, or with an 'error' (the upload is over then).
 */
typedef void (*sessions_upload_cb)(uint64_t upload, bool done, const char *path,
                                   const char *error, void *data);
bool sessions_upload_supported(void);
uint64_t sessions_upload_begin(struct session_link *link, const char *name,
                               sessions_upload_cb answered, void *data);
bool sessions_upload_send(uint64_t upload, const void *data, size_t len, bool last);
void sessions_upload_cancel(uint64_t upload);

/*
 * Logging in to other machines: ssh asks (e.g. for a password; footd
 * passes it on). 'ask' asks ('confirm': yes or no, else a secret;
 * 'again': the last answer was wrong), and sessions_answer() answers
 * ('ok' false: refused). 'asked': it isn't to be answered any more
 * (e.g. ssh gave up). Without them, nothing is answered.
 */
void sessions_set_login(
    void (*ask)(uint64_t id, const char *host, const char *prompt, bool confirm, bool again,
                void *data),
    void (*asked)(uint64_t id, void *data),
    void *data);
void sessions_answer(uint64_t id, bool ok, const char *answer);

/* foot exits: the connection to footd is closed (once the terminals are gone) */
void sessions_fini(void);

/*
 * Restoring: the sessions no window is attached to (and the layout of
 * the windows, from the last foot)
 */
struct session_info {
    uint64_t id;
    bool attached;
    pid_t pid;
    char *title;

    /*
     * Kept by the footd before (the Mac restarted): not running. The
     * terminal that attaches to it (sessions_attach_next()) creates it
     * again instead: a new shell, in the directory the old one was in,
     * below what it showed.
     */
    bool kept;
};

struct session_list {
    struct session_info *sessions;
    size_t count;
    void *layout;
    size_t layout_len;
};

/* Asks footd (if it's running; it isn't started for this) */
bool sessions_list(struct fdm *fdm, struct session_list *list);
void session_list_free(struct session_list *list);

/*
 * The next terminal (session_link_new()) attaches to the session 'id',
 * instead of creating one. With 'hold', it doesn't before
 * sessions_release(): until the window has its final size (it isn't
 * resized after it got the session's state).
 */
void sessions_attach_next(uint64_t id, bool hold);
void sessions_release(void);

/* The windows' layout, for the next foot (sessions_list()) */
void sessions_set_layout(const void *layout, size_t len);
