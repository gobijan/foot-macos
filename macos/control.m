#import "app.h"

#include <errno.h>
#include <fcntl.h>
#include <libproc.h>
#include <string.h>
#include <unistd.h>

#include <sys/socket.h>
#include <sys/epoll.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <sys/wait.h>

#include <tllist.h>

#define LOG_MODULE "control"
#define LOG_ENABLE_DBG 0
#include "log.h"
#include "control.h"
#include "fdm.h"
#include "ports.h"
#include "selection.h"
#include "session.h"
#include "session-protocol.h"
#include "status.h"
#include "terminal.h"
#include "url-mode.h"
#include "util.h"
#include "xmalloc.h"
#import "split-view.h"
#import "view.h"

/*
 * Remote control (control.h): the application's side. foot @ COMMAND
 * connects, sends its arguments, and gets the command's output.
 *
 * A terminal is a pane (struct wl_window), known by a number that it
 * keeps while it's open. Without --id, or --match, a command is for the
 * terminal it was called in (terminal_of()): a program's commands are
 * for where it runs, whatever the user looks at meanwhile. Called
 * elsewhere (a script with a hot key of its own), or with --focused,
 * it's for the focused one: the key window's, or else the frontmost
 * window's.
 *
 * commands and run are the menus' items, as the command palette has
 * them (palette.m), for that terminal: what can be chosen there can be
 * run from a script.
 *
 * wait (and launch --wait) is answered later: once the terminal's
 * program has exited, with its exit status (waiters). That's known
 * when all its output is there too: get-text has it, if the terminal
 * stays (--hold).
 *
 * events isn't answered at all: its client is told what happens in the
 * terminals, a line of JSON each (CONTROL_MSG_OUTPUT), until it's gone
 * (watchers).
 */

struct client {
    struct session_conn conn;
    pid_t pid;      /* foot @'s (0: not known) */

    /*
     * Not on the socket: asked through footd, by a program in a session
     * (control_session_command()), and answered that way
     */
    bool via_footd;
    bool cancelled;     /* Cancelled before the queued client_serve() ran */
    uint64_t request;   /* footd's number for it */
    uint64_t session;   /* The session it's called in */
};

static struct {
    struct fdm *fdm;
    struct wayland *wayl;
    int listen_fd;
    char *path;
    uint32_t last_id;

    /* The terminal the command that's run was called in, if any */
    struct terminal *caller;

    /*
     * Called on another machine (through footd): for the terminals of
     * that machine only (in_scope()), and what's the Mac's own isn't
     * for it (the menus)
     */
    bool scoped;

    /* The command's client, and whether it's answered later (a waiter) */
    struct client *client;
    bool waits;
} control = {.listen_fd = -1};

/*
 * A client that's answered once a terminal's program has exited. Its
 * terminal may be gone before the status is known: a session's is
 * footd's to say (control_session_ended()), around when its window's
 * socket is closed.
 */
struct waiter {
    struct client *client;
    uint32_t id;        /* The terminal's; 0: it's gone */
    uint64_t session;   /* Then: its session's, which footd says the status of */
    uint32_t printed;   /* launch --wait: the ID, as its output (0: none) */
};

static tll(struct waiter) waiters;

/* A client that's told what happens in the terminals (events) */
struct watcher {
    struct client *client;
    uint32_t *ids;      /* In these only (NULL: in all of them) */
    size_t count;
    char *host;         /* Called on another machine: in that one's only (NULL: in all) */
    bool writing;
};

static tll(struct watcher) watchers;

/* via_footd requests queued onto the run loop, not yet in client_serve() */
static tll(struct client *) pending_commands;

/* Chunk size for large replies, well below SESSION_MAX_PAYLOAD (16 MiB) */
#define REPLY_CHUNK (1024 * 1024)

/* One that doesn't read what it's told isn't told for ever */
#define WATCHER_MAX_OUTPUT (4 * 1024 * 1024)

struct reply {
    int status;
    NSData *output;
    NSString *error;
};

static void waiter_add(struct terminal *term, uint32_t printed);
static void event(struct terminal *term, NSString *name, NSDictionary *more);

static struct reply
failed(NSString *error)
{
    return (struct reply){.status = EXIT_FAILURE, .error = error};
}

static struct reply
succeeded(NSData *output)
{
    return (struct reply){.status = EXIT_SUCCESS, .output = output};
}

/* Not all of a terminal's text is valid UTF-8 (e.g. a title) */
static NSString *
string(const char *s)
{
    NSString *str = s != NULL ? @(s) : nil;
    return str != nil ? str : @"";
}

/* In the order they were opened in */
static void
assign_ids(void)
{
    tll_foreach(control.wayl->terms, it) {
        struct wl_window *win = it->item->window;
        if (win != NULL && win->control_id == 0)
            win->control_id = ++control.last_id;
    }
}

/* The machine it runs on ("": this one) */
static const char *
host_of(const struct terminal *term)
{
    const char *host = term->session != NULL ? session_link_host(term->session) : NULL;
    return host != NULL ? host : "";
}

/* Whether the command that's run may know of it: see control.scoped */
static bool
in_scope(const struct terminal *term)
{
    return !control.scoped ||
        (control.caller != NULL && strcmp(host_of(term), host_of(control.caller)) == 0);
}

static struct terminal *
terminal_with_id(uint32_t id)
{
    /* (0: one that has none yet) */
    tll_foreach(control.wayl->terms, it) {
        const struct wl_window *win = it->item->window;
        if (id != 0 && win != NULL && win->control_id == id &&
            !it->item->shutdown.in_progress)
        {
            return it->item;
        }
    }
    return NULL;
}

/* Its window's focused pane */
static struct terminal *
focused_in(NSWindow *window)
{
    if (window == nil)
        return NULL;

    tll_foreach(control.wayl->terms, it) {
        struct wl_window *win = it->item->window;
        if (win == NULL || win->nswindow != (__bridge void *)window ||
            it->item->shutdown.in_progress)
        {
            continue;
        }

        if (((__bridge FootSplitView *)win->splits).focused == win)
            return it->item;
    }
    return NULL;
}

static struct terminal *
focused_terminal(void)
{
    struct terminal *term = focused_in(NSApp.keyWindow);
    if (term == NULL)
        term = focused_in(NSApp.mainWindow);

    /* foot isn't in front: its frontmost window's */
    for (NSWindow *window in NSApp.orderedWindows) {
        if (term != NULL)
            break;
        term = focused_in(window);
    }
    return term;
}

static bool
process_info(pid_t pid, struct proc_bsdinfo *info)
{
    return pid > 0 &&
        proc_pidinfo(pid, PROC_PIDTBSDINFO, 0, info, sizeof(*info)) == (int)sizeof(*info);
}

/*
 * The terminal a process runs in, if any: the one whose program (the
 * shell) has the same controlling terminal. A process without one (some
 * programs run others in a session of their own: setsid()), or with
 * another (script), is in the terminal whose program it descends from.
 *
 * Not on other machines (their programs have no PID here), and not
 * through what has a terminal and a server of its own in between
 * (tmux, ssh to this Mac): those are in no terminal of foot's.
 */
