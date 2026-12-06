#import "app.h"

#include <ctype.h>
#include <string.h>

#include <xkbcommon/xkbcommon.h>

#define LOG_MODULE "shortcuts"
#define LOG_ENABLE_DBG 0
#include "log.h"
#include "config.h"

/*
 * The menus' keys, as the user wants them: foot.ini's [macos-shortcuts]
 * has a menu item's title (as the command palette and foot @ commands
 * have it: "New Tab", "Theme: Dark: nord") and its key (Cmd+Shift+t), or
 * none. foot > Change a Shortcut… writes it there: the command is
 * chosen in the palette, and the key pressed.
 *
 * A key that's given to an item is that item's only: the item that has
 * it as foot's own key is without one then.
 *
 * The items the menus have from the start ("static" here) get their
 * keys themselves, and so do those that are added later, when they are
 * (AppKit's, e.g. Window > Merge All Windows; the other machines').
 * The menus that are filled only when they're opened (the themes, the
 * settings) say that the key is theirs (shortcuts_menu_key()), and the
 * command is run by its title then, as foot @ run does.
 *
 * (AppKit lets a key be one item's only: the second one that's given
 * it is without a key.)
 */

#define MODS (NSEventModifierFlagCommand | NSEventModifierFlagControl | \
              NSEventModifierFlagOption | NSEventModifierFlagShift)

#define SECTION @"macos-shortcuts"

/* Borderless windows don't become key */
@interface FootShortcutPanel : NSPanel
@end

@implementation FootShortcutPanel
- (BOOL)canBecomeKeyWindow
{
    return YES;
}
@end

@interface FootShortcuts : NSObject <NSWindowDelegate>
@property (nonatomic) NSPanel *panel;
@property (nonatomic) NSTextField *title;
@property (nonatomic) NSTextField *detail;
@property (nonatomic) id monitor;
@property (nonatomic, weak) NSWindow *window;       /* The one it was opened in */

/* The one whose key is pressed now */
@property (nonatomic) NSMenuItem *item;
@property (nonatomic, copy) NSString *name;
@property (nonatomic, copy) NSString *pending;      /* Another one's key: pressed once */

/* The command whose key was pressed, of a menu that's filled when it's opened */
@property (nonatomic, copy) NSString *run;
@end

static struct {
    /* The static items, in the menus' order; what they're called; and foot's own keys */
    NSMutableArray<NSMenuItem *> *items;
    NSMapTable<NSMenuItem *, NSString *> *names;
    NSMapTable<NSMenuItem *, NSArray *> *own;

    /* foot.ini's: a key and its modifiers by name (the key is @"" for none); and those keys */
    NSDictionary<NSString *, NSArray *> *assigned;
    NSSet<NSString *> *taken;

    /* Those keys that aren't a static item's, with the names */
    NSDictionary<NSString *, NSString *> *others;

    /* The items that aren't static and have a key of foot.ini's, with their own */
    NSMapTable<NSMenuItem *, NSArray *> *shown;

    FootShortcuts *recorder;
} shortcuts;

/*
 * A key and its modifiers, however they're written: Shift+Cmd+P is "P"
 * with Cmd, and "p" with Shift and Cmd; Shift+Cmd+[ is "{" with Cmd (as
 * foot's own keys are, for a US keyboard)
 */
static NSString *
combo(NSString *key, NSEventModifierFlags mods)
{
    if (key.length == 0)
        return nil;

    static const char shifted[] = "~!@#$%^&*()_+{}|:\"<>?";
    static const char plain[] = "`1234567890-=[]\\;',./";

    unichar c = [key.lowercaseString characterAtIndex:0];
    const unichar given = [key characterAtIndex:0];
    mods &= MODS;

    if (given != c)
        mods |= NSEventModifierFlagShift;
    else if (c != 0 && c < 0x80) {
        const char *at = strchr(shifted, c);
        if (at != NULL) {
            c = plain[at - shifted];
            mods |= NSEventModifierFlagShift;
        }
    }

    return [NSString stringWithFormat:@"%lx+%04x", (unsigned long)mods, c];
}

/* The key the event is of, without its modifiers (in this keyboard layout) */
static NSString *
plain_key(NSEvent *event)
{
    NSString *key = [event charactersByApplyingModifiers:0];
    return key.length > 0 ? key : event.charactersIgnoringModifiers.lowercaseString;
}

