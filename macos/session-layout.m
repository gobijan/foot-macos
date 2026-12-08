/*
 * The windows' layout, for persistent sessions (macos/session.h).
 *
 * footd keeps it, for the next foot: which sessions are in which
 * windows, and where. The windows (with their tabs, and their splits'
 * trees, frames and focus) and the quake terminal. It's sent whenever
 * it changed (once per run loop iteration, at most), and when foot
 * quits.
 *
 * When foot starts, the sessions no window is attached to are restored
 * that way: their windows are opened, split and placed, then they're
 * attached (with the windows' final sizes: they're held until then).
 * Sessions that aren't in the layout get windows of their own.
 */

#import "app.h"
#import "session-layout.h"
#import "split-view.h"
#import "view.h"

#include <tllist.h>

#define LOG_MODULE "layout"
#define LOG_ENABLE_DBG 0
#include "log.h"
#include "fdm.h"
#include "session.h"
#include "terminal.h"

#define LAYOUT_VERSION 1

static struct {
    struct fdm *fdm;
    bool hooked;
    bool dirty;
    bool frozen;    /* Saved for the last time: the windows are going */
    NSData *sent;

    /* Restoring: the windows' frames, until they're configured */
    NSMapTable<NSWindow *, NSValue *> *frames;

    /* The quake terminal's session, until it's started */
    uint64_t quake_session;

    /*
     * Undo Close: what was closed and can still be opened again (the
     * latest last), and what's being closed right now
     */
    NSMutableArray<NSMutableDictionary *> *closed;
    NSMutableDictionary *closing;
    /* Sessions being re-opened by Undo Close, until sessions_release() sends ATTACH */
    NSMutableSet<NSNumber *> *restoring;
} layout;

/* Seconds a closed pane's session is kept for */
#define UNDO_CLOSE_SECONDS 5.

/*
 * Saving
 */

static uint64_t
pane_session(const struct wl_window *win)
{
    return win != NULL && win->term != NULL && !win->term->shutdown.in_progress
        ? session_link_id(win->term->session) : 0;
}

/* A split tree, without the panes that aren't sessions; nil if none is */
static NSDictionary *
save_node(const struct split *node)
{
    if (node->kind == SPLIT_LEAF) {
        const uint64_t id = pane_session(node->pane);
        if (id == 0)
            return nil;

        /* View > Change Title */
        const struct wl_window *pane = node->pane;
        NSString *title = pane->fixed_title != NULL ? @(pane->fixed_title) : nil;
        return title != nil ? @{@"session": @(id), @"title": title} : @{@"session": @(id)};
    }

    NSDictionary *first = save_node(node->first);
    NSDictionary *second = save_node(node->second);
    if (first == nil || second == nil)
        return first != nil ? first : second;

    return @{
        @"split": node->kind == SPLIT_HORIZONTAL ? @"horizontal" : @"vertical",
        @"ratio": @(node->ratio),
        @"first": first,
        @"second": second,
    };
}

static FootSplitView *
splits_of(NSWindow *window)
{
    return [window.contentView isKindOfClass:[FootSplitView class]]
        ? window.contentView : nil;
}

/* The windows with sessions, as they are: front to back */
static NSMutableArray<NSDictionary *> *
windows_now(void)
{
    NSMutableArray<NSDictionary *> *windows = [NSMutableArray array];
    NSMutableArray<NSArray<NSWindow *> *> *groups = [NSMutableArray array];

    /* Front to back */
    NSInteger order = 0;
    for (NSWindow *window in NSApp.orderedWindows) {
        FootSplitView *splits = splits_of(window);
        if (splits == nil || splits.focused == NULL || splits.focused->quake)
            continue;

        NSDictionary *tree = save_node(splits.root);
        if (tree == nil)
            continue;

        /* Tabs are windows of their own, in a group */
        NSArray<NSWindow *> *tabs = window.tabbedWindows;
        NSInteger group = -1, tab = 0;
        if (tabs.count > 1) {
            for (NSUInteger i = 0; i < groups.count && group < 0; i++) {
                if ([groups[i] containsObject:window])
                    group = i;
            }
            if (group < 0) {
                [groups addObject:tabs];
                group = groups.count - 1;
            }
            tab = [tabs indexOfObject:window];
        }

        const uint64_t focused = pane_session(splits.focused);

        [windows addObject:@{
            @"order": @(order++),
            @"frame": NSStringFromRect(window.frame),
            @"fullscreen": @((window.styleMask & NSWindowStyleMaskFullScreen) != 0),
            @"key": @(window.isKeyWindow || window.isMainWindow),
            @"group": @(group),
            @"tab": @(tab),
            @"selected": @(tabs.count <= 1 || window.tabGroup.selectedWindow == window),
            @"focused": @(focused),
            @"tree": tree,
        }];
    }

    return windows;
}