static struct terminal *
terminal_of(pid_t pid)
{
    struct proc_bsdinfo info;
    if (!process_info(pid, &info))
        return NULL;

    if (info.e_tdev != (uint32_t)NODEV) {
        tll_foreach(control.wayl->terms, it) {
            struct terminal *term = it->item;
            struct proc_bsdinfo program;
            if (term->window != NULL && !term->shutdown.in_progress &&
                process_info(terminal_pid(term), &program) &&
                program.e_tdev == info.e_tdev)
            {
                return term;
            }
        }
    }

    /* (Not forever, should the parents ever be a circle) */
    for (int i = 0; i < 64 && pid > 1; i++) {
        tll_foreach(control.wayl->terms, it) {
            struct terminal *term = it->item;
            if (term->window != NULL && !term->shutdown.in_progress &&
                terminal_pid(term) == pid)
            {
                return term;
            }
        }

        if (!process_info(pid, &info))
            break;
        pid = (pid_t)info.pbi_ppid;
    }
    return NULL;
}

/* An ID is a number, and nothing else */
static uint32_t
parse_id(NSString *value)
{
    const char *s = value.UTF8String;
    if (s == NULL || s[0] < '0' || s[0] > '9')
        return 0;

    errno = 0;
    char *end;
    const unsigned long long id = strtoull(s, &end, 10);
    return errno == 0 && *end == '\0' && id <= UINT32_MAX ? (uint32_t)id : 0;
}

/*
 * A program that isn't in the focused terminal is in the background:
 * what it opens, and what it runs of the menus, leaves the focus with
 * the terminal the user is at (foot @ focus is how it takes it).
 */
static bool
in_background(void)
{
    return control.caller != NULL && control.caller != focused_terminal();
}

/* What runs in it: its foreground process' name (not on other machines) */
static NSString *
program_of(const struct terminal *term)
{
    const pid_t pids[] = {terminal_foreground_pgrp(term), terminal_pid(term)};
    for (size_t i = 0; i < ALEN(pids); i++) {
        char name[2 * MAXCOMLEN + 1];
        if (pids[i] > 0 && proc_name(pids[i], name, sizeof(name)) > 0)
            return string(name);
    }
    return @"";
}

/*
 * What the terminal's programs say about themselves (status.h), for ls
 * and events: the most urgent of it; nil: nothing
 */
static NSDictionary *
status_of(const struct terminal *term)
{
    struct status_record status;
    if (!status_get(term, &status))
        return nil;

    NSMutableDictionary *entry = [NSMutableDictionary dictionary];
    entry[@"state"] = @(status_state_name(status.state));
    if (status.kind != STATUS_KIND_NONE)
        entry[@"kind"] = @(status_kind_name(status.kind));
    if (status.progress >= 0)
        entry[@"progress"] = @(status.progress);
    if (status.id[0] != '\0')
        entry[@"task"] = string(status.id);
    if (status.app != NULL)
        entry[@"app"] = string(status.app);
    if (status.title != NULL)
        entry[@"label"] = string(status.title);
    if (status.msg != NULL)
        entry[@"message"] = string(status.msg);
    return entry;
}

/* --match's FIELD:REGEX; the regular expression is searched for in the field */
static bool
matches(const struct terminal *term, NSString *field, NSRegularExpression *regex)
{
    const struct wl_window *win = term->window;
    NSString *value;

    if ([field isEqualToString:@"id"])
        value = [NSString stringWithFormat:@"%u", win->control_id];
    else if ([field isEqualToString:@"title"])
        value = string(win->fixed_title != NULL ? win->fixed_title : term->window_title);
    else if ([field isEqualToString:@"cwd"])
        value = string(term->cwd);
    else if ([field isEqualToString:@"program"])
        value = program_of(term);
    else if ([field isEqualToString:@"status"]) {
        NSDictionary *status = status_of(term);
        value = status != nil ? status[@"state"] : @"";
    } else {
        const char *host = term->session != NULL ? session_link_host(term->session) : NULL;
        value = string(host);
    }

    /* An ID is that one, not one that has it */
    if ([field isEqualToString:@"id"])
        return [value isEqualToString:regex.pattern];

    return [regex firstMatchInString:value options:0
                               range:NSMakeRange(0, value.length)] != nil;
}

/*
 * --id=ID and --match=FIELD:REGEX (or with the value as the next
 * argument), --self and --focused, removed from 'args': the terminals
 * that are meant, in the order they were opened in. Without these
 * options, it's the one the command was called in; called elsewhere,
 * the focused one. Returns nil, with an error, if there's none.
 */
static NSArray<NSValue *> *
targets(NSMutableArray<NSString *> *args, NSString **error)
{
    NSMutableArray<NSValue *> *terms = [NSMutableArray array];

    for (NSUInteger i = 0; i < args.count; i++) {
        if ([args[i] isEqualToString:@"--"])
            break;

        const bool self = [args[i] isEqualToString:@"--self"];
        if (self || [args[i] isEqualToString:@"--focused"]) {
            [args removeObjectAtIndex:i];

            struct terminal *term = self ? control.caller : focused_terminal();
            if (term == NULL) {
                *error = self
                    ? @"--self: not called in a terminal of foot's (on this Mac)"
                    : @"there is no terminal";
                return nil;
            }
            if (!in_scope(term)) {
                *error = @"--focused: the focused terminal isn't one of this machine's";
                return nil;
            }
            return @[[NSValue valueWithPointer:term]];
        }

        NSString *option = nil, *value = nil;
        for (NSString *name in @[@"--id", @"--match"]) {
            if ([args[i] hasPrefix:[name stringByAppendingString:@"="]]) {
                option = name;
                value = [args[i] substringFromIndex:name.length + 1];
                [args removeObjectAtIndex:i];
            } else if ([args[i] isEqualToString:name] && i + 1 < args.count) {
                option = name;
                value = args[i + 1];
                [args removeObjectsInRange:NSMakeRange(i, 2)];
            }
            if (option != nil)
                break;
        }
        if (option == nil)
            continue;

        if ([option isEqualToString:@"--id"]) {
            struct terminal *term = terminal_with_id(parse_id(value));
            if (term == NULL || !in_scope(term)) {
                *error = [NSString stringWithFormat:
                    @"%@: no terminal with this ID (see foot @ ls)", value];
                return nil;
            }
            return @[[NSValue valueWithPointer:term]];
        }

        const NSRange colon = [value rangeOfString:@":"];
        NSString *field = colon.location != NSNotFound ? [value substringToIndex:colon.location] : @"";
        if (![@[@"id", @"title", @"cwd", @"program", @"host", @"status"] containsObject:field]) {
            *error = [NSString stringWithFormat:
                @"--match %@: it's FIELD:REGEX, with id, title, cwd, program, host or status",
                value];
            return nil;
        }

        NSRegularExpression *regex = [NSRegularExpression
            regularExpressionWithPattern:[value substringFromIndex:colon.location + 1]
                                 options:0 error:NULL];
        if (regex == nil) {
            *error = [NSString stringWithFormat:@"--match %@: not a regular expression", value];
            return nil;
        }

        tll_foreach(control.wayl->terms, it) {
            if (it->item->window != NULL && !it->item->shutdown.in_progress &&
                in_scope(it->item) && matches(it->item, field, regex))
            {
                [terms addObject:[NSValue valueWithPointer:it->item]];
            }
        }

        if (terms.count == 0) {
            *error = [NSString stringWithFormat:@"--match %@: no such terminal (see foot @ ls)", value];
            return nil;
        }
        return terms;
    }

    struct terminal *term = control.caller != NULL ? control.caller : focused_terminal();
    if (term == NULL) {
        *error = @"there is no terminal";
        return nil;
    }
    return @[[NSValue valueWithPointer:term]];
}

/* For what one terminal does: the first of them */
static bool
target(NSMutableArray<NSString *> *args, struct terminal **term, NSString **error)
{
    NSArray<NSValue *> *terms = targets(args, error);
    *term = terms != nil ? terms[0].pointerValue : NULL;
    return terms != nil;
}

