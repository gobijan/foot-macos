#pragma once

/*
 * What a terminal's programs say about themselves: that they work (and
 * how far they are), wait for the user, are done, or failed. For who
 * isn't looking at that terminal: its tab shows it, the Dock counts
 * the ones that wait, and foot @ ls and events tell it (status-view.m).
 *
 * Programs report it with OSC 7501 (the program status protocol,
 * https://www.superlogical.com/rex/docs/build/program-status.md, as of
 * its revision 0.4):
 *
 *   OSC 7501 ; state=blocked:kind=permission:app=terraform:msg=<base64> ST
 *
 * - state: idle, working, done, blocked or error; clear removes
 * - id: which of the program's tasks (build/test: a task of build's);
 *   none: the program itself
 * - kind (blocked): permission, question or auth
 * - progress (working, blocked): 0 to 100
 * - app: the program's name, to tell by (cargo, claude-code)
 * - title, msg: a label for the task, and a line of text, as base64
 *
 * A report replaces what was said for its ID before. OSC 7501 ; ? asks
 * whether the terminal knows it. foot @ status makes one for a program
 * that has no terminal to write to (an agent's commands): control.m.
 *
 * OSC 9;4 (ConEmu's progress, which more programs send) is taken for
 * the program itself, until there's an OSC 7501 report.
 *
 * What works or waits is forgotten at the next prompt of the shell's
 * (OSC 133;A) and when the terminal's program exits. What's done or
 * failed stays until it has been seen: status_seen().
 *
 * footd has it for its sessions too (it's part of a window's snapshot).
 */

#include <stdbool.h>
#include <stddef.h>

struct terminal;
struct status;

enum status_state {
    STATUS_NONE,
    STATUS_IDLE,
    STATUS_WORKING,
    STATUS_DONE,
    STATUS_BLOCKED,
    STATUS_ERROR,
};

enum status_kind {
    STATUS_KIND_NONE,
    STATUS_KIND_PERMISSION,
    STATUS_KIND_QUESTION,
    STATUS_KIND_AUTH,
};

/* What's said, for one ID. The strings: NULL if there's none */
struct status_record {
    char *id;                /* "": the program itself */
    enum status_state state;
    enum status_kind kind;
    int progress;            /* -1: not known */
    char *app;
    char *title;
    char *msg;

    bool progress_only;      /* OSC 9;4's */
    bool quiet;              /* From a snapshot: the user has been told before */
    unsigned long serial;    /* The later one's is larger */
};

const char *status_state_name(enum status_state state);
const char *status_kind_name(enum status_kind kind);

/*
 * The terminal's status, as one: the most urgent of its records (who
 * waits, before what failed, what works, and what's done; the latest of
 * those). Its strings are the terminal's: until its status changes.
 * False: there's none.
 */
bool status_get(const struct terminal *term, struct status_record *status);

/* All of them, in the order they were first reported in */
size_t status_records(const struct terminal *term, const struct status_record **records);

/*
 * The user has seen the terminal: what's done or failed is forgotten.
 * Whether there was something. (status_changed() isn't called)
 */
bool status_seen(struct terminal *term);

/* The terminal's program has exited */
void status_exited(struct terminal *term);

/*
 * The terminal's status is another ('quiet': a snapshot's): whether
 * that's something to tell who isn't looking (a program starts to wait
 * for the user, is done, or failed; not progress alone, OSC 9;4), once.
 * Then, how a notification says it: '*title', and '*body' (to free):
 * the terminal's title, and what the program says.
 */
bool status_to_tell(struct terminal *term, bool quiet, const char **title, char **body);

/* For a window's snapshot: the control sequences that say the same (malloc:ed) */
char *status_snapshot(const struct terminal *term);

void status_free(struct status *status);

/*
 * The platform's (status-view.m; nothing in footd, headless.c): the
 * terminal's status is another. 'quiet': it's a snapshot's, nothing to
 * tell the user of.
 */
void status_changed(struct terminal *term, bool quiet);