static NSData *
serialize(void)
{
    NSMutableDictionary *root = [NSMutableDictionary dictionary];
    root[@"version"] = @(LAYOUT_VERSION);
    root[@"windows"] = windows_now();

    struct terminal *quake = quake_terminal();
    const uint64_t quake_session = quake != NULL
        ? session_link_id(quake->session) : layout.quake_session;
    if (quake_session != 0)
        root[@"quake"] = @(quake_session);

    NSError *error = nil;
    NSData *data = [NSPropertyListSerialization
        dataWithPropertyList:root format:NSPropertyListBinaryFormat_v1_0
                     options:0 error:&error];
    if (data == nil)
        LOG_ERR("failed to serialize the layout: %s", error.description.UTF8String);
    return data;
}

void
session_layout_save(void)
{
    layout.dirty = false;
    if (layout.frozen)
        return;

    @autoreleasepool {
        NSData *data = serialize();
        if (data == nil || [data isEqualToData:layout.sent])
            return;

        sessions_set_layout(data.bytes, data.length);
        layout.sent = data;
    }
}

/* A window, or its splits, being resized with the mouse: it changes all the time */
static bool
resizing(void)
{
    tll_foreach(app_wayland()->terms, it) {
        if (it->item->window != NULL && it->item->window->is_resizing)
            return true;
    }
    return false;
}

static void
fdm_hook(struct fdm *fdm, void *data)
{
    /* Once it's done (the hooks run then, too) */
    if (layout.dirty && !resizing())
        session_layout_save();
}

/* Undo Close, below */
static void kept(uint64_t id, uint64_t token);
static void forget(NSMutableDictionary *entry);

void
session_layout_init(struct fdm *fdm)
{
    layout.fdm = fdm;
    layout.hooked = fdm_hook_add(fdm, &fdm_hook, NULL, FDM_HOOK_PRIORITY_LOW);
    layout.closed = [NSMutableArray array];
    layout.restoring = [NSMutableSet set];
    layout.frames = [NSMapTable weakToStrongObjectsMapTable];
    sessions_on_kept(&kept);
}

void
session_layout_fini(void)
{
    /* What's sent last is what the windows were before they're gone */
    layout.frozen = true;

    /* What was closed stays closed */
    if (layout.closing != nil)
        forget(layout.closing);
    for (NSMutableDictionary *entry in layout.closed)
        forget(entry);
    layout.closing = nil;
    layout.closed = nil;
    layout.restoring = nil;

    if (layout.hooked)
        fdm_hook_del(layout.fdm, &fdm_hook, FDM_HOOK_PRIORITY_LOW);
    layout.hooked = false;
    layout.sent = nil;
    layout.frames = nil;
}

void
session_layout_changed(void)
{
    layout.dirty = true;
}

/*
 * Restoring
 */

uint64_t
session_layout_take_quake_session(void)
{
    const uint64_t id = layout.quake_session;
    layout.quake_session = 0;
    return id;
}

bool
session_layout_restored_frame(NSWindow *window, NSRect *frame)
{
    NSValue *value = [layout.frames objectForKey:window];
    if (value == nil)
        return false;

    [layout.frames removeObjectForKey:window];
    *frame = value.rectValue;
    return true;
}