/* All of them; with --id, or --match, those */
static struct reply
ls(NSMutableArray<NSString *> *args)
{
    NSArray<NSValue *> *only = nil;
    if (args.count > 0) {
        NSString *error;
        only = targets(args, &error);
        if (only == nil)
            return failed(error);
        if (args.count > 0)
            return failed([NSString stringWithFormat:@"ls: %@: unknown option", args[0]]);
    }

    const struct terminal *focused = focused_terminal();
    NSMutableArray *list = [NSMutableArray array];

    tll_foreach(control.wayl->terms, it) {
        const struct terminal *term = it->item;
        const struct wl_window *win = term->window;
        if (win == NULL || term->shutdown.in_progress || !in_scope(term))
            continue;
        if (only != nil && ![only containsObject:[NSValue valueWithPointer:term]])
            continue;

        NSMutableDictionary *entry = [NSMutableDictionary dictionary];
        entry[@"id"] = @(win->control_id);
        entry[@"window"] = @(((__bridge NSWindow *)win->nswindow).windowNumber);
        entry[@"focused"] = term == focused ? @YES : @NO;
        entry[@"self"] = term == control.caller ? @YES : @NO;
        entry[@"title"] = string(win->fixed_title != NULL ? win->fixed_title : term->window_title);
        entry[@"cwd"] = string(term->cwd);
        entry[@"program"] = program_of(term);
        entry[@"columns"] = @(term->cols);
        entry[@"rows"] = @(term->rows);
        if (win->quake)
            entry[@"quake"] = @YES;

        /* What ran in it has exited (--hold: it's still there) */
        if (win->exited) {
            entry[@"exited"] = @YES;
            entry[@"exit_status"] = @(win->exit_code);
        }

        /* What its programs say about themselves, if they do */
        NSDictionary *status = status_of(term);
        if (status != nil)
            entry[@"status"] = status;

        /* A session (footd's): where it runs, if on another machine */
        if (term->session != NULL) {
            entry[@"session"] = [NSString stringWithFormat:@"%016llx",
                                 (unsigned long long)session_link_id(term->session)];
            const char *host = session_link_host(term->session);
            if (host != NULL && host[0] != '\0')
                entry[@"host"] = string(host);
        }

        [list addObject:entry];
    }

    NSMutableData *json = [[NSJSONSerialization
        dataWithJSONObject:list
                   options:NSJSONWritingPrettyPrinted | NSJSONWritingSortedKeys |
                           NSJSONWritingWithoutEscapingSlashes
                     error:NULL] mutableCopy];
    [json appendBytes:"\n" length:1];
    return succeeded(json);
}

/* send-key KEY...: each, in all that match, as if it was pressed there */
static struct reply
send_keys(NSMutableArray<NSString *> *args)
{
    NSString *error;
    NSArray<NSValue *> *terms = targets(args, &error);
    if (terms == nil)
        return failed(error);
    if (args.count == 0)
        return failed(@"send-key: which key? E.g. enter, ctrl+c, shift+tab, up, f5");

    /* All of them, or none */
    for (NSString *key in args) {
        if (!send_key_valid(key.UTF8String)) {
            return failed([NSString stringWithFormat:
                @"send-key: %@: not a key. Modifiers (ctrl, shift, alt, super) and a "
                @"character, or enter, tab, escape, backspace, delete, insert, space, up, "
                @"down, left, right, home, end, page_up, page_down, f1 to f24", key]);
        }
    }

    bool ok = true;
    for (NSValue *term in terms) {
        for (NSString *key in args)
            ok = send_key(term.pointerValue, key.UTF8String) && ok;
    }
    return ok ? succeeded(nil) : failed(@"send-key: the terminal didn't take it");
}

static struct reply
send_text(NSMutableArray<NSString *> *args, NSData *data)
{
    /* All that match */
    NSString *error;
    NSArray<NSValue *> *terms = targets(args, &error);
    if (terms == nil)
        return failed(error);

    /*
     * --paste: as from the clipboard. A program that asked to be told
     * (bracketed paste: shells, editors, agents) gets it as one piece of
     * text, with its lines, not as keys: nothing in it is a Return
     */
    const bool paste = [args containsObject:@"--paste"];
    [args removeObject:@"--paste"];
    if (args.count > 0)
        return failed([NSString stringWithFormat:@"send-text: %@: unknown option", args[0]]);

    bool ok = true;
    for (NSValue *value in terms) {
        struct terminal *term = value.pointerValue;
        if (data.length == 0)
            continue;

        if (!paste)
            ok = term_to_slave(term, data.bytes, data.length) && ok;
        else if (term->is_sending_paste_data)
            ok = false;
        else {
            /* (Its copy: it's the paste's to free) */
            char *text = xmalloc(data.length);
            memcpy(text, data.bytes, data.length);
            selection_drop(tll_length(control.wayl->seats) > 0
                               ? &tll_front(control.wayl->seats) : NULL,
                           term, text, data.length, DATA_OFFER_MIME_TEXT_UTF8);
        }
    }
    return ok ? succeeded(nil) : failed(@"send-text: the terminal didn't take it");
}

static struct reply
get_text(NSMutableArray<NSString *> *args)
{
    struct terminal *term;
    NSString *error;
    if (!target(args, &term, &error))
        return failed(error);

    bool (*extract)(const struct terminal *, char **, size_t *) = &term_view_to_text;
    if (args.count == 1 && [args[0] isEqualToString:@"--scrollback"])
        extract = &term_scrollback_to_text;
    else if (args.count == 1 && [args[0] isEqualToString:@"--command-output"])
        extract = &term_command_output_to_text;
    else if (args.count > 0)
        return failed([NSString stringWithFormat:@"get-text: %@: unknown option", args[0]]);

    char *text = NULL;
    size_t len = 0;
    if (!extract(term, &text, &len)) {
        return failed(extract == &term_command_output_to_text
            ? @"get-text: no command's output (it needs the shell's integration)"
            : @"get-text: failed");
    }

    return succeeded([NSData dataWithBytesNoCopy:text length:len freeWhenDone:YES]);
}

/* View > Change Title's; none: the programs' title again */
/*
 * open URL: in the browser, as a click on it in the terminal would. A
 * web page only (programs here have open(1) for all else; ones on other
 * machines get nothing else opened here). One of another machine's own
 * (http://localhost:3000) is opened once its port is open here.
 */
static struct reply
open_url(NSMutableArray<NSString *> *args)
{
    struct terminal *term;
    NSString *error;
    if (!target(args, &term, &error))
        return failed(error);
    if (args.count != 1)
        return failed(@"open: it's one URL");

    NSString *raw = args[0];
    if ([raw rangeOfCharacterFromSet:NSCharacterSet.whitespaceAndNewlineCharacterSet].location != NSNotFound ||
        [raw rangeOfCharacterFromSet:NSCharacterSet.controlCharacterSet].location != NSNotFound)
    {
        return failed([NSString stringWithFormat:
            @"open: %@: not a web page's address (http, https)", raw]);
    }

    NSURL *url = [NSURL URLWithString:raw];
    NSString *scheme = url.scheme.lowercaseString;
    if (url == nil || url.host.length == 0 ||
        !([scheme isEqualToString:@"http"] || [scheme isEqualToString:@"https"]))
    {
        return failed([NSString stringWithFormat:
            @"open: %@: not a web page's address (http, https)", raw]);
    }

    /* (With [url]'s launch, as urls_launch(): ports_open_url() is for that one only) */
    const struct config_spawn_template *launch = term->url.launch;
    term->url.launch = &term->conf->url.launch;
    const bool there = ports_open_url(term, args[0].UTF8String);
    term->url.launch = launch;

    if (there || urls_launch(term, args[0].UTF8String))
        return succeeded(nil);
    return failed(@"open: failed to open it");
}

