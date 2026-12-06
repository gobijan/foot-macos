#import "app.h"
#import "split-view.h"

#include <string.h>

#define LOG_MODULE "status-view"
#define LOG_ENABLE_DBG 0
#include "log.h"
#include "control.h"
#include "notify.h"
#include "session.h"
#include "status.h"
#include "terminal.h"
#include "xmalloc.h"

/*
 * What the terminals' programs say about themselves (status.h), for
 * who isn't looking at them:
 *
 * - a tab shows the most urgent of what its panes say (tabs.m)
 * - the Dock counts the terminals that wait for the user, are done, or
 *   failed: all but the one with the keyboard
 * - a notification, when one starts to wait, is done or failed (not
 *   for the terminal with the keyboard, as all notifications)
 * - Window > Show Next Waiting Terminal goes to them, one by one
 * - foot @ ls and events (control.m)
 *
 * What's done or failed has been seen once its terminal has the
 * keyboard: it's forgotten then (in footd too, for a session).
 */

static const char *
text_of(const struct status_record *status)
{
    return status->msg != NULL ? status->msg : status->title;
}

/* The tabs and the Dock: as it is now */
static void
update(void)
{
    struct wayland *wayl = app_wayland();
    const struct seat *seat = app_seat();
    if (wayl == NULL)
        return;

    /* Each window's most urgent */
    NSMapTable<NSWindow *, NSValue *> *shown = [NSMapTable strongToStrongObjectsMapTable];
    NSUInteger waiting = 0;

    tll_foreach(wayl->terms, it) {
        const struct terminal *term = it->item;
        const struct wl_window *win = term->window;

        struct status_record status;
        if (win == NULL || win->nswindow == NULL || !status_get(term, &status))
            continue;

        if ((status.state == STATUS_BLOCKED || status.state == STATUS_DONE ||
             status.state == STATUS_ERROR) &&
            (seat == NULL || seat->kbd_focus != term))
        {
            waiting++;
        }

        NSWindow *window = (__bridge NSWindow *)win->nswindow;
        NSValue *value = [shown objectForKey:window];

        struct status_record other;
        if (value != nil) {
            [value getValue:&other size:sizeof(other)];

            /* (As status_get(): who waits, what failed, what works, what's done) */
            static const int urgency[] = {
                [STATUS_BLOCKED] = 4, [STATUS_ERROR] = 3, [STATUS_WORKING] = 2, [STATUS_DONE] = 1,
            };
            if (urgency[other.state] >= urgency[status.state])
                continue;
        }

        [shown setObject:[NSValue valueWithBytes:&status objCType:@encode(struct status_record)]
                  forKey:window];
    }

    for (NSWindow *window in NSApp.windows) {
        NSValue *value = [shown objectForKey:window];
        if (value == nil) {
            tabs_window_set_status(window, STATUS_NONE, -1, nil);
            continue;
        }

        struct status_record status;
        [value getValue:&status size:sizeof(status)];

        const char *text = text_of(&status);
        tabs_window_set_status(window, status.state, status.progress,
                               text != NULL ? [NSString stringWithUTF8String:text] : nil);
    }

    NSString *badge = waiting > 0 ? [NSString stringWithFormat:@"%lu", (unsigned long)waiting] : nil;
    NSDockTile *dock = NSApp.dockTile;
    if (!(badge == dock.badgeLabel || [badge isEqualToString:dock.badgeLabel]))
        dock.badgeLabel = badge;
}

/* Once back in the run loop, once (the terminals' lists and focus are as they'll be) */
void
status_view_update(void)
{
    static bool pending;
    if (pending)
        return;

    pending = true;
    CFRunLoopPerformBlock(CFRunLoopGetMain(), kCFRunLoopCommonModes, ^{
        pending = false;
        @autoreleasepool {
            update();
        }
    });
    CFRunLoopWakeUp(CFRunLoopGetMain());
}

/* The terminal has the keyboard: what was done or failed has been seen */
static void
seen(struct terminal *term)
{
    if (!status_seen(term))
        return;

    session_link_seen(term->session);
    control_status(term);
}

void
status_view_focused(struct wl_window *win)
{
    const struct seat *seat = app_seat();
    if (win->term != NULL && seat != NULL && seat->kbd_focus == win->term)
        seen(win->term);
    status_view_update();
}

bool
status_view_next(bool show)
{
    struct wayland *wayl = app_wayland();
    const struct seat *seat = app_seat();
    if (wayl == NULL)
        return false;

    const struct terminal *current = seat != NULL ? seat->kbd_focus : NULL;

    /* From the one after the current terminal on, around: the first of the most urgent */
    static const int urgency[] = {[STATUS_BLOCKED] = 3, [STATUS_ERROR] = 2, [STATUS_DONE] = 1};
    struct terminal *next = NULL;
    int most = 0;

    for (int after = current != NULL; after >= 0; after--) {
        bool passed = current == NULL;

        tll_foreach(wayl->terms, it) {
            struct terminal *term = it->item;
            if (term == current) {
                passed = true;
                continue;
            }

            /* (First those after it, then those before it) */
            struct status_record status;
            if (passed != (after || current == NULL) || term->window == NULL ||
                term->window->nswindow == NULL || term->shutdown.in_progress ||
                !status_get(term, &status))
            {
                continue;
            }

            if (urgency[status.state] > most) {
                most = urgency[status.state];
                next = term;
            }
        }
    }

    if (next == NULL)
        return false;
    if (!show)
        return true;

    struct wl_window *win = next->window;
    NSWindow *window = (__bridge NSWindow *)win->nswindow;
    [NSApp activateIgnoringOtherApps:YES];
    [window makeKeyAndOrderFront:nil];
    [(__bridge FootSplitView *)win->splits focusPane:win];
    return true;
}

/* A notification: for who is elsewhere (in another application, window or split) */
static void
tell(struct terminal *term, const char *title, char *body)
{
    struct notification notif = {
        .title = xstrdup(title),
        .body = body,
        .expire_time = -1,
        .focus = true,
    };

    /* Not with the keyboard focus, as the programs' (inhibit-when-focused) */
    notify_notify(term, &notif);
    notify_free(term, &notif);
}

void
status_changed(struct terminal *term, bool quiet)
{
    struct wl_window *win = term->window;
    if (win == NULL)
        return;

    control_status(term);

    const char *title;
    char *body;
    if (status_to_tell(term, quiet, &title, &body))
        tell(term, title, body);

    const struct seat *seat = app_seat();
    if (seat != NULL && seat->kbd_focus == term)
        seen(term);

    status_view_update();
}