static NSNumber *
first_session(NSDictionary *node)
{
    return node[@"session"] != nil ? node[@"session"] : first_session(node[@"first"]);
}

/* The tree, without the sessions that are gone (or taken) */
static NSDictionary *
prune(NSDictionary *node, NSMutableSet<NSNumber *> *available)
{
    if (![node isKindOfClass:[NSDictionary class]])
        return nil;

    NSNumber *session = node[@"session"];
    if (session != nil) {
        if (![session isKindOfClass:[NSNumber class]] || ![available containsObject:session])
            return nil;
        [available removeObject:session];
        return node;
    }

    NSDictionary *first = prune(node[@"first"], available);
    NSDictionary *second = prune(node[@"second"], available);
    if (first == nil || second == nil)
        return first != nil ? first : second;

    NSMutableDictionary *pruned = [node mutableCopy];
    pruned[@"first"] = first;
    pruned[@"second"] = second;
    return pruned;
}

/* A terminal attached to 'session' (once released), in a new window, tab or split */
static struct terminal *
open_session(NSNumber *session, NSWindow *tab_parent,
             struct wl_window *split_parent, enum split_dir dir)
{
    sessions_attach_next(session.unsignedLongLongValue, true);
    struct terminal *term = app_new_terminal(NULL, tab_parent, split_parent, dir);
    sessions_attach_next(0, false);
    return term;
}

/*
 * 'leaf' is the pane that's 'node': each split splits it, the first
 * half being the pane, the second a new one
 */
static void
restore_node(NSDictionary *node, struct wl_window *leaf,
             NSMutableDictionary<NSNumber *, NSValue *> *panes)
{
    if (node[@"session"] != nil) {
        panes[node[@"session"]] = [NSValue valueWithPointer:leaf];
        if ([node[@"title"] isKindOfClass:[NSString class]])
            window_set_fixed_title(leaf, [node[@"title"] UTF8String]);
        return;
    }

    const bool horizontal = [node[@"split"] isEqual:@"horizontal"];
    struct terminal *second = open_session(
        first_session(node[@"second"]), nil, leaf,
        horizontal ? SPLIT_RIGHT : SPLIT_DOWN);

    if (second == NULL || second->window == NULL) {
        restore_node(node[@"first"], leaf, panes);
        return;
    }

    FootSplitView *splits = (__bridge FootSplitView *)leaf->splits;
    NSNumber *ratio = node[@"ratio"];
    if ([ratio isKindOfClass:[NSNumber class]])
        [splits setRatio:ratio.doubleValue ofSplitAbove:second->window];

    restore_node(node[@"first"], leaf, panes);
    restore_node(node[@"second"], second->window, panes);
}

/*
 * A window as it was ('window', with what's left of its tree), with its
 * sessions: a tab of 'tab_parent', or (nil) a window where it was. For
 * finish(), it's added to 'restored'.
 */
static NSWindow *
open_window(NSDictionary *window, NSDictionary *tree, NSWindow *tab_parent,
            NSMutableArray<NSDictionary *> *restored)
{
    struct terminal *term = open_session(first_session(tree), tab_parent, NULL, 0);
    if (term == NULL || term->window == NULL)
        return nil;

    NSWindow *nswindow = (__bridge NSWindow *)term->window->nswindow;

    /* Tabs share the window's frame */
    NSString *frame = window[@"frame"];
    if (tab_parent == nil && [frame isKindOfClass:[NSString class]]) {
        [layout.frames setObject:[NSValue valueWithRect:NSRectFromString(frame)]
                          forKey:nswindow];
    }

    NSMutableDictionary<NSNumber *, NSValue *> *panes = [NSMutableDictionary dictionary];
    restore_node(tree, term->window, panes);

    [restored addObject:@{
        @"window": nswindow,
        @"panes": panes,
        @"focused": (window[@"focused"] != nil ? window[@"focused"] : @0),
        @"selected": (window[@"selected"] != nil ? window[@"selected"] : @YES),
        @"key": (window[@"key"] != nil ? window[@"key"] : @NO),
        @"fullscreen": (window[@"fullscreen"] != nil ? window[@"fullscreen"] : @NO),
    }];
    return nswindow;
}