static struct reply
set_title(NSMutableArray<NSString *> *args)
{
    NSString *error;
    NSArray<NSValue *> *terms = targets(args, &error);
    if (terms == nil)
        return failed(error);

    if (args.count > 0 && [args[0] isEqualToString:@"--"])
        [args removeObjectAtIndex:0];

    for (NSValue *term in terms) {
        window_set_fixed_title(((struct terminal *)term.pointerValue)->window,
                               [args componentsJoinedByString:@" "].UTF8String);
    }
    return succeeded(nil);
}

/*
 * status STATE [--progress=N] [--kind=KIND] [TEXT...]: how the
 * terminal's program is doing, as if it had said so itself (an OSC 7501
 * report; status.h). For a program that has no terminal to write to:
 * an agent's commands. A session's terminal in footd is told too.
 */
static struct reply
set_status(NSMutableArray<NSString *> *args)
{
    NSString *error;
    NSArray<NSValue *> *terms = targets(args, &error);
    if (terms == nil)
        return failed(error);

    NSString *state = args.count > 0 ? args[0] : @"";
    if (![@[@"working", @"blocked", @"done", @"error", @"idle", @"clear"] containsObject:state]) {
        return failed(@"status: it's status STATE [TEXT...], with working, blocked, done, "
                      @"error, idle or clear");
    }
    [args removeObjectAtIndex:0];

    NSMutableString *report = [NSMutableString stringWithFormat:@"state=%@", state];
    while (args.count > 0 && [args[0] hasPrefix:@"--"]) {
        NSString *option = args[0];
        [args removeObjectAtIndex:0];
        if ([option isEqualToString:@"--"])
            break;

        if ([option hasPrefix:@"--progress="]) {
            NSScanner *scanner = [NSScanner scannerWithString:[option substringFromIndex:11]];
            scanner.charactersToBeSkipped = nil;
            NSInteger progress;
            if (![scanner scanInteger:&progress] || !scanner.atEnd || progress < 0 || progress > 100) {
                return failed([NSString stringWithFormat:
                    @"status: %@: it's --progress=0 to 100", option]);
            }
            [report appendFormat:@":progress=%ld", (long)progress];
        } else if ([option hasPrefix:@"--kind="]) {
            NSString *kind = [option substringFromIndex:7];
            if (![@[@"permission", @"question", @"auth"] containsObject:kind]) {
                return failed([NSString stringWithFormat:
                    @"status: %@: it's --kind=permission, question or auth", option]);
            }
            [report appendFormat:@":kind=%@", kind];
        } else
            return failed([NSString stringWithFormat:@"status: %@: unknown option", option]);
    }

    /* What, or why: a line of text */
    NSString *text = [args componentsJoinedByString:@" "];
    if (text.length > 0) {
        NSData *bytes = [text dataUsingEncoding:NSUTF8StringEncoding];
        if (bytes.length > 2048)
            return failed(@"status: the text is too long (2048 bytes at most)");
        if ([text rangeOfCharacterFromSet:NSCharacterSet.controlCharacterSet].location != NSNotFound)
            return failed(@"status: the text is one line");
        [report appendFormat:@":msg=%@", [bytes base64EncodedStringWithOptions:0]];
    }

    for (NSValue *value in terms) {
        struct terminal *term = value.pointerValue;
        /* Tell footd first: on a focused terminal, wayl_program_status() sends SEEN */
        session_link_status(term->session, report.UTF8String);
        wayl_program_status(term, report.UTF8String);
    }
    return succeeded(nil);
}

/*
 * launch [OPTIONS] [COMMAND...]: a new terminal, in a window, a tab or
 * a split, next to the terminal that's meant. 'data' is the client's
 * environment (each variable ends with a NUL): the command's, as with
 * footclient. Prints the new terminal's ID. It has the focus, unless
 * the caller is in the background, or with --keep-focus.
 */
static struct reply
launch(NSMutableArray<NSString *> *args, NSData *data)
{
    /* The options end where the command begins */
    NSMutableArray<NSString *> *options = [NSMutableArray array];
    while (args.count > 0 && [args[0] hasPrefix:@"--"]) {
        NSString *option = args[0];
        [args removeObjectAtIndex:0];
        if ([option isEqualToString:@"--"])
            break;
        [options addObject:option];

        /* --id ID */
        if (([option isEqualToString:@"--id"] || [option isEqualToString:@"--match"]) &&
            args.count > 0)
        {
            [options addObject:args[0]];
            [args removeObjectAtIndex:0];
        }
    }

    /* Without terminals, there's still a new window */
    struct terminal *near = NULL;
    NSString *error;
    const bool chosen = [options indexOfObjectPassingTest:^BOOL(NSString *o, NSUInteger i, BOOL *s) {
        return [o hasPrefix:@"--id"] || [o hasPrefix:@"--match"] ||
            [o isEqualToString:@"--self"] || [o isEqualToString:@"--focused"];
    }] != NSNotFound;
    if (!target(options, &near, &error) && (chosen || tll_length(control.wayl->terms) > 0))
        return failed(error);

    enum launch_type type = LAUNCH_WINDOW;
    enum split_dir dir = SPLIT_RIGHT;
    NSString *cwd = nil, *client_cwd = nil, *title = nil;
    bool hold = false;
    bool wait = false;
    bool keep_focus = in_background();

    for (NSString *option in options) {
        NSString *value = [option substringFromIndex:
            MIN(option.length, [option rangeOfString:@"="].location + 1)];

        if ([option isEqualToString:@"--type=window"])
            type = LAUNCH_WINDOW;
        else if ([option isEqualToString:@"--type=tab"])
            type = LAUNCH_TAB;
        else if ([option isEqualToString:@"--type=split"])
            type = LAUNCH_SPLIT;
        else if ([option isEqualToString:@"--direction=right"])
            dir = SPLIT_RIGHT;
        else if ([option isEqualToString:@"--direction=down"])
            dir = SPLIT_DOWN;
        else if ([option isEqualToString:@"--direction=left"])
            dir = SPLIT_LEFT;
        else if ([option isEqualToString:@"--direction=up"])
            dir = SPLIT_UP;
        else if ([option hasPrefix:@"--cwd="])
            cwd = value;
        else if ([option hasPrefix:@"--client-cwd="])
            client_cwd = value;
        else if ([option hasPrefix:@"--title="])
            title = value;
        else if ([option isEqualToString:@"--hold"])
            hold = true;
        else if ([option isEqualToString:@"--keep-focus"])
            keep_focus = true;
        else if ([option isEqualToString:@"--wait"])
            wait = true;
        else
            return failed([NSString stringWithFormat:@"launch: %@: unknown option", option]);
    }

    if (near == NULL && type != LAUNCH_WINDOW)
        return failed(@"launch: there is no terminal for a tab, or a split");
    if (cwd == nil)
        cwd = client_cwd;

    /* The command, and the client's environment */
    const size_t argc = args.count;
    char **argv = xcalloc(argc + 1, sizeof(argv[0]));
    for (size_t i = 0; i < argc; i++)
        argv[i] = xstrdup(args[i].UTF8String);

    size_t env_count = 0;
    const char *bytes = data.bytes;
    const bool have_env = data.length > 0 && bytes[data.length - 1] == '\0';
    for (size_t i = 0; have_env && i < data.length; i++)
        env_count += bytes[i] == '\0';

    const char **envp = xcalloc(env_count + 1, sizeof(envp[0]));
    for (size_t i = 0, n = 0; have_env && n < env_count; i += strlen(bytes + i) + 1)
        envp[n++] = bytes + i;

    /* (Asked on another machine: it runs there, in the directory that's one there) */
    struct terminal *term = app_launch(
        near, type, dir, control.scoped ? host_of(control.caller) : NULL,
        cwd.length > 0 ? (control.scoped ? cwd.UTF8String : cwd.fileSystemRepresentation) : NULL,
        (int)argc, argv, have_env ? envp : NULL, hold, keep_focus);

    for (size_t i = 0; i < argc; i++)
        free(argv[i]);
    free(argv);
    free(envp);

    if (term == NULL || term->window == NULL) {
        return failed(type == LAUNCH_TAB
            ? @"launch: failed (this window has no tabs?)" : @"launch: failed");
    }

    if (title.length > 0)
        window_set_fixed_title(term->window, title.UTF8String);

    assign_ids();

    /* --wait: answered once the command has exited, with its exit status */
    if (wait) {
        waiter_add(term, term->window->control_id);
        return (struct reply){0};
    }

    return succeeded([[NSString stringWithFormat:@"%u\n", term->window->control_id]
                      dataUsingEncoding:NSUTF8StringEncoding]);
}

