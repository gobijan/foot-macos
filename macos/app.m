#import "app.h"
#include "hints.h"
#import "session-layout.h"
#import "split-view.h"
#import "view.h"

#import <Carbon/Carbon.h>
#import <QuartzCore/QuartzCore.h>

#include <crt_externs.h>
#include <libproc.h>
#include <limits.h>
#include <locale.h>
#include <math.h>
#include <string.h>
#include <unistd.h>

#include <tllist.h>

#define LOG_MODULE "app"
#define LOG_ENABLE_DBG 0
#include "log.h"
#include "config.h"
#include "control.h"
#include "debug.h"
#include "fdm.h"
#include "ime.h"
#include "input.h"
#include "key-binding.h"
#include "render.h"
#include "session.h"
#include "terminal.h"
#include "util.h"
#include "windows.h"
#include "xmalloc.h"

/*
 * The application: NSApplication, with foot's FDM integrated into
 * the main run loop.
 *
 * The FDM's kqueue is watched by a CFFileDescriptor on the main run
 * loop; when it becomes readable, pending events are dispatched
 * without blocking. foot's FDM hooks (which, among other things,
 * render terminals with pending updates) run after each dispatch, and
 * right before the run loop goes to sleep - just like they run before
 * every epoll_wait() on Linux.
 */

@interface FootAppDelegate : NSObject <NSApplicationDelegate, NSMenuDelegate>
@end

static struct {
    struct wayland *wayl;
    uint32_t serial;

    CFFileDescriptorRef fdm_cffd;
    CFRunLoopSourceRef fdm_source;
    CFRunLoopObserverRef observer;

    volatile sig_atomic_t *aborted;
    bool keep_running;
    bool launched_as_app;  /* By launchd (Finder, Dock, open(1)), not a shell */
    bool server;           /* foot --server */
    bool fdm_failed;
    bool running;
    bool terminating;
    bool end_sessions;     /* Quit and End Sessions (Option+Cmd+Q) */

    bool (*new_window)(void *data, const char *cwd);
    void *new_window_data;
    NSWindow *tab_parent;
    struct wl_window *split_parent;
    enum split_dir split_dir;
    bool keep_focus;       /* app_keep_focus() */
    bool activate_next;    /* app_new_activates() */

    bool (*run_script)(void *data, const char *path);
    void *run_script_data;

    bool (*pager)(void *data, const char *command, const char *path);
    void *pager_data;

    bool (*launch)(void *data, const char *cwd, int argc, char *const *argv,
                   const char *const *envp, bool hold);
    void *launch_data;

    /* The first window of the application, and when it was started */
    struct terminal *initial_term;
    CFAbsoluteTime started;

    bool (*editor)(void *data, const char *path, int line, int column);
    void *editor_data;

    /* The quake terminal: Shell > Show Quake Terminal, the Dock menu, the hotkey */
    void (*quake)(void *data);
    void *quake_data;
    uint32_t hotkey_sym;
    unsigned hotkey_mods;
    NSMenuItem *quake_item;

    NSMenuItem *close_item;
    NSMenu *window_hosts_menu;  /* Shell > New Window on */
    NSMenu *tab_hosts_menu;     /* Shell > New Tab on */
    NSMenuItem *uninstall_item; /* Shell > Remove footd from (the focused terminal's machine) */
    NSMenuItem *port_item;      /* Shell > Open Port of (the same) */
    __weak NSResponder *menus_for;  /* app_menus_for() */

    FootAppDelegate *delegate;
} app;

struct wayland *
app_wayland(void)
{
    return app.wayl;
}

struct seat *
app_seat(void)
{
    return tll_length(app.wayl->seats) > 0 ? &tll_front(app.wayl->seats) : NULL;
}

uint32_t
app_next_serial(void)
{
    if (++app.serial == 0)
        app.serial = 1;
    return app.serial;
}

enum option_as_alt
app_option_as_alt(void)
{
    /* Windows differ, as new ones re-read the configuration */
    const struct seat *seat = app_seat();
    if (seat == NULL || seat->kbd_focus == NULL)
        return OPTION_AS_ALT_NONE;

    return keyboard_option_as_alt(
        (enum option_as_alt)seat->kbd_focus->conf->macos.option_as_alt);
}

/*
 * Run loop integration
 */

static bool
should_exit(void)
{
    if (app.fdm_failed)
        return true;
    if (app.aborted != NULL && *app.aborted)
        return true;
    return !app.keep_running && tll_length(app.wayl->terms) == 0;
}

static void
stop_running(void)
{
    if (!app.running)
        return;

    /* -stop: would only end the modal session (e.g. an alert); the
     * main event loop is stopped when this is called again from it */
    if (NSApp.modalWindow != nil) {
        [NSApp abortModal];
        return;
    }

    app.running = false;
    [NSApp stop:nil];

    /* -stop: only takes effect after the next event has been processed */
    NSEvent *event = [NSEvent otherEventWithType:NSEventTypeApplicationDefined
                                        location:NSZeroPoint
                                   modifierFlags:0
                                       timestamp:0
                                    windowNumber:0
                                         context:nil
                                         subtype:0
                                           data1:0
                                           data2:0];
    [NSApp postEvent:event atStart:YES];
}

bool
app_terminating(void)
{
    return app.terminating;
}

void
app_run_hooks(void)
{
    if (app.wayl == NULL)
        return;

    fdm_run_hooks(app.wayl->fdm);

    if (app.running && should_exit())
        stop_running();
}

static void
before_waiting(CFRunLoopObserverRef observer, CFRunLoopActivity activity, void *info)
{
    app_run_hooks();

    /*
     * CFFileDescriptor doesn't call back if the kqueue isn't readable
     * any more when the run loop gets to it, and its callbacks, being
     * one-shot, are disabled then: for good, as fdm_callback() is what
     * enables them. That happens when an event is taken back between
     * the two, by something AppKit calls: e.g. the selection's scroll
     * timer, stopped (or set again) as the mouse moves. Without this,
     * nothing is read from then on: the terminals are frozen, and
     * windows don't close.
     */
    if (app.fdm_cffd != NULL && !app.fdm_failed)
        CFFileDescriptorEnableCallBacks(app.fdm_cffd, kCFFileDescriptorReadCallBack);
}

/*
 * A PTY hands out (at most) 1 KiB per read(), and a run loop iteration
 * per read() is expensive. While events keep coming, keep dispatching
 * them, for at most this long, before returning to the run loop.
 */
#define DISPATCH_BUDGET_NS (2 * 1000 * 1000)

static void
fdm_readable(void)
{
    const uint64_t deadline =
        clock_gettime_nsec_np(CLOCK_UPTIME_RAW) + DISPATCH_BUDGET_NS;

    for (;;) {
        const int count = fdm_dispatch(app.wayl->fdm);
        if (count < 0) {
            LOG_ERR("FDM failure; exiting");
            app.fdm_failed = true;
            stop_running();
            return;
        }

        if (count == 0)
            return;

        /*
         * The run loop doesn't go to sleep (and thus doesn't run the
         * hooks) as long as events keep coming; run them here, or
         * nothing would be rendered while e.g. a command floods the
         * terminal with output.
         */
        app_run_hooks();

        if (!app.running || clock_gettime_nsec_np(CLOCK_UPTIME_RAW) >= deadline)
            return;
    }
}

static void
fdm_callback(CFFileDescriptorRef fd, CFOptionFlags types, void *info)
{
    fdm_readable();

    /* Callbacks are one-shot */
    if (!app.fdm_failed)
        CFFileDescriptorEnableCallBacks(fd, kCFFileDescriptorReadCallBack);
}

void
wayl_set_quake_handler(struct wayland *wayl, void (*handler)(void *data),
                       void *data, uint32_t hotkey_sym, unsigned hotkey_mods)
{
    app.quake = handler;
    app.quake_data = data;
    app.hotkey_sym = hotkey_sym;
    app.hotkey_mods = hotkey_mods;

    if (app.quake_item != nil)
        hotkey_set_key_equivalent(app.quake_item, hotkey_sym, hotkey_mods);
}

static void
toggle_quake(void)
{
    if (app.quake == NULL)
        return;

    app.quake(app.quake_data);
    app_run_hooks();
}

void
app_set_quake_hotkey(uint32_t sym, unsigned mods)
{
    if (sym == app.hotkey_sym && mods == app.hotkey_mods)
        return;

    app.hotkey_sym = sym;
    app.hotkey_mods = mods;

    if (app.quake_item != nil)
        hotkey_set_key_equivalent(app.quake_item, sym, mods);

    /* Only if wayl_run() registered one */
    if (app.running && app.launched_as_app && !app.server && app.quake != NULL)
        hotkey_register(sym, mods, &toggle_quake);
}

static NSString *
quake_item_title(void)
{
    return quake_is_focused() ? @"Hide Quake Terminal" : @"Show Quake Terminal";
}

