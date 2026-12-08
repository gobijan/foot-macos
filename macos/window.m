#import "app.h"
#import "session-layout.h"
#import "split-view.h"
#import "view.h"

#import <QuartzCore/QuartzCore.h>

#include <dlfcn.h>
#include <math.h>

#include <tllist.h>

#define LOG_MODULE "window"
#define LOG_ENABLE_DBG 0
#include "log.h"
#include "config.h"
#include "control.h"
#include "debug.h"
#include "fdm.h"
#include "ime.h"
#include "input.h"
#include "render.h"
#include "session.h"
#include "shm.h"
#include "status.h"
#include "terminal.h"
#include "util.h"
#include "xmalloc.h"

/*
 * A terminal window: an NSWindow, whose content view (FootSplitView)
 * holds its panes, a FootView each. A struct wl_window is a pane: what
 * foot's terminal knows as its window. Most windows have one.
 *
 * Like a Wayland toplevel, a pane is "configured" by the platform:
 * once at startup (choosing the initial size), and then whenever its
 * size, scale, focus or state (fullscreen etc) changes.
 */

@interface FootWindowDelegate : NSObject <NSWindowDelegate>
@property (nonatomic, weak) FootSplitView *splits;
@end

static FootView *
view_of(const struct wl_window *win)
{
    return (__bridge FootView *)win->view;
}

static NSWindow *
nswindow_of(const struct wl_window *win)
{
    return (__bridge NSWindow *)win->nswindow;
}

static FootSplitView *
splits_of(const struct wl_window *win)
{
    return (__bridge FootSplitView *)win->splits;
}

static CALayer *
layer_of(const struct wayl_surface *surf)
{
    return (__bridge CALayer *)surf->layer;
}

/*
 * Surfaces
 */

void
wayl_surface_attach(struct wayl_surface *surf, struct buffer *buf)
{
    surf->buf = buf;
    surf->has_pending = true;
}

void
wayl_surface_damage(struct wayl_surface *surf, int x, int y, int width, int height)
{
    /* The window server composites whole layers */
}

void
wayl_surface_commit(struct wayl_surface *surf)
{
    if (!surf->has_pending)
        return;

    surf->has_pending = false;

    CALayer *layer = layer_of(surf);
    if (layer == nil)
        return;

    struct buffer *buf = surf->buf;
    struct buffer *old = surf->committed;

    [CATransaction begin];
    [CATransaction setDisableActions:YES];

    if (buf != NULL) {
        const float scale = surf->scale > 0. ? surf->scale : 1.;

        /* Publishes our writes to the window server */
        shm_buffer_attached(buf);

        layer.contents = (__bridge id)buf->iosurface;
        layer.contentsScale = scale;
        layer.backgroundColor = NULL;
        layer.bounds = CGRectMake(0, 0, buf->width / scale, buf->height / scale);
        layer.hidden = NO;
    } else {
        layer.contents = nil;
        layer.backgroundColor = NULL;
        layer.hidden = YES;
    }

    [CATransaction commit];

    if (old != NULL && old != buf)
        shm_buffer_detached(old);
    surf->committed = buf;
}

void
wayl_surface_set_opaque(struct wayl_surface *surf, bool opaque)
{
    CALayer *layer = layer_of(surf);
    if (layer != nil && layer.opaque != opaque) {
        [CATransaction begin];
        [CATransaction setDisableActions:YES];
        layer.opaque = opaque;
        [CATransaction commit];
    }
}

void
wayl_surface_scale(const struct wl_window *win, struct wayl_surface *surf,
                   const struct buffer *buf, float scale)
{
    surf->scale = scale;
}

void
wayl_surface_scale_explicit_width_height(
    const struct wl_window *win, struct wayl_surface *surf,
    int width, int height, float scale)
{
    surf->scale = scale;
}

void
wayl_win_scale(struct wl_window *win, const struct buffer *buf)
{
    wayl_surface_scale(win, &win->surface, buf, win->term->scale);
}

void
wayl_sub_surface_set_position(struct wayl_sub_surface *sub, int x, int y)
{
    CALayer *layer = layer_of(&sub->surface);
    if (layer == nil)
        return;

    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    layer.position = CGPointMake(x, y);
    [CATransaction commit];
}

void
wayl_sub_surface_set_color(struct wayl_sub_surface *sub, uint32_t argb,
                           int width, int height)
{
    struct wayl_surface *surf = &sub->surface;
    CALayer *layer = layer_of(surf);
    if (layer == nil)
        return;

    CGColorRef color = CGColorCreateSRGB(
        ((argb >> 16) & 0xff) / 255.,
        ((argb >> 8) & 0xff) / 255.,
        (argb & 0xff) / 255.,
        ((argb >> 24) & 0xff) / 255.);

    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    layer.contents = nil;
    layer.backgroundColor = color;
    layer.position = CGPointZero;
    layer.bounds = CGRectMake(0, 0, width, height);
    layer.hidden = NO;
    [CATransaction commit];

    CGColorRelease(color);

    if (surf->committed != NULL)
        shm_buffer_detached(surf->committed);
    surf->committed = NULL;
    surf->buf = NULL;
    surf->has_pending = false;
}