/*
 * wait: until the terminal's program has exited (not a command of its
 * shell's: the shell). Its exit status is the command's, then.
 */
static struct reply
wait_for(NSMutableArray<NSString *> *args)
{
    struct terminal *term;
    NSString *error;
    if (!target(args, &term, &error))
        return failed(error);
    if (args.count > 0)
        return failed([NSString stringWithFormat:@"wait: %@: unknown option", args[0]]);

    /* It would wait for the shell it's run from */
    if (term == control.caller)
        return failed(@"wait: this is the terminal it's called in (which one? --id, or --match)");

    /* It has already (and is still there: --hold) */
    if (term->window->exited && term->ptmx < 0)
        return (struct reply){.status = term->window->exit_code};

    waiter_add(term, 0);
    return (struct reply){0};
}

/*
 * events: what happens from now on, in all terminals; with --id, or
 * --match, in those there are now
 */
static struct reply
events(NSMutableArray<NSString *> *args)
{
    struct watcher w = {
        .client = control.client,
        .host = control.scoped ? xstrdup(host_of(control.caller)) : NULL,
    };

    if (args.count > 0) {
        NSString *error;
        NSArray<NSValue *> *only = targets(args, &error);
        if (only == nil || args.count > 0) {
            free(w.host);
            return failed(only == nil ? error
                : [NSString stringWithFormat:@"events: %@: unknown option", args[0]]);
        }

        w.ids = xcalloc(only.count, sizeof(w.ids[0]));
        for (NSValue *term in only)
            w.ids[w.count++] = ((struct terminal *)term.pointerValue)->window->control_id;
    }

    tll_push_back(watchers, w);
    control.waits = true;
    return (struct reply){0};
}

/*
 * As the menus' Close, for each of them: asks first, if something runs
 * there; not with --force
 */
static struct reply
close_terminals(NSMutableArray<NSString *> *args)
{
    NSString *error;
    NSArray<NSValue *> *terms = targets(args, &error);
    if (terms == nil)
        return failed(error);
    const bool force = args.count == 1 && [args[0] isEqualToString:@"--force"];
    if (args.count > 0 && !force)
        return failed([NSString stringWithFormat:@"close: %@: unknown option", args[0]]);

    for (NSValue *value in terms) {
        struct terminal *term = value.pointerValue;
        if (force)
            term_shutdown(term);
        else
            window_close(term->window, false);
    }
    return succeeded(nil);
}

static void
focus_terminal(struct terminal *term, bool activate)
{
    struct wl_window *win = term->window;
    NSWindow *window = (__bridge NSWindow *)win->nswindow;

    if (activate) {
        [NSApp activateIgnoringOtherApps:YES];
        [window makeKeyAndOrderFront:nil];
    }
    [(__bridge FootSplitView *)win->splits focusPane:win];
}

static struct reply
focus(NSMutableArray<NSString *> *args)
{
    struct terminal *term;
    NSString *error;
    if (!target(args, &term, &error))
        return failed(error);
    if (args.count > 0)
        return failed([NSString stringWithFormat:@"focus: %@: unknown option", args[0]]);

    focus_terminal(term, true);
    return succeeded(nil);
}

static struct reply
commands(NSMutableArray<NSString *> *args, bool run)
{
    struct terminal *term = NULL;
    NSString *error;

    /* Without terminals, there's still the application's (e.g. New Window) */
    if (!target(args, &term, &error) && tll_length(control.wayl->terms) > 0)
        return failed(error);

    /*
     * In a window of several: the menus' items are for its focused one.
     * To list them, and for a caller in the background, the pane has the
     * focus for that long only
     */
    const bool lent = term != NULL && (!run || in_background());
    FootSplitView *splits = term != NULL ? (__bridge FootSplitView *)term->window->splits : nil;
    struct wl_window *before = splits.focused;

    if (lent)
        [splits lendFocusToPane:term->window];
    else if (term != NULL)
        focus_terminal(term, false);

    NSArray<FootCommand *> *all = palette_commands(
        term != NULL ? (__bridge FootView *)term->window->view : nil);

    struct reply reply;
    if (!run) {
        NSMutableString *out = [NSMutableString string];
        for (FootCommand *command in all) {
            [out appendString:command.title];
            if (command.shortcut.length > 0 || command.checked)
                [out appendFormat:@"\t%@", command.shortcut];
            if (command.checked)
                [out appendString:@"\t✓"];  /* As in the menus: it's on, or the one chosen */
            [out appendString:@"\n"];
        }
        reply = succeeded([out dataUsingEncoding:NSUTF8StringEncoding]);
    } else if (args.count == 0)
        reply = failed(@"run: which command? (see foot @ commands)");
    else {
        NSString *title = [args componentsJoinedByString:@" "];
        reply = failed([NSString stringWithFormat:
            @"run: %@: no such command here (see foot @ commands)", title]);

        for (FootCommand *command in all) {
            if ([command.title caseInsensitiveCompare:title] == NSOrderedSame) {
                /* (A split, a tab or a window it opens) */
                app_keep_focus(lent);
                palette_run(command);
                app_keep_focus(false);
                reply = succeeded(nil);
                break;
            }
        }
    }

    /* (The command may have closed either of them) */
    for (FootView *pane in lent ? splits.panes : @[]) {
        if (pane.win == before) {
            [splits lendFocusToPane:before];
            break;
        }
    }
    return reply;
}