bool
wayl_run(struct wayland *wayl, volatile sig_atomic_t *aborted, bool keep_running)
{
    app.aborted = aborted;

    /* Like other Mac apps, keep running without windows; but from a
     * shell, exit with the last window, as upstream */
    app.keep_running = keep_running || app.launched_as_app;
    app.server = keep_running;

    /* footclient's terminals are footclient's (it waits for them) */
    if (app.server)
        sessions_enable(false);

    if (should_exit())
        return !app.fdm_failed;

    if (app.launched_as_app && !app.server && tll_length(wayl->terms) == 1) {
        app.initial_term = tll_front(wayl->terms);
        app.started = CFAbsoluteTimeGetCurrent();
    }

    /*
     * Sessions the last foot left running: their windows are opened
     * again, instead of the new one (unless it runs a command)
     */
    if (!app.server && tll_length(wayl->terms) <= 1) {
        struct terminal *initial = tll_length(wayl->terms) == 1 ? tll_front(wayl->terms) : NULL;
        if (session_layout_restore(wayl->fdm) && initial != NULL &&
            initial->session != NULL && !session_link_has_command(initial->session))
        {
            term_shutdown(initial);
            if (app.initial_term == initial)
                app.initial_term = NULL;
        }
    }

    /* A server starts in the background, without windows */
    if (app.server)
        app_windows_changed();
    else if (@available(macOS 14.0, *))
        [NSApp activate];

    /*
     * Only for the application: a server is controlled by footclient,
     * and foot started from a shell exits with its last window (also,
     * there may be many of those)
     */
    if (app.launched_as_app && !app.server && app.quake != NULL)
        hotkey_register(app.hotkey_sym, app.hotkey_mods, &toggle_quake);

    /* The menus' keys that foot.ini has */
    shortcuts_apply(windows_initial_config());

    /* foot @ (control.h): the application's too */
    control_init(wayl->fdm, wayl,
                 app.launched_as_app && !app.server &&
                 windows_initial_config()->macos.remote_control);

    app.running = true;
    [NSApp run];
    app.running = false;
    control_fini();

    /*
     * However the run loop ended, the terminals that are left are
     * destroyed now (main()): their sessions keep running, as they're
     * laid out
     */
    session_layout_save();
    session_layout_fini();
    sessions_detach_all();

    return !app.fdm_failed;
}

void
wayl_set_new_window_handler(struct wayland *wayl,
                            bool (*handler)(void *data, const char *cwd),
                            void *data)
{
    app.new_window = handler;
    app.new_window_data = data;
}

void
wayl_set_run_script_handler(struct wayland *wayl,
                            bool (*handler)(void *data, const char *path),
                            void *data)
{
    app.run_script = handler;
    app.run_script_data = data;
}

void
wayl_set_pager_handler(struct wayland *wayl,
                       bool (*handler)(void *data, const char *command, const char *path),
                       void *data)
{
    app.pager = handler;
    app.pager_data = data;
}

void
wayl_set_launch_handler(struct wayland *wayl,
                        bool (*handler)(void *data, const char *cwd, int argc,
                                        char *const *argv, const char *const *envp, bool hold),
                        void *data)
{
    app.launch = handler;
    app.launch_data = data;
}

bool
app_show_in_pager(const char *command, const char *path)
{
    return app.pager != NULL && app.pager(app.pager_data, command, path);
}

void
wayl_set_editor_handler(struct wayland *wayl,
                        bool (*handler)(void *data, const char *path, int line, int column),
                        void *data)
{
    app.editor = handler;
    app.editor_data = data;
}

bool
wayl_open_in_editor(struct wayland *wayl, const char *path, int line, int column)
{
    return app.editor != NULL && app.editor(app.editor_data, path, line, column);
}

void
app_windows_changed(void)
{
    if (!app.server)
        return;

    bool windows = false;
    tll_foreach(app.wayl->terms, it) {
        const struct wl_window *win = it->item->window;
        if (win != NULL && win->nswindow != NULL && win->is_configured && !win->quake) {
            windows = true;
            break;
        }
    }

    const NSApplicationActivationPolicy policy = windows
        ? NSApplicationActivationPolicyRegular
        : NSApplicationActivationPolicyAccessory;

    if (NSApp.activationPolicy != policy)
        [NSApp setActivationPolicy:policy];
}

static void
new_window(const char *cwd)
{
    if (app.new_window == NULL)
        return;

    if (!app.new_window(app.new_window_data, cwd))
        LOG_ERR("failed to open a new window");
}

static void
new_tab(const char *cwd)
{
    /* While another application is active, there's no main window */
    NSWindow *window = NSApp.mainWindow != nil
        ? NSApp.mainWindow : NSApp.orderedWindows.firstObject;

    /*
     * The tab that's selected there: the windows' order is the window
     * server's, and may still have the tab that was selected before
     * (the new one went after that, not after the one that's shown)
     */
    if (window.tabGroup.selectedWindow != nil)
        window = window.tabGroup.selectedWindow;

    /* Not the quake terminal, nor e.g. Sparkle's window */
    if ([window.contentView isKindOfClass:[FootSplitView class]] &&
        window.tabbingMode != NSWindowTabbingModeDisallowed)
    {
        app.tab_parent = window;
    }

    new_window(cwd);
    app.tab_parent = nil;
}

NSWindow *
app_new_tab_parent(void)
{
    return app.tab_parent;
}

void
app_keep_focus(bool keep)
{
    app.keep_focus = keep;
}

bool
app_new_keeps_focus(void)
{
    return app.keep_focus;
}

bool
app_new_activates(void)
{
    return app.activate_next;
}

struct terminal *
app_new_terminal(const char *cwd, NSWindow *tab_parent,
                 struct wl_window *split_parent, enum split_dir dir)
{
    if (app.new_window == NULL)
        return NULL;

    const size_t count = tll_length(app.wayl->terms);

    app.tab_parent = tab_parent;
    app.split_parent = split_parent;
    app.split_dir = dir;
    const bool ok = app.new_window(app.new_window_data, cwd);
    app.tab_parent = nil;
    app.split_parent = NULL;

    /* term_init() adds it last */
    return ok && tll_length(app.wayl->terms) > count ? tll_back(app.wayl->terms) : NULL;
}

/*
 * The terminal's working directory, for a new window (or tab, or pane)
 * to start in: the foreground process' (e.g. a sub shell), or else the
 * shell's. Asked from the processes, so that it works with any shell
 * (no OSC 7 needed).
 */
static bool
term_cwd(const struct terminal *term, char cwd[static PATH_MAX])
{
    const pid_t pids[] = {terminal_foreground_pgrp(term), terminal_pid(term)};
    for (size_t i = 0; i < ALEN(pids); i++) {
        struct proc_vnodepathinfo info;
        if (pids[i] <= 0 ||
            proc_pidinfo(pids[i], PROC_PIDVNODEPATHINFO, 0, &info, sizeof(info)) != sizeof(info))
        {
            continue;
        }

        /* The shell fails to start in a removed directory */
        strlcpy(cwd, info.pvi_cdir.vip_path, PATH_MAX);
        if (cwd[0] == '/' && access(cwd, X_OK) == 0)
            return true;
    }
    return false;
}

/* The main window's focused pane's */
static bool
main_window_cwd(char cwd[static PATH_MAX])
{
    NSWindow *main = NSApp.mainWindow;
    if (![main.contentView isKindOfClass:[FootSplitView class]])
        return false;

    const struct wl_window *win = ((FootSplitView *)main.contentView).focused;
    return win != NULL && term_cwd(win->term, cwd);
}

/* The main window's focused pane's machine (NULL: this one) */
static const char *
main_window_host(void)
{
    NSWindow *main = NSApp.mainWindow;
    if (![main.contentView isKindOfClass:[FootSplitView class]])
        return NULL;

    const struct wl_window *win = ((FootSplitView *)main.contentView).focused;
    return win != NULL && win->term != NULL ? session_link_host(win->term->session) : NULL;
}

void
app_menus_for(NSResponder *first)
{
    app.menus_for = first;
}

/* The machine the menus' items are for: that pane's, or else the main window's */
static const char *
menus_host(void)
{
    NSResponder *first = app.menus_for;
    if (![first isKindOfClass:[FootView class]])
        return main_window_host();

    struct terminal *term = ((FootView *)first).term;
    return term != NULL ? session_link_host(term->session) : NULL;
}