static void
surface_init(struct wl_window *win, struct wayl_surface *surf, CALayer *layer)
{
    *surf = (struct wayl_surface){
        .layer = (void *)CFBridgingRetain(layer),
        .scale = win->scale > 0. ? win->scale : 1.,
    };
}

static void
surface_destroy(struct wayl_surface *surf)
{
    if (surf->layer == NULL)
        return;

    CALayer *layer = CFBridgingRelease(surf->layer);
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    [layer removeFromSuperlayer];
    layer.contents = nil;
    [CATransaction commit];

    if (surf->committed != NULL)
        shm_buffer_detached(surf->committed);

    *surf = (struct wayl_surface){0};
}

bool
wayl_win_subsurface_new_with_custom_parent(
    struct wl_window *win, struct wayl_surface *parent,
    struct wayl_sub_surface *sub, bool allow_pointer_input)
{
    CALayer *layer = view_create_layer();

    /* Stacked above the main surface, and previously created sub-surfaces */
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    [view_of(win).rootLayer addSublayer:layer];
    [CATransaction commit];

    surface_init(win, &sub->surface, layer);
    return true;
}

bool
wayl_win_subsurface_new(struct wl_window *win, struct wayl_sub_surface *sub,
                        bool allow_pointer_input)
{
    return wayl_win_subsurface_new_with_custom_parent(
        win, &win->surface, sub, allow_pointer_input);
}

void
wayl_win_subsurface_destroy(struct wayl_sub_surface *sub)
{
    if (sub == NULL)
        return;
    surface_destroy(&sub->surface);
}

/*
 * Window state
 */

static void
update_root_background(struct wl_window *win)
{
    /* Visible around the grid, e.g. while resizing */
    const struct terminal *term = win->term;
    const uint32_t bg = term->colors.bg;
    const bool transparent = term->colors.alpha < 0xffff && !win->is_fullscreen;

    CGColorRef color = CGColorCreateSRGB(
        ((bg >> 16) & 0xff) / 255., ((bg >> 8) & 0xff) / 255., (bg & 0xff) / 255.,
        transparent ? term->colors.alpha / 65535. : 1.);

    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    view_of(win).rootLayer.backgroundColor = color;
    [CATransaction commit];

    CGColorRelease(color);
}

static bool
is_transparent(const struct wl_window *win)
{
    return win->term->colors.alpha < 0xffff && !win->is_fullscreen;
}

/*
 * [colors]' blur: what's behind a transparent window is blurred. AppKit
 * has nothing for a window's own contents to be drawn over a blur; this
 * is the window server's, which kitty and Ghostty use too (a private
 * function: a macOS update could take it away, hence the dlsym())
 */
#define BLUR_RADIUS 20

static void
set_blur(NSWindow *nswindow, bool blur)
{
    static int (*connection)(void);
    static int (*set_radius)(int connection, uint32_t window, int radius);
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        /* (ISO C has no cast from an object pointer to a function's) */
        void *symbol = dlsym(RTLD_DEFAULT, "CGSDefaultConnectionForThread");
        memcpy(&connection, &symbol, sizeof(symbol));
        symbol = dlsym(RTLD_DEFAULT, "CGSSetWindowBackgroundBlurRadius");
        memcpy(&set_radius, &symbol, sizeof(symbol));
        if (connection == NULL || set_radius == NULL)
            LOG_WARN("blur: not available on this macOS");
    });

    if (connection != NULL && set_radius != NULL && nswindow.windowNumber > 0)
        set_radius(connection(), (uint32_t)nswindow.windowNumber, blur ? BLUR_RADIUS : 0);
}

void
wayl_win_alpha_changed(struct wl_window *win)
{
    NSWindow *nswindow = nswindow_of(win);
    const bool transparent = is_transparent(win);

    /* The window is opaque while all its panes are; and blurred, if one wants it */
    bool any_transparent = transparent;
    bool any_blur = transparent && term_theme_get(win->term)->blur;
    for (FootView *view in splits_of(win).panes) {
        if (view.win != NULL && view.win != win && is_transparent(view.win)) {
            any_transparent = true;
            any_blur = any_blur || term_theme_get(view.win->term)->blur;
        }
    }
    set_blur(nswindow, any_blur);

    nswindow.opaque = !any_transparent;
    nswindow.backgroundColor = any_transparent
        ? [NSColor clearColor] : [NSColor windowBackgroundColor];

    wayl_surface_set_opaque(&win->surface, !transparent);
    window_colors_changed(win);
}