/*
 * Once the windows are configured (and placed): the tabs selected,
 * the panes focused; then the sessions are attached, in their
 * final sizes
 */
static void
finish(NSArray<NSDictionary *> *restored)
{
    CFRunLoopPerformBlock(CFRunLoopGetMain(), kCFRunLoopCommonModes, ^{
        NSWindow *key = nil;
        for (NSDictionary *window in restored) {
            NSWindow *nswindow = window[@"window"];
            FootSplitView *splits = splits_of(nswindow);
            if (splits == nil || splits.count == 0)
                continue;

            /* (Undo Close: the first tab again) */
            NSWindow *before = window[@"before"];
            NSWindowTabGroup *group = nswindow.tabGroup;
            if (before != nil && group != nil && before.tabGroup == group) {
                const NSUInteger index = [group.windows indexOfObjectIdenticalTo:before];
                if (index != NSNotFound) {
                    [group removeWindow:nswindow];
                    [group insertWindow:nswindow atIndex:index];
                }
            }

            NSValue *focused = window[@"panes"][window[@"focused"]];
            if (focused != nil)
                [splits focusPane:focused.pointerValue];

            if ([window[@"selected"] boolValue] && nswindow.tabGroup != nil)
                nswindow.tabGroup.selectedWindow = nswindow;

            if ([window[@"key"] boolValue])
                key = nswindow;
        }

        if (key != nil)
            [key makeKeyAndOrderFront:nil];

        for (NSDictionary *window in restored) {
            NSWindow *nswindow = window[@"window"];
            FootSplitView *splits = splits_of(nswindow);
            if ([window[@"fullscreen"] boolValue] && splits != nil && splits.count > 0 &&
                !(nswindow.styleMask & NSWindowStyleMaskFullScreen))
            {
                [nswindow toggleFullScreen:nil];
            }
        }

        CFRunLoopPerformBlock(CFRunLoopGetMain(), kCFRunLoopCommonModes, ^{
            sessions_release();
            for (NSDictionary *window in restored) {
                [layout.frames removeObjectForKey:window[@"window"]];
                for (NSNumber *session in [window[@"panes"] allKeys])
                    [layout.restoring removeObject:session];
            }
            session_layout_changed();
            app_run_hooks();
        });
        CFRunLoopWakeUp(CFRunLoopGetMain());
        app_run_hooks();
    });
    CFRunLoopWakeUp(CFRunLoopGetMain());
}