struct terminal *
app_launch(struct terminal *near, enum launch_type type, enum split_dir dir,
           const char *there, const char *cwd, int argc, char *const *argv,
           const char *const *envp, bool hold, bool keep_focus)
{
    if (app.launch == NULL || (near == NULL && type != LAUNCH_WINDOW))
        return NULL;

    struct wl_window *win = near != NULL ? near->window : NULL;
    NSWindow *nswindow = win != NULL ? (__bridge NSWindow *)win->nswindow : nil;
    if (type == LAUNCH_TAB && nswindow.tabbingMode == NSWindowTabbingModeDisallowed)
        return NULL;

    /*
     * A tab, or a split, of a terminal on another machine runs there.
     * And so does all that a program there asks for: in its directory
     */
    const bool asked_there = there != NULL && there[0] != '\0';
    const char *host = asked_there ? there
        : type != LAUNCH_WINDOW ? session_link_host(near->session) : NULL;
    const char *host_cwd = asked_there ? cwd : NULL;
    if (host != NULL && host[0] != '\0') {
        cwd = NULL;
        envp = NULL;
    }

    char near_cwd[PATH_MAX];
    if (cwd == NULL && near != NULL && (host == NULL || host[0] == '\0') &&
        term_cwd(near, near_cwd))
    {
        cwd = near_cwd;
    }

    const size_t count = tll_length(app.wayl->terms);

    if (asked_there)
        sessions_create_next_there(host, host_cwd);
    else
        sessions_create_next_on(host);
    app.tab_parent = type == LAUNCH_TAB ? nswindow : nil;
    app.split_parent = type == LAUNCH_SPLIT ? win : NULL;
    app.split_dir = dir;
    app.keep_focus = keep_focus;
    const bool ok = app.launch(app.launch_data, cwd, argc, argv, envp, hold);
    app.keep_focus = false;
    app.tab_parent = nil;
    app.split_parent = NULL;
    sessions_create_next_on(NULL);

    /* term_init() adds it last */
    return ok && tll_length(app.wayl->terms) > count ? tll_back(app.wayl->terms) : NULL;
}

void
app_new_split(struct wl_window *win, enum split_dir dir)
{
    char cwd[PATH_MAX];
    const bool have_cwd = term_cwd(win->term, cwd);

    /* Where it runs (e.g. on another machine) */
    sessions_create_next_on(session_link_host(win->term->session));
    app.split_parent = win;
    app.split_dir = dir;
    new_window(have_cwd ? cwd : NULL);
    app.split_parent = NULL;
    sessions_create_next_on(NULL);
}

struct wl_window *
app_new_split_parent(enum split_dir *dir)
{
    if (dir != NULL)
        *dir = app.split_dir;
    return app.split_parent;
}

void
wayl_prepare_environment(void)
{
    /* Before a parent shell may be gone */
    app.launched_as_app = getppid() == 1;

    /*
     * The application's terminals keep running when it quits; foot
     * started from a shell exits with them, as upstream. Unless a
     * footd is given (e.g. for testing).
     */
    const char *sessions_socket = getenv("SHOE_SESSIONS_SOCKET");
    sessions_enable(app.launched_as_app ||
                    (sessions_socket != NULL && sessions_socket[0] != '\0'));
    login_init();

    @autoreleasepool {
        /* Started through a symlink to foot.app's executable (e.g.
         * Homebrew's, in $PATH): it isn't the main bundle then. Run
         * the executable itself, for the bundle's resources (terminfo,
         * themes, Sparkle) */
        char path[PATH_MAX];
        if (NSBundle.mainBundle.bundleIdentifier == nil &&
            realpath(NSBundle.mainBundle.executablePath.fileSystemRepresentation, path) != NULL &&
            strstr(path, ".app/Contents/MacOS/") != NULL)
        {
            execv(path, *_NSGetArgv());
            LOG_ERRNO("%s: failed to execute", path);
        }

        /* Started from Finder/Dock: no locale in the environment */
        if (getenv("LANG") == NULL && getenv("LC_ALL") == NULL &&
            getenv("LC_CTYPE") == NULL)
        {
            NSLocale *locale = [NSLocale currentLocale];
            NSString *lang = locale.languageCode != nil && locale.countryCode != nil
                ? [NSString stringWithFormat:@"%@_%@.UTF-8",
                   locale.languageCode, locale.countryCode]
                : @"en_US.UTF-8";

            if (setlocale(LC_CTYPE, lang.UTF8String) == NULL)
                lang = @"en_US.UTF-8";

            setenv("LANG", lang.UTF8String, 1);
            setlocale(LC_CTYPE, "C");
        }

        /* foot's terminfo; in the bundle, or next to the binary (build dir) */
        NSString *terminfo = nil;
        NSString *resources = [NSBundle mainBundle].resourcePath;
        NSString *exe_dir = [NSBundle mainBundle].executablePath.stringByDeletingLastPathComponent;

        for (NSString *dir in @[[resources stringByAppendingPathComponent:@"terminfo"],
                                [exe_dir stringByAppendingPathComponent:@"terminfo"]])
        {
            BOOL is_dir = NO;
            if ([[NSFileManager defaultManager] fileExistsAtPath:dir isDirectory:&is_dir] && is_dir) {
                terminfo = dir;
                break;
            }
        }

        if (terminfo != nil) {
            /* A trailing ':' means "and the system's default locations" */
            const char *existing = getenv("TERMINFO_DIRS");
            NSString *dirs = existing != NULL && existing[0] != '\0'
                ? [NSString stringWithFormat:@"%@:%s", terminfo, existing]
                : [NSString stringWithFormat:@"%@:", terminfo];
            setenv("TERMINFO_DIRS", dirs.UTF8String, 1);
        }

        /*
         * foot @ in the terminals, without Homebrew's link too: foot's
         * own folder is the last one of PATH (a foot before it is the
         * one that's run, as it was). The application's only: foot run
         * from a shell was found by that.
         */
        const char *search = getenv("PATH");
        if (app.launched_as_app && search != NULL && search[0] != '\0' &&
            [exe_dir hasPrefix:@"/"] && ![exe_dir containsString:@":"] &&
            ![[@(search) componentsSeparatedByString:@":"] containsObject:exe_dir])
        {
            setenv("PATH", [NSString stringWithFormat:@"%s:%@", search, exe_dir].UTF8String, 1);
        }

        /* ... and the working directory is the root directory */
        char cwd[2];
        if (!isatty(STDIN_FILENO) && getcwd(cwd, sizeof(cwd)) != NULL &&
            strcmp(cwd, "/") == 0)
        {
            const char *home = getenv("HOME");
            if (home != NULL && chdir(home) == 0)
                setenv("PWD", home, 1);
        }
    }
}

/*
 * Monitors
 */

static void
monitor_update(struct monitor *mon, NSScreen *screen)
{
    const NSRect frame = screen.frame;
    const CGFloat scale = screen.backingScaleFactor;
    const CGSize mm = CGDisplayScreenSize(mon->display_id);

    mon->x = frame.origin.x;
    mon->y = frame.origin.y;
    mon->scale = (int)scale;
    mon->refresh = screen.maximumFramesPerSecond;
    mon->subpixel = MONITOR_SUBPIXEL_UNKNOWN;

    mon->dim.mm.width = mm.width;
    mon->dim.mm.height = mm.height;
    mon->dim.px_scaled.width = frame.size.width;
    mon->dim.px_scaled.height = frame.size.height;
    mon->dim.px_real.width = frame.size.width * scale;
    mon->dim.px_real.height = frame.size.height * scale;

    free(mon->name);
    free(mon->description);
    mon->name = xstrdup(screen.localizedName.UTF8String);
    mon->description = xstrdup(screen.localizedName.UTF8String);

    mon->inch = sqrt(pow(mm.width, 2) + pow(mm.height, 2)) * 0.03937008;

    /* PPI/DPI, as in upstream foot */
    if (mon->dim.mm.width > 0 && mon->dim.mm.height > 0) {
        const double x_inches = mon->dim.mm.width * 0.03937008;
        const double y_inches = mon->dim.mm.height * 0.03937008;

        mon->ppi.real.x = mon->dim.px_real.width / x_inches;
        mon->ppi.real.y = mon->dim.px_real.height / y_inches;
        mon->ppi.scaled.x = mon->dim.px_scaled.width / x_inches;
        mon->ppi.scaled.y = mon->dim.px_scaled.height / y_inches;

        const double px_diag_physical = sqrt(
            pow(mon->dim.px_real.width, 2) + pow(mon->dim.px_real.height, 2));
        const double px_diag_scaled = sqrt(
            pow(mon->dim.px_scaled.width, 2) + pow(mon->dim.px_scaled.height, 2));

        mon->dpi.physical = px_diag_physical / mon->inch;
        mon->dpi.scaled = px_diag_scaled / mon->inch * mon->scale;

        if (mon->dpi.physical > 1000)
            mon->dpi.physical = 96;
        if (mon->dpi.scaled > 1000)
            mon->dpi.scaled = 96;
    } else {
        mon->dpi.physical = mon->dpi.scaled = 72. * scale;
    }

    LOG_INFO("%s: %dx%d+%dx%d@%.0fHz, %.2f\" scale=%d, DPI=%.2f/%.2f",
             mon->name, mon->dim.px_real.width, mon->dim.px_real.height,
             mon->x, mon->y, mon->refresh, mon->inch, mon->scale,
             mon->dpi.physical, mon->dpi.scaled);
}

static void
monitor_destroy(struct monitor *mon)
{
    free(mon->make);
    free(mon->model);
    free(mon->name);
    free(mon->description);
}