void
window_colors_changed(struct wl_window *win)
{
    update_root_background(win);
    [splits_of(win) paneColorsChanged:win];
    tabs_window_colors_changed(win);
}

void
window_update_outputs(struct wl_window *win)
{
    tll_free(win->on_outputs);

    const struct monitor *mon = app_monitor_for_screen(nswindow_of(win).screen);
    if (mon != NULL)
        tll_push_back(win->on_outputs, mon);
}

/* Scale or monitor changed; as update_term_for_output_change() upstream */
static void
output_changed(struct wl_window *win)
{
    struct terminal *term = win->term;

    win->scale = nswindow_of(win).backingScaleFactor;
    window_update_outputs(win);

    const float old_scale = term->scale;
    const float logical_width = term->width / old_scale;
    const float logical_height = term->height / old_scale;

    /* Note: order matters! term_update_scale() must come first */
    bool scale_updated = term_update_scale(term);
    bool fonts_updated = term_font_dpi_changed(term, old_scale);
    term_font_subpixel_changed(term);

    if (!win->is_configured)
        return;

    enum resize_options resize_opts = RESIZE_KEEP_GRID;

    if (fonts_updated)
        resize_opts |= RESIZE_FORCE;
    else if (!scale_updated)
        return;
    else if (term->conf->dpi_aware)
        resize_opts |= RESIZE_FORCE;

    render_resize(
        term, (int)roundf(logical_width), (int)roundf(logical_height), resize_opts);
}

void
window_backing_changed(struct wl_window *win)
{
    /* Before the initial configure (e.g. during wayl_win_init()), the
     * terminal isn't ready; the initial configure takes care of it */
    if (!win->is_configured)
        return;

    output_changed(win);
    app_run_hooks();
}

void
window_resized(struct wl_window *win)
{
    if (!win->is_configured)
        return;

    struct terminal *term = win->term;
    const NSSize size = view_of(win).bounds.size;

    NSWindow *nswindow = nswindow_of(win);

    /* A new tab of a full screen window is one, without entering it */
    const bool fullscreen = (nswindow.styleMask & NSWindowStyleMaskFullScreen) != 0;
    if (fullscreen != win->is_fullscreen) {
        win->is_fullscreen = fullscreen;
        wayl_win_alpha_changed(win);
    }

    win->is_maximized = nswindow.isZoomed && !win->is_fullscreen;

    render_resize(term, (int)size.width, (int)size.height, RESIZE_BY_CELLS);

    /* Render right away, to avoid stretched/stale contents while resizing */
    app_run_hooks();
}

void
window_layout_changed(struct wl_window *win)
{
    if (!win->is_configured)
        return;

    const NSSize size = view_of(win).bounds.size;
    render_resize(win->term, (int)size.width, (int)size.height, RESIZE_FORCE);
}

/*
 * The cell size changed (font size, scale), and the terminal kept its
 * grid (resize-keep-grid): like a Wayland compositor, the window adopts
 * the terminal's new size. Within the screen; if it can't (or a window
 * manager resizes it back), the grid follows the window instead.
 */
static void
window_fit(struct wl_window *win)
{
    struct terminal *term = win->term;
    NSWindow *nswindow = nswindow_of(win);

    /* Tabs share their window's size */
    if (!win->is_fullscreen && !win->is_maximized && !win->is_tiled &&
        !win->is_resizing && nswindow.tabbedWindows.count <= 1)
    {
        const NSRect old = nswindow.frame;
        NSRect frame = [nswindow frameRectForContentRect:NSMakeRect(
            0, 0, term->width / term->scale, term->height / term->scale)];

        /* Keep the top left corner, but stay on the screen */
        const NSRect visible = nswindow.screen != nil
            ? nswindow.screen.visibleFrame : old;
        frame.size.width = MIN(NSWidth(frame), NSWidth(visible));
        frame.size.height = MIN(NSHeight(frame), NSHeight(visible));
        frame.origin.x = MAX(
            MIN(NSMinX(old), NSMaxX(visible) - NSWidth(frame)), NSMinX(visible));
        frame.origin.y = MIN(
            MAX(NSMaxY(old) - NSHeight(frame), NSMinY(visible)),
            NSMaxY(visible) - NSHeight(frame));

        if (!NSEqualRects(frame, old))
            [nswindow setFrame:frame display:YES];
    }

    /* Whatever size the window ended up with, the grid must fit it */
    window_resized(win);
}

/*
 * The initial configure; picks the window size, and shows the window.
 * As a tab of 'tab_parent', if any: its size, not the configuration's.
 * A new pane of a 'split' takes the size it gets, in a window that's
 * already shown.
 */