bool
session_layout_restore(struct fdm *fdm)
{
    struct session_list list;
    if (!sessions_list(fdm, &list))
        return false;

    NSMutableSet<NSNumber *> *available = [NSMutableSet set];
    for (size_t i = 0; i < list.count; i++) {
        if (!list.sessions[i].attached)
            [available addObject:@(list.sessions[i].id)];
    }

    NSDictionary *saved = nil;
    if (list.layout != NULL) {
        NSData *data = [NSData dataWithBytes:list.layout length:list.layout_len];
        saved = [NSPropertyListSerialization propertyListWithData:data options:0
                                                           format:NULL error:nil];
        if (![saved isKindOfClass:[NSDictionary class]] ||
            ![saved[@"version"] isEqual:@(LAYOUT_VERSION)])
        {
            saved = nil;
        }
    }
    session_list_free(&list);

    if (available.count == 0)
        return false;

    LOG_INFO("restoring %zu sessions", (size_t)available.count);

    /* The quake terminal's, for when it's shown */
    NSNumber *quake = saved[@"quake"];
    if ([quake isKindOfClass:[NSNumber class]] && [available containsObject:quake]) {
        layout.quake_session = quake.unsignedLongLongValue;
        [available removeObject:quake];
    }

    if (available.count == 0)
        return false;


    /*
     * Windows, and tab groups, back to front (the front one is opened
     * last); a group's tabs in their order
     */
    NSArray *saved_windows = [saved[@"windows"] isKindOfClass:[NSArray class]]
        ? saved[@"windows"] : @[];

    NSMutableArray<NSMutableArray<NSDictionary *> *> *units = [NSMutableArray array];
    NSMutableDictionary<NSNumber *, NSMutableArray<NSDictionary *> *> *groups = [NSMutableDictionary dictionary];
    for (NSDictionary *window in saved_windows) {
        if (![window isKindOfClass:[NSDictionary class]])
            continue;

        NSNumber *group = [window[@"group"] isKindOfClass:[NSNumber class]] ? window[@"group"] : @(-1);
        if (group.integerValue >= 0 && groups[group] != nil) {
            [groups[group] addObject:window];
            continue;
        }

        NSMutableArray<NSDictionary *> *unit = [NSMutableArray arrayWithObject:window];
        [units addObject:unit];
        if (group.integerValue >= 0)
            groups[group] = unit;
    }

    for (NSMutableArray<NSDictionary *> *unit in units) {
        [unit sortUsingComparator:^NSComparisonResult(NSDictionary *a, NSDictionary *b) {
            return [a[@"tab"] compare:b[@"tab"]];
        }];
    }

    /* The frontmost of a unit's windows is where it is */
    NSInteger (^front)(NSArray<NSDictionary *> *) = ^NSInteger(NSArray<NSDictionary *> *unit) {
        NSInteger order = NSIntegerMax;
        for (NSDictionary *window in unit)
            order = MIN(order, [window[@"order"] integerValue]);
        return order;
    };
    [units sortUsingComparator:^NSComparisonResult(NSArray *a, NSArray *b) {
        const NSInteger fa = front(a), fb = front(b);
        return fa > fb ? NSOrderedAscending : fa < fb ? NSOrderedDescending : NSOrderedSame;
    }];

    NSMutableArray<NSDictionary *> *restored = [NSMutableArray array];

    for (NSArray<NSDictionary *> *unit in units) {
        NSWindow *tab_parent = nil;

        for (NSDictionary *window in unit) {
            NSDictionary *tree = prune(window[@"tree"], available);
            if (tree == nil)
                continue;

            /* The next tab is the one after this one (a tab is added after its parent) */
            NSWindow *nswindow = open_window(window, tree, tab_parent, restored);
            if (nswindow != nil)
                tab_parent = nswindow;
        }
    }

    /* The rest (e.g. without a layout): a window each */
    for (NSNumber *session in [available.allObjects sortedArrayUsingSelector:@selector(compare:)])
        open_session(session, nil, NULL, 0);

    finish(restored);
    return true;
}

/*
 * Undo Close
 */

static NSTimeInterval
undo_close_seconds(void)
{
    const char *seconds = getenv("SHOE_UNDO_CLOSE");
    return seconds != NULL ? strtod(seconds, NULL) : UNDO_CLOSE_SECONDS;
}

/* The pane that shows the session (and isn't being closed) */
static struct wl_window *
pane_of(NSNumber *session)
{
    struct wayland *wayl = app_wayland();
    if (session == nil || wayl == NULL)
        return NULL;

    tll_foreach(wayl->terms, it) {
        struct wl_window *win = it->item->window;
        if (win != NULL && win->nswindow != NULL &&
            pane_session(win) == session.unsignedLongLongValue)
        {
            return win;
        }
    }
    return NULL;
}

static bool
in_tree(NSDictionary *node, NSNumber *session)
{
    return node[@"session"] != nil
        ? [node[@"session"] isEqual:session]
        : in_tree(node[@"first"], session) || in_tree(node[@"second"], session);
}

/* A pane of the tree that isn't closed: its first, or its last */
static NSNumber *
remaining(NSDictionary *node, NSSet<NSNumber *> *closed, BOOL last)
{
    NSNumber *session = node[@"session"];
    if (session != nil)
        return [closed containsObject:session] ? nil : session;

    NSNumber *found = remaining(node[last ? @"second" : @"first"], closed, last);
    return found != nil ? found : remaining(node[last ? @"first" : @"second"], closed, last);
}

