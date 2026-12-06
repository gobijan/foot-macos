#pragma once

/*
 * Remote control: `foot @ COMMAND` controls the running foot, as
 * `kitty @` does kitty. foot (the application) listens on a socket of
 * its own ($FOOT_CONTROL_SOCKET, or in its Application Support folder;
 * the user's processes only), unless macos-remote-control=no. A command
 * is for the terminal it's called in, as tmux's, WezTerm's and Rex's.
 *
 * It's on by default, as the sockets of tmux, WezTerm and Rex are, and
 * unlike kitty's: programs reach that through the terminal itself,
 * those on other machines too. Nothing in a terminal reaches this
 * socket; only the user's own processes on this Mac do (its mode, and
 * the peer's user ID), which have ssh-agent's socket and the shell's
 * startup files as well. A secret in the terminals' environment
 * wouldn't keep them out: they can read that too.
 *
 * Programs on other machines, in foot's windows there (footd's
 * sessions), ask through footd instead (control_session_command()
 * below): for the terminals of their own machine only, which are
 * theirs anyway. What's this Mac's, or another machine's, isn't
 * theirs to list, read, type into or run.
 *
 * A connection is one request and its reply (wait's: once the
 * terminal's program has exited), in the session protocol's framing
 * (session-protocol.h). The client (control-client.c) is part
 * of foot's binary, so that there's nothing else to install; the
 * commands themselves are the application's (control.m).
 */

#include <stdbool.h>
#include <stdint.h>

/* strv arguments (the command first), blob data (send-text's) */
#define CONTROL_MSG_REQUEST 1

/* i32 exit status, blob output (stdout's), str error (stderr's; may be empty) */
#define CONTROL_MSG_REPLY 2

/* blob: more of the output, as it comes (events'), before the reply */
#define CONTROL_MSG_OUTPUT 3

/* Where foot listens; malloc:ed (NULL: nowhere) */
char *control_socket_path(void);

/*
 * foot @ ...: 'argv' is what follows the @. Returns the exit status.
 *
 * In a session whose window is on another machine ($FOOT_REMOTE,
 * footd-bridge.c), there's no foot here to ask: footd is (the session
 * protocol's COMMAND; $FOOTD_SOCKET, $FOOT_SESSION), which passes it on
 * to the foot that shows the session. That's all footd as `foot` (on
 * machines without foot) does: control_client_via_footd().
 */
int control_client(int argc, char *const *argv);

/*
 * foot @ --notify SESSION TITLE [BODY]: not a command for the running
 * foot, but foot's binary as footd's helper (notify-detached.m; what
 * footd runs: its notify()). -1: it's not that.
 */
int notify_detached(int argc, char *const *argv);
int control_client_via_footd(int argc, char *const *argv);

/*
 * The application's side: listens, if 'enabled' (or $FOOT_CONTROL_SOCKET
 * is set: e.g. a test's foot)
 */
struct fdm;
struct wayland;
void control_init(struct fdm *fdm, struct wayland *wayl, bool enabled);
void control_fini(void);

/*
 * For foot @ wait. footd says (ENDED) that the program of the session
 * 'id' has exited, with 'exit_code': 'term' is its terminal, if there
 * still is one (it stays with --hold; else it closes around then). Or
 * footd is gone, and its sessions with it: nothing of them is heard
 * any more.
 */
struct terminal;
void control_session_ended(struct terminal *term, uint64_t id, int exit_code);
void control_session_lost(uint64_t id);
void control_sessions_lost(void);

/*
 * A key by its name ("ctrl+c", "shift+tab", "up", "f5"), as 'term'
 * would send it to its program if it was pressed there (send-key.c)
 */
bool send_key_valid(const char *spec);
bool send_key(struct terminal *term, const char *spec);

/*
 * foot @ from a program in a session, asked through footd (session.c;
 * answered with sessions_command_answer()): as a request on the socket,
 * called in that session's terminal. On another machine, it's for that
 * machine's terminals only, and what it launches runs there: nothing
 * of another machine's reaches the Mac itself, or other machines.
 * Cancelled: who asked is gone.
 */
void control_session_command(uint64_t request, uint64_t session, char *const *argv,
                             const void *data, size_t len);
void control_session_command_cancelled(uint64_t request);

/* wayl_win_destroy(): the terminal is gone (its window still is its) */
void control_terminal_closed(struct terminal *term);

/*
 * For foot @ events, what else happens in a terminal: it's there (its
 * window is configured), has another title, its shell runs a command
 * (or that has finished, with 'status': OSC 133's, ";0"), a program
 * notifies (OSC 9, 99, 777), or says how it's doing. Its directory and its bell are the
 * core's to tell: wayl_cwd_changed(), wayl_bell() (macos/wayland.h).
 */
void control_terminal_opened(struct terminal *term);
void control_title_changed(struct terminal *term);
void control_command(struct terminal *term, const char *status);
void control_notification(struct terminal *term, const char *title, const char *body);

/* What its programs say about themselves is another (macos/status.h) */
void control_status(struct terminal *term);