static void
window_configure(struct wl_window *win, NSWindow *tab_parent, bool split)
{
    struct terminal *term = win->term;
    NSWindow *nswindow = nswindow_of(win);

    if (split) {
        output_changed(win);

        /* The pane that was split makes room for this one */
        FootSplitView *splits = splits_of(win);
        [splits relayoutAnimated];

        win->is_configured = true;

        const NSSize size = view_of(win).bounds.size;
        render_resize(term, (int)size.width, (int)size.height, RESIZE_BY_CELLS);
        app_apply_color_theme(term, false);
        term_window_configured(term);

        if (!win->keep_focus)
            [splits focusPane:win];
        app_windows_changed();
        app_run_hooks();
        return;
    }

    /* The quake terminal's size (and screen) is its placement's */
    if (win->quake)
        quake_window_place(win);

    output_changed(win);

    win->is_configured = true;

    if (win->quake) {
        const NSSize size = view_of(win).bounds.size;
        render_resize(term, (int)size.width, (int)size.height, RESIZE_BY_CELLS);
        app_apply_color_theme(term, false);
        quake_window_configured(win);

        term_window_configured(term);
        app_run_hooks();
        return;
    }

    /* Width/height 0: foot picks the size (from the configuration) */
    render_resize(term, 0, 0, RESIZE_BY_CELLS);

    /* The color theme, before the first frame */
    app_apply_color_theme(term, false);

    /* Before it's shown: as a tab of a full screen window, that resizes it */
    term_window_configured(term);

    const NSSize size = NSMakeSize(term->width / term->scale, term->height / term->scale);
    [nswindow setContentSize:size];

    /* Cascade from the key window, if any; or where it was (a session's) */
    NSWindow *key = NSApp.keyWindow;
    NSRect restored;
    if (tab_parent == nil && session_layout_restored_frame(nswindow, &restored)) {
        /* Not on a screen that's gone */
        NSScreen *on = nil;
        for (NSScreen *screen in NSScreen.screens) {
            if (NSIntersectsRect(screen.visibleFrame, restored)) {
                on = screen;
                break;
            }
        }

        if (on == nil) {
            const NSRect visible = NSScreen.mainScreen.visibleFrame;
            restored.size.width = MIN(NSWidth(restored), NSWidth(visible));
            restored.size.height = MIN(NSHeight(restored), NSHeight(visible));
            restored.origin.x = NSMidX(visible) - NSWidth(restored) / 2;
            restored.origin.y = NSMidY(visible) - NSHeight(restored) / 2;
        }

        [nswindow setFrame:restored display:NO];
        window_resized(win);
    } else if (tab_parent != nil) {
        [nswindow setFrame:tab_parent.frame display:NO];
        [tab_parent addTabbedWindow:nswindow ordered:NSWindowAbove];
    } else if (key != nil && key != nswindow) {
        NSPoint top_left = NSMakePoint(NSMinX(key.frame), NSMaxY(key.frame));
        [nswindow cascadeTopLeftFromPoint:top_left];
        [nswindow cascadeTopLeftFromPoint:[nswindow cascadeTopLeftFromPoint:top_left]];
    } else
        [nswindow center];

    app_windows_changed();

    /*
     * A new window is a window, next to a full screen one too: AppKit
     * would make it a tab of that (System Settings' "Prefer tabs when
     * opening documents" is "In Full Screen" by default). "Always" is
     * the user's choice, and still applies.
     */
    const NSWindowTabbingMode tabbing = nswindow.tabbingMode;
    if (tab_parent == nil &&
        NSWindow.userTabbingPreference == NSWindowUserTabbingPreferenceInFullScreen)
    {
        nswindow.tabbingMode = NSWindowTabbingModeDisallowed;
    }

    /*
     * Without taking the focus: a tab is there, but not selected; a
     * window is behind the one in front
     */
    NSWindow *front = key != nil ? key : NSApp.mainWindow;
    for (NSWindow *window in NSApp.orderedWindows) {
        if (front != nil)
            break;
        if (window != nswindow && [window.contentView isKindOfClass:[FootSplitView class]])
            front = window;
    }

    if (!win->keep_focus || front == nil || front == nswindow) {
        [nswindow makeKeyAndOrderFront:nil];
        if (win->activate && !NSApp.isActive) {
            [NSApp activateIgnoringOtherApps:YES];
            [nswindow makeKeyAndOrderFront:nil];
        }
    } else if (tab_parent == nil)
        [nswindow orderWindow:NSWindowBelow relativeTo:front.windowNumber];
    nswindow.tabbingMode = tabbing;

    app_run_hooks();
}

/*
 * Window API
 */