static void
update_monitors(struct wayland *wayl)
{
    NSArray<NSScreen *> *screens = [NSScreen screens];

    /* Remove monitors that are gone */
    tll_foreach(wayl->monitors, it) {
        struct monitor *mon = &it->item;
        bool found = false;

        for (NSScreen *screen in screens) {
            if ([screen.deviceDescription[@"NSScreenNumber"] unsignedIntValue] == mon->display_id) {
                found = true;
                break;
            }
        }

        if (found)
            continue;

        tll_foreach(wayl->terms, tit) {
            struct wl_window *win = tit->item->window;
            if (win == NULL)
                continue;
            tll_foreach(win->on_outputs, oit) {
                if (oit->item == mon)
                    tll_remove(win->on_outputs, oit);
            }
        }

        monitor_destroy(mon);
        tll_remove(wayl->monitors, it);
    }

    /* Add new, update existing */
    for (NSScreen *screen in screens) {
        const uint32_t id = [screen.deviceDescription[@"NSScreenNumber"] unsignedIntValue];
        struct monitor *mon = NULL;

        tll_foreach(wayl->monitors, it) {
            if (it->item.display_id == id) {
                mon = &it->item;
                break;
            }
        }

        if (mon == NULL) {
            tll_push_back(wayl->monitors, ((struct monitor){.wayl = wayl, .display_id = id}));
            mon = &tll_back(wayl->monitors);
        }

        monitor_update(mon, screen);
    }

    tll_foreach(wayl->terms, it) {
        if (it->item->window != NULL)
            window_update_outputs(it->item->window);
    }
}

const struct monitor *
app_monitor_for_screen(NSScreen *screen)
{
    if (screen == nil || app.wayl == NULL)
        return NULL;

    const uint32_t id = [screen.deviceDescription[@"NSScreenNumber"] unsignedIntValue];
    tll_foreach(app.wayl->monitors, it) {
        if (it->item.display_id == id)
            return &it->item;
    }
    return NULL;
}

/*
 * Seat
 */

static void
load_keymap(struct seat *seat)
{
    size_t len;
    char *keymap = keyboard_keymap_create(&len);
    input_keymap(seat, keymap, len);
    free(keymap);
}

static void
layout_changed(void *data)
{
    load_keymap(data);

    /* The hotkey's key may be another one now */
    hotkey_layout_changed();
}

static void
seat_init(struct wayland *wayl)
{
    tll_push_back(wayl->seats, ((struct seat){
        .wayl = wayl,
        .name = xstrdup("seat0"),
        .kbd = {.repeat = {.fd = -1}},
        .pointer = {.shape = CURSOR_SHAPE_NONE},
    }));

    struct seat *seat = &tll_back(wayl->seats);

    /* Keymaps are generated, and compiled from strings */
    seat->kbd.xkb = xkb_context_new(
        XKB_CONTEXT_NO_DEFAULT_INCLUDES | XKB_CONTEXT_NO_ENVIRONMENT_NAMES);

    key_binding_new_for_seat(wayl->key_binding_manager, seat);
    load_keymap(seat);
    keyboard_observe_layout_changes(&layout_changed, seat);
}

static void
seat_destroy(struct seat *seat)
{
    tll_free(seat->mouse.buttons);
    key_binding_remove_seat(seat->wayl->key_binding_manager, seat);

    if (seat->kbd.xkb_compose_state != NULL)
        xkb_compose_state_unref(seat->kbd.xkb_compose_state);
    if (seat->kbd.xkb_compose_table != NULL)
        xkb_compose_table_unref(seat->kbd.xkb_compose_table);
    if (seat->kbd.xkb_keymap != NULL)
        xkb_keymap_unref(seat->kbd.xkb_keymap);
    if (seat->kbd.xkb_state != NULL)
        xkb_state_unref(seat->kbd.xkb_state);
    if (seat->kbd.xkb != NULL)
        xkb_context_unref(seat->kbd.xkb);

    ime_reset_pending(seat);
    ime_reset_preedit(seat);
    free(seat->clipboard.text);
    free(seat->primary.text);
    free(seat->pointer.last_custom_xcursor);
    free(seat->name);
}

/*
 * Appearance: with macos-follow-appearance, the system's light/dark
 * mode picks the color theme ([colors-light] or [colors-dark])
 */

static int appearance_context;

bool
app_appearance_is_dark(void)
{
    NSAppearanceName name = [NSApp.effectiveAppearance
        bestMatchFromAppearancesWithNames:@[NSAppearanceNameAqua, NSAppearanceNameDarkAqua]];
    return [name isEqualToString:NSAppearanceNameDarkAqua];
}

/*
 * Not before the initial configure (the grid has no size yet; it
 * applies the color theme), nor while shutting down
 */
static bool
term_ready(const struct terminal *term)
{
    return !term->shutdown.in_progress &&
        term->window != NULL && term->window->is_configured;
}

void
app_apply_color_theme(struct terminal *term, bool reload)
{
    if (!term_ready(term))
        return;

    /* The configurations aren't const objects (see main.c, server.c
     * and windows.c) */
    struct config *conf = (struct config *)term->conf;

    /*
     * The appearance takes the place of initial-color-theme, which
     * hard resets (term_reset()) return to
     */
    if (conf->macos.follow_appearance) {
        conf->initial_color_theme =
            app_appearance_is_dark() ? COLOR_THEME_DARK : COLOR_THEME_LIGHT;
    } else if (!reload)
        return;

    const bool dark = conf->initial_color_theme == COLOR_THEME_DARK;

    /* term_theme_switch_to_*() only switch to another theme */
    if (reload)
        term->colors.active_theme = dark ? COLOR_THEME_LIGHT : COLOR_THEME_DARK;

    if (dark)
        term_theme_switch_to_dark(term);
    else
        term_theme_switch_to_light(term);
}

void
wayl_theme_switch_all(bool dark)
{
    tll_foreach(app.wayl->terms, it) {
        struct terminal *term = it->item;
        if (!term_ready(term))
            continue;

        if (dark)
            term_theme_switch_to_dark(term);
        else
            term_theme_switch_to_light(term);
    }
}

/*
 * Secure Keyboard Entry: other processes can't see what's typed, while
 * foot is the active application; e.g. passwords. Like in Terminal.app,
 * it's the user's choice, and stays on.
 */

static NSString *const secure_input_key = @"SecureKeyboardEntry";
static bool secure_input_enabled;

static void
update_secure_input(void)
{
    const bool enable = NSApp.isActive &&
        [NSUserDefaults.standardUserDefaults boolForKey:secure_input_key];

    if (enable == secure_input_enabled)
        return;

    secure_input_enabled = enable;
    if (enable)
        EnableSecureEventInput();
    else
        DisableSecureEventInput();
}

/*
 * Menu
 *
 * Key equivalents are macOS' usual ones (Cmd+C, Cmd+F, Ctrl+Cmd+F) or,
 * where there's none, foot's default binding with Cmd instead of Ctrl
 * (Ctrl+Shift+O: Cmd+Shift+O). foot's own bindings keep working.
 */

static NSMenuItem *
menu_item(NSString *title, SEL action, NSString *key, NSEventModifierFlags mods)
{
    NSMenuItem *item = [[NSMenuItem alloc] initWithTitle:title action:action keyEquivalent:key];
    item.keyEquivalentModifierMask = mods;
    return item;
}

/* Window > Select Split, Move Split, Resize Split: one item for each direction */
struct split_item {
    const char *title;
    SEL action;
    unichar key;
};

static NSMenuItem *
splits_submenu(NSString *title, const struct split_item items[static 4],
               NSEventModifierFlags mods, NSMenuItem *first)
{
    NSMenuItem *item = menu_item(title, nil, @"", 0);
    NSMenu *menu = [[NSMenu alloc] initWithTitle:title];

    if (first != nil) {
        [menu addItem:first];
        [menu addItem:[NSMenuItem separatorItem]];
    }

    for (size_t i = 0; i < 4; i++) {
        NSString *key = [NSString stringWithCharacters:&items[i].key length:1];
        [menu addItem:menu_item(@(items[i].title), items[i].action, key, mods)];
    }

    item.submenu = menu;
    return item;
}