/* What an item with the event's key may have (one of them) */
static NSArray<NSString *> *
combos(NSEvent *event)
{
    const NSEventModifierFlags mods = event.modifierFlags & MODS;
    NSMutableArray<NSString *> *all = [NSMutableArray array];

    for (NSString *key in @[plain_key(event), event.charactersIgnoringModifiers]) {
        NSString *c = combo(key, mods);
        if (c != nil && ![all containsObject:c])
            [all addObject:c];
    }
    return all;
}

static bool
is_quake(NSMenuItem *item)
{
    /* Its key is the hotkey (macos-quake-hotkey), from everywhere */
    return item.action == NSSelectorFromString(@"toggleQuakeTerminal:");
}

static void
set_key(NSMenuItem *item, NSString *key, NSEventModifierFlags mods)
{
    if ([item.keyEquivalent isEqualToString:key] && item.keyEquivalentModifierMask == mods)
        return;

    item.keyEquivalent = key;
    item.keyEquivalentModifierMask = mods;
}

static void
each_item(NSMenu *menu, void (^found)(NSMenuItem *item))
{
    for (NSMenuItem *item in menu.itemArray) {
        if (item.separatorItem)
            continue;

        if (item.submenu != nil) {
            if (item.submenu != NSApp.servicesMenu)
                each_item(item.submenu, found);
        } else if (item.action != NULL && !is_quake(item))
            found(item);
    }
}

/* An item that isn't static has foot.ini's key, if there's one for it */
static void
show_key(NSMenuItem *item)
{
    if (item.separatorItem || item.submenu != nil || item.action == NULL || is_quake(item) ||
        [shortcuts.names objectForKey:item] != nil || item.menu == NSApp.servicesMenu)
    {
        return;
    }

    NSArray *user = shortcuts.assigned[palette_title(item)];
    if (user == nil)
        return;

    if ([shortcuts.shown objectForKey:item] == nil) {
        [shortcuts.shown setObject:@[item.keyEquivalent, @(item.keyEquivalentModifierMask)]
                            forKey:item];
    }
    set_key(item, user[0], [user[1] unsignedIntegerValue]);
}

void
shortcuts_init(void)
{
    shortcuts.items = [NSMutableArray array];
    shortcuts.names = [NSMapTable
        mapTableWithKeyOptions:NSMapTableStrongMemory | NSMapTableObjectPointerPersonality
                  valueOptions:NSMapTableStrongMemory];
    shortcuts.own = [NSMapTable
        mapTableWithKeyOptions:NSMapTableStrongMemory | NSMapTableObjectPointerPersonality
                  valueOptions:NSMapTableStrongMemory];
    shortcuts.shown = [NSMapTable
        mapTableWithKeyOptions:NSMapTableWeakMemory | NSMapTableObjectPointerPersonality
                  valueOptions:NSMapTableStrongMemory];
    shortcuts.assigned = @{};
    shortcuts.others = @{};
    shortcuts.taken = [NSSet set];
    shortcuts.recorder = [[FootShortcuts alloc] init];

    /* What's there now: with the titles it has now (e.g. Close, which is Close Tab at times) */
    each_item(NSApp.mainMenu, ^(NSMenuItem *item) {
        [shortcuts.items addObject:item];
        [shortcuts.names setObject:palette_title(item) forKey:item];
        [shortcuts.own setObject:@[item.keyEquivalent, @(item.keyEquivalentModifierMask),
                                   @(item.alternate), @(item.hidden)]
                          forKey:item];
    });

    /* What's added to the menus later (by AppKit, mostly) */
    [NSNotificationCenter.defaultCenter
        addObserverForName:NSMenuDidAddItemNotification object:nil queue:nil
                usingBlock:^(NSNotification *notification) {
        NSMenu *menu = notification.object;
        const NSInteger index = [notification.userInfo[@"NSMenuItemIndex"] integerValue];
        if (shortcuts.assigned.count > 0 && index >= 0 && index < menu.numberOfItems)
            show_key([menu itemAtIndex:index]);
    }];
}

NSString *
shortcuts_name(NSMenuItem *item)
{
    NSString *name = [shortcuts.names objectForKey:item];
    return name != nil ? name : palette_title(item);
}

void
shortcuts_menu_filled(NSMenu *menu)
{
    if (shortcuts.assigned.count == 0)
        return;

    each_item(menu, ^(NSMenuItem *item) {
        show_key(item);
    });
}