struct wl_window *
wayl_win_init(struct terminal *term, const char *token)
{
    const struct config *conf = term->conf;

    struct wl_window *win = xcalloc(1, sizeof(*win));
    win->term = term;
    win->csd_mode = CSD_NO;
    win->csd.move_timeout_fd = -1;
    win->resize_timeout_fd = -1;
    win->wm_capabilities.maximize = true;
    win->wm_capabilities.minimize = true;
    win->keep_focus = app_new_keeps_focus();
    win->activate = app_new_activates();

    /* The real size is chosen in the initial configure */
    const NSRect rect = NSMakeRect(0, 0, 640, 400);

    /* The quake terminal's size is fixed, like a tiled window's */
    win->quake = quake_owns_config(conf);
    win->is_tiled = win->quake;

    /* A new pane, of the window being split (never the quake terminal's) */
    enum split_dir split_dir;
    struct wl_window *split_parent = app_new_split_parent(&split_dir);
    if (split_parent != NULL && (win->quake || split_parent->quake || split_parent->splits == NULL))
        split_parent = NULL;

    FootView *view;

    if (split_parent != NULL) {
        NSWindow *nswindow = nswindow_of(split_parent);
        win->scale = nswindow.backingScaleFactor;

        view = [[FootView alloc] initWithFrame:NSZeroRect window:win];
        win->nswindow = (void *)CFBridgingRetain(nswindow);
        win->view = (__bridge void *)view;

        [splits_of(split_parent) insertPane:win next:split_parent direction:split_dir];
    } else {
        NSWindow *nswindow;
        if (win->quake)
            nswindow = quake_window_create(rect);
        else {
            nswindow = tabs_window_create(
                rect, conf->macos.titlebar_style == MACOS_TITLEBAR_TABS);
            nswindow.collectionBehavior |= NSWindowCollectionBehaviorFullScreenPrimary;
        }

        nswindow.releasedWhenClosed = NO;
        nswindow.title = @"Shoe";
        win->scale = nswindow.backingScaleFactor;

        view = [[FootView alloc] initWithFrame:rect window:win];
        win->view = (__bridge void *)view;

        FootSplitView *splits = [[FootSplitView alloc] initWithPane:win];
        nswindow.contentView = splits;
        [nswindow makeFirstResponder:view];

        FootWindowDelegate *delegate = [[FootWindowDelegate alloc] init];
        delegate.splits = splits;
        splits.windowDelegate = delegate;
        nswindow.delegate = delegate;

        win->nswindow = (void *)CFBridgingRetain(nswindow);
    }

    surface_init(win, &win->surface, view.gridLayer);
    wayl_win_alpha_changed(win);

    if (!wayl_win_subsurface_new(win, &win->overlay, false)) {
        LOG_ERR("failed to create overlay surface");
        wayl_win_destroy(win);
        return NULL;
    }

    switch (conf->tweak.render_timer) {
    case RENDER_TIMER_OSD:
    case RENDER_TIMER_BOTH:
        if (!wayl_win_subsurface_new(win, &win->render_timer, false)) {
            LOG_ERR("failed to create render timer surface");
            wayl_win_destroy(win);
            return NULL;
        }
        break;

    case RENDER_TIMER_NONE:
    case RENDER_TIMER_LOG:
        break;
    }

    /*
     * Configure (size, and show) once the terminal is fully
     * initialized, i.e. after we've returned to the run loop. Like a
     * Wayland compositor's first configure event. In the run loop's
     * common modes, like FDM events (see wayl_init()).
     */
    __weak FootView *weak_view = view;
    __weak NSWindow *weak_parent = app_new_tab_parent();
    const bool split = split_parent != NULL;
    CFRunLoopPerformBlock(CFRunLoopGetMain(), kCFRunLoopCommonModes, ^{
        FootView *v = weak_view;
        if (v != nil && v.win != NULL && !v.win->is_configured)
            window_configure(v.win, weak_parent, split);
        if (v != nil && v.win != NULL && v.win->term != NULL && v.win->term->window == v.win)
            control_terminal_opened(v.win->term);
    });
    CFRunLoopWakeUp(CFRunLoopGetMain());

    return win;
}