static void
create_menu(void)
{
    NSMenu *bar = [[NSMenu alloc] init];
    const NSEventModifierFlags cmd = NSEventModifierFlagCommand;

    /* Application menu */
    {
        NSMenuItem *item = [[NSMenuItem alloc] init];
        NSMenu *menu = [[NSMenu alloc] initWithTitle:@"Shoe"];

        [menu addItem:menu_item(@"About Shoe", @selector(orderFrontStandardAboutPanel:), @"", 0)];
        NSMenuItem *updates = updates_menu_item();
        if (updates != nil)
            [menu addItem:updates];
        [menu addItem:[NSMenuItem separatorItem]];
        /* What's chosen there is written to shoe.ini; and the file itself */
        [menu addItem:settings_menu_item()];
        [menu addItem:menu_item(@"Edit shoe.ini…", @selector(openSettings:), @",", cmd)];
        [menu addItem:menu_item(@"Reload Configuration", @selector(reloadConfiguration:), @",",
                                cmd | NSEventModifierFlagShift)];
        /* The menus' keys, to shoe.ini's [macos-shortcuts] (shortcuts.m) */
        [menu addItem:menu_item(@"Change a Shortcut…", @selector(changeShortcut:), @"", 0)];
        [menu addItem:menu_item(@"Secure Keyboard Entry", @selector(toggleSecureInput:), @"", 0)];
        /* Their skill for shoe @ (agents.m) */
        [menu addItem:menu_item(@"Set Up Shoe for Agents…", @selector(setUpAgents:), @"", 0)];
        [menu addItem:[NSMenuItem separatorItem]];

        NSMenuItem *services = menu_item(@"Services", nil, @"", 0);
        NSMenu *services_menu = [[NSMenu alloc] initWithTitle:@"Services"];
        services.submenu = services_menu;
        NSApp.servicesMenu = services_menu;
        [menu addItem:services];
        [menu addItem:[NSMenuItem separatorItem]];

        [menu addItem:menu_item(@"Hide Shoe", @selector(hide:), @"h", cmd)];
        [menu addItem:menu_item(@"Hide Others", @selector(hideOtherApplications:), @"h",
                                cmd | NSEventModifierFlagOption)];
        [menu addItem:menu_item(@"Show All", @selector(unhideAllApplications:), @"", 0)];
        [menu addItem:[NSMenuItem separatorItem]];
        [menu addItem:menu_item(@"Quit Shoe", @selector(terminate:), @"q", cmd)];

        /* What runs in foot ends too (as without sessions) */
        [menu addItem:menu_item(@"Quit and End Sessions", @selector(quitEndingSessions:),
                                @"q", cmd | NSEventModifierFlagOption)];

        item.submenu = menu;
        [bar addItem:item];
    }

    /* Shell */
    {
        NSMenuItem *item = [[NSMenuItem alloc] init];
        NSMenu *menu = [[NSMenu alloc] initWithTitle:@"Shell"];

        [menu addItem:menu_item(@"New Window", @selector(newWindow:), @"n", cmd)];
        [menu addItem:menu_item(@"New Tab", @selector(newWindowForTab:), @"t", cmd)];

        /* On another machine (filled when they're opened) */
        NSMenuItem *window_on = menu_item(@"New Window on", nil, @"", 0);
        app.window_hosts_menu = window_on.submenu = [[NSMenu alloc] initWithTitle:@"New Window on"];
        app.window_hosts_menu.delegate = app.delegate;
        [menu addItem:window_on];
        NSMenuItem *tab_on = menu_item(@"New Tab on", nil, @"", 0);
        app.tab_hosts_menu = tab_on.submenu = [[NSMenu alloc] initWithTitle:@"New Tab on"];
        app.tab_hosts_menu.delegate = app.delegate;
        [menu addItem:tab_on];
        [menu addItem:menu_item(@"Connections…", @selector(showConnections:), @"K",
                                cmd | NSEventModifierFlagShift)];

        /* Shown in a window on another machine (menuNeedsUpdate:) */
        app.port_item = menu_item(@"Open Port…", @selector(openRemotePort:), @"", 0);
        app.port_item.hidden = YES;
        [menu addItem:app.port_item];

        app.uninstall_item = menu_item(@"Remove shoed…", @selector(removeFootd:), @"", 0);
        app.uninstall_item.hidden = YES;
        [menu addItem:app.uninstall_item];

        app.quake_item = menu_item(quake_item_title(), @selector(toggleQuakeTerminal:), @"", 0);
        [menu addItem:app.quake_item];
        [menu addItem:[NSMenuItem separatorItem]];
        [menu addItem:menu_item(@"Split Right", @selector(splitRight:), @"d", cmd)];
        [menu addItem:menu_item(@"Split Down", @selector(splitDown:), @"D", cmd | NSEventModifierFlagShift)];
        [menu addItem:menu_item(@"Split Left", @selector(splitLeft:), @"", 0)];
        [menu addItem:menu_item(@"Split Up", @selector(splitUp:), @"", 0)];
        [menu addItem:[NSMenuItem separatorItem]];
        app.close_item = menu_item(@"Close", @selector(performClose:), @"w", cmd);
        [menu addItem:app.close_item];
        [menu addItem:menu_item(@"Close Window", @selector(performCloseWindow:), @"W",
                                cmd | NSEventModifierFlagShift)];

        menu.delegate = app.delegate;
        item.submenu = menu;
        [bar addItem:item];
    }

    /* Edit */
    {
        NSMenuItem *item = [[NSMenuItem alloc] init];
        NSMenu *menu = [[NSMenu alloc] initWithTitle:@"Edit"];

        /* What was closed last, with what runs there (session-layout.h) */
        [menu addItem:menu_item(@"Undo Close", @selector(undoClose:), @"z", cmd)];
        [menu addItem:[NSMenuItem separatorItem]];
        [menu addItem:menu_item(@"Copy", @selector(copy:), @"c", cmd)];
        [menu addItem:menu_item(@"Paste", @selector(paste:), @"v", cmd)];
        [menu addItem:menu_item(@"Paste Selection", @selector(pasteSelection:), @"V",
                                cmd | NSEventModifierFlagShift)];
        [menu addItem:menu_item(@"Copy Command Output", @selector(copyCommandOutput:), @"", 0)];
        [menu addItem:[NSMenuItem separatorItem]];
        [menu addItem:menu_item(@"Find…", @selector(performFindPanelAction:), @"f", cmd)];
        [menu addItem:[NSMenuItem separatorItem]];
        [menu addItem:menu_item(@"Clear to Start", @selector(clearToStart:), @"k", cmd)];
        [menu addItem:menu_item(@"Clear Scrollback", @selector(clearScrollback:), @"k",
                                cmd | NSEventModifierFlagOption)];

        item.submenu = menu;
        [bar addItem:item];
    }

    /* View */
    {
        NSMenuItem *item = [[NSMenuItem alloc] init];
        NSMenu *menu = [[NSMenu alloc] initWithTitle:@"View"];

        [menu addItem:menu_item(@"Bigger", @selector(increaseFontSize:), @"+", cmd)];
        [menu addItem:menu_item(@"Bigger", @selector(increaseFontSize:), @"=", cmd)];
        menu.itemArray.lastObject.alternate = YES;
        [menu addItem:menu_item(@"Smaller", @selector(decreaseFontSize:), @"-", cmd)];
        [menu addItem:menu_item(@"Default Font Size", @selector(resetFontSize:), @"0", cmd)];
        [menu addItem:[NSMenuItem separatorItem]];
        [menu addItem:themes_menu_item()];
        [menu addItem:[NSMenuItem separatorItem]];
        [menu addItem:menu_item(@"Command Palette", @selector(showCommandPalette:), @"P",
                                cmd | NSEventModifierFlagShift)];
        [menu addItem:menu_item(@"Open URL or Path", @selector(showURLs:), @"o",
                                cmd | NSEventModifierFlagShift)];

        /* (In the command palette: "Hints: Copy Path") */
        NSMenuItem *hints = menu_item(@"Hints", nil, @"", 0);
        hints.submenu = [[NSMenu alloc] initWithTitle:@"Hints"];
        const struct { NSString *title; enum hint hint; } kinds[] = {
            {@"Copy Path", HINT_PATH},
            {@"Copy Git Hash", HINT_HASH},
            {@"Copy IP Address", HINT_IP},
            {@"Copy Line", HINT_LINE},
            {@"Copy Word", HINT_WORD},
        };
        for (size_t i = 0; i < ALEN(kinds); i++) {
            NSMenuItem *item = menu_item(kinds[i].title, @selector(showHints:), @"", 0);
            item.tag = kinds[i].hint;
            [hints.submenu addItem:item];
        }
        [menu addItem:hints];

        /* kitty's shortcuts (view.m: Control+Shift is the menu's first) */
        const NSEventModifierFlags ctrl_shift =
            NSEventModifierFlagControl | NSEventModifierFlagShift;
        [menu addItem:menu_item(@"Show Scrollback in Pager", @selector(showScrollbackInPager:),
                                @"H", ctrl_shift)];
        [menu addItem:menu_item(@"Show Command Output in Pager",
                                @selector(showCommandOutputInPager:), @"G", ctrl_shift)];
        [menu addItem:menu_item(@"Change Title…", @selector(changeTitle:), @"", 0)];
        [menu addItem:[NSMenuItem separatorItem]];

        /* The shell's prompts (shell-integration.h), as Ghostty has them */
        const unichar up = NSUpArrowFunctionKey, down = NSDownArrowFunctionKey;
        [menu addItem:menu_item(@"Jump to Previous Prompt", @selector(jumpToPreviousPrompt:),
                                [NSString stringWithCharacters:&up length:1], cmd)];
        [menu addItem:menu_item(@"Jump to Next Prompt", @selector(jumpToNextPrompt:),
                                [NSString stringWithCharacters:&down length:1], cmd)];
        [menu addItem:[NSMenuItem separatorItem]];
        [menu addItem:menu_item(@"Enter Full Screen", @selector(toggleFullScreen:), @"f",
                                cmd | NSEventModifierFlagControl)];

        item.submenu = menu;
        [bar addItem:item];
    }

    /* Window */
    {
        NSMenuItem *item = [[NSMenuItem alloc] init];
        NSMenu *menu = [[NSMenu alloc] initWithTitle:@"Window"];

        [menu addItem:menu_item(@"Minimize", @selector(performMiniaturize:), @"m", cmd)];
        [menu addItem:menu_item(@"Zoom", @selector(performZoom:), @"", 0)];
        [menu addItem:[NSMenuItem separatorItem]];
        [menu addItem:menu_item(@"Show Previous Tab", @selector(selectPreviousTab:), @"{", cmd)];
        [menu addItem:menu_item(@"Show Next Tab", @selector(selectNextTab:), @"}", cmd)];
        /* Show's keys, with Option: the tab goes along */
        [menu addItem:menu_item(@"Move Tab Left", @selector(moveTabLeft:), @"{",
                                cmd | NSEventModifierFlagOption)];
        [menu addItem:menu_item(@"Move Tab Right", @selector(moveTabRight:), @"}",
                                cmd | NSEventModifierFlagOption)];
        /* Where a program waits for the user, is done or failed (status-view.m) */
        [menu addItem:menu_item(@"Show Next Waiting Terminal",
                                @selector(showNextWaitingTerminal:), @"U", cmd)];
        [menu addItem:[NSMenuItem separatorItem]];
        [menu addItem:menu_item(@"Send Input to All Splits", @selector(toggleInputToAll:),
                                @"", 0)];
        [menu addItem:menu_item(@"Zoom Split", @selector(toggleSplitZoom:), @"\r",
                                cmd | NSEventModifierFlagShift)];
        [menu addItem:menu_item(@"Select Previous Split", @selector(selectPreviousSplit:), @"[", cmd)];
        [menu addItem:menu_item(@"Select Next Split", @selector(selectNextSplit:), @"]", cmd)];
        [menu addItem:splits_submenu(@"Select Split", (const struct split_item[]){
            {"Select Split Above", @selector(selectSplitAbove:), NSUpArrowFunctionKey},
            {"Select Split Below", @selector(selectSplitBelow:), NSDownArrowFunctionKey},
            {"Select Split Left", @selector(selectSplitLeft:), NSLeftArrowFunctionKey},
            {"Select Split Right", @selector(selectSplitRight:), NSRightArrowFunctionKey},
        }, cmd | NSEventModifierFlagOption, nil)];

        /*
         * Select Split's keys, with Shift: the pane goes along. Toggle
         * Split Direction has Omarchy's key for it (Super+J), with
         * Resize Split's modifiers (Cmd+J is Jump to Selection, on macOS)
         */
        [menu addItem:splits_submenu(@"Move Split", (const struct split_item[]){
            {"Move Split Up", @selector(moveSplitUp:), NSUpArrowFunctionKey},
            {"Move Split Down", @selector(moveSplitDown:), NSDownArrowFunctionKey},
            {"Move Split Left", @selector(moveSplitLeft:), NSLeftArrowFunctionKey},
            {"Move Split Right", @selector(moveSplitRight:), NSRightArrowFunctionKey},
        }, cmd | NSEventModifierFlagOption | NSEventModifierFlagShift,
           menu_item(@"Toggle Split Direction", @selector(toggleSplitDirection:), @"j",
                     cmd | NSEventModifierFlagControl))];
        [menu addItem:splits_submenu(@"Resize Split", (const struct split_item[]){
            {"Move Divider Up", @selector(moveDividerUp:), NSUpArrowFunctionKey},
            {"Move Divider Down", @selector(moveDividerDown:), NSDownArrowFunctionKey},
            {"Move Divider Left", @selector(moveDividerLeft:), NSLeftArrowFunctionKey},
            {"Move Divider Right", @selector(moveDividerRight:), NSRightArrowFunctionKey},
        }, cmd | NSEventModifierFlagControl,
           menu_item(@"Equalize Splits", @selector(equalizeSplits:), @"=",
                     cmd | NSEventModifierFlagControl))];
        [menu addItem:[NSMenuItem separatorItem]];
        [menu addItem:menu_item(@"Bring All to Front", @selector(arrangeInFront:), @"", 0)];

        item.submenu = menu;
        [bar addItem:item];
        NSApp.windowsMenu = menu;
    }

    NSApp.mainMenu = bar;
}