void
shortcuts_apply(const struct config *conf)
{
    if (shortcuts.items == nil)
        return;

    NSMutableDictionary<NSString *, NSArray *> *assigned = [NSMutableDictionary dictionary];
    NSMutableSet<NSString *> *taken = [NSMutableSet set];
    NSMenuItem *scratch = [[NSMenuItem alloc] init];

    tll_foreach(conf->macos.shortcuts, it) {
        hotkey_set_key_equivalent(scratch, it->item.sym, it->item.mods);
        if (it->item.sym != XKB_KEY_NoSymbol && scratch.keyEquivalent.length == 0) {
            LOG_WARN("[macos-shortcuts].%s: not a key a menu can have", it->item.name);
            continue;
        }

        NSString *name = [NSString stringWithUTF8String:it->item.name];
        if (name == nil)
            continue;

        NSString *c = combo(scratch.keyEquivalent, scratch.keyEquivalentModifierMask);
        if (c != nil && [taken containsObject:c]) {
            LOG_WARN("[macos-shortcuts].%s: another one has that key already", it->item.name);
            continue;
        }
        if (c != nil)
            [taken addObject:c];
        assigned[name] = @[scratch.keyEquivalent, @(scratch.keyEquivalentModifierMask)];
    }

    shortcuts.assigned = assigned;
    shortcuts.taken = taken;

    /* The static items: foot.ini's key; or their own, unless another one has it now */
    NSMutableSet<NSString *> *names = [NSMutableSet set];
    NSMutableSet<NSString *> *given = [NSMutableSet set];

    for (NSMenuItem *item in shortcuts.items) {
        NSString *name = [shortcuts.names objectForKey:item];
        NSArray *own = [shortcuts.own objectForKey:item];
        NSArray *user = assigned[name];
        [names addObject:name];

        NSString *key = own[0];
        NSEventModifierFlags mods = [own[1] unsignedIntegerValue];
        BOOL alternate = [own[2] boolValue];
        BOOL hidden = [own[3] boolValue];

        if (user != nil && ![given containsObject:name]) {
            key = user[0];
            mods = [user[1] unsignedIntegerValue];
            [given addObject:name];
        } else if (user != nil) {
            /* Its other key (View > Bigger has two): one is given */
            key = @"";
            mods = 0;
            alternate = NO;
            hidden = YES;
        } else {
            NSString *c = combo(key, mods);
            if (c != nil && [taken containsObject:c]) {
                key = @"";
                mods = 0;
            }
        }

        set_key(item, key, mods);
        if ([own[2] boolValue]) {
            item.alternate = alternate;
            item.hidden = hidden;
        }
    }

    /* The others: those that are there show it (or their own again) */
    for (NSMenuItem *item in shortcuts.shown.keyEnumerator.allObjects) {
        NSArray *own = [shortcuts.shown objectForKey:item];
        set_key(item, own[0], [own[1] unsignedIntegerValue]);
    }
    [shortcuts.shown removeAllObjects];

    NSMutableDictionary<NSString *, NSString *> *others = [NSMutableDictionary dictionary];
    for (NSString *name in assigned) {
        NSArray *user = assigned[name];
        NSString *c = combo(user[0], [user[1] unsignedIntegerValue]);
        if (c != nil && ![names containsObject:name])
            others[c] = name;
    }
    shortcuts.others = others;

    shortcuts_menu_filled(NSApp.mainMenu);
}

bool
shortcuts_menu_key(NSMenu *menu, NSEvent *event, id *target, SEL *action)
{
    if (shortcuts.others.count == 0)
        return false;

    NSString *name = nil;
    for (NSString *c in combos(event))
        name = name != nil ? name : shortcuts.others[c];
    if (name == nil)
        return false;

    /* This menu's: its commands' titles start with its own */
    NSMenu *above = menu.supermenu;
    const NSInteger index = above != nil ? [above indexOfItemWithSubmenu:menu] : -1;
    if (index < 0 ||
        ![name hasPrefix:[palette_title([above itemAtIndex:index]) stringByAppendingString:@": "]])
    {
        return false;
    }

    shortcuts.recorder.run = name;
    *target = shortcuts.recorder;
    *action = @selector(runByName:);
    return true;
}

/* The command with that title, for 'first' (nil: the key window): as foot @ run */
static bool
run_by_name(NSString *name, NSResponder *first)
{
    for (FootCommand *command in palette_commands(first)) {
        if ([shortcuts_name(command.item) isEqualToString:name]) {
            palette_run(command);
            return true;
        }
    }
    return false;
}