void
wayl_win_destroy(struct wl_window *win)
{
    if (win == NULL)
        return;

    struct terminal *term = win->term;

    /*
     * Drop input focus (Wayland: the compositor's leave events). The
     * terminal is going away (its PTY may already be closed); reset
     * the seat's state, without notifying the client.
     */
    tll_foreach(term->wl->seats, it) {
        struct seat *seat = &it->item;

        if (seat->kbd_focus == term) {
            ime_leave(seat);
            seat->kbd_focus = NULL;
            input_kbd_leave(seat);
        }
        if (seat->mouse_focus == term)
            input_pointer_leave(seat);
    }

    tll_foreach(win->urls, it) {
        wayl_win_subsurface_destroy(&it->item.surf);
        tll_remove(win->urls, it);
    }

    render_wait_for_preapply_damage(term);

    /* foot @ wait: it's gone */
    control_terminal_closed(term);

    /* While it still has its frame */
    [splits_of(win) paneWillClose:win];

    for (size_t i = 0; i < ALEN(win->csd.surface); i++)
        wayl_win_subsurface_destroy(&win->csd.surface[i]);
    wayl_win_subsurface_destroy(&win->search);
    wayl_win_subsurface_destroy(&win->scrollback_indicator);
    wayl_win_subsurface_destroy(&win->render_timer);
    wayl_win_subsurface_destroy(&win->overlay);
    surface_destroy(&win->surface);

    shm_purge(term->render.chains.search);
    shm_purge(term->render.chains.scrollback_indicator);
    shm_purge(term->render.chains.render_timer);
    shm_purge(term->render.chains.grid);
    shm_purge(term->render.chains.url);
    shm_purge(term->render.chains.csd);

    tll_free(win->on_outputs);
    free(win->title);
    free(win->fixed_title);
    status_free(win->status);
    win->status = NULL;
    status_view_update();

    if (win->view != NULL)
        [view_of(win) invalidate];

    /* The window closes with its last pane */
    FootSplitView *splits = splits_of(win);
    const bool last = splits == nil || splits.count <= 1;
    const bool own_sheet = splits != nil && splits.sheetPane == win;
    [splits removePane:win];

    if (win->quake)
        quake_window_destroyed(win);

    if (win->nswindow != NULL) {
        NSWindow *nswindow = CFBridgingRelease(win->nswindow);
        win->nswindow = NULL;

        /* E.g. the shell exited, while asking whether to close the window */
        if (nswindow.attachedSheet != nil && (last || own_sheet))
            [nswindow endSheet:nswindow.attachedSheet];

        if (last) {
            nswindow.delegate = nil;

            /*
             * A tab is closed as its close button does. Not ordered out
             * (that hides all of them), nor taken out of its tabs first:
             * in full screen, it'd be a window of its own, and macOS'
             * switch to its desktop got stuck, over the other tabs
             */
            if (nswindow.tabbedWindows.count <= 1)
                [nswindow orderOut:nil];
            [nswindow close];
        }
    }

    if (!win->quake)
        app_windows_changed();

    if (win->resize_timeout_fd >= 0)
        fdm_del(term->wl->fdm, win->resize_timeout_fd);

    free(win);
}

void
wayl_win_request_frame(struct wl_window *win)
{
    win->frame_callback = true;
    [view_of(win) requestFrame];
}

void
wayl_win_set_title(struct wl_window *win, const char *title)
{
    /*
     * On another machine: which one, first: its badge (a dot in its color,
     * and its name in Shell > Connections, or else its host)
     */
    const char *host = win->term != NULL ? session_link_host(win->term->session) : NULL;
    NSString *badge = host != NULL ? connections_badge([NSString stringWithUTF8String:host]) : nil;

    /* View > Change Title */
    if (win->fixed_title != NULL)
        title = win->fixed_title;

    char *before = win->title;
    win->title = badge != nil ? xasprintf("%s — %s", badge.UTF8String, title) : xstrdup(title);
    title = win->title;

    /* foot @ events */
    if (win->term != NULL && win->term->window == win &&
        (before == NULL || strcmp(before, title) != 0))
    {
        control_title_changed(win->term);
    }
    free(before);

    /* The window's title is its focused pane's */
    FootSplitView *splits = splits_of(win);
    if (splits != nil && splits.focused != win)
        return;

    NSString *str = [NSString stringWithUTF8String:title];
    nswindow_of(win).title = str != nil ? str : @"Shoe";
}

void
window_set_fixed_title(struct wl_window *win, const char *title)
{
    free(win->fixed_title);
    win->fixed_title = title != NULL && title[0] != '\0' ? xstrdup(title) : NULL;

    const char *current = win->term != NULL ? win->term->window_title : NULL;
    wayl_win_set_title(win, current != NULL ? current : "Shoe");
    session_layout_changed();
}

void
wayl_win_set_app_id(struct wl_window *win, const char *app_id)
{
    /* Windows are identified by the application bundle */
}

void
wayl_win_set_fullscreen(struct wl_window *win, bool fullscreen)
{
    /* initial-window-mode: a new tab (or pane) is what its window is */
    if (win->quake || app_new_tab_parent() != nil || app_new_split_parent(NULL) != NULL)
        return;

    NSWindow *nswindow = nswindow_of(win);
    const bool is_fullscreen =
        (nswindow.styleMask & NSWindowStyleMaskFullScreen) != 0;

    if (fullscreen != is_fullscreen)
        [nswindow toggleFullScreen:nil];
}

void
wayl_win_set_maximized(struct wl_window *win, bool maximized)
{
    if (win->quake || app_new_tab_parent() != nil || app_new_split_parent(NULL) != NULL)
        return;

    NSWindow *nswindow = nswindow_of(win);
    if (maximized != nswindow.isZoomed)
        [nswindow zoom:nil];
}