static struct reply
execute(NSMutableArray<NSString *> *args, NSData *data)
{
    if (args.count == 0)
        return failed(@"no command");

    NSString *command = args[0];
    [args removeObjectAtIndex:0];
    assign_ids();

    if ([command isEqualToString:@"ls"])
        return ls(args);
    if ([command isEqualToString:@"send-text"])
        return send_text(args, data);
    if ([command isEqualToString:@"get-text"])
        return get_text(args);
    if ([command isEqualToString:@"focus"])
        return focus(args);
    if ([command isEqualToString:@"set-title"])
        return set_title(args);
    if ([command isEqualToString:@"launch"])
        return launch(args, data);
    if ([command isEqualToString:@"close"])
        return close_terminals(args);
    if ([command isEqualToString:@"send-key"])
        return send_keys(args);
    if ([command isEqualToString:@"open"])
        return open_url(args);
    if ([command isEqualToString:@"status"])
        return set_status(args);
    if ([command isEqualToString:@"wait"])
        return wait_for(args);
    if ([command isEqualToString:@"events"])
        return events(args);
    /* The menus are the Mac's own: not for programs on other machines */
    if (control.scoped && ([command isEqualToString:@"commands"] ||
                           [command isEqualToString:@"run"]))
    {
        return failed([NSString stringWithFormat:
            @"%@: only on the Mac itself (foot's menus aren't for other machines)", command]);
    }

    if ([command isEqualToString:@"commands"])
        return commands(args, false);
    if ([command isEqualToString:@"run"])
        return commands(args, true);

    return failed([NSString stringWithFormat:@"%@: unknown command (see foot @ --help)", command]);
}

static void
client_close(struct client *c)
{
    if (c->via_footd) {
        free(c);
        return;
    }

    fdm_del_no_close(control.fdm, c->conn.fd);
    session_conn_close(&c->conn);
    free(c);
}

/* The rest of the answer, as the client reads it; or the client is gone */
static bool
fdm_reply(struct fdm *fdm, int fd, int events, void *data)
{
    struct client *c = data;

    if ((events & (EPOLLHUP | EPOLLERR)) || !session_conn_flush(&c->conn) ||
        !session_conn_has_output(&c->conn))
    {
        client_close(c);
    }
    return true;
}

/* The client (which the FDM doesn't have) is answered; that's it */
static void
client_answer(struct client *c, struct reply reply)
{
    const uint8_t *bytes = reply.output.bytes;
    size_t len = reply.output.length;

    if (c->via_footd) {
        const uint64_t req = c->request;
        free(c);

        while (len > REPLY_CHUNK) {
            if (!sessions_command_answer(req, false, 0, bytes, REPLY_CHUNK, NULL))
                return;
            bytes += REPLY_CHUNK;
            len -= REPLY_CHUNK;
        }
        sessions_command_answer(req, true, reply.status, bytes, len, reply.error.UTF8String);
        return;
    }

    bool sent = true;
    while (sent && len > REPLY_CHUNK) {
        struct session_msg chunk = {0};
        session_msg_begin(&chunk, CONTROL_MSG_OUTPUT);
        session_msg_blob(&chunk, bytes, REPLY_CHUNK);
        sent = session_conn_send(&c->conn, &chunk, -1);
        session_msg_free(&chunk);
        bytes += REPLY_CHUNK;
        len -= REPLY_CHUNK;
    }

    if (sent) {
        struct session_msg msg = {0};
        session_msg_begin(&msg, CONTROL_MSG_REPLY);
        session_msg_i32(&msg, reply.status);
        session_msg_blob(&msg, bytes, len);
        session_msg_str(&msg, reply.error.UTF8String);
        sent = session_conn_send(&c->conn, &msg, -1);
        session_msg_free(&msg);
    }

    /*
     * What the socket's buffer didn't take (the scrollback may be more)
     * is written as the client reads it: foot doesn't wait for a client
     * that doesn't.
     */
    if (!sent || !session_conn_has_output(&c->conn) ||
        !fdm_add(control.fdm, c->conn.fd, EPOLLOUT, &fdm_reply, c))
    {
        session_conn_close(&c->conn);
        free(c);
    }
}

/*
 * Waiters
 */

static void
waiters_drop(const struct client *c)
{
    tll_foreach(waiters, it) {
        if (it->item.client == c)
            tll_remove(waiters, it);
    }
    tll_foreach(watchers, it) {
        if (it->item.client == c) {
            free(it->item.ids);
            free(it->item.host);
            tll_remove(watchers, it);
        }
    }
}

/* What a watcher wasn't sent yet is, as it reads */
static void
watcher_update(struct watcher *w)
{
    if (w->client->via_footd)
        return;

    const bool writing = session_conn_has_output(&w->client->conn);
    if (writing == w->writing)
        return;

    w->writing = writing;
    if (writing)
        fdm_event_add(control.fdm, w->client->conn.fd, EPOLLOUT);
    else
        fdm_event_del(control.fdm, w->client->conn.fd, EPOLLOUT);
}

/*
 * A client that waits, or watches, has nothing to say: it's gone (e.g.
 * its --timeout; Ctrl+C). Or a watcher reads again.
 */
static bool
fdm_waiter(struct fdm *fdm, int fd, int events, void *data)
{
    struct client *c = data;

    if (!(events & (EPOLLIN | EPOLLHUP | EPOLLERR)) && session_conn_flush(&c->conn)) {
        tll_foreach(watchers, it) {
            if (it->item.client == c)
                watcher_update(&it->item);
        }
        return true;
    }

    waiters_drop(c);
    client_close(c);
    return true;
}

/*
 * Events: a line of JSON for each, with the terminal's ID and what it
 * is ('more': what there's to say about it)
 */
static void
event(struct terminal *term, NSString *name, NSDictionary *more)
{
    if (tll_length(watchers) == 0 || term == NULL || term->window == NULL)
        return;

    @autoreleasepool {
        /* (None: it isn't there yet, for all that's known of it; opened says when) */
        assign_ids();
        const uint32_t id = term->window->control_id;
        if (id == 0)
            return;

        NSMutableDictionary *entry = [NSMutableDictionary dictionaryWithDictionary:
            more != nil ? more : @{}];
        entry[@"event"] = name;
        entry[@"id"] = @(id);

        NSMutableData *line = [[NSJSONSerialization
            dataWithJSONObject:entry
                       options:NSJSONWritingSortedKeys | NSJSONWritingWithoutEscapingSlashes
                         error:NULL] mutableCopy];
        [line appendBytes:"\n" length:1];

        /*
         * Collect via_footd request IDs first: sessions_command_answer()
         * can synchronously disconnect() -> control_sessions_lost(),
         * removing all via_footd watchers mid-iteration.
         */
        tll(uint64_t) footd_reqs = tll_init();

        tll_foreach(watchers, it) {
            struct watcher *w = &it->item;

            bool meant = w->ids == NULL;
            for (size_t i = 0; i < w->count && !meant; i++)
                meant = w->ids[i] == id;
            if (!meant || (w->host != NULL && strcmp(w->host, host_of(term)) != 0))
                continue;

            if (w->client->via_footd) {
                tll_push_back(footd_reqs, w->client->request);
                continue;
            }

            struct session_msg msg = {0};
            session_msg_begin(&msg, CONTROL_MSG_OUTPUT);
            session_msg_blob(&msg, line.bytes, line.length);
            const bool sent = session_conn_send(&w->client->conn, &msg, -1) &&
                              w->client->conn.out.len <= WATCHER_MAX_OUTPUT;
            session_msg_free(&msg);

            if (!sent) {
                struct client *c = w->client;
                free(w->ids);
                free(w->host);
                tll_remove(watchers, it);
                client_close(c);
                continue;
            }
            watcher_update(w);
        }

        tll_foreach(footd_reqs, it) {
            const uint64_t req = it->item;
            if (!sessions_command_answer(req, false, 0, line.bytes, line.length, NULL))
                control_session_command_cancelled(req);
        }
        tll_free(footd_reqs);
    }
}

void
control_terminal_opened(struct terminal *term)
{
    event(term, @"opened", nil);
}

void
control_title_changed(struct terminal *term)
{
    if (term->window == NULL)
        return;

    const struct wl_window *win = term->window;
    event(term, @"title", @{
        @"title": string(win->fixed_title != NULL ? win->fixed_title : term->window_title)});
}

