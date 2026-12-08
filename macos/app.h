#pragma once

/*
 * Internal interface of the macOS platform layer (the .m files in macos/).
 */

#import <AppKit/AppKit.h>

#include "keyboard.h"
#include "splits.h"
#include "wayland.h"

/* app.m */
struct wayland *app_wayland(void);
struct seat *app_seat(void);
uint32_t app_next_serial(void);
enum option_as_alt app_option_as_alt(void);

/* Runs foot's FDM hooks (e.g. rendering), after handling AppKit events */
void app_run_hooks(void);

/*
 * Applies the color theme: with macos-follow-appearance, the one
 * matching the system's appearance. 'reload': the configuration's
 * themes changed; re-apply, and use initial-color-theme otherwise.
 */
void app_apply_color_theme(struct terminal *term, bool reload);
bool app_appearance_is_dark(void);  /* The system's, now */

/*
 * reload.m: foot > Reload Configuration: the windows that are open take
 * the configuration as it is now
 */
void app_reload_config(void);

/* foot > Set Up foot for Agents… (agents.m): their skill for foot @; says what it did */
void agents_set_up(void);

/* macos-quake-hotkey is another one now (the configuration was reloaded) */
void app_set_quake_hotkey(uint32_t sym, unsigned mods);

/*
 * clipboard.m: the files a pasteboard has (the clipboard, a drag), by
 * their paths (the Finder gives them by reference)
 */
NSArray<NSURL *> *clipboard_file_urls(NSPasteboard *pb);

/* notifications.m: before the application has finished launching */
void notifications_init(void);

/* themes.m: View > Theme */
NSMenuItem *themes_menu_item(void);

/*
 * settings.m: foot > Settings: options of foot.ini, to choose from. An
 * item writes its option to the file, and the configuration is reloaded.
 */
NSMenuItem *settings_menu_item(void);

/* 'term's font size (e.g. after Cmd-+) is foot.ini's from now on */
void settings_set_font_size(const struct terminal *term);

/*
 * foot.ini, line by line, to change options in it: the rest of the
 * file stays as it is
 */
@interface FootIni : NSObject
@property (nonatomic, copy) NSString *path;  /* Symlinks resolved */
@property (nonatomic) NSMutableArray<NSString *> *lines;

/*
 * nil: it can't be read. 'create': it's created (from the documented
 * defaults) if it doesn't exist, and what fails is shown; else, a file
 * that doesn't exist has no lines.
 */
+ (instancetype)load:(BOOL)create;

/* The first line that may be an option's (after the mode line, if any) */
- (NSUInteger)top;

/* 'key' of 'section' (e.g. "main", "cursor") is 'value' */
- (void)set:(NSString *)key in:(NSString *)section to:(NSString *)value;

/* 'key' of 'section' isn't assigned any more (its default counts again) */
- (void)remove:(NSString *)key in:(NSString *)section;

/* NO: it couldn't be written (which is shown) */
- (BOOL)save;
@end

/* updates.m: foot > Check for Updates… (nil without Sparkle.framework) */
NSMenuItem *updates_menu_item(void);

/*
 * A new window, or tab, on another machine ('host', as for ssh; nil:
 * this one): a session there (macos/session.h)
 */
void app_open_on(NSString *host, bool tab);

/* Shell > Remove footd from: footd is removed there, once confirmed */
void app_remove_footd(NSString *host);

/*
 * connections.m: Shell > Connections, the other machines (for sessions
 * there). They're known by their address (as for ssh: [user@]host, or
 * a Host of ~/.ssh/config), and may have a name given there.
 */
void connections_show(void);

/* Those for Shell > New Window on (addresses), by title */
NSArray<NSString *> *connections_addresses(void);

/* The name given (nil: none); and that, or else the address */
NSString *connections_name(NSString *address);
NSString *connections_title(NSString *address);

/*
 * Its badge, for titles and menus: a dot (an emoji) in its color, and its
 * name, or else its host (without the user)
 */
NSString *connections_badge(NSString *address);

/* A window was opened there (Other…): it's in the list from now on */
void connections_remember(NSString *address);

/* 'text', if it's an address (nil: it isn't, e.g. an option, or empty) */
NSString *connections_address(NSString *text);

/*
 * palette.m: View > Command Palette: what the menus have (the other
 * machines and the themes too), found by typing. Opens it, or closes it.
 */
void palette_toggle(void);
bool palette_is_open(void);

/*
 * A submenu's item with this tag: the titles of the submenus in it are
 * part of their commands' ("Settings: Cursor: Beam"), and its commands
 * are listed after all others. Else, a command has the outermost
 * submenu's title only ("New Window on: This Mac"), and its menu's place.
 * MENU_TAG_TITLES: the titles, in its menu's place ("Theme: Dark: nord").
 */
#define MENU_TAG_PATH 1
#define MENU_TAG_TITLES 2