void
wayl_win_minimize(struct wl_window *win)
{
    if (!win->quake)
        [nswindow_of(win) miniaturize:nil];
}

void
wayl_win_close(struct wl_window *win)
{
    term_shutdown(win->term);
}

void
wayl_win_set_content_size(struct wl_window *win, int width, int height)
{
    /* Not a pane's size: its window's */
    if (!win->quake && splits_of(win).count <= 1)
        [nswindow_of(win) setContentSize:NSMakeSize(width, height)];
}

void
wayl_win_set_resize_increments(struct wl_window *win, int cell_width, int cell_height)
{
    NSWindow *nswindow = nswindow_of(win);
    const struct config *conf = win->term->conf;

    /* Not contentResizeIncrements: AppKit applies those to tiled
     * windows too, rounding up (overlapping the neighbor). See
     * windowWillResize:toSize: instead */
    const NSSize min = NSMakeSize(
        cell_width + conf->pad_left + conf->pad_right,
        cell_height + conf->pad_top + conf->pad_bottom);

    /* The window's: large enough for all of its panes */
    FootSplitView *splits = splits_of(win);
    if (splits != nil)
        [splits setMinimumSize:min ofPane:win];
    else
        nswindow.contentMinSize = min;

    /* A new cell size; not the initial one (see window_configure()) */
    const struct terminal *term = win->term;
    const bool changed = win->cell_width != 0 &&
        (term->cell_width != win->cell_width ||
         term->cell_height != win->cell_height);

    win->cell_width = term->cell_width;
    win->cell_height = term->cell_height;

    if (!changed)
        return;

    /* We're in render_resize(); fit once back in the run loop */
    __weak FootView *weak_view = view_of(win);
    CFRunLoopPerformBlock(CFRunLoopGetMain(), kCFRunLoopCommonModes, ^{
        FootView *v = weak_view;
        if (v != nil && v.win != NULL)
            window_fit(v.win);
    });
    CFRunLoopWakeUp(CFRunLoopGetMain());
}

bool
wayl_win_set_urgent(struct wl_window *win)
{
    if (!NSApp.isActive)
        [NSApp requestUserAttention:NSInformationalRequest];
    return true;
}

bool
wayl_win_ring_bell(const struct wl_window *win)
{
    NSBeep();
    return true;
}

bool
wayl_win_csd_titlebar_visible(const struct wl_window *win)
{
    return false;
}

bool
wayl_win_csd_borders_visible(const struct wl_window *win)
{
    return false;
}

void
wayl_win_ime_reset(struct wl_window *win)
{
    [view_of(win) resetInputMethod];
}

void
wayl_win_ime_cursor_rect_changed(struct wl_window *win)
{
    [view_of(win).inputContext invalidateCharacterCoordinates];
}

/*
 * Focus: the pane that's focused in a key window has the keyboard
 */

void
window_focus_in(struct wl_window *win)
{
    struct seat *seat = app_seat();
    if (seat == NULL)
        return;

    struct terminal *term = win->term;

    win->is_activated = true;
    term_visual_focus_in(term);

    input_kbd_enter(seat, term, app_next_serial());
    ime_enter(seat, term);

    /* Modifiers may have changed while we were unfocused */
    uint32_t depressed, locked;
    keyboard_modifiers(seat, [NSEvent modifierFlags], app_option_as_alt(), &depressed, &locked);
    input_modifiers(seat, depressed, 0, locked, 0);

    /* What its programs said was done has been seen with this */
    status_view_focused(win);
}

void
window_focus_out(struct wl_window *win)
{
    struct seat *seat = app_seat();
    if (seat == NULL)
        return;

    struct terminal *term = win->term;

    if (seat->kbd_focus == term) {
        ime_leave(seat);
        input_kbd_leave(seat);
    }

    win->is_activated = false;
    term_visual_focus_out(term);
    status_view_update();
}

void
window_live_resize_ended(struct wl_window *win)
{
    win->is_resizing = false;

    /* Send the final size to the client right away */
    const NSSize size = view_of(win).bounds.size;
    render_resize(win->term, (int)size.width, (int)size.height,
                  RESIZE_BY_CELLS | RESIZE_FORCE);
}

/*
 * Window events: for all of its panes (or the focused one)
 */

@implementation FootWindowDelegate

/* The panes that still have a terminal */
- (NSArray<FootView *> *)panes
{
    NSMutableArray<FootView *> *panes = [NSMutableArray array];
    for (FootView *view in _splits.panes) {
        if (view.win != NULL)
            [panes addObject:view];
    }
    return panes;
}