/*
 * The closed panes of a window that's still there: each with the pane
 * that was next to it ("next"), and where it was from there ("dir").
 * 'path': the splits above 'node', and whether it's their first half.
 */
static void
closed_panes(NSDictionary *node, NSSet<NSNumber *> *closed,
             NSMutableArray<NSArray *> *path, NSMutableArray<NSDictionary *> *found)
{
    NSNumber *session = node[@"session"];
    if (session == nil) {
        [path addObject:@[node, @YES]];
        closed_panes(node[@"first"], closed, path, found);
        path[path.count - 1] = @[node, @NO];
        closed_panes(node[@"second"], closed, path, found);
        [path removeLastObject];
        return;
    }

    if (![closed containsObject:session])
        return;

    for (NSArray *step in path.reverseObjectEnumerator) {
        NSDictionary *split = step[0];
        const BOOL first = [step[1] boolValue];
        NSDictionary *other = split[first ? @"second" : @"first"];

        /* (The nearest one: the other half's first pane, or its last) */
        NSNumber *next = remaining(other, closed, !first);
        if (next == nil)
            continue;

        const BOOL horizontal = [split[@"split"] isEqual:@"horizontal"];
        NSMutableDictionary *pane = [node mutableCopy];
        pane[@"next"] = next;
        pane[@"dir"] = @(first ? (horizontal ? SPLIT_LEFT : SPLIT_UP)
                               : (horizontal ? SPLIT_RIGHT : SPLIT_DOWN));

        /* (Of the two of them; with more in the other half, it's a half of that pane) */
        if (other[@"session"] != nil && split[@"ratio"] != nil)
            pane[@"ratio"] = split[@"ratio"];
        [found addObject:pane];
        return;
    }
}

/* It can't be opened again any more: its sessions end */
static void
forget(NSMutableDictionary *entry)
{
    /* (The timer's block has the entry) */
    [entry[@"timer"] invalidate];
    [entry removeObjectForKey:@"timer"];

    /* (One whose window isn't gone yet: kept() ends it) */
    NSDictionary<NSNumber *, NSNumber *> *tokens = entry[@"tokens"];
    for (NSNumber *session in tokens)
        sessions_end(session.unsignedLongLongValue, tokens[session].unsignedLongLongValue);
    [entry[@"tokens"] removeAllObjects];
}

/* session.c: the window of a session that's kept is gone */
static void
kept(uint64_t id, uint64_t token)
{
    @autoreleasepool {
        NSNumber *session = @(id);
        if ([layout.closing[@"sessions"] containsObject:session]) {
            layout.closing[@"tokens"][session] = @(token);
            return;
        }

        for (NSMutableDictionary *entry in layout.closed) {
            if ([entry[@"sessions"] containsObject:session]) {
                entry[@"tokens"][session] = @(token);
                return;
            }
        }

        /* Currently being re-opened (before sessions_release() sets sent=true) */
        if ([layout.restoring containsObject:session])
            return;

        /* Too late to open it again; if it has been, it has another window */
        if (pane_of(session) == NULL)
            sessions_end(id, token);
    }
}

