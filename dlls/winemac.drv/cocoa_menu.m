/*
 * MACDRV Cocoa menu bar
 *
 * WINESKIN: The Mac menu bar shows the Win32 menu bar of the key window, between the
 * application menu and the Window menu. Each WineWindow keeps the menu bar items built from
 * the latest snapshot of its Win32 menu bar; they go into the main menu while the window is key.
 * Before a popup opens, the window's thread initializes it (WM_INITMENUPOPUP) and sends a fresh
 * snapshot of it. Choosing an item, by mouse or key equivalent, posts an event to that thread.
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

#import "config.h"
#import "macdrv.h"

#import <objc/runtime.h>

#import "cocoa_app.h"
#import "cocoa_event.h"
#import "cocoa_menu.h"
#import "cocoa_window.h"

#pragma GCC diagnostic ignored "-Wdeclaration-after-statement"

WINE_DEFAULT_DEBUG_CHANNEL(menu);


/* How long the menu bar waits for a program to initialize a popup before it shows the popup
   as last seen. */
static const NSTimeInterval WineMenuPopupQueryTimeout = 0.5;

/* Associated objects of a WineWindow: the NSArray of its menu bar items, and the NSNumber hash
   of the snapshot they were built from (NSNull once a popup has been refreshed since). */
static char WineMenuItemsKey;
static char WineHelpMenuKey; /* WINESKIN: see -menuBarItemsFromSnapshot: */
/* WINESKIN: associated object of the WineMenu of a program's Window menu, see -appendMacWindowItemsTo: */
static char WineWindowMenuKey;
static char WineMenuHashKey;
/* WINESKIN: associated object of a WineMenu: the NSNumber hash of what its items show, see
   -refreshOpenMenusFromSnapshot: */
static char WineMenuContentKey;


/***********************************************************************
 *              macdrv_free_menu
 */
/* WINESKIN: a hash of what a menu's items show (not of their handles and positions) */
static uint32_t menu_content_hash(const struct macdrv_menu *menu)
{
    uint32_t hash = 2166136261u;
    unsigned int i;

    for (i = 0; i < menu->count; i++)
    {
        const struct macdrv_menu_item *item = &menu->items[i];
        uint32_t values[4] = { item->flags, item->key_equivalent, item->key_modifiers, item->submenu != NULL };
        const unsigned char *p = (const unsigned char *)values;
        unsigned int j;

        for (j = 0; j < sizeof(values); j++) hash = (hash ^ p[j]) * 16777619u;
        hash = (hash ^ (item->title ? (uint32_t)CFHash(item->title) : 0)) * 16777619u;
    }
    return hash;
}

/* WINESKIN: the menu with the handle among a snapshot and its submenus */
static const struct macdrv_menu *find_snapshot_menu(const struct macdrv_menu *menu, void *handle)
{
    const struct macdrv_menu *found;
    unsigned int i;

    if (!menu) return NULL;
    if (menu->handle == handle) return menu;
    for (i = 0; i < menu->count; i++)
        if ((found = find_snapshot_menu(menu->items[i].submenu, handle))) return found;
    return NULL;
}


void macdrv_free_menu(struct macdrv_menu *menu)
{
    unsigned int i;

    if (!menu) return;

    for (i = 0; i < menu->count; i++)
    {
        if (menu->items[i].title)
            CFRelease(menu->items[i].title);
        macdrv_free_menu(menu->items[i].submenu);
    }
    free(menu->items);
    free(menu);
}


/* A popup of a Win32 menu bar. A NULL handle is a menu holding a single command that is
   directly in the menu bar. */
@interface WineMenu : NSMenu
{
    void* wineHandle;
    void* wineParent;
    unsigned int winePosition;
}

@property (nonatomic) void* wineHandle;
@property (nonatomic) void* wineParent;
@property (nonatomic) unsigned int winePosition;

@end

@implementation WineMenu

    @synthesize wineHandle, wineParent, winePosition;

@end


@interface WineMenuItem : NSMenuItem
{
    void* wineMenu;
    void* wineMenuParent;
    unsigned int wineMenuPosition;
    unsigned int winePosition;
    unsigned int wineCommandID;
}

@property (nonatomic) void* wineMenu;                   /* HMENU holding the item */
@property (nonatomic) void* wineMenuParent;             /* HMENU holding that menu */
@property (nonatomic) unsigned int wineMenuPosition;    /* position of that menu in its parent */
@property (nonatomic) unsigned int winePosition;        /* position of the item in its menu */
@property (nonatomic) unsigned int wineCommandID;

@end

@implementation WineMenuItem

    @synthesize wineMenu, wineMenuParent, wineMenuPosition, winePosition, wineCommandID;

@end


static NSImage* WineMenuRadioImage(void)
{
    static NSImage* image;

    if (!image)
    {
        image = [[NSImage imageWithSize:NSMakeSize(10, 10) flipped:NO drawingHandler:^BOOL(NSRect rect){
            [[NSColor blackColor] set];
            [[NSBezierPath bezierPathWithOvalInRect:NSInsetRect(rect, 2.5, 2.5)] fill];
            return YES;
        }] retain];
        [image setTemplate:YES];
    }

    return image;
}