/* The close button (window, tab), and Close with a single pane: all panes */
- (BOOL)windowShouldClose:(NSWindow *)sender
{
    if (_splits != nil && sender.attachedSheet == nil)
        window_close_all(sender, @[sender]);
    app_run_hooks();
    return NO;
}

- (void)windowDidBecomeKey:(NSNotification *)notification
{
    struct wl_window *win = _splits.focused;
    if (win == NULL)
        return;

    window_focus_in(win);

    if (win->quake)
        quake_window_became_key(win);

    app_run_hooks();
}

- (void)windowDidResignKey:(NSNotification *)notification
{
    struct wl_window *win = _splits.focused;
    if (win == NULL)
        return;

    window_focus_out(win);

    if (win->quake)
        quake_window_resigned_key(win);

    app_run_hooks();
}

/*
 * resize-by-cells: the user resizes the window in whole cells. Only
 * while resizing it with the mouse; tiled, zoomed etc windows get the
 * exact size they're given. Never larger than proposed. Not with
 * several panes: they get the size they're given, too.
 */
- (NSSize)windowWillResize:(NSWindow *)sender toSize:(NSSize)size
{
    struct wl_window *win = _splits.focused;
    if (win == NULL || _splits.count != 1 || !sender.inLiveResize)
        return size;

    const struct terminal *term = win->term;
    const struct config *conf = term->conf;
    if (!conf->resize_by_cells || term->cell_width == 0 || term->cell_height == 0)
        return size;

    /* In pixels, as render_resize() */
    const float scale = term->scale;
    const int pad_x = scale * conf->pad_left + scale * conf->pad_right;
    const int pad_y = scale * conf->pad_top + scale * conf->pad_bottom;

    NSRect content = [sender contentRectForFrameRect:
        NSMakeRect(0, 0, size.width, size.height)];

    const int width = roundf(NSWidth(content) * scale);
    const int height = roundf(NSHeight(content) * scale);
    const int cols = MAX((width - pad_x) / term->cell_width, 1);
    const int rows = MAX((height - pad_y) / term->cell_height, 1);

    /* Whole points: the grid is sized from the view's (integral) size */
    content.size = NSMakeSize(
        ceilf((cols * term->cell_width + pad_x) / scale),
        ceilf((rows * term->cell_height + pad_y) / scale));

    return [sender frameRectForContentRect:content].size;
}

- (void)windowWillStartLiveResize:(NSNotification *)notification
{
    for (FootView *view in [self panes])
        view.win->is_resizing = true;
}

- (void)windowDidEndLiveResize:(NSNotification *)notification
{
    for (FootView *view in [self panes])
        window_live_resize_ended(view.win);
    app_run_hooks();
}

- (void)windowDidChangeScreen:(NSNotification *)notification
{
    for (FootView *view in [self panes]) {
        if (view.win->is_configured)
            output_changed(view.win);
    }
    app_run_hooks();
}

- (void)windowWillEnterFullScreen:(NSNotification *)notification
{
    for (FootView *view in [self panes]) {
        struct wl_window *win = view.win;
        win->is_fullscreen = true;
        wayl_win_alpha_changed(win);
        render_refresh(win->term);
    }
}

- (void)windowDidExitFullScreen:(NSNotification *)notification
{
    for (FootView *view in [self panes]) {
        struct wl_window *win = view.win;
        win->is_fullscreen = false;
        wayl_win_alpha_changed(win);
        window_resized(win);
        render_refresh(win->term);
    }
    session_layout_changed();
    app_run_hooks();
}

- (void)windowDidMiniaturize:(NSNotification *)notification
{
    for (FootView *view in [self panes]) {
        struct wl_window *win = view.win;
        win->is_suspended = true;
        if (win->term->visibility_reports)
            term_send_visibility_report(win->term);
    }
}

- (void)windowDidDeminiaturize:(NSNotification *)notification
{
    for (FootView *view in [self panes]) {
        struct wl_window *win = view.win;
        win->is_suspended = false;
        if (win->term->visibility_reports)
            term_send_visibility_report(win->term);
    }
}

- (void)windowDidChangeOcclusionState:(NSNotification *)notification
{
    /* Hidden windows don't get frame callbacks (and don't render) */
    NSWindow *nswindow = notification.object;
    const BOOL visible = (nswindow.occlusionState & NSWindowOcclusionStateVisible) != 0;
    [_splits setWindowOccluded:!visible];
}

/* Sessions: where the windows are, and their tabs, are kept (layout.m) */
- (void)windowDidMove:(NSNotification *)notification
{
    session_layout_changed();
    app_run_hooks();
}

- (void)windowDidBecomeMain:(NSNotification *)notification
{
    session_layout_changed();
    app_run_hooks();
}

- (void)windowDidEnterFullScreen:(NSNotification *)notification
{
    session_layout_changed();
    app_run_hooks();
}

@end