/*
 * Other machines, for sessions there (Shell > New Window on, New Tab
 * on, Connections): see connections.m
 */

/* As for ssh: [user@]host, or a name from ~/.ssh/config (no options) */
static NSString *
ask_host(bool tab)
{
    NSAlert *alert = [[NSAlert alloc] init];
    alert.messageText = tab ? @"New Tab on Another Machine" : @"New Window on Another Machine";
    alert.informativeText = @"As for ssh: user@host, or a host in ~/.ssh/config, "
        "with your SSH key (or Shoe asks for the password). Shoe needs its shoed there: "
        "if it's missing, the window offers to install it (~/.local/bin/shoed, no sudo).";
    [alert addButtonWithTitle:@"Connect"];
    [alert addButtonWithTitle:@"Cancel"];

    NSTextField *field = [NSTextField textFieldWithString:@""];
    field.placeholderString = @"user@host";
    field.frame = NSMakeRect(0, 0, 260, 24);
    alert.accessoryView = field;
    alert.window.initialFirstResponder = field;

    if ([alert runModal] != NSAlertFirstButtonReturn)
        return nil;
    return connections_address(field.stringValue);
}

void
app_open_on(NSString *host, bool tab)
{
    if (host != nil && !sessions_remote_supported()) {
        NSAlert *alert = [[NSAlert alloc] init];
        alert.messageText = @"Sessions on other machines need a newer shoed";
        alert.informativeText = @"The shoed running now was started by an older Shoe. "
            "It keeps running until its sessions have ended: Quit and End Sessions "
            "(Option+Cmd+Q) ends them, and the next Shoe starts a new shoed.";
        [alert runModal];
        return;
    }

    if (host != nil)
        connections_remember(host);

    sessions_create_next_on(host.UTF8String);
    if (tab)
        new_tab(NULL);
    else
        new_window(NULL);
    sessions_create_next_on(NULL);
}

static void
fill_hosts_menu(NSMenu *menu, bool tab)
{
    [menu removeAllItems];

    NSMenuItem *here = menu_item(@"This Mac", tab ? @selector(newTabOn:) : @selector(newWindowOn:),
                                 @"", 0);
    [menu addItem:here];
    [menu addItem:[NSMenuItem separatorItem]];

    for (NSString *host in connections_addresses()) {
        NSMenuItem *item = menu_item(connections_badge(host),
                                     tab ? @selector(newTabOn:) : @selector(newWindowOn:), @"", 0);
        item.representedObject = host;
        item.toolTip = host;
        [menu addItem:item];
    }

    [menu addItem:menu_item(@"Other…", tab ? @selector(newTabOnOther:) : @selector(newWindowOnOther:),
                            @"", 0)];
}

static bool
has_regular_window(void)
{
    if (app.wayl == NULL)
        return false;

    tll_foreach(app.wayl->terms, it) {
        const struct wl_window *win = it->item->window;
        if (win != NULL && win->nswindow != NULL && !win->quake)
            return true;
    }
    return false;
}

@implementation FootAppDelegate

/* In the working directory of the window it's opened from (and on its machine) */
- (void)newWindow:(id)sender
{
    char cwd[PATH_MAX];
    sessions_create_next_on(main_window_host());
    new_window(main_window_cwd(cwd) ? cwd : NULL);
    sessions_create_next_on(NULL);
}

/* The tab bar's + button too. Each tab is a window of its own */
- (void)newWindowForTab:(id)sender
{
    char cwd[PATH_MAX];
    sessions_create_next_on(main_window_host());
    new_tab(main_window_cwd(cwd) ? cwd : NULL);
    sessions_create_next_on(NULL);
}

- (void)newWindowOn:(NSMenuItem *)sender
{
    app_open_on(sender.representedObject, false);
}

- (void)newTabOn:(NSMenuItem *)sender
{
    app_open_on(sender.representedObject, true);
}

- (void)newWindowOnOther:(id)sender
{
    NSString *host = ask_host(false);
    if (host != nil)
        app_open_on(host, false);
}

- (void)newTabOnOther:(id)sender
{
    NSString *host = ask_host(true);
    if (host != nil)
        app_open_on(host, true);
}

- (void)showConnections:(id)sender
{
    connections_show();
}

- (void)showCommandPalette:(id)sender
{
    palette_toggle();
}

- (void)showNextWaitingTerminal:(id)sender
{
    if (!status_view_next(true))
        NSBeep();
}

- (void)undoClose:(id)sender
{
    session_layout_undo_close();
}