@interface WineMenuBarController ()

    - (void) updateForWindow:(NSWindow*)window;
    - (void) updateForKeyWindow;

@end


@implementation WineMenuBarController

    + (WineMenuBarController*) sharedController
    {
        static WineMenuBarController* sharedController;
        static dispatch_once_t once;

        dispatch_once(&once, ^{
            sharedController = [[self alloc] init];
        });

        return sharedController;
    }

    - (id) init
    {
        self = [super init];
        if (self)
        {
            NSNotificationCenter* nc = [NSNotificationCenter defaultCenter];

            [nc addObserver:self selector:@selector(windowDidBecomeKey:)
                       name:NSWindowDidBecomeKeyNotification object:nil];
            [nc addObserver:self selector:@selector(windowDidResignKey:)
                       name:NSWindowDidResignKeyNotification object:nil];
            [nc addObserver:self selector:@selector(windowWillClose:)
                       name:NSWindowWillCloseNotification object:nil];
            [nc addObserver:self selector:@selector(menuDidBeginTracking:)
                       name:NSMenuDidBeginTrackingNotification object:nil];
            [nc addObserver:self selector:@selector(menuDidEndTracking:)
                       name:NSMenuDidEndTrackingNotification object:nil];
        }
        return self;
    }


    /*
     * ---------- Building menus from snapshots ----------
     */
    - (WineMenu*) menuWithTitle:(NSString*)title snapshot:(const struct macdrv_menu*)snapshot
    {
        WineMenu* menu = [[[WineMenu alloc] initWithTitle:title] autorelease];
        [menu setAutoenablesItems:NO];
        [menu setDelegate:self];
        if (snapshot)
            [self populateMenu:menu fromSnapshot:snapshot];
        return menu;
    }

    /* WINESKIN: Whether an item can be given what a snapshot item shows in place: the kind of item, a radio
       item's mark, the bold title of a default item and having a submenu are kept as they are. */
    - (BOOL) item:(NSMenuItem*)item canShowSnapshotItem:(const struct macdrv_menu_item*)snapshotItem
    {
        if (![item isKindOfClass:[WineMenuItem class]]) return NO;
        if (([item onStateImage] == WineMenuRadioImage()) != !!(snapshotItem->flags & MACDRV_MENU_ITEM_RADIO))
            return NO;
        if (([item attributedTitle] != nil) != !!(snapshotItem->flags & MACDRV_MENU_ITEM_DEFAULT)) return NO;
        return ([[item submenu] isKindOfClass:[WineMenu class]]) == (snapshotItem->submenu != NULL);
    }

    /* WINESKIN: Gives an item what a snapshot item shows. An item that has a submenu keeps it, filled in
       place, so a menu that is open stays open. */
    - (void) setItem:(WineMenuItem*)item fromSnapshot:(const struct macdrv_menu_item*)snapshotItem
              inMenu:(const struct macdrv_menu*)snapshot
    {
        NSString* title = (NSString*)snapshotItem->title;
        NSString* key = @"";
        NSUInteger mask = NSEventModifierFlagCommand;

        if (snapshotItem->key_equivalent && !snapshotItem->submenu)
        {
            key = [NSString stringWithCharacters:&snapshotItem->key_equivalent length:1];
            mask = 0;
            if (snapshotItem->key_modifiers & MACDRV_KEY_EQUIVALENT_COMMAND)
                mask |= NSEventModifierFlagCommand;
            if (snapshotItem->key_modifiers & MACDRV_KEY_EQUIVALENT_SHIFT)
                mask |= NSEventModifierFlagShift;
            if (snapshotItem->key_modifiers & MACDRV_KEY_EQUIVALENT_OPTION)
                mask |= NSEventModifierFlagOption;
        }
        if (![[item title] isEqualToString:title]) [item setTitle:title];
        if (![[item keyEquivalent] isEqualToString:key]) [item setKeyEquivalent:key];
        if ([item keyEquivalentModifierMask] != mask) [item setKeyEquivalentModifierMask:mask];

        item.wineMenu = snapshot->handle;
        item.wineMenuParent = snapshot->parent;
        item.wineMenuPosition = snapshot->position;
        item.winePosition = snapshotItem->position;
        item.wineCommandID = snapshotItem->command_id;

        [item setEnabled:!(snapshotItem->flags & MACDRV_MENU_ITEM_DISABLED)];
        [item setState:(snapshotItem->flags & MACDRV_MENU_ITEM_CHECKED) ? NSOnState : NSOffState];
        if ((snapshotItem->flags & MACDRV_MENU_ITEM_RADIO) && [item onStateImage] != WineMenuRadioImage())
            [item setOnStateImage:WineMenuRadioImage()];
        if (snapshotItem->flags & MACDRV_MENU_ITEM_DEFAULT)
        {
            NSFont* font = [[NSFontManager sharedFontManager] convertFont:[NSFont menuFontOfSize:0]
                                                              toHaveTrait:NSBoldFontMask];
            NSAttributedString* string = [[NSAttributedString alloc] initWithString:title
                                                                         attributes:@{ NSFontAttributeName: font }];
            if (![[item attributedTitle] isEqualToAttributedString:string]) [item setAttributedTitle:string];
            [string release];
        }

        if (snapshotItem->submenu)
        {
            if ([[item submenu] isKindOfClass:[WineMenu class]])
            {
                [self populateMenu:(WineMenu*)[item submenu] fromSnapshot:snapshotItem->submenu];
                if (![[[item submenu] title] isEqualToString:title]) [[item submenu] setTitle:title];
            }
            else
                [item setSubmenu:[self menuWithTitle:title snapshot:snapshotItem->submenu]];
        }
    }

    - (WineMenuItem*) itemFromSnapshot:(const struct macdrv_menu_item*)snapshotItem
                                inMenu:(const struct macdrv_menu*)snapshot
    {
        WineMenuItem* item = [[[WineMenuItem alloc] initWithTitle:(NSString*)snapshotItem->title
                                                           action:@selector(wineMenuItemSelected:)
                                                    keyEquivalent:@""] autorelease];
        [item setTarget:self];
        [self setItem:item fromSnapshot:snapshotItem inMenu:snapshot];
        return item;
    }

    /* Fills a menu from a snapshot. WINESKIN: The items it has are updated in place where they can show what
       the snapshot has at their place, so that a menu changed while it is open stays open and an item the
       user is choosing stays the same object. */
    - (void) populateMenu:(WineMenu*)menu fromSnapshot:(const struct macdrv_menu*)snapshot
    {
        BOOL separatorPending = NO;
        NSInteger index = 0;
        unsigned int i;

        menu.wineHandle = snapshot->handle;
        menu.wineParent = snapshot->parent;
        menu.winePosition = snapshot->position;
        objc_setAssociatedObject(menu, &WineMenuContentKey, [NSNumber numberWithUnsignedInt:menu_content_hash(snapshot)],
                                 OBJC_ASSOCIATION_RETAIN_NONATOMIC); /* WINESKIN */

        for (i = 0; i < snapshot->count; i++)
        {
            const struct macdrv_menu_item* snapshotItem = &snapshot->items[i];
            NSMenuItem* existing;

            if (snapshotItem->flags & MACDRV_MENU_ITEM_SEPARATOR)
            {
                separatorPending = YES;
                continue;
            }
            if (!snapshotItem->title)
                continue;

            if (separatorPending && index)
            {
                if (index >= [menu numberOfItems] || ![[menu itemAtIndex:index] isSeparatorItem])
                    [menu insertItem:[NSMenuItem separatorItem] atIndex:index];
                index++;
            }
            separatorPending = NO;

            existing = index < [menu numberOfItems] ? [menu itemAtIndex:index] : nil;
            while (existing && [existing isSeparatorItem])
            {
                [menu removeItemAtIndex:index];
                existing = index < [menu numberOfItems] ? [menu itemAtIndex:index] : nil;
            }
            if (existing && [self item:existing canShowSnapshotItem:snapshotItem])
                [self setItem:(WineMenuItem*)existing fromSnapshot:snapshotItem inMenu:snapshot];
            else
            {
                if (existing) [menu removeItemAtIndex:index];
                [menu insertItem:[self itemFromSnapshot:snapshotItem inMenu:snapshot] atIndex:index];
            }
            index++;
        }
        while ([menu numberOfItems] > index)
            [menu removeItemAtIndex:[menu numberOfItems] - 1];

        if (objc_getAssociatedObject(menu, &WineWindowMenuKey)) [self appendMacWindowItemsTo:menu]; /* WINESKIN */
    }

    /* WINESKIN: A program with a Window menu of its own gets one Window menu in the menu bar, as a Mac
       application has: its own, which also holds the Mac Window menu's items (Zoom, Enter Full Screen,
       Bring All to Front and the list of windows); the Mac Window menu itself is hidden while it is
       there (see -installItemsForWindow:). A Mac item that the program's menu has already, by its
       title or its key equivalent, is left out: the program's command is the one that counts. */
    - (void) appendMacWindowItemsTo:(NSMenu*)menu
    {
        NSMenu* macMenu = [NSApp windowsMenu];
        NSArray* ownItems = [[[menu itemArray] copy] autorelease];
        BOOL separatorPending = [ownItems count] > 0;
        BOOL added = NO;  /* the last Mac item was added, so an alternate of it can follow */

        if (!macMenu || macMenu == menu) return;
        for (NSMenuItem* macItem in [macMenu itemArray])
        {
            BOOL duplicate = NO;

            if ([macItem isSeparatorItem])
            {
                separatorPending = [menu numberOfItems] > 0;
                added = NO;
                continue;
            }
            /* an alternate (shown in its item's place while Option is held) goes only with its item */
            if ([macItem isAlternate] && !added) continue;
            added = NO;
            if ([macItem isHidden]) continue;
            for (NSMenuItem* own in ownItems)
            {
                if ([own isSeparatorItem]) continue;
                if ([[own title] caseInsensitiveCompare:[macItem title]] == NSOrderedSame ||
                    ([[macItem keyEquivalent] length] && [[own keyEquivalent] isEqualToString:[macItem keyEquivalent]] &&
                     [own keyEquivalentModifierMask] == [macItem keyEquivalentModifierMask]))
                    duplicate = YES;
            }
            if (duplicate) continue;
            if (separatorPending) [menu addItem:[NSMenuItem separatorItem]];
            separatorPending = NO;
            [menu addItem:[[macItem copy] autorelease]];
            added = YES;
        }
    }

    /* WINESKIN: whether a menu bar title is "Window" in the Mac's language or one of the usual ones */
    static BOOL is_window_menu_title(NSString* title)
    {
        static NSArray* titles;
        NSString* macTitle = [[NSApp windowsMenu] title];

        if (!titles)
            titles = [@[@"Window", @"Windows", @"Fenster", @"Fenêtre", @"Fenêtres", @"Ventana", @"Finestra",
                        @"Janela", @"Venster", @"Fönster", @"Vindu", @"Vindue", @"Ikkuna", @"Okno", @"Ablak",
                        @"Pencere", @"Окно", @"ウインドウ",
                        @"ウィンドウ", @"窗口", @"視窗", @"창"] retain];
        title = [title stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceCharacterSet]];
        if (macTitle && [title caseInsensitiveCompare:macTitle] == NSOrderedSame) return YES;
        for (NSString* name in titles)
            if ([title caseInsensitiveCompare:name] == NSOrderedSame) return YES;
        return NO;
    }

    /* WINESKIN: give an open menu that shows the same items as the snapshot the snapshot's handles,
       as -populateMenu:fromSnapshot: would without rebuilding it */
    - (void) updateHandlesOfMenu:(WineMenu*)menu fromSnapshot:(const struct macdrv_menu*)snapshot
    {
        NSArray* items = [menu itemArray];
        NSUInteger index = 0;
        unsigned int i;

        menu.wineHandle = snapshot->handle;
        menu.wineParent = snapshot->parent;
        menu.winePosition = snapshot->position;
        for (i = 0; i < snapshot->count; i++)
        {
            const struct macdrv_menu_item* snapshotItem = &snapshot->items[i];
            WineMenuItem* item;

            if ((snapshotItem->flags & MACDRV_MENU_ITEM_SEPARATOR) || !snapshotItem->title)
                continue;
            while (index < [items count] && [[items objectAtIndex:index] isSeparatorItem])
                index++;
            if (index >= [items count])
                return;
            item = [items objectAtIndex:index++];
            if (![item isKindOfClass:[WineMenuItem class]])
                continue;
            item.wineMenu = snapshot->handle;
            item.wineMenuParent = snapshot->parent;
            item.wineMenuPosition = snapshot->position;
            item.winePosition = snapshotItem->position;
            item.wineCommandID = snapshotItem->command_id;
            if (snapshotItem->submenu && [[item submenu] isKindOfClass:[WineMenu class]])
            {
                WineMenu* submenu = (WineMenu*)[item submenu];
                if ([openMenus containsObject:submenu])
                    [self updateHandlesOfMenu:submenu fromSnapshot:snapshotItem->submenu];
                else
                {
                    submenu.wineHandle = snapshotItem->submenu->handle;
                    submenu.wineParent = snapshotItem->submenu->parent;
                    submenu.winePosition = snapshotItem->submenu->position;
                }
            }
        }
    }

    /* WINESKIN: The window's menu bar changed while the user is in it. Each open menu shows what its
       Win32 menu now holds, as a Windows menu does when the program changes it while it is open. */
    - (void) refreshOpenMenusFromSnapshot:(const struct macdrv_menu*)snapshot
    {
        for (WineMenu* menu in [[openMenus copy] autorelease])
        {
            const struct macdrv_menu* found = find_snapshot_menu(snapshot, menu.wineHandle);
            NSNumber* content;

            if (!found)
                continue;
            content = [NSNumber numberWithUnsignedInt:menu_content_hash(found)];
            if ([content isEqual:objc_getAssociatedObject(menu, &WineMenuContentKey)])
                [self updateHandlesOfMenu:menu fromSnapshot:found];
            else
            {
                TRACE("refreshing open menu %p\n", menu.wineHandle);
                [self populateMenu:menu fromSnapshot:found];
            }
        }
    }

    - (NSArray*) menuBarItemsFromSnapshot:(const struct macdrv_menu*)snapshot
    {
        NSMutableArray* items = [NSMutableArray array];
        unsigned int i;

        for (i = 0; i < snapshot->count; i++)
        {
            const struct macdrv_menu_item* snapshotItem = &snapshot->items[i];
            NSString* title = (NSString*)snapshotItem->title;
            NSMenuItem* item;

            if (!title || (snapshotItem->flags & MACDRV_MENU_ITEM_SEPARATOR))
                continue;

            if (snapshotItem->submenu)
            {
                item = [self itemFromSnapshot:snapshotItem inMenu:snapshot];
                /* WINESKIN: see -appendMacWindowItemsTo: */
                if (is_window_menu_title(title) && [[item submenu] isKindOfClass:[WineMenu class]])
                {
                    objc_setAssociatedObject([item submenu], &WineWindowMenuKey, @YES, OBJC_ASSOCIATION_RETAIN);
                    [self appendMacWindowItemsTo:[item submenu]];
                }
            }
            else
            {
                /* The Mac menu bar opens menus; a command directly in the Win32 menu bar
                   gets a menu of its own holding just that command. */
                WineMenu* menu = [self menuWithTitle:title snapshot:NULL];
                [menu addItem:[self itemFromSnapshot:snapshotItem inMenu:snapshot]];
                item = [[[NSMenuItem alloc] initWithTitle:title action:NULL keyEquivalent:@""] autorelease];
                [item setSubmenu:menu];
                [item setEnabled:!(snapshotItem->flags & MACDRV_MENU_ITEM_DISABLED)];
            }

            [[item submenu] setTitle:title];
            [items addObject:item];
        }

        /* WINESKIN: a Mac application's Help menu comes after its Window menu. The last menu of the menu bar
           is the Help menu when Windows puts it at the right, or by its name. */
        if ([items count])
        {
            static NSArray* help_titles;
            NSMenuItem* last = [items lastObject];
            NSString* title = [[last title] stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceCharacterSet]];
            BOOL help = FALSE;

            if (!help_titles)
                help_titles = [@[@"Help", @"?", @"Hilfe", @"Aide", @"Ayuda", @"Aiuto", @"Ajuda", @"Hulp", @"Hj\u00e4lp",
                                 @"Hjelp", @"Hj\u00e6lp", @"Ohje", @"Pomoc", @"S\u00fag\u00f3", @"Yard\u0131m",
                                 @"\u0421\u043f\u0440\u0430\u0432\u043a\u0430", @"\u041f\u043e\u043c\u043e\u0449\u044c",
                                 @"\u30d8\u30eb\u30d7", @"\u5e2e\u52a9", @"\u8aaa\u660e", @"\ub3c4\uc6c0\ub9d0"] retain];
            for (i = 0; i < snapshot->count && !help; i++)
            {
                if (snapshot->items[i].title && CFEqual(snapshot->items[i].title, (CFStringRef)[last title]))
                    help = !!(snapshot->items[i].flags & MACDRV_MENU_ITEM_HELP);
            }
            for (NSString* name in help_titles)
                if (!help && [title caseInsensitiveCompare:name] == NSOrderedSame) help = TRUE;
            if (help)
                objc_setAssociatedObject(last, &WineHelpMenuKey, @YES, OBJC_ASSOCIATION_RETAIN);
        }

        return items;
    }

    /* WINESKIN: Gives a window's menu bar items what a new snapshot of its menu bar shows, in place, when the
       new items (made from the snapshot) are the same menus with the same titles: the main menu then keeps its
       items, so a menu the user is opening, or has open, stays open. Returns whether it did. */
    - (BOOL) updateItems:(NSArray*)oldItems toItems:(NSArray*)newItems fromSnapshot:(const struct macdrv_menu*)snapshot
    {
        const struct macdrv_menu_item** snapshotItems;
        NSUInteger count = [oldItems count], index = 0;
        BOOL same = (count && count == [newItems count]);
        unsigned int i;

        if (!same || !(snapshotItems = calloc(count, sizeof(*snapshotItems)))) return NO;
        for (i = 0; i < snapshot->count && index < count; i++)
        {
            if (snapshot->items[i].title && !(snapshot->items[i].flags & MACDRV_MENU_ITEM_SEPARATOR))
                snapshotItems[index++] = &snapshot->items[i];
        }
        same = (index == count);
        for (index = 0; same && index < count; index++)
        {
            NSMenuItem* old = [oldItems objectAtIndex:index];
            NSMenuItem* new = [newItems objectAtIndex:index];

            same = [old class] == [new class] && [[old title] isEqualToString:[new title]] &&
                   !objc_getAssociatedObject(old, &WineHelpMenuKey) == !objc_getAssociatedObject(new, &WineHelpMenuKey) &&
                   [[old submenu] isKindOfClass:[WineMenu class]] &&
                   (snapshotItems[index]->submenu || [[old submenu] numberOfItems] == 1) &&
                   (!snapshotItems[index]->submenu || [self item:old canShowSnapshotItem:snapshotItems[index]]);
        }
        for (index = 0; same && index < count; index++)
        {
            const struct macdrv_menu_item* snapshotItem = snapshotItems[index];
            NSMenuItem* old = [oldItems objectAtIndex:index];
            WineMenu* menu = (WineMenu*)[old submenu];
            NSMenuItem* command;

            if (snapshotItem->submenu)
            {
                [self setItem:(WineMenuItem*)old fromSnapshot:snapshotItem inMenu:snapshot];
                continue;
            }
            /* a command directly in the Win32 menu bar, see -menuBarItemsFromSnapshot: */
            command = [menu itemAtIndex:0];
            if ([self item:command canShowSnapshotItem:snapshotItem])
                [self setItem:(WineMenuItem*)command fromSnapshot:snapshotItem inMenu:snapshot];
            else
            {
                [menu removeAllItems];
                [menu addItem:[self itemFromSnapshot:snapshotItem inMenu:snapshot]];
            }
            [old setEnabled:!(snapshotItem->flags & MACDRV_MENU_ITEM_DISABLED)];
        }
        free(snapshotItems);
        return same;
    }


    /*
     * ---------- The main menu ----------
     */
    - (void) uninstallItems
    {
        NSMenu* mainMenu = [NSApp mainMenu];
        NSInteger index;

        for (NSMenuItem* item in installedItems)
        {
            if ([item menu])
                [[item menu] removeItem:item];
        }
        /* WINESKIN: see -appendMacWindowItemsTo: */
        index = mainMenu && [NSApp windowsMenu] ? [mainMenu indexOfItemWithSubmenu:[NSApp windowsMenu]] : -1;
        if (index >= 0) [[mainMenu itemAtIndex:index] setHidden:NO];
        [installedItems release];
        installedItems = nil;
        [menuWindow release];
        menuWindow = nil;
    }

    - (void) installItemsForWindow:(WineWindow*)window
    {
        NSArray* items;
        NSMenu* mainMenu = [NSApp mainMenu];
        NSInteger index;

        [[window retain] autorelease];
        [self uninstallItems];

        items = objc_getAssociatedObject(window, &WineMenuItemsKey);
        if (![items count])
            return;

        menuWindow = [window retain];
        installedItems = [items retain];
        if (!mainMenu)
            return;

        index = [mainMenu indexOfItemWithSubmenu:[NSApp windowsMenu]];
        if (index < 0)
            index = [mainMenu numberOfItems];
        for (NSMenuItem* item in items)
        {
            if ([item menu])
                [[item menu] removeItem:item];
            /* WINESKIN: the Help menu goes after the Window menu, see -menuBarItemsFromSnapshot: */
            if (item == [items lastObject] && objc_getAssociatedObject(item, &WineHelpMenuKey) &&
                index < [mainMenu numberOfItems])
            {
                [mainMenu insertItem:item atIndex:index + 1];
                continue;
            }
            [mainMenu insertItem:item atIndex:index++];
            /* WINESKIN: see -appendMacWindowItemsTo: */
            if (objc_getAssociatedObject([item submenu], &WineWindowMenuKey) && index < [mainMenu numberOfItems] &&
                [[mainMenu itemAtIndex:index] submenu] == [NSApp windowsMenu])
                [[mainMenu itemAtIndex:index] setHidden:YES];
        }
    }

    - (void) mainMenuDidChange
    {
        if (menuWindow)
            [self installItemsForWindow:menuWindow];
        else
            [self updateForKeyWindow];
    }

    - (void) updateForWindow:(NSWindow*)window
    {
        if (tracking)
            return;

        if ([window isKindOfClass:[WineWindow class]] &&
            [objc_getAssociatedObject(window, &WineMenuItemsKey) count])
        {
            if (window != menuWindow)
                [self installItemsForWindow:(WineWindow*)window];
        }
        /* A Wine window without a menu bar of its own, such as a dialog, leaves the menus of a window
           still on screen in place, as a Mac app keeps its menus while one of its panels is key. */
        else if ([window isKindOfClass:[WineWindow class]] && menuWindow && [menuWindow isVisible])
            return;
        else
            [self uninstallItems];
    }

    - (void) updateForKeyWindow
    {
        NSWindow* window = [NSApp keyWindow];

        if (tracking)
            return;

        if (window)
            [self updateForWindow:window];
        else if ([NSApp isActive] && menuWindow && ![menuWindow isVisible])
            [self uninstallItems];
    }

    - (void) applyItems:(NSArray*)items hash:(NSNumber*)hash toWindow:(WineWindow*)window
    {
        BOOL installed = (window == menuWindow);

        [[window retain] autorelease];
        if (installed)
            [self uninstallItems];

        objc_setAssociatedObject(window, &WineMenuItemsKey, items, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        objc_setAssociatedObject(window, &WineMenuHashKey, hash, OBJC_ASSOCIATION_RETAIN_NONATOMIC);

        if (installed || window == [NSApp keyWindow])
            [self updateForWindow:window];
    }

    - (void) setMenu:(const struct macdrv_menu*)snapshot forWindow:(WineWindow*)window
    {
        NSNumber* hash = snapshot ? [NSNumber numberWithUnsignedInt:snapshot->hash] : nil;
        NSArray* items;
        id oldHash;

        if (window == pendingWindow)
            oldHash = pendingHash;
        else
            oldHash = objc_getAssociatedObject(window, &WineMenuHashKey);

        if (snapshot && [hash isEqual:oldHash])
            return;
        if (!snapshot && !oldHash && ![objc_getAssociatedObject(window, &WineMenuItemsKey) count])
            return;

        TRACE("window %p menu %p hash %08x\n", window, snapshot ? snapshot->handle : NULL,
              snapshot ? snapshot->hash : 0);

        items = snapshot ? [self menuBarItemsFromSnapshot:snapshot] : nil;

        /* WINESKIN: the same menus are updated where they are, see -updateItems:toItems:fromSnapshot: */
        if (snapshot && [self updateItems:objc_getAssociatedObject(window, &WineMenuItemsKey) toItems:items
                             fromSnapshot:snapshot])
        {
            TRACE("updated window %p's menus in place\n", window);
            objc_setAssociatedObject(window, &WineMenuHashKey, hash, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
            if (window == pendingWindow)
            {
                [pendingWindow release];
                pendingWindow = nil;
                [pendingItems release];
                pendingItems = nil;
                [pendingHash release];
                pendingHash = nil;
            }
            return;
        }

        /* Changing the menu bar while the user is in it would close it; wait. */
        if (tracking && window == menuWindow)
        {
            [pendingWindow release];
            pendingWindow = [window retain];
            [pendingItems release];
            pendingItems = [items retain];
            [pendingHash release];
            pendingHash = [hash retain];
            if (snapshot) [self refreshOpenMenusFromSnapshot:snapshot]; /* WINESKIN */
            return;
        }

        [self applyItems:items hash:hash toWindow:window];
    }


    /*
     * ---------- Events to the window's thread ----------
     */
    - (void) postLoopEvent:(int)kind menu:(void*)menu window:(WineWindow*)window
    {
        macdrv_event* event = macdrv_create_event(WINDOW_MENU_LOOP, window);
        event->window_menu_loop.kind = kind;
        event->window_menu_loop.menu = menu;
        [window.queue postEvent:event];
        macdrv_release_event(event);
    }

    - (void) postCommandForItem:(WineMenuItem*)item keyEquivalent:(BOOL)keyEquivalent
    {
        macdrv_event* event;

        if (!menuWindow)
            return;

        TRACE("window %p menu %p position %u id %u key equivalent %d\n", menuWindow, item.wineMenu,
              item.winePosition, item.wineCommandID, keyEquivalent);

        event = macdrv_create_event(WINDOW_MENU_COMMAND, menuWindow);
        event->window_menu_command.menu = item.wineMenu;
        event->window_menu_command.menu_parent = item.wineMenuParent;
        event->window_menu_command.menu_position = item.wineMenuPosition;
        event->window_menu_command.position = item.winePosition;
        event->window_menu_command.command_id = item.wineCommandID;
        event->window_menu_command.key_equivalent = keyEquivalent;
        [menuWindow.queue postEvent:event];
        macdrv_release_event(event);
    }

    - (void) endMenuLoop
    {
        if (loopWindow)
        {
            [self postLoopEvent:MENU_LOOP_END menu:NULL window:loopWindow];
            [loopWindow release];
            loopWindow = nil;
        }
    }

    - (void) wineMenuItemSelected:(id)sender
    {
        if ([sender isKindOfClass:[WineMenuItem class]])
            [self postCommandForItem:sender keyEquivalent:NO];
    }


    /*
     * ---------- Key equivalents ----------
     */
    - (WineMenuItem*) itemInArray:(NSArray*)items matchingKey:(NSString*)key modifiers:(NSUInteger)modifiers
    {
        const NSUInteger relevant = NSEventModifierFlagCommand | NSEventModifierFlagShift |
                                    NSEventModifierFlagOption | NSEventModifierFlagControl;

        for (NSMenuItem* item in items)
        {
            if ([item hasSubmenu])
            {
                WineMenuItem* found = [self itemInArray:[[item submenu] itemArray]
                                            matchingKey:key
                                              modifiers:modifiers];
                if (found)
                    return found;
            }
            else if ([item isKindOfClass:[WineMenuItem class]] && [[item keyEquivalent] length] &&
                     ([item keyEquivalentModifierMask] & relevant) == modifiers &&
                     [[[item keyEquivalent] lowercaseString] isEqualToString:key])
                return (WineMenuItem*)item;
        }

        return nil;
    }

    - (BOOL) handleKeyEquivalent:(NSEvent*)event
    {
        NSUInteger modifiers = [event modifierFlags];
        NSString* key;
        WineMenuItem* item;

        if (!(modifiers & NSEventModifierFlagCommand) || !menuWindow || tracking ||
            [event window] != menuWindow)
            return NO;

        key = [[event charactersIgnoringModifiers] lowercaseString];
        if ([key length] != 1)
            return NO;

        modifiers &= NSEventModifierFlagCommand | NSEventModifierFlagShift |
                     NSEventModifierFlagOption | NSEventModifierFlagControl;
        item = [self itemInArray:installedItems matchingKey:key modifiers:modifiers];
        /* Shift may be what types a symbol such as "+" at all. */
        if (!item && (modifiers & NSEventModifierFlagShift) && [[key uppercaseString] isEqualToString:key])
        {
            item = [self itemInArray:installedItems
                         matchingKey:key
                           modifiers:modifiers & ~(NSUInteger)NSEventModifierFlagShift];
        }
        if (!item)
            return NO;

        /* The window's thread checks whether the item is enabled, after letting the program
           initialize it, as TranslateAccelerator does. */
        [self postCommandForItem:item keyEquivalent:YES];
        return YES;
    }


    /*
     * ---------- NSMenuDelegate methods ----------
     */
    - (void) menuNeedsUpdate:(NSMenu*)menu
    {
        WineMenu* wineMenu = (WineMenu*)menu;
        WineWindow* window = menuWindow;
        macdrv_query* query;
        BOOL begin;

        if (![menu isKindOfClass:[WineMenu class]] || !wineMenu.wineHandle || !window)
            return;

        /* Only a popup the user opens is initialized, never one AppKit merely looks at. */
        if (!tracking)
        {
            if (![[[NSRunLoop currentRunLoop] currentMode] isEqualToString:NSEventTrackingRunLoopMode])
                return;
            tracking = YES;
        }
        if (loopUnresponsive)
            return;

        /* A disabled window, such as the owner of a modal dialog, takes no commands: its menus show
           their items disabled until it is enabled again. */
        if (window.disabled)
        {
            for (NSMenuItem* item in [menu itemArray])
                [item setEnabled:NO];
            return;
        }

        begin = (loopWindow != window);
        if (begin)
        {
            [self endMenuLoop];
            loopWindow = [window retain];
        }

        query = macdrv_create_query();
        query->type = QUERY_MENU_POPUP;
        query->window = [window retain];
        query->menu_popup.menu = wineMenu.wineHandle;
        query->menu_popup.parent = wineMenu.wineParent;
        query->menu_popup.position = wineMenu.winePosition;
        query->menu_popup.begin = begin;

        if ([window.queue query:query timeout:WineMenuPopupQueryTimeout] && query->menu_popup.result)
        {
            [self populateMenu:wineMenu fromSnapshot:query->menu_popup.result];
            objc_setAssociatedObject(window, &WineMenuHashKey, [NSNull null], OBJC_ASSOCIATION_RETAIN_NONATOMIC);
            /* WINESKIN: see -refreshOpenMenusFromSnapshot: */
            if (!openMenus) openMenus = [[NSMutableArray alloc] init];
            if (![openMenus containsObject:wineMenu]) [openMenus addObject:wineMenu];
        }
        else if (!query->done)
        {
            WARN("window %p did not initialize menu %p in time\n", window, wineMenu.wineHandle);
            loopUnresponsive = YES;
        }

        macdrv_release_query(query);
    }

    - (void) menuDidClose:(NSMenu*)menu
    {
        [openMenus removeObject:menu]; /* WINESKIN */
        if ([menu isKindOfClass:[WineMenu class]] && [(WineMenu*)menu wineHandle] && loopWindow)
            [self postLoopEvent:MENU_LOOP_POPUP_CLOSED menu:[(WineMenu*)menu wineHandle] window:loopWindow];
    }

    - (BOOL) menuHasKeyEquivalent:(NSMenu*)menu forEvent:(NSEvent*)event target:(id*)target action:(SEL*)action
    {
        /* -handleKeyEquivalent: has already looked; don't have AppKit fill the popups to look again. */
        return NO;
    }


    /*
     * ---------- Notifications ----------
     */
    - (void) windowDidBecomeKey:(NSNotification*)note
    {
        [self updateForWindow:[note object]];
    }

    - (void) windowDidResignKey:(NSNotification*)note
    {
        if ([note object] == menuWindow)
            [self performSelector:@selector(updateForKeyWindow) withObject:nil afterDelay:0];
    }

    - (void) windowWillClose:(NSNotification*)note
    {
        NSWindow* window = [note object];

        if (![window isKindOfClass:[WineWindow class]] || [(WineWindow*)window isFakingClose])
            return;

        if (window == menuWindow)
            [self uninstallItems];
        if (window == pendingWindow)
        {
            [pendingWindow release];
            pendingWindow = nil;
        }
        objc_setAssociatedObject(window, &WineMenuItemsKey, nil, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        objc_setAssociatedObject(window, &WineMenuHashKey, nil, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    }

    - (void) menuDidBeginTracking:(NSNotification*)note
    {
        if ([note object] != [NSApp mainMenu])
            return;

        tracking = YES;
        loopUnresponsive = NO;
    }

    - (void) menuDidEndTracking:(NSNotification*)note
    {
        if ([note object] != [NSApp mainMenu])
            return;

        tracking = NO;
        loopUnresponsive = NO;
        [openMenus removeAllObjects]; /* WINESKIN */
        [self endMenuLoop];

        if (pendingWindow)
        {
            WineWindow* window = [pendingWindow autorelease];
            NSArray* items = [pendingItems autorelease];
            NSNumber* hash = [pendingHash autorelease];

            pendingWindow = nil;
            pendingItems = nil;
            pendingHash = nil;
            [self applyItems:items hash:hash toWindow:window];
        }

        [self updateForKeyWindow];
    }

@end


/***********************************************************************
 *              macdrv_set_cocoa_window_menu
 *
 * Give the window the snapshot of its menu bar, which the function takes ownership of. NULL
 * takes the window's menu bar away.
 */
void macdrv_set_cocoa_window_menu(WineWindow *window, struct macdrv_menu *menu)
{
    OnMainThreadAsync(^{
        [[WineMenuBarController sharedController] setMenu:menu forWindow:window];
        macdrv_free_menu(menu);
    });
}