/* One of its commands: a menu item, and the target it has */
@interface FootCommand : NSObject
@property (nonatomic, copy) NSString *title;     /* A submenu's first, e.g. "Theme: Dark: nord" */
@property (nonatomic, copy) NSString *shortcut;  /* As the menus show it, e.g. ⇧⌘P */
@property (nonatomic) BOOL checked;              /* As the menus show it: it's on, or the one chosen */
@property (nonatomic) NSMenuItem *item;
@property (nonatomic) id target;
@end

/*
 * The commands that can be chosen now: for the key window (nil), or
 * for 'first' (a terminal's view, whose window needn't be key: foot @,
 * control.m). And running one.
 */
NSArray<FootCommand *> *palette_commands(NSResponder *first);

/*
 * The menus' items that are for a pane's machine (Shell > Open Port of)
 * are for 'first's, while the palette lists them; nil: the main window's
 * focused pane's again, as in the menus
 */
void app_menus_for(NSResponder *first);
void palette_run(FootCommand *command);

/* A menu item, for 'first' (as palette_commands()). False: it can't be chosen now */
bool palette_run_item(NSResponder *first, NSMenuItem *item);

/*
 * The palette, to choose one of all the menus' commands for something
 * else than running it (those that can't be chosen now too: they have
 * no target). 'prompt': what its field says.
 */
void palette_pick(NSString *prompt, void (^picked)(FootCommand *command));

/* A menu item's command's title; and its key as the menus show it, e.g. ⇧⌘P (or @"") */
NSString *palette_title(NSMenuItem *item);
NSString *palette_shortcut(NSMenuItem *item);

/*
 * shortcuts.m: the menus' keys that foot.ini's [macos-shortcuts] has,
 * by the items' titles. Once the menus are there; then the
 * configuration's (and again when it's reloaded).
 */
struct config;
void shortcuts_init(void);
void shortcuts_apply(const struct config *conf);

/* What an item is called there: its command's title (the one it had at first) */
NSString *shortcuts_name(NSMenuItem *item);

/* A menu was filled (one that is when it's opened): its items show their keys */
void shortcuts_menu_filled(NSMenu *menu);

/*
 * The event's key is one of foot.ini's: its command is run, for
 * 'first' (a terminal's view, which has the keyboard). False: it isn't
 * one, or its command can't be chosen now.
 */
bool shortcuts_perform(NSEvent *event, NSResponder *first);

/*
 * For a menu that's filled when it's opened, as its delegate's
 * menuHasKeyEquivalent:forEvent:target:action:: whether the key is one
 * of its commands' (which 'action' runs then)
 */
bool shortcuts_menu_key(NSMenu *menu, NSEvent *event, id *target, SEL *action);

/* foot > Change a Shortcut…: a command is chosen in the palette, and its new key pressed */
void shortcuts_change(void);

/*
 * login.m: logging in to other machines: what ssh asks (e.g. a
 * password) is asked in a window there (and may be kept in the Keychain)
 */
void login_init(void);

/* While a new tab's window is created: the window it joins (else nil) */
NSWindow *app_new_tab_parent(void);

/*
 * The terminals created while this is set keep the focus where it is
 * (app_new_keeps_focus(): wayl_win_init() asks): a split isn't the
 * focused pane, a tab isn't selected, and a window is behind the one in
 * front. For what a program opens that isn't where the user is
 * (macos/control.m).
 */
void app_keep_focus(bool keep);
bool app_new_keeps_focus(void);
bool app_new_activates(void);

/*
 * A new terminal, in 'cwd' (NULL: the home directory): in a window of
 * its own, or a tab of 'tab_parent', or a split of 'split_parent' (in
 * 'dir'). Returns it, or NULL.
 */
struct terminal *app_new_terminal(const char *cwd, NSWindow *tab_parent,
                                  struct wl_window *split_parent,
                                  enum split_dir dir);

/*
 * Splits 'win': a new terminal, in its working directory, goes in 'dir'
 * (macos/split-view.m). While it's created, app_new_split_parent()
 * returns 'win' (else NULL), and the direction in '*dir' (may be NULL).
 */
void app_new_split(struct wl_window *win, enum split_dir dir);
struct wl_window *app_new_split_parent(enum split_dir *dir);

/* The monitor corresponding to 'screen' (may be NULL) */
const struct monitor *app_monitor_for_screen(NSScreen *screen);

/*
 * A window (not the quake terminal's) was opened or closed: in server
 * mode, foot is in the Dock (and the application switcher) only while
 * there are windows.
 */
void app_windows_changed(void);

/* quake.m: the quake terminal's window, a panel (see wayl_quake()) */
bool quake_owns_config(const struct config *conf);

/* The quake terminal, if there is one */
struct terminal *quake_terminal(void);
NSWindow *quake_window_create(NSRect content_rect);

/* The initial configure: its frame (before the terminal is sized), and shown */
void quake_window_place(struct wl_window *win);
void quake_window_configured(struct wl_window *win);