/* Close (Cmd+W): a split (see FootSplitView), a tab, or else the window */
- (void)menuNeedsUpdate:(NSMenu *)menu
{
    if (menu == app.window_hosts_menu || menu == app.tab_hosts_menu) {
        fill_hosts_menu(menu, menu == app.tab_hosts_menu);
        shortcuts_menu_filled(menu);
        return;
    }

    app.close_item.title = NSApp.keyWindow.tabbedWindows.count > 1
        ? @"Close Tab" : @"Close";

    const char *host = menus_host();
    NSString *address = host != NULL ? [NSString stringWithUTF8String:host] : nil;
    app.uninstall_item.hidden = address == nil;
    if (address != nil) {
        app.uninstall_item.title = [NSString stringWithFormat:@"Remove shoed from %@…",
                                    connections_title(address)];
        app.uninstall_item.representedObject = address;
    }

    /* (Not with an older footd) */
    app.port_item.hidden = address == nil || !sessions_ports_supported();
    if (address != nil) {
        app.port_item.title = [NSString stringWithFormat:@"Open Port of %@…",
                               connections_title(address)];
    }
}

/* footd has answered (in its connection's callback: the alert comes after) */
static void
footd_uninstalled(const char *host, const char *error, void *data)
{
    NSString *h = @(host);
    NSString *e = error != NULL ? @(error) : nil;
    dispatch_async(dispatch_get_main_queue(), ^{
        NSAlert *alert = [[NSAlert alloc] init];
        alert.messageText = e == nil
            ? [NSString stringWithFormat:@"shoed was removed from %@", h]
            : [NSString stringWithFormat:@"Failed to remove shoed from %@", h];
        alert.informativeText = e == nil
            ? @"A new window there installs it again (after asking)." : e;
        if (e != nil)
            alert.alertStyle = NSAlertStyleWarning;
        [alert runModal];
    });
}

/*
 * Shell > Remove footd from: footd is removed from the focused
 * terminal's machine (where foot installed it); its sessions there end
 */
- (void)removeFootd:(NSMenuItem *)sender
{
    NSString *host = sender.representedObject;
    if (host != nil)
        app_remove_footd(host);
}

/* (Also Connections') */
void
app_remove_footd(NSString *host)
{
    NSAlert *alert = [[NSAlert alloc] init];
    alert.messageText = [NSString stringWithFormat:@"Remove shoed from %@?", connections_title(host)];
    alert.informativeText = @"Shoe's shoed (~/.local/bin/shoed) is removed there. All "
        "sessions there end, also those of other computers, and their windows close.";
    alert.alertStyle = NSAlertStyleWarning;
    [alert addButtonWithTitle:@"Remove"];
    [alert addButtonWithTitle:@"Cancel"];
    if ([alert runModal] != NSAlertFirstButtonReturn)
        return;

    if (!sessions_uninstall(host.UTF8String, &footd_uninstalled, NULL)) {
        NSAlert *old = [[NSAlert alloc] init];
        old.messageText = @"Removing shoed needs a newer shoed";
        old.informativeText = @"The shoed running now was started by an older Shoe. "
            "It keeps running until its sessions have ended: Quit and End Sessions "
            "(Option+Cmd+Q) ends them, and the next Shoe starts a new shoed.";
        [old runModal];
    }
}

/* The Dock's menu isn't a window's: in the home directory, and brought to front */
- (void)newHomeWindow:(id)sender
{
    app.activate_next = true;
    new_window(NULL);
    app.activate_next = false;
}

- (void)toggleQuakeTerminal:(id)sender
{
    toggle_quake();
}

- (void)toggleSecureInput:(id)sender
{
    NSUserDefaults *defaults = NSUserDefaults.standardUserDefaults;
    [defaults setBool:![defaults boolForKey:secure_input_key] forKey:secure_input_key];
    update_secure_input();
}

- (void)applicationDidBecomeActive:(NSNotification *)notification
{
    update_secure_input();
}

- (void)applicationDidResignActive:(NSNotification *)notification
{
    update_secure_input();
}

- (BOOL)validateMenuItem:(NSMenuItem *)item
{
    if (item.action == @selector(toggleSecureInput:)) {
        item.state = [NSUserDefaults.standardUserDefaults boolForKey:secure_input_key]
            ? NSControlStateValueOn : NSControlStateValueOff;
        return YES;
    }

    if (item.action == @selector(toggleQuakeTerminal:)) {
        item.title = quake_item_title();
        return app.quake != NULL;
    }

    if (item.action == @selector(showNextWaitingTerminal:))
        return status_view_next(false);

    /* (In a text field, Cmd+Z is the text's) */
    if (item.action == @selector(undoClose:)) {
        return session_layout_can_undo_close() &&
            ![NSApp.keyWindow.firstResponder isKindOfClass:[NSText class]];
    }
    return YES;
}

- (void)openSettings:(id)sender
{
    char *path = windows_settings_path();
    if (path != NULL)
        windows_create_settings(path);

    if (path == NULL || !wayl_open_in_editor(app.wayl, path, 0, 0))
        LOG_ERR("failed to open the settings");
    free(path);
}

- (void)reloadConfiguration:(id)sender
{
    app_reload_config();
}

- (void)changeShortcut:(id)sender
{
    shortcuts_change();
}

- (void)setUpAgents:(id)sender
{
    agents_set_up();
}

- (void)quitEndingSessions:(id)sender
{
    app.end_sessions = true;
    [NSApp terminate:sender];
    app.end_sessions = false;
}

- (NSApplicationTerminateReply)applicationShouldTerminate:(NSApplication *)sender
{
    if (!app.running)
        return NSTerminateNow;

    const bool end_sessions = app.end_sessions;
    if (tll_length(app.wayl->terms) == 0) {
        if (end_sessions && !app_confirm_quit(true))
            return NSTerminateCancel;
        session_layout_fini();
        if (end_sessions)
            sessions_end_detached();
        sessions_fini();
        return NSTerminateNow;
    }

    if (!app_confirm_quit(end_sessions))
        return NSTerminateCancel;

    /* Shut down all terminals; the run loop exits when they're gone */
    app.terminating = true;
    app.keep_running = false;

    /* Sessions only detach: they keep running, as they're laid out */
    if (!end_sessions)
        session_layout_save();
    session_layout_fini();
    if (end_sessions)
        sessions_end_detached();
    else
        sessions_detach_all();

    tll_foreach(app.wayl->terms, it)
        term_shutdown(it->item);

    app_run_hooks();
    return NSTerminateCancel;
}

- (NSMenu *)applicationDockMenu:(NSApplication *)sender
{
    NSMenu *menu = [[NSMenu alloc] init];
    [menu addItemWithTitle:@"New Window" action:@selector(newHomeWindow:) keyEquivalent:@""];
    [menu addItemWithTitle:quake_item_title() action:@selector(toggleQuakeTerminal:) keyEquivalent:@""];
    return menu;
}

- (BOOL)applicationShouldHandleReopen:(NSApplication *)sender hasVisibleWindows:(BOOL)visible
{
    if (!has_regular_window())
        new_window(NULL);
    return YES;
}

/* Open With, and files dropped on the Dock icon */
- (void)application:(NSApplication *)sender openURLs:(NSArray<NSURL *> *)urls
{
    /* foot was started for this: the window it started with isn't wanted */
    if (app.initial_term != NULL && CFAbsoluteTimeGetCurrent() - app.started < 1. &&
        tll_length(app.wayl->terms) == 1 && tll_front(app.wayl->terms) == app.initial_term)
    {
        term_shutdown(app.initial_term);
    }
    app.initial_term = NULL;

    for (NSURL *url in urls) {
        BOOL is_dir = NO;
        const char *path = url.fileSystemRepresentation;

        if (!url.isFileURL ||
            ![[NSFileManager defaultManager] fileExistsAtPath:url.path isDirectory:&is_dir])
        {
            LOG_WARN("%s: can't open", url.absoluteString.UTF8String);
        } else if (is_dir)
            new_window(path);
        else if (app.run_script != NULL && !app.run_script(app.run_script_data, path))
            LOG_ERR("%s: failed to run", path);
    }

    app_run_hooks();
}

/* Services: New foot Window Here, New foot Tab Here */
- (void)openFolders:(NSPasteboard *)pasteboard tabs:(bool)tabs
{
    for (NSURL *url in clipboard_file_urls(pasteboard)) {
        if (tabs)
            new_tab(url.fileSystemRepresentation);
        else
            new_window(url.fileSystemRepresentation);
    }

    [NSApp activate];
    app_run_hooks();
}

- (void)openWindow:(NSPasteboard *)pasteboard userData:(NSString *)data error:(NSString **)error
{
    [self openFolders:pasteboard tabs:false];
}

- (void)openTab:(NSPasteboard *)pasteboard userData:(NSString *)data error:(NSString **)error
{
    [self openFolders:pasteboard tabs:true];
}

- (BOOL)applicationSupportsSecureRestorableState:(NSApplication *)sender
{
    return YES;
}

- (void)screensChanged:(NSNotification *)notification
{
    update_monitors(app.wayl);
    app_run_hooks();
}

- (void)observeValueForKeyPath:(NSString *)keyPath
                      ofObject:(id)object
                        change:(NSDictionary<NSKeyValueChangeKey, id> *)change
                       context:(void *)context
{
    if (context != &appearance_context) {
        [super observeValueForKeyPath:keyPath ofObject:object change:change context:context];
        return;
    }

    /* The system's appearance changed */
    tll_foreach(app.wayl->terms, it)
        app_apply_color_theme(it->item, false);
    app_run_hooks();
}