bool
shortcuts_perform(NSEvent *event, NSResponder *first)
{
    if (shortcuts.taken.count == 0)
        return false;

    NSArray<NSString *> *pressed = combos(event);
    BOOL taken = NO;
    for (NSString *c in pressed)
        taken = taken || [shortcuts.taken containsObject:c];
    if (!taken)
        return false;

    /* (Before the terminal's own use of the key, e.g. Cmd+3 for its third tab) */
    for (NSMenuItem *item in shortcuts.items) {
        NSString *c = combo(item.keyEquivalent, item.keyEquivalentModifierMask);
        if (c == nil || ![pressed containsObject:c])
            continue;

        /* (What its menu says of it now, e.g. whether there's something to close) */
        id<NSMenuDelegate> delegate = item.menu.delegate;
        if ([delegate respondsToSelector:@selector(menuNeedsUpdate:)])
            [delegate menuNeedsUpdate:item.menu];
        return palette_run_item(first, item);
    }

    for (NSString *c in pressed) {
        NSString *name = shortcuts.others[c];
        if (name != nil)
            return run_by_name(name, first);
    }
    return false;
}

/* The key's name in foot.ini (an XKB one, as macos-quake-hotkey's); nil: it has none */
static NSString *
key_name(unichar c)
{
    switch (c) {
    case '\r': case 0x03: return @"Return";
    case '\t': return @"Tab";
    case ' ': return @"space";
    case 0x7f: case '\b': return @"BackSpace";
    case NSLeftArrowFunctionKey: return @"Left";
    case NSRightArrowFunctionKey: return @"Right";
    case NSUpArrowFunctionKey: return @"Up";
    case NSDownArrowFunctionKey: return @"Down";
    }

    if (c >= NSF1FunctionKey && c <= NSF1FunctionKey + 19)
        return [NSString stringWithFormat:@"F%d", c - NSF1FunctionKey + 1];
    if (c <= 0x20 || c == 0x7f || (c >= 0xf700 && c <= 0xf8ff))
        return nil;

    /* (As hotkey_set_key_equivalent() reads it) */
    char name[64];
    const xkb_keysym_t sym = xkb_utf32_to_keysym(c);
    if (sym == XKB_KEY_NoSymbol || xkb_keysym_get_name(sym, name, sizeof(name)) <= 0 ||
        xkb_keysym_to_utf32(xkb_keysym_to_lower(xkb_keysym_from_name(name, 0))) != c)
    {
        return nil;
    }
    return @(name);
}

/* As the menus show it, e.g. ⇧⌘P */
static NSString *
shown_key(NSString *key, NSEventModifierFlags mods)
{
    NSMenuItem *scratch = [[NSMenuItem alloc] init];
    scratch.keyEquivalent = key;
    scratch.keyEquivalentModifierMask = mods;
    return palette_shortcut(scratch);
}

@implementation FootShortcuts

/* A key of foot.ini's, for an item that isn't there now: the command with that title */
- (void)runByName:(id)sender
{
    NSString *name = self.run;
    self.run = nil;

    if (name == nil || !run_by_name(name, nil))
        NSBeep();
}