void quake_window_became_key(struct wl_window *win);
void quake_window_resigned_key(struct wl_window *win);
void quake_window_destroyed(struct wl_window *win);

/* themes.m: the quake terminal's color themes were replaced */
void quake_theme_changed(void);

/* Shown, and has the keyboard focus (a toggle hides it) */
bool quake_is_focused(void);

/*
 * hotkey.m: the quake terminal's global hotkey (macos-quake-hotkey);
 * sym 0 (XKB_KEY_NoSymbol): none
 */
void hotkey_register(uint32_t sym, unsigned mods, void (*pressed)(void));
void hotkey_layout_changed(void);

/* Shows the hotkey in the menu */
void hotkey_set_key_equivalent(NSMenuItem *item, uint32_t sym, unsigned mods);

/*
 * close.m: with something running in the terminal (macos-confirm-close),
 * asks first. Shuts the pane's terminal down, now or once confirmed.
 * 'undo': it's the user who closes it, and Edit > Undo Close opens it
 * again (session-layout.h); not what a script closes.
 */
void window_close(struct wl_window *win, bool undo);

/* As above, for all panes of 'windows' (e.g. tabs), asking (once) in 'window'; undone as one */
void window_close_all(NSWindow *window, NSArray<NSWindow *> *windows);

/*
 * Whether to go ahead with quitting; with 'end_sessions', sessions end
 * too (else they keep running: nothing to ask about them)
 */
bool app_confirm_quit(bool end_sessions);

/* foot is quitting: its terminals are shutting down, and it exits with the last */
bool app_terminating(void);

/*
 * tabs.m: a terminal window; with 'titlebar_tabs', its tab bar is in the
 * titlebar (macos-titlebar-style=tabs, the default; macOS 26 and later)
 */
NSWindow *tabs_window_create(NSRect content_rect, bool titlebar_tabs);

/* The pane's colors changed, or it got the focus: the titlebar's follow */
void tabs_window_colors_changed(struct wl_window *win);

/*
 * What the window's terminals' programs say about themselves, for its
 * tab ('state': a status_state, 'progress': -1 if not known, 'tip':
 * the text, or nil; status.h)
 */
void tabs_window_set_status(NSWindow *window, int state, int progress, NSString *tip);

/*
 * status-view.m: the pane got or lost the focus, or is gone: what its
 * programs said was done, or failed, has been seen; the tabs and the
 * Dock say what the others say
 */
void status_view_focused(struct wl_window *win);
void status_view_update(void);

/*
 * Window > Show Next Waiting Terminal: the next one after the terminal
 * with the keyboard whose program waits for the user; if none does,
 * one that failed, or else is done. With 'show', it gets the keyboard.
 * False: there's none.
 */
bool status_view_next(bool show);

/* window.m */
void window_update_outputs(struct wl_window *win);
void window_resized(struct wl_window *win);
void window_backing_changed(struct wl_window *win);

/*
 * View > Change Title: the pane's title is this one, whatever the
 * programs set (NULL, or empty: theirs again). Kept with the layout.
 */
void window_set_fixed_title(struct wl_window *win, const char *title);

/*
 * foot @ launch: a new terminal that runs 'argv' (argc 0: the shell)
 * in 'cwd', with 'envp' (NULL for these: as the menus' new terminals,
 * i.e. 'near's directory and foot's environment). A window of its own,
 * or a tab of 'near's window, or a split of 'near' (in 'dir'); tabs and
 * splits run where 'near' does (another machine: without 'cwd' and
 * 'envp', which are this one's). With 'host', it runs on that machine
 * whatever it is (a window too), and 'cwd' is a directory there: for a
 * program there that asks (without 'envp'). With 'keep_focus', the
 * focus stays where it is (app_keep_focus()). Returns it, or NULL.
 */
enum launch_type { LAUNCH_WINDOW, LAUNCH_TAB, LAUNCH_SPLIT };
struct terminal *app_launch(struct terminal *near, enum launch_type type, enum split_dir dir,
                            const char *host, const char *cwd, int argc, char *const *argv,
                            const char *const *envp, bool hold, bool keep_focus);

/*
 * 'path' in a pager, in a new window (wayl_set_pager_handler()); the
 * file is removed when the pager exits
 */
bool app_show_in_pager(const char *command, const char *path);

/* The pane gets, or loses, the keyboard focus (its window is key) */
void window_focus_in(struct wl_window *win);
void window_focus_out(struct wl_window *win);

/* The padding changed: the grid is laid out again, in the pane's size */
void window_layout_changed(struct wl_window *win);

/* The window (or a divider) is no longer being resized: the final size */
void window_live_resize_ended(struct wl_window *win);

/* The terminal's background color changed (e.g. OSC 11, a color theme) */
void window_colors_changed(struct wl_window *win);

/* The current mouse cursor (app.m) */
NSCursor *window_cursor(void);