void
wayl_cwd_changed(struct terminal *term)
{
    event(term, @"cwd", @{@"cwd": string(term->cwd)});
}

void
wayl_bell(struct terminal *term)
{
    event(term, @"bell", nil);
}

/* The shell's command: started ('status' NULL), or finished (";0"; not all shells tell) */
void
control_command(struct terminal *term, const char *status)
{
    if (status == NULL)
        event(term, @"command-started", nil);
    else if (status[0] == ';' && status[1] >= '0' && status[1] <= '9')
        event(term, @"command-finished", @{@"exit_status": @(strtol(status + 1, NULL, 10))});
    else
        event(term, @"command-finished", nil);
}

/* (state "none": nothing any more) */
void
control_status(struct terminal *term)
{
    if (tll_length(watchers) == 0)
        return;

    NSDictionary *status = status_of(term);
    event(term, @"status", status != nil ? status : @{@"state": @"none"});
}

void
control_notification(struct terminal *term, const char *title, const char *body)
{
    event(term, @"notification", @{@"title": string(title), @"body": string(body)});
}

/* The command's client waits for the program of 'term' (its ID: 'printed', for launch) */
static void
waiter_add(struct terminal *term, uint32_t printed)
{
    const struct waiter w = {
        .client = control.client,
        .id = term->window->control_id,
        .printed = printed,
    };
    tll_push_back(waiters, w);
    control.waits = true;
}

static void
waiter_answer(const struct waiter *w, bool known, int exit_code)
{
    if (!w->client->via_footd)
        fdm_del_no_close(control.fdm, w->client->conn.fd);

    @autoreleasepool {
        const struct reply reply = {
            .status = known ? exit_code : EXIT_FAILURE,
            .output = w->printed == 0 ? nil
                : [[NSString stringWithFormat:@"%u\n", w->printed]
                      dataUsingEncoding:NSUTF8StringEncoding],
            .error = known ? nil
                : @"the terminal is gone, and with what its program exited isn't known",
        };
        client_answer(w->client, reply);
    }
}

/* Its program has exited, and all its output is there: or it's gone */
static void
waiters_answer(const struct wl_window *win)
{
    tll(struct waiter) ready = tll_init();
    tll_foreach(waiters, it) {
        if (it->item.id != 0 && it->item.id == win->control_id) {
            tll_push_back(ready, it->item);
            tll_remove(waiters, it);
        }
    }
    const int exit_code = win->exit_code;
    tll_foreach(ready, it)
        waiter_answer(&it->item, true, exit_code);
    tll_free(ready);
}

static void
terminal_exited(struct terminal *term, int exit_code)
{
    struct wl_window *win = term->window;
    if (win == NULL || win->exited)
        return;

    win->exited = true;
    win->exit_code = exit_code;
    event(term, @"exited", @{@"exit_status": @(exit_code)});

    /* (What it said it works on, or waits for: no longer) */
    status_exited(term);

    /* (Else: once its output is there, or it's closed) */
    if (term->ptmx < 0)
        waiters_answer(win);
}

void
wayl_program_exited(struct terminal *term, int status)
{
    /*
     * The terminal was closed while its program ran, which ended it:
     * not an exit to tell of. Who waits for it is told that it was
     * closed (control_terminal_closed()), whether the window is gone
     * before the program is, or after it.
     */
    if (term->shutdown.in_progress && (term->window == NULL || !term->window->pty_closed))
        return;

    terminal_exited(term, WIFEXITED(status) ? WEXITSTATUS(status) :
                          WIFSIGNALED(status) ? 128 + WTERMSIG(status) : EXIT_FAILURE);
}

void
wayl_pty_closed(struct terminal *term)
{
    if (term->window == NULL)
        return;

    term->window->pty_closed = true;
    if (term->window->exited)
        waiters_answer(term->window);
}

void
control_session_ended(struct terminal *term, uint64_t id, int exit_code)
{
    if (term != NULL)
        terminal_exited(term, exit_code);

    /* Those whose terminal was closed first */
    tll(struct waiter) ready = tll_init();
    tll_foreach(waiters, it) {
        if (it->item.id == 0 && it->item.session == id) {
            tll_push_back(ready, it->item);
            tll_remove(waiters, it);
        }
    }
    tll_foreach(ready, it)
        waiter_answer(&it->item, true, exit_code);
    tll_free(ready);
}

void
control_session_lost(uint64_t id)
{
    tll(struct waiter) ready = tll_init();
    tll_foreach(waiters, it) {
        if (it->item.id == 0 && it->item.session == id) {
            tll_push_back(ready, it->item);
            tll_remove(waiters, it);
        }
    }
    tll_foreach(ready, it)
        waiter_answer(&it->item, false, 0);
    tll_free(ready);
}

void
control_sessions_lost(void)
{
    tll_foreach(pending_commands, it)
        it->item->cancelled = true;

    tll(struct waiter) ready = tll_init();
    tll_foreach(waiters, it) {
        if (it->item.id == 0) {
            tll_push_back(ready, it->item);
            tll_remove(waiters, it);
        }
    }
    tll_foreach(ready, it)
        waiter_answer(&it->item, false, 0);
    tll_free(ready);

    /* Who asked through footd can't be answered any more */
    for (;;) {
        struct client *gone = NULL;
        tll_foreach(waiters, it) {
            if (it->item.client->via_footd)
                gone = it->item.client;
        }
        tll_foreach(watchers, it) {
            if (it->item.client->via_footd)
                gone = it->item.client;
        }
        if (gone == NULL)
            break;
        waiters_drop(gone);
        client_close(gone);
    }
}

static void client_serve(struct client *c, NSMutableArray<NSString *> *args, NSData *data);

void
control_session_command(uint64_t request, uint64_t session, char *const *argv,
                        const void *data, size_t len)
{
    if (control.listen_fd < 0) {
        sessions_command_answer(request, true, EXIT_FAILURE, NULL, 0,
                                "foot's remote control is off (macos-remote-control=no)");
        return;
    }

    struct client *c = xcalloc(1, sizeof(*c));
    c->conn.fd = -1;
    c->via_footd = true;
    c->request = request;
    c->session = session;
    tll_push_back(pending_commands, c);

    @autoreleasepool {
        NSMutableArray<NSString *> *args = [NSMutableArray array];
        for (char *const *arg = argv; arg != NULL && *arg != NULL; arg++)
            [args addObject:string(*arg)];
        NSData *input = [NSData dataWithBytes:data length:len];

        /* Not within the FDM, which called us: as fdm_client() */
        CFRunLoopPerformBlock(CFRunLoopGetMain(), kCFRunLoopCommonModes, ^{
            tll_foreach(pending_commands, it) {
                if (it->item == c) {
                    tll_remove(pending_commands, it);
                    break;
                }
            }
            if (c->cancelled || control.listen_fd < 0) {
                free(c);
                return;
            }
            client_serve(c, args, input);
        });
        CFRunLoopWakeUp(CFRunLoopGetMain());
    }
}

void
control_session_command_cancelled(uint64_t request)
{
    tll_foreach(pending_commands, it) {
        if (it->item->request == request)
            it->item->cancelled = true;
    }

    struct client *gone = NULL;
    tll_foreach(waiters, it) {
        if (it->item.client->via_footd && it->item.client->request == request)
            gone = it->item.client;
    }
    tll_foreach(watchers, it) {
        if (it->item.client->via_footd && it->item.client->request == request)
            gone = it->item.client;
    }
    if (gone != NULL) {
        waiters_drop(gone);
        client_close(gone);
    }
}