/* As the command palette's, where it was */
- (void)createPanel
{
    NSPanel *panel = [[FootShortcutPanel alloc]
        initWithContentRect:NSMakeRect(0, 0, 560, 84)
                  styleMask:NSWindowStyleMaskBorderless
                    backing:NSBackingStoreBuffered
                      defer:YES];
    panel.releasedWhenClosed = NO;
    panel.hidesOnDeactivate = NO;
    panel.opaque = NO;
    panel.backgroundColor = NSColor.clearColor;
    panel.hasShadow = YES;
    panel.collectionBehavior = NSWindowCollectionBehaviorFullScreenAuxiliary |
        NSWindowCollectionBehaviorTransient;
    panel.delegate = self;
    self.panel = panel;

    NSVisualEffectView *content = [[NSVisualEffectView alloc] init];
    content.material = NSVisualEffectMaterialMenu;
    content.state = NSVisualEffectStateActive;
    content.wantsLayer = YES;
    content.layer.cornerRadius = 12;
    content.layer.masksToBounds = YES;
    panel.contentView = content;

    NSTextField *title = [NSTextField labelWithString:@""];
    title.font = [NSFont systemFontOfSize:18];
    title.lineBreakMode = NSLineBreakByTruncatingMiddle;
    title.translatesAutoresizingMaskIntoConstraints = NO;
    self.title = title;

    NSTextField *detail = [NSTextField labelWithString:@""];
    detail.font = [NSFont systemFontOfSize:13];
    detail.textColor = NSColor.secondaryLabelColor;
    detail.lineBreakMode = NSLineBreakByTruncatingTail;
    detail.translatesAutoresizingMaskIntoConstraints = NO;
    self.detail = detail;

    [content addSubview:title];
    [content addSubview:detail];
    [NSLayoutConstraint activateConstraints:@[
        [title.topAnchor constraintEqualToAnchor:content.topAnchor constant:16],
        [title.leadingAnchor constraintEqualToAnchor:content.leadingAnchor constant:18],
        [title.trailingAnchor constraintEqualToAnchor:content.trailingAnchor constant:-18],
        [detail.topAnchor constraintEqualToAnchor:title.bottomAnchor constant:8],
        [detail.leadingAnchor constraintEqualToAnchor:title.leadingAnchor],
        [detail.trailingAnchor constraintEqualToAnchor:title.trailingAnchor],
    ]];
}

- (void)close
{
    if (self.monitor != nil)
        [NSEvent removeMonitor:self.monitor];
    self.monitor = nil;
    self.item = nil;
    self.name = self.pending = nil;

    const BOOL was_key = self.panel.keyWindow;
    [self.panel orderOut:nil];
    if (was_key)
        [self.window makeKeyWindow];
    self.window = nil;
}

/* E.g. a click in another window */
- (void)windowDidResignKey:(NSNotification *)notification
{
    [self close];
}

- (void)record:(FootCommand *)command
{
    [self close];
    if (self.panel == nil)
        [self createPanel];

    self.item = command.item;
    self.name = is_quake(command.item) ? @"Quake Terminal" : shortcuts_name(command.item);

    /* (What foot.ini's lines can't have) */
    NSCharacterSet *space = NSCharacterSet.whitespaceAndNewlineCharacterSet;
    if (![[self.name stringByTrimmingCharactersInSet:space] isEqualToString:self.name] ||
        [self.name containsString:@"="] || [self.name containsString:@"\n"] ||
        [self.name hasPrefix:@"["] || [self.name hasPrefix:@"#"])
    {
        self.item = nil;
        NSBeep();
        return;
    }

    NSString *now = palette_shortcut(command.item);
    self.title.stringValue = [NSString stringWithFormat:@"Press the new shortcut for “%@”",
                              self.name];
    self.detail.stringValue = [NSString stringWithFormat:@"%@⌫ for none, ⎋ to cancel.",
        now.length > 0 ? [NSString stringWithFormat:@"Now %@. ", now] : @""];

    /* Over the window's upper part; without one, the screen's (as the palette) */
    NSWindow *window = NSApp.keyWindow != nil ? NSApp.keyWindow : NSApp.mainWindow;
    self.window = window;

    NSRect frame = self.panel.frame;
    if (window != nil) {
        const NSRect w = window.frame;
        frame.size.width = MAX(MIN(560, NSWidth(w) - 40), 280);
        frame.origin.x = round(NSMidX(w) - NSWidth(frame) / 2);
        frame.origin.y = NSMaxY(w) - MIN(80, NSHeight(w) / 4) - NSHeight(frame);
    } else {
        const NSRect s = NSScreen.mainScreen.visibleFrame;
        frame.size.width = 560;
        frame.origin.x = round(NSMidX(s) - 560 / 2);
        frame.origin.y = NSMaxY(s) - round(NSHeight(s) / 5) - NSHeight(frame);
    }
    [self.panel setFrame:frame display:YES];
    self.panel.level = window != nil ? MAX(window.level, NSNormalWindowLevel) : NSNormalWindowLevel;

    /* The keys aren't the menus' meanwhile, nor the panel's */
    __weak FootShortcuts *weak = self;
    self.monitor = [NSEvent addLocalMonitorForEventsMatchingMask:NSEventMaskKeyDown
                                                         handler:^NSEvent *(NSEvent *event) {
        [weak pressed:event];
        return nil;
    }];

    [self.panel makeKeyAndOrderFront:nil];
}