/* All the panes of this turn of the run loop are closing: what to open again */
static void
closing_done(void)
{
    NSMutableDictionary *entry = layout.closing;
    layout.closing = nil;
    if (entry == nil)
        return;

    NSSet<NSNumber *> *sessions = entry[@"sessions"];
    NSArray<NSDictionary *> *before = entry[@"before"];
    NSMutableArray<NSDictionary *> *windows = [NSMutableArray array];
    NSMutableArray<NSDictionary *> *panes = [NSMutableArray array];

    for (NSDictionary *window in before) {
        NSDictionary *tree = window[@"tree"];
        if (remaining(tree, sessions, NO) != nil) {
            /* Splits of a window that's still there */
            closed_panes(tree, sessions, [NSMutableArray array], panes);
            continue;
        }

        /*
         * All of it. A tab: it was after a tab that's still there, or
         * else before one
         */
        NSMutableDictionary *closed = [window mutableCopy];
        NSDictionary *previous = nil, *next = nil;
        for (NSDictionary *other in before) {
            if ([window[@"group"] integerValue] < 0 || ![other[@"group"] isEqual:window[@"group"]] ||
                remaining(other[@"tree"], sessions, NO) == nil)
            {
                continue;
            }

            const NSInteger tab = [other[@"tab"] integerValue];
            if (tab < [window[@"tab"] integerValue]) {
                if (previous == nil || tab > [previous[@"tab"] integerValue])
                    previous = other;
            } else if (next == nil || tab < [next[@"tab"] integerValue])
                next = other;
        }

        if (previous != nil)
            closed[@"after"] = remaining(previous[@"tree"], sessions, NO);
        else if (next != nil)
            closed[@"before"] = remaining(next[@"tree"], sessions, NO);
        [windows addObject:closed];
    }

    [entry removeObjectForKey:@"before"];
    if (layout.frozen || windows.count + panes.count == 0) {
        forget(entry);
        return;
    }

    /* A group's tabs in their order */
    [windows sortUsingComparator:^NSComparisonResult(NSDictionary *a, NSDictionary *b) {
        const NSComparisonResult group = [a[@"group"] compare:b[@"group"]];
        return group != NSOrderedSame ? group : [a[@"tab"] compare:b[@"tab"]];
    }];

    entry[@"windows"] = windows;
    entry[@"panes"] = panes;
    [layout.closed addObject:entry];

    /* (Once: nothing wakes up later) */
    NSTimer *timer = [NSTimer timerWithTimeInterval:undo_close_seconds() repeats:NO
                                              block:^(NSTimer *fired) {
        [layout.closed removeObjectIdenticalTo:entry];
        forget(entry);
    }];
    entry[@"timer"] = timer;
    [NSRunLoop.mainRunLoop addTimer:timer forMode:NSRunLoopCommonModes];
}

void
session_layout_closing(struct wl_window *win)
{
    const uint64_t id = pane_session(win);
    if (id == 0 || layout.frozen || layout.closed == nil || !(undo_close_seconds() > 0.))
        return;

    @autoreleasepool {
        if (layout.closing == nil) {
            layout.closing = [NSMutableDictionary dictionary];
            layout.closing[@"before"] = windows_now();
            layout.closing[@"sessions"] = [NSMutableSet set];
            layout.closing[@"tokens"] = [NSMutableDictionary dictionary];

            CFRunLoopPerformBlock(CFRunLoopGetMain(), kCFRunLoopCommonModes, ^{
                @autoreleasepool {
                    closing_done();
                }
            });
            CFRunLoopWakeUp(CFRunLoopGetMain());
        }

        /* (Not the quake terminal's: it has no place among the windows) */
        NSNumber *session = @(id);
        for (NSDictionary *window in layout.closing[@"before"]) {
            if (in_tree(window[@"tree"], session)) {
                [layout.closing[@"sessions"] addObject:session];
                session_link_keep(win->term->session);
                break;
            }
        }
    }
}

bool
session_layout_can_undo_close(void)
{
    return layout.closed.count > 0;
}