void
control_terminal_closed(struct terminal *term)
{
    const struct wl_window *win = term->window;
    if (win == NULL)
        return;

    event(term, @"closed", nil);
    if (win->control_id == 0)
        return;

    if (win->exited) {
        waiters_answer(win);
        return;
    }

    /* Closed before its program has exited: footd says with what that does, if it can */
    const bool awaited = session_link_end_awaited(term->session);
    tll(struct waiter) failed_waiters = tll_init();
    tll_foreach(waiters, it) {
        if (it->item.id != win->control_id)
            continue;

        if (awaited) {
            it->item.id = 0;
            it->item.session = session_link_id(term->session);
        } else {
            tll_push_back(failed_waiters, it->item);
            tll_remove(waiters, it);
        }
    }
    tll_foreach(failed_waiters, it)
        waiter_answer(&it->item, false, 0);
    tll_free(failed_waiters);
}

/* The client's request ('args' nil: it wasn't one) is run, and answered; that's it */
static void
client_serve(struct client *c, NSMutableArray<NSString *> *args, NSData *data)
{
    @autoreleasepool {
        /*
         * (A command that asks runs others meanwhile: it has found its
         * terminals by then)
         */
        struct client *const outer = control.client;
        struct terminal *const outer_caller = control.caller;
        const bool outer_waits = control.waits;
        const bool outer_scoped = control.scoped;

        /*
         * Asked through footd: called in that session's terminal. On
         * another machine, it's for that machine's terminals
         */
        control.caller = c->via_footd ? sessions_terminal(c->session) : terminal_of(c->pid);
        control.scoped = c->via_footd && control.caller != NULL &&
                         host_of(control.caller)[0] != '\0';
        control.client = c;
        control.waits = false;
        const struct reply reply =
            c->via_footd && control.caller == NULL
                ? failed(@"no window of foot's shows this terminal now")
            : args != nil ? execute(args, data) : failed(@"not a request");
        const bool waits = control.waits;
        control.caller = outer_caller;
        control.scoped = outer_scoped;
        control.client = outer;
        control.waits = outer_waits;

        /*
         * (The FDM has it no more: fdm_client().) One that waits is
         * answered later, or goes: that's all that's heard of it
         * (through footd: its CANCEL)
         */
        if (!waits)
            client_answer(c, reply);
        else if (c->via_footd)
            ;
        else if (!fdm_add(control.fdm, c->conn.fd, EPOLLIN, &fdm_waiter, c)) {
            waiters_drop(c);
            session_conn_close(&c->conn);
            free(c);
        }
    }

    /* What the command changed is drawn */
    app_run_hooks();
}

static bool
fdm_client(struct fdm *fdm, int fd, int events, void *data)
{
    struct client *c = data;

    bool eof;
    const bool ok = session_conn_read(&c->conn, &eof);

    uint32_t type;
    struct session_reader r;
    bool error;
    if (!session_conn_next(&c->conn, &type, &r, &error)) {
        if (!ok || error)
            client_close(c);
        return true;
    }

    char **argv = session_read_strv(&r);
    size_t len;
    const void *bytes = session_read_blob(&r, &len);

    NSMutableArray<NSString *> *args = nil;
    if (type == CONTROL_MSG_REQUEST && r.ok && argv != NULL) {
        args = [NSMutableArray array];
        for (char **arg = argv; *arg != NULL; arg++)
            [args addObject:string(*arg)];
    }
    NSData *input = [NSData dataWithBytes:bytes length:len];
    session_strv_free(argv);

    /*
     * Run once we're back in the run loop, not here: a command may ask
     * (run, with a menu item that shows an alert: that has an event loop
     * of its own), and the FDM, which called us, can't be dispatched
     * from within itself: the terminals' output would end foot. The
     * client waits for its answer; nothing else is read from it.
     */
    fdm_del_no_close(fdm, fd);
    CFRunLoopPerformBlock(CFRunLoopGetMain(), kCFRunLoopCommonModes, ^{
        client_serve(c, args, input);
    });
    CFRunLoopWakeUp(CFRunLoopGetMain());
    return true;
}

static bool
fdm_listen(struct fdm *fdm, int fd, int events, void *data)
{
    int client = accept(fd, NULL, NULL);
    if (client < 0)
        return true;

    /* Only the user's own */
    uid_t uid;
    gid_t gid;
    if (getpeereid(client, &uid, &gid) < 0 || uid != getuid() ||
        fcntl(client, F_SETFD, FD_CLOEXEC) < 0 ||
        fcntl(client, F_SETFL, fcntl(client, F_GETFL) | O_NONBLOCK) < 0)
    {
        close(client);
        return true;
    }

    struct client *c = xcalloc(1, sizeof(*c));
    session_conn_init(&c->conn, client);

    /* Who asks: for the terminal it's in (terminal_of()) */
    socklen_t len = sizeof(c->pid);
    if (getsockopt(client, SOL_LOCAL, LOCAL_PEERPID, &c->pid, &len) < 0)
        c->pid = 0;

    if (!fdm_add(fdm, client, EPOLLIN, &fdm_client, c)) {
        session_conn_close(&c->conn);
        free(c);
    }
    return true;
}

void
control_init(struct fdm *fdm, struct wayland *wayl, bool enabled)
{
    const char *env = getenv("FOOT_CONTROL_SOCKET");
    if (!enabled && (env == NULL || env[0] == '\0'))
        return;

    char *path = control_socket_path();
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    if (path == NULL || strlen(path) >= sizeof(addr.sun_path)) {
        free(path);
        return;
    }
    strcpy(addr.sun_path, path);

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        LOG_ERRNO("failed to create the control socket");
        free(path);
        return;
    }

    /* Another foot's, if it answers; else it's left behind */
    if (connect(fd, (const struct sockaddr *)&addr, sizeof(addr)) == 0) {
        LOG_INFO("%s: another foot listens there", path);
        close(fd);
        free(path);
        return;
    }

    /* (Only a socket: $FOOT_CONTROL_SOCKET may name anything) */
    struct stat st;
    if (lstat(path, &st) == 0 && S_ISSOCK(st.st_mode))
        unlink(path);

    [[NSFileManager defaultManager]
              createDirectoryAtPath:@(path).stringByDeletingLastPathComponent
        withIntermediateDirectories:YES attributes:nil error:NULL];

    const mode_t mask = umask(0077);
    const bool ok =
        bind(fd, (const struct sockaddr *)&addr, sizeof(addr)) == 0 &&
        listen(fd, 16) == 0 &&
        fcntl(fd, F_SETFD, FD_CLOEXEC) == 0 &&
        fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK) == 0;
    umask(mask);

    if (!ok || !fdm_add(fdm, fd, EPOLLIN, &fdm_listen, NULL)) {
        LOG_ERRNO("%s: failed to listen", path);
        close(fd);
        free(path);
        return;
    }

    control.fdm = fdm;
    control.wayl = wayl;
    control.listen_fd = fd;
    control.path = path;
}

void
control_fini(void)
{
    if (control.listen_fd < 0)
        return;

    tll_foreach(pending_commands, it)
        it->item->cancelled = true;
    tll_foreach(waiters, it) {
        client_close(it->item.client);
        tll_remove(waiters, it);
    }
    tll_foreach(watchers, it) {
        client_close(it->item.client);
        free(it->item.ids);
        free(it->item.host);
        tll_remove(watchers, it);
    }

    fdm_del(control.fdm, control.listen_fd);
    unlink(control.path);
    free(control.path);
    control.path = NULL;
    control.listen_fd = -1;
}