/* foot.ini has it (nil: its own key again), and the menus */
- (void)write:(NSString *)value insteadOf:(NSString *)other
{
    const bool quake = is_quake(self.item);
    NSString *name = self.name;
    [self close];

    FootIni *ini = [FootIni load:YES];
    if (ini == nil)
        return;

    if (quake)
        [ini set:@"macos-quake-hotkey" in:@"main" to:value != nil ? value : @"none"];
    else if (value != nil)
        [ini set:name in:SECTION to:value];
    else
        [ini remove:name in:SECTION];

    /* Who had it by foot.ini has its own again (or none, if that's this one) */
    if (other != nil)
        [ini remove:other in:SECTION];

    if ([ini save]) {
        LOG_INFO("%s: %s=%s", ini.path.UTF8String, name.UTF8String,
                 value != nil ? value.UTF8String : "(its own)");
        app_reload_config();
    }
}

- (void)pressed:(NSEvent *)event
{
    if (self.item == nil)
        return;

    const NSEventModifierFlags mods = event.modifierFlags & MODS;
    NSString *plain = plain_key(event);
    const unichar c = plain.length > 0 ? [plain characterAtIndex:0] : 0;
    const bool quake = is_quake(self.item);

    NSArray *own = [shortcuts.own objectForKey:self.item];
    NSString *own_combo = own != nil ? combo(own[0], [own[1] unsignedIntegerValue]) : nil;

    if (mods == 0 && c == 0x1b) {
        [self close];
        return;
    }

    if (mods == 0 && (c == 0x7f || c == '\b' || c == NSDeleteFunctionKey)) {
        /* (One without a key of its own needs no line for that) */
        [self write:own_combo != nil || quake ? @"none" : nil insteadOf:nil];
        return;
    }

    /* What a program in the terminal doesn't get (the hotkey: what isn't typed) */
    const NSEventModifierFlags needed = quake
        ? NSEventModifierFlagCommand | NSEventModifierFlagControl | NSEventModifierFlagOption
        : NSEventModifierFlagCommand;
    if (!(mods & needed)) {
        self.pending = nil;
        self.detail.stringValue = quake
            ? @"A hotkey needs ⌘, ⌃ or ⌥. ⌫ for none, ⎋ to cancel."
            : @"A shortcut needs ⌘. ⌫ for none, ⎋ to cancel.";
        return;
    }

    NSString *key = key_name(c);
    if (key == nil) {
        self.pending = nil;
        self.detail.stringValue = @"That key can't be part of a shortcut. ⎋ to cancel.";
        return;
    }

    NSString *value = [NSString stringWithFormat:@"%@%@%@%@%@",
        mods & NSEventModifierFlagCommand ? @"Cmd+" : @"",
        mods & NSEventModifierFlagControl ? @"Control+" : @"",
        mods & NSEventModifierFlagOption ? @"Option+" : @"",
        mods & NSEventModifierFlagShift ? @"Shift+" : @"", key];

    if (quake) {
        [self write:value insteadOf:nil];
        return;
    }

    /* Whose it is now: asked once, by pressing it again */
    NSArray<NSString *> *pressed = combos(event);
    NSString *owner = nil, *assigned_to = nil;

    for (NSMenuItem *item in shortcuts.items) {
        NSString *c = combo(item.keyEquivalent, item.keyEquivalentModifierMask);
        NSString *name = [shortcuts.names objectForKey:item];
        if (c != nil && [pressed containsObject:c] && ![name isEqualToString:self.name])
            owner = name;
    }
    for (NSString *name in shortcuts.assigned) {
        NSArray *user = shortcuts.assigned[name];
        NSString *c = combo(user[0], [user[1] unsignedIntegerValue]);
        if (c != nil && [pressed containsObject:c] && ![name isEqualToString:self.name])
            owner = assigned_to = name;
    }

    if (owner != nil && ![self.pending isEqualToString:value]) {
        self.pending = value;
        self.detail.stringValue = [NSString stringWithFormat:
            @"%@ is “%@” now. Press it again to use it here instead.",
            shown_key(plain, mods), owner];
        return;
    }

    /* Its own key: no line needed */
    const bool is_own = own_combo != nil && [pressed containsObject:own_combo];
    [self write:is_own ? nil : value insteadOf:assigned_to];
}

@end

void
shortcuts_change(void)
{
    palette_pick(@"Change the shortcut of…", ^(FootCommand *command) {
        [shortcuts.recorder record:command];
    });
}