/* Whether something of it is there again */
static bool
open_again(NSMutableDictionary *entry)
{
    /* What's left of it (a program may have exited meanwhile) */
    struct session_list list;
    if (!sessions_list(layout.fdm, &list))
        return false;

    NSSet<NSNumber *> *sessions = entry[@"sessions"];
    NSMutableDictionary *tokens = entry[@"tokens"];
    NSMutableSet<NSNumber *> *available = [NSMutableSet set];
    for (size_t i = 0; i < list.count; i++) {
        /* (Attached: to our own closing window, whose EOF footd may not have read yet) */
        NSNumber *session = @(list.sessions[i].id);
        if ([sessions containsObject:session] &&
            (!list.sessions[i].attached || pane_of(session) == NULL))
        {
            [available addObject:session];
        }
    }
    session_list_free(&list);

    NSMutableArray<NSDictionary *> *restored = [NSMutableArray array];

    /* Windows and tabs: a tab after the one before it */
    NSMutableDictionary<NSNumber *, NSWindow *> *last = [NSMutableDictionary dictionary];
    for (NSDictionary *window in entry[@"windows"]) {
        NSDictionary *tree = prune(window[@"tree"], available);
        if (tree == nil)
            continue;

        NSNumber *group = window[@"group"];
        NSWindow *tab_parent = last[group], *before = nil;
        if (tab_parent == nil) {
            struct wl_window *pane = pane_of(window[@"after"]);
            if (pane == NULL && (pane = pane_of(window[@"before"])) != NULL)
                before = (__bridge NSWindow *)pane->nswindow;
            tab_parent = pane != NULL ? (__bridge NSWindow *)pane->nswindow : nil;
        }

        NSWindow *nswindow = open_window(window, tree, tab_parent, restored);
        if (nswindow == nil)
            continue;
        if (group.integerValue >= 0)
            last[group] = nswindow;

        if (before != nil) {
            NSMutableDictionary *first = [restored.lastObject mutableCopy];
            first[@"before"] = before;
            restored[restored.count - 1] = first;
        }
    }

    /*
     * It's what the user asked for: it's shown (its tab that was
     * selected), whether it was when it was closed or not
     */
    NSUInteger shown = NSNotFound;
    for (NSUInteger i = 0; i < restored.count; i++) {
        if ([restored[i][@"key"] boolValue] ||
            (shown == NSNotFound && [restored[i][@"selected"] boolValue]))
        {
            shown = i;
        }
    }
    if (restored.count > 0) {
        NSMutableDictionary *window = [restored[shown != NSNotFound ? shown : 0] mutableCopy];
        window[@"selected"] = @YES;
        window[@"key"] = @YES;
        restored[shown != NSNotFound ? shown : 0] = window;
    }

    /* Splits: next to the pane they were next to (a window, if that's gone) */
    for (NSDictionary *pane in entry[@"panes"]) {
        NSNumber *session = pane[@"session"];
        if (![available containsObject:session])
            continue;
        [available removeObject:session];

        const enum split_dir dir = [pane[@"dir"] intValue];
        struct wl_window *next = pane_of(pane[@"next"]);
        if (next != NULL && ![(__bridge FootSplitView *)next->splits canSplit:next direction:dir])
            next = NULL;

        struct terminal *term = open_session(session, nil, next, dir);
        if (term == NULL || term->window == NULL)
            continue;

        struct wl_window *win = term->window;
        if ([pane[@"title"] isKindOfClass:[NSString class]])
            window_set_fixed_title(win, [pane[@"title"] UTF8String]);
        if (next != NULL && pane[@"ratio"] != nil) {
            [(__bridge FootSplitView *)win->splits setRatio:[pane[@"ratio"] doubleValue]
                                                ofSplitAbove:win];
        }

        [restored addObject:@{
            @"window": (__bridge NSWindow *)win->nswindow,
            @"panes": @{session: [NSValue valueWithPointer:win]},
            @"focused": session,
            @"selected": @YES,
            @"key": @YES,
            @"fullscreen": @NO,
        }];
    }

    if (restored.count == 0)
        return false;

    /* Protect re-opened sessions from kept() until sessions_release() runs */
    for (NSDictionary *window in restored) {
        for (NSNumber *session in [window[@"panes"] allKeys]) {
            [layout.restoring addObject:session];
            [tokens removeObjectForKey:session];
        }
    }

    finish(restored);
    return true;
}

void
session_layout_undo_close(void)
{
    @autoreleasepool {
        /* The latest that still has something to open */
        while (layout.closed.count > 0) {
            NSMutableDictionary *entry = layout.closed.lastObject;
            [layout.closed removeLastObject];

            [entry[@"timer"] invalidate];
            [entry removeObjectForKey:@"timer"];
            const bool opened = open_again(entry);
            /* End any sessions of this entry that couldn't be re-opened */
            forget(entry);
            if (opened)
                return;
        }
    }
    NSBeep();
}
