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
 * A connection is one request and its reply, in the session protocol's
 * framing (session-protocol.h). The client (control-client.c) is part
 * of foot's binary, so that there's nothing else to install; the
 * commands themselves are the application's (control.m).
 */

#include <stdbool.h>

/* strv arguments (the command first), blob data (send-text's) */
#define CONTROL_MSG_REQUEST 1

/* i32 exit status, blob output (stdout's), str error (stderr's; may be empty) */
#define CONTROL_MSG_REPLY 2

/* Where foot listens; malloc:ed (NULL: nowhere) */
char *control_socket_path(void);

/* foot @ ...: 'argv' is what follows the @. Returns the exit status */
int control_client(int argc, char *const *argv);

/*
 * The application's side: listens, if 'enabled' (or $FOOT_CONTROL_SOCKET
 * is set: e.g. a test's foot)
 */
struct fdm;
struct wayland;
void control_init(struct fdm *fdm, struct wayland *wayl, bool enabled);
void control_fini(void);