@end

struct wayland *
wayl_init(struct fdm *fdm, struct key_binding_manager *key_binding_manager,
          bool presentation_timings)
{
    struct wayland *wayl = xcalloc(1, sizeof(*wayl));
    wayl->fdm = fdm;
    wayl->key_binding_manager = key_binding_manager;
    wayl->presentation_timings = presentation_timings;

    if (presentation_timings)
        LOG_WARN("presentation timings are not supported on macOS");

    app.wayl = wayl;
    app.serial = 1;

    @autoreleasepool {
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];

        app.delegate = [[FootAppDelegate alloc] init];
        NSApp.delegate = app.delegate;
        create_menu();
        shortcuts_init();
        notifications_init();
        NSApp.servicesProvider = app.delegate;

        [[NSNotificationCenter defaultCenter]
            addObserver:app.delegate
               selector:@selector(screensChanged:)
                   name:NSApplicationDidChangeScreenParametersNotification
                 object:nil];

        [NSApp addObserver:app.delegate
                forKeyPath:@"effectiveAppearance"
                   options:0
                   context:&appearance_context];

        [NSApp finishLaunching];
    }

    update_monitors(wayl);
    if (tll_length(wayl->monitors) == 0) {
        LOG_ERR("no monitors");
        goto err;
    }

    seat_init(wayl);

    /* FDM events are dispatched from the main run loop, in its common
     * modes. Not from the main dispatch queue: run loops nested in a
     * main queue block (e.g. a modal alert shown from one) don't
     * service it */
    app.fdm_cffd = CFFileDescriptorCreate(NULL, fdm_fd(fdm), false, &fdm_callback, NULL);
    CFFileDescriptorEnableCallBacks(app.fdm_cffd, kCFFileDescriptorReadCallBack);
    app.fdm_source = CFFileDescriptorCreateRunLoopSource(NULL, app.fdm_cffd, 0);
    CFRunLoopAddSource(CFRunLoopGetMain(), app.fdm_source, kCFRunLoopCommonModes);

    /* Run FDM hooks before the run loop goes to sleep (and before
     * Core Animation commits its implicit transactions) */
    app.observer = CFRunLoopObserverCreate(
        NULL, kCFRunLoopBeforeWaiting, true, 0, &before_waiting, NULL);
    CFRunLoopAddObserver(CFRunLoopGetMain(), app.observer, kCFRunLoopCommonModes);

    /* Sessions: the windows' layout is kept */
    session_layout_init(fdm);

    return wayl;

err:
    wayl_destroy(wayl);
    return NULL;
}

void
wayl_destroy(struct wayland *wayl)
{
    if (wayl == NULL)
        return;

    /* However foot exits (e.g. SIGTERM), its sessions keep running */
    sessions_detach_all();

    tll_foreach(wayl->terms, it) {
        static bool have_warned = false;
        if (!have_warned) {
            have_warned = true;
            LOG_WARN("there are terminals still running");
        }
        term_destroy(it->item);
    }
    tll_free(wayl->terms);

    if (app.observer != NULL) {
        CFRunLoopRemoveObserver(CFRunLoopGetMain(), app.observer, kCFRunLoopCommonModes);
        CFRelease(app.observer);
        app.observer = NULL;
    }

    if (app.fdm_source != NULL) {
        CFRunLoopRemoveSource(CFRunLoopGetMain(), app.fdm_source, kCFRunLoopCommonModes);
        CFRelease(app.fdm_source);
        app.fdm_source = NULL;
    }

    if (app.fdm_cffd != NULL) {
        CFFileDescriptorInvalidate(app.fdm_cffd);
        CFRelease(app.fdm_cffd);
        app.fdm_cffd = NULL;
    }

    tll_foreach(wayl->seats, it) {
        seat_destroy(&it->item);
        tll_remove(wayl->seats, it);
    }

    tll_foreach(wayl->monitors, it) {
        monitor_destroy(&it->item);
        tll_remove(wayl->monitors, it);
    }

    [[NSNotificationCenter defaultCenter] removeObserver:app.delegate];
    [NSApp removeObserver:app.delegate
               forKeyPath:@"effectiveAppearance"
                  context:&appearance_context];

    session_layout_fini();
    sessions_fini();

    app.wayl = NULL;
    free(wayl);
}

void
wayl_flush(struct wayland *wayl)
{
    [CATransaction flush];
}

void
wayl_roundtrip(struct wayland *wayl)
{
    [CATransaction flush];
}

bool
wayl_fractional_scaling(const struct wayland *wayl)
{
    return false;
}

bool
wayl_do_linear_blending(const struct wayland *wayl, const struct config *conf)
{
    /* TODO: linear blending, with half-float IOSurfaces */
    return false;
}

bool
wayl_get_activation_token(
    struct wayland *wayl, struct seat *seat, uint32_t serial,
    struct wl_window *win, activation_token_cb_t cb, void *cb_data)
{
    /* There are no activation tokens on macOS */
    return false;
}

void
wayl_activate(struct wayland *wayl, struct wl_window *win, const char *token)
{
    if (win == NULL || win->nswindow == NULL)
        return;

    NSWindow *nswindow = (__bridge NSWindow *)win->nswindow;
    [NSApp activateIgnoringOtherApps:YES];
    [nswindow makeKeyAndOrderFront:nil];

    /* The pane, e.g. of a notification, even if another one is zoomed */
    [(__bridge FootSplitView *)win->splits focusPane:win];
}

/*
 * Cursors
 */

static NSCursor *
cursor_for_name(const char *name)
{
    if (name == NULL)
        return nil;

    static const struct {
        const char *name;
        const char *sel;  /* NSCursor class method */
    } map[] = {
        {"default", "arrowCursor"},
        {"left_ptr", "arrowCursor"},
        {"text", "IBeamCursor"},
        {"xterm", "IBeamCursor"},
        {"vertical-text", "IBeamCursorForVerticalLayout"},
        {"pointer", "pointingHandCursor"},
        {"hand", "pointingHandCursor"},
        {"hand2", "pointingHandCursor"},
        {"crosshair", "crosshairCursor"},
        {"cross", "crosshairCursor"},
        {"cell", "crosshairCursor"},
        {"grab", "openHandCursor"},
        {"hand1", "openHandCursor"},
        {"grabbing", "closedHandCursor"},
        {"not-allowed", "operationNotAllowedCursor"},
        {"no-drop", "operationNotAllowedCursor"},
        {"crossed_circle", "operationNotAllowedCursor"},
        {"copy", "dragCopyCursor"},
        {"dnd-copy", "dragCopyCursor"},
        {"alias", "dragLinkCursor"},
        {"dnd-link", "dragLinkCursor"},
        {"context-menu", "contextualMenuCursor"},
        {"col-resize", "resizeLeftRightCursor"},
        {"ew-resize", "resizeLeftRightCursor"},
        {"sb_h_double_arrow", "resizeLeftRightCursor"},
        {"row-resize", "resizeUpDownCursor"},
        {"ns-resize", "resizeUpDownCursor"},
        {"sb_v_double_arrow", "resizeUpDownCursor"},
        {"e-resize", "resizeRightCursor"},
        {"right_side", "resizeRightCursor"},
        {"w-resize", "resizeLeftCursor"},
        {"left_side", "resizeLeftCursor"},
        {"n-resize", "resizeUpCursor"},
        {"top_side", "resizeUpCursor"},
        {"s-resize", "resizeDownCursor"},
        {"bottom_side", "resizeDownCursor"},
        {"move", "openHandCursor"},
        {"all-scroll", "openHandCursor"},
        {"fleur", "openHandCursor"},
        {"wait", "arrowCursor"},
        {"progress", "arrowCursor"},
        {"help", "arrowCursor"},
    };

    for (size_t i = 0; i < ALEN(map); i++) {
        if (strcmp(map[i].name, name) == 0) {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Warc-performSelector-leaks"
            return [NSCursor performSelector:NSSelectorFromString(@(map[i].sel))];
#pragma clang diagnostic pop
        }
    }

    return nil;
}

bool
wayl_cursor_is_valid(const char *name)
{
    return cursor_for_name(name) != nil;
}

static NSCursor *current_cursor = nil;

NSCursor *
window_cursor(void)
{
    return current_cursor != nil ? current_cursor : [NSCursor arrowCursor];
}

void
wayl_set_cursor(struct seat *seat, enum cursor_shape shape, const char *custom_name)
{
    switch (shape) {
    case CURSOR_SHAPE_NONE:
        return;

    case CURSOR_SHAPE_HIDDEN:
        [NSCursor setHiddenUntilMouseMoves:YES];
        return;

    case CURSOR_SHAPE_CUSTOM:
        current_cursor = cursor_for_name(custom_name);
        break;

    case CURSOR_SHAPE_TEXT:
        current_cursor = [NSCursor IBeamCursor];
        break;

    case CURSOR_SHAPE_LEFT_PTR:
    default:
        current_cursor = [NSCursor arrowCursor];
        break;
    }

    [window_cursor() set];
}
