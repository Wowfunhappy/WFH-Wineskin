/*
 * WINESKIN: Mac menu bar menus for GTK, Qt and Electron programs
 *
 * GTK (2 and 3), Qt (4, 5 and 6) and Electron draw their menu bars themselves; a window of theirs has no Win32 menu for
 * the Mac menu bar to show. When such a window is activated, macdrv_toolkit_menu_check (menu.c) asks
 * this code to look for the toolkit's menu bar in it. If there is one, the window is given a
 * Win32 menu bar made from it and the toolkit's own bar is hidden where the toolkit has a way to.
 * The window is subclassed: WM_INITMENUPOPUP, which the Mac menu bar sends as a menu opens,
 * refills that menu from the toolkit's, so it shows the items' current text and state, and
 * WM_COMMAND activates the toolkit's item.
 *
 * GTK and Qt are reached through the functions their DLLs export, looked up when a window is
 * first examined, so nothing is loaded into a program that does not use them; Electron through
 * Chromium's accessibility tree (see below).
 *
 * Copyright 2026 WFH Wineskin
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

#include <stdarg.h>
#include "ntstatus.h"
#include "windef.h"
#include "winbase.h"
#include "winuser.h"
#include "winnls.h"
#define COBJMACROS
#include "ole2.h"
#include "oleacc.h"
#include "unixlib.h"
#include "wine/debug.h"

WINE_DEFAULT_DEBUG_CHANNEL(menu);

#define FIRST_COMMAND_ID 0x6000
#define MAX_DEPTH 6

/* A toolkit: how to read and drive its menus. */
struct toolkit
{
    const char *name;
    /* the toolkit's menu bar widget in the window, or NULL */
    void *(*find_menu_bar)(HWND hwnd);
    /* the items of a menu bar or menu, in order; free the array with free_items */
    void **(*get_items)(void *menu, UINT *count);
    void (*free_items)(void **items, UINT count);
    /* an item's text with '&' mnemonics and "\tCtrl+..." accelerator text, or NULL for a separator;
       HeapFree it */
    WCHAR *(*item_text)(void *item);
    void *(*item_submenu)(void *item);
    BOOL (*item_visible)(void *item);
    BOOL (*item_enabled)(void *item);
    /* MF_CHECKED, plus MFT_RADIOCHECK for a radio item, or 0 */
    UINT (*item_check)(void *item);
    void (*keep_item)(void *item);
    void (*activate)(void *item);
    void (*hide_menu_bar)(void *bar);
    /* optional: the Mac menu bar has opened the menu (after it was filled) */
    void (*popup_opened)(HWND hwnd, void *menu);
    /* optional: the window enters or leaves a menu loop of the Mac menu bar */
    void (*menu_loop)(HWND hwnd, void *bar, BOOL entering);
    /* optional: the window has been activated */
    void (*refresh)(HWND hwnd, void *bar);
};

struct popup
{
    HMENU hmenu;
    void *menu;
};

struct bridged_window
{
    struct bridged_window *next;
    HWND hwnd;
    const struct toolkit *toolkit;
    void *bar;
    WNDPROC old_proc;
    void **items;               /* by command ID - FIRST_COMMAND_ID */
    UINT item_count, item_capacity;
    struct popup *popups;
    UINT popup_count, popup_capacity;
};

static struct bridged_window *bridged_windows;
static CRITICAL_SECTION bridge_cs;
static CRITICAL_SECTION_DEBUG bridge_cs_debug =
{
    0, 0, &bridge_cs,
    { &bridge_cs_debug.ProcessLocksList, &bridge_cs_debug.ProcessLocksList },
      0, 0, { (DWORD_PTR)(__FILE__ ": bridge_cs") }
};
static CRITICAL_SECTION bridge_cs = { &bridge_cs_debug, -1, 0, 0, 0, 0 };

/* Whether an integration is on: WINESKIN_INTEGRATION_<NAME> = 0 turns it off (an app profile sets it, see
   WineskinSupport/wrapper/src/profiles.m); on otherwise. */
static BOOL integration_enabled(const WCHAR *name)
{
    WCHAR variable[64] = L"WINESKIN_INTEGRATION_", value[8];
    DWORD len;

    lstrcatW(variable, name);
    len = GetEnvironmentVariableW(variable, value, ARRAY_SIZE(value));
    return !(len == 1 && value[0] == '0');
}

static void *grow(void *array, UINT *capacity, UINT count, SIZE_T size)
{
    UINT new_capacity;
    void *ret;

    if (count < *capacity) return array;
    new_capacity = *capacity ? *capacity * 2 : 32;
    if (array) ret = HeapReAlloc(GetProcessHeap(), 0, array, new_capacity * size);
    else ret = HeapAlloc(GetProcessHeap(), 0, new_capacity * size);
    if (ret) *capacity = new_capacity;
    return ret;
}

static WCHAR *utf8_to_wide(const char *str)
{
    int len;
    WCHAR *ret;

    if (!str) return NULL;
    len = MultiByteToWideChar(CP_UTF8, 0, str, -1, NULL, 0);
    if (!(ret = HeapAlloc(GetProcessHeap(), 0, len * sizeof(WCHAR)))) return NULL;
    MultiByteToWideChar(CP_UTF8, 0, str, -1, ret, len);
    return ret;
}

/* "Label" + "\t" + accelerator text, with the toolkit's mnemonic character made '&' and literal
   '&'s doubled. */
static WCHAR *make_item_text(const WCHAR *label, WCHAR mnemonic, const WCHAR *accel)
{
    SIZE_T len = lstrlenW(label) * 2 + (accel ? lstrlenW(accel) + 1 : 0) + 1;
    WCHAR *ret, *p;
    const WCHAR *s;

    if (!(ret = p = HeapAlloc(GetProcessHeap(), 0, len * sizeof(WCHAR)))) return NULL;
    for (s = label; *s; s++)
    {
        if (*s == mnemonic)
        {
            if (s[1] == mnemonic) { *p++ = mnemonic; s++; }
            else if (s[1]) *p++ = '&';
        }
        else if (*s == '&' && mnemonic != '&') { *p++ = '&'; *p++ = '&'; }
        else *p++ = *s;
    }
    if (accel && *accel)
    {
        *p++ = '\t';
        lstrcpyW(p, accel);
    }
    else *p = 0;
    return ret;
}


/***********************************************************************
 *              GTK (2 and 3)
 */

typedef ULONG_PTR GType;
typedef struct _GList { void *data; struct _GList *next, *prev; } GList;
typedef struct { unsigned int accel_key; unsigned int accel_mods; unsigned int accel_flags; } GtkAccelKey;

static struct
{
    BOOL tried, ok;
    void *(CDECL *handle_table_lookup)(HWND);
    void (CDECL *window_get_user_data)(void *, void **);
    GList *(CDECL *container_get_children)(void *);
    void (CDECL *list_free)(GList *);
    int (CDECL *type_check_instance_is_a)(void *, GType);
    GType (CDECL *menu_bar_get_type)(void);
    GType (CDECL *container_get_type)(void);
    GType (CDECL *menu_item_get_type)(void);
    GType (CDECL *separator_menu_item_get_type)(void);
    GType (CDECL *check_menu_item_get_type)(void);
    GType (CDECL *radio_menu_item_get_type)(void);
    GType (CDECL *tearoff_menu_item_get_type)(void);
    GType (CDECL *label_get_type)(void);
    const char *(CDECL *menu_item_get_label)(void *);
    void *(CDECL *bin_get_child)(void *);
    const char *(CDECL *label_get_label)(void *);
    void *(CDECL *menu_item_get_submenu)(void *);
    int (CDECL *widget_is_sensitive)(void *);
    int (CDECL *widget_get_visible)(void *);
    int (CDECL *check_menu_item_get_active)(void *);
    const char *(CDECL *menu_item_get_accel_path)(void *);
    int (CDECL *accel_map_lookup_entry)(const char *, GtkAccelKey *);
    const char *(CDECL *keyval_name)(unsigned int);
    unsigned int (CDECL *keyval_to_unicode)(unsigned int);
    void (CDECL *menu_item_activate)(void *);
    void (CDECL *widget_hide)(void *);
    void (CDECL *widget_set_no_show_all)(void *, int);
    unsigned long (CDECL *signal_connect_data)(void *, const char *, void *, void *, void *, int);
    void *(CDECL *object_ref)(void *);
    unsigned int (CDECL *idle_add)(int (CDECL *)(void *), void *);
} gtk;

static BOOL load_gtk(void)
{
    static const WCHAR *gtk_names[] = { L"libgtk-win32-2.0-0.dll", L"libgtk-3-0.dll" };
    static const WCHAR *gdk_names[] = { L"libgdk-win32-2.0-0.dll", L"libgdk-3-0.dll" };
    HMODULE gtk_module = 0, gdk_module = 0, gobject, glib;
    UINT i;

    if (gtk.tried) return gtk.ok;

    for (i = 0; i < ARRAY_SIZE(gtk_names); i++)
    {
        if ((gtk_module = GetModuleHandleW(gtk_names[i])))
        {
            gdk_module = GetModuleHandleW(gdk_names[i]);
            break;
        }
    }
    if (!gtk_module) return FALSE;  /* not yet: a program may load GTK later */
    gtk.tried = TRUE;
    gobject = GetModuleHandleW(L"libgobject-2.0-0.dll");
    glib = GetModuleHandleW(L"libglib-2.0-0.dll");
    if (!gdk_module || !gobject || !glib) return FALSE;

#define GET(mod, field, name) gtk.field = (void *)GetProcAddress(mod, name)
    GET(gdk_module, handle_table_lookup, "gdk_win32_handle_table_lookup");
    GET(gdk_module, window_get_user_data, "gdk_window_get_user_data");
    GET(gdk_module, keyval_name, "gdk_keyval_name");
    GET(gdk_module, keyval_to_unicode, "gdk_keyval_to_unicode");
    GET(gtk_module, container_get_children, "gtk_container_get_children");
    GET(gtk_module, menu_bar_get_type, "gtk_menu_bar_get_type");
    GET(gtk_module, container_get_type, "gtk_container_get_type");
    GET(gtk_module, menu_item_get_type, "gtk_menu_item_get_type");
    GET(gtk_module, separator_menu_item_get_type, "gtk_separator_menu_item_get_type");
    GET(gtk_module, check_menu_item_get_type, "gtk_check_menu_item_get_type");
    GET(gtk_module, radio_menu_item_get_type, "gtk_radio_menu_item_get_type");
    GET(gtk_module, tearoff_menu_item_get_type, "gtk_tearoff_menu_item_get_type");
    GET(gtk_module, label_get_type, "gtk_label_get_type");
    GET(gtk_module, menu_item_get_label, "gtk_menu_item_get_label");
    GET(gtk_module, bin_get_child, "gtk_bin_get_child");
    GET(gtk_module, label_get_label, "gtk_label_get_label");
    GET(gtk_module, menu_item_get_submenu, "gtk_menu_item_get_submenu");
    GET(gtk_module, widget_is_sensitive, "gtk_widget_is_sensitive");
    GET(gtk_module, widget_get_visible, "gtk_widget_get_visible");
    GET(gtk_module, check_menu_item_get_active, "gtk_check_menu_item_get_active");
    GET(gtk_module, menu_item_get_accel_path, "gtk_menu_item_get_accel_path");
    GET(gtk_module, accel_map_lookup_entry, "gtk_accel_map_lookup_entry");
    GET(gtk_module, menu_item_activate, "gtk_menu_item_activate");
    GET(gtk_module, widget_hide, "gtk_widget_hide");
    GET(gtk_module, widget_set_no_show_all, "gtk_widget_set_no_show_all");
    GET(gobject, signal_connect_data, "g_signal_connect_data");
    GET(gobject, list_free, "g_list_free");
    if (!gtk.list_free) GET(glib, list_free, "g_list_free");
    GET(gobject, type_check_instance_is_a, "g_type_check_instance_is_a");
    GET(gobject, object_ref, "g_object_ref");
    GET(glib, idle_add, "g_idle_add");
#undef GET

    gtk.ok = gtk.handle_table_lookup && gtk.window_get_user_data && gtk.container_get_children &&
             gtk.list_free && gtk.type_check_instance_is_a && gtk.menu_bar_get_type &&
             gtk.container_get_type && gtk.menu_item_get_type && gtk.menu_item_get_submenu &&
             gtk.menu_item_activate && gtk.widget_hide && gtk.object_ref && gtk.idle_add &&
             (gtk.menu_item_get_label || (gtk.bin_get_child && gtk.label_get_label && gtk.label_get_type));
    TRACE("GTK %s\n", gtk.ok ? "found" : "lacks functions");
    return gtk.ok;
}

static BOOL gtk_is_a(void *instance, GType (CDECL *get_type)(void))
{
    return instance && get_type && gtk.type_check_instance_is_a(instance, get_type());
}

static void *gtk_find_menu_bar_in(void *widget, int depth)
{
    GList *children, *l;
    void *ret = NULL;

    if (depth > MAX_DEPTH || !gtk_is_a(widget, gtk.container_get_type)) return NULL;
    children = gtk.container_get_children(widget);
    for (l = children; l && !ret; l = l->next)
    {
        if (gtk_is_a(l->data, gtk.menu_bar_get_type) &&
            (!gtk.widget_get_visible || gtk.widget_get_visible(l->data)))
            ret = l->data;
        else
            ret = gtk_find_menu_bar_in(l->data, depth + 1);
    }
    gtk.list_free(children);
    return ret;
}

static void *gtk_find_menu_bar(HWND hwnd)
{
    void *window, *widget = NULL;

    if (!integration_enabled(L"GTKMENU") || !load_gtk()) return NULL;
    if (!(window = gtk.handle_table_lookup(hwnd))) return NULL;
    gtk.window_get_user_data(window, &widget);
    return gtk_find_menu_bar_in(widget, 0);
}

static void **gtk_get_items(void *menu, UINT *count)
{
    GList *children = gtk.container_get_children(menu), *l;
    void **ret;
    UINT n = 0;

    for (l = children; l; l = l->next) n++;
    if ((ret = HeapAlloc(GetProcessHeap(), 0, max(n, 1) * sizeof(*ret))))
        for (n = 0, l = children; l; l = l->next) ret[n++] = l->data;
    gtk.list_free(children);
    *count = ret ? n : 0;
    return ret;
}

static void gtk_free_items(void **items, UINT count)
{
    HeapFree(GetProcessHeap(), 0, items);
}

static WCHAR *gtk_accel_text(void *item)
{
    const char *path, *name;
    GtkAccelKey key = { 0 };
    WCHAR buffer[64], *p = buffer;
    unsigned int c;

    if (!gtk.menu_item_get_accel_path || !gtk.accel_map_lookup_entry) return NULL;
    if (!(path = gtk.menu_item_get_accel_path(item))) return NULL;
    if (!gtk.accel_map_lookup_entry(path, &key) || !key.accel_key) return NULL;

    if (key.accel_mods & 4) { lstrcpyW(p, L"Ctrl+"); p += 5; }     /* GDK_CONTROL_MASK */
    if (key.accel_mods & 1) { lstrcpyW(p, L"Shift+"); p += 6; }    /* GDK_SHIFT_MASK */
    if (key.accel_mods & 8) { lstrcpyW(p, L"Alt+"); p += 4; }      /* GDK_MOD1_MASK */

    c = gtk.keyval_to_unicode ? gtk.keyval_to_unicode(key.accel_key) : 0;
    if (c > ' ' && c < 0x10000)
    {
        *p++ = (c >= 'a' && c <= 'z') ? c - 'a' + 'A' : c;
        *p = 0;
    }
    else
    {
        static const struct { const char *gdk; const WCHAR *win; } names[] =
        {
            { "Page_Up", L"PgUp" }, { "Page_Down", L"PgDn" }, { "BackSpace", L"Backspace" },
            { "Delete", L"Del" }, { "Insert", L"Ins" }, { "Return", L"Enter" }, { "KP_Enter", L"Enter" },
            { "Escape", L"Esc" }, { "space", L"Space" }, { "Home", L"Home" }, { "End", L"End" },
            { "Left", L"Left" }, { "Right", L"Right" }, { "Up", L"Up" }, { "Down", L"Down" },
            { "Tab", L"Tab" }, { "KP_Add", L"Plus" }, { "KP_Subtract", L"Minus" },
        };
        UINT i;

        if (!gtk.keyval_name || !(name = gtk.keyval_name(key.accel_key))) return NULL;
        for (i = 0; i < ARRAY_SIZE(names); i++)
            if (!lstrcmpA(name, names[i].gdk)) break;
        if (i < ARRAY_SIZE(names)) lstrcpyW(p, names[i].win);
        else if (name[0] == 'F' && name[1] >= '1' && name[1] <= '9' && lstrlenA(name) <= 3)
            MultiByteToWideChar(CP_UTF8, 0, name, -1, p, ARRAY_SIZE(buffer) - (p - buffer));
        else return NULL;
    }
    {
        WCHAR *ret = HeapAlloc(GetProcessHeap(), 0, (lstrlenW(buffer) + 1) * sizeof(WCHAR));
        if (ret) lstrcpyW(ret, buffer);
        return ret;
    }
}

static WCHAR *gtk_item_text(void *item)
{
    const char *label = NULL;
    WCHAR *wlabel, *accel, *ret;

    if (gtk_is_a(item, gtk.separator_menu_item_get_type) || gtk_is_a(item, gtk.tearoff_menu_item_get_type))
        return NULL;
    if (gtk.menu_item_get_label) label = gtk.menu_item_get_label(item);
    if (!label && gtk.bin_get_child)
    {
        void *child = gtk.bin_get_child(item);
        if (child && gtk_is_a(child, gtk.label_get_type)) label = gtk.label_get_label(child);
    }
    if (!label) label = "";
    if (!(wlabel = utf8_to_wide(label))) return NULL;
    accel = gtk_accel_text(item);
    ret = make_item_text(wlabel, '_', accel);
    HeapFree(GetProcessHeap(), 0, wlabel);
    HeapFree(GetProcessHeap(), 0, accel);
    return ret;
}

static void *gtk_item_submenu(void *item)
{
    if (!gtk_is_a(item, gtk.menu_item_get_type)) return NULL;
    return gtk.menu_item_get_submenu(item);
}

static BOOL gtk_item_visible(void *item)
{
    if (!gtk_is_a(item, gtk.menu_item_get_type)) return FALSE;
    if (gtk_is_a(item, gtk.tearoff_menu_item_get_type)) return FALSE;
    return !gtk.widget_get_visible || gtk.widget_get_visible(item);
}

static BOOL gtk_item_enabled(void *item)
{
    return !gtk.widget_is_sensitive || gtk.widget_is_sensitive(item);
}

static UINT gtk_item_check(void *item)
{
    UINT ret;

    if (!gtk.check_menu_item_get_active || !gtk_is_a(item, gtk.check_menu_item_get_type)) return 0;
    ret = gtk.check_menu_item_get_active(item) ? MF_CHECKED : 0;
    if (gtk_is_a(item, gtk.radio_menu_item_get_type)) ret |= MFT_RADIOCHECK;
    return ret;
}

static void gtk_keep_item(void *item)
{
    gtk.object_ref(item);
}

static int CDECL gtk_activate_idle(void *item)
{
    gtk.menu_item_activate(item);
    return 0;  /* run once */
}

/* Activated from the main loop rather than from inside the message being dispatched. */
static void gtk_activate(void *item)
{
    gtk.idle_add(gtk_activate_idle, item);
}

static void CDECL gtk_hide_again(void *widget, void *data)
{
    gtk.widget_hide(widget);
}

/* Hidden for good: gtk_widget_show_all() passes over it, and showing it hides it again. */
static void gtk_hide_menu_bar(void *bar)
{
    if (gtk.widget_set_no_show_all) gtk.widget_set_no_show_all(bar, TRUE);
    if (gtk.signal_connect_data)
        gtk.signal_connect_data(bar, "show", gtk_hide_again, NULL, NULL, 1 /* G_CONNECT_AFTER */);
    gtk.widget_hide(bar);
}

static const struct toolkit gtk_toolkit =
{
    "GTK", gtk_find_menu_bar, gtk_get_items, gtk_free_items, gtk_item_text, gtk_item_submenu,
    gtk_item_visible, gtk_item_enabled, gtk_item_check, gtk_keep_item, gtk_activate, gtk_hide_menu_bar,
};


/***********************************************************************
 *              Qt 4, 5 and 6 (built with Visual C++)
 *
 * Member functions are called through their exported decorated names, written here as a 64-bit
 * build decorates them and changed to the 32-bit form for 32-bit builds. A member function that
 * returns a class takes a hidden pointer to the result after "this". The layouts of the strings
 * and lists such functions return differ between Qt 4, Qt 5 and Qt 6.
 */

#ifdef __i386__
#define QT_THISCALL __attribute__((thiscall))
#else
#define QT_THISCALL
#endif

struct qt4_list_data { LONG ref; int alloc, begin, end; unsigned int sharable; void *array[1]; };
struct qt_list_data { LONG ref; int alloc, begin, end; void *array[1]; };      /* Qt 5 */
struct qt4_string_data { LONG ref; int alloc, size; WCHAR *data; };
struct qt5_array_data { LONG ref; int size; unsigned int alloc; LONG_PTR offset; };
struct qt6_array { LONG *d; void *ptr; LONG_PTR size; };                      /* QString and QList */

/* room for a QString, QList or QKeySequence returned by value */
typedef struct { void *p[4]; } qt_value;

static struct
{
    BOOL tried, ok;
    int version;
    void *(CDECL *widget_find)(ULONG_PTR);
    const void *(QT_THISCALL *object_children)(void *);
    unsigned char (QT_THISCALL *object_inherits)(void *, const char *);
    qt_value *(QT_THISCALL *widget_actions)(void *, qt_value *);
    qt_value *(QT_THISCALL *action_text)(void *, qt_value *);
    void *(QT_THISCALL *action_menu)(void *);
    unsigned char (QT_THISCALL *action_is_separator)(void *);
    unsigned char (QT_THISCALL *action_is_enabled)(void *);
    unsigned char (QT_THISCALL *action_is_visible)(void *);
    unsigned char (QT_THISCALL *action_is_checkable)(void *);
    unsigned char (QT_THISCALL *action_is_checked)(void *);
    void *(QT_THISCALL *action_group)(void *);
    unsigned char (QT_THISCALL *group_is_exclusive)(void *);
    qt_value *(QT_THISCALL *action_shortcut)(void *, qt_value *);
    qt_value *(QT_THISCALL *key_sequence_to_string)(qt_value *, qt_value *, int);
    void (QT_THISCALL *key_sequence_destroy)(qt_value *);
    void (QT_THISCALL *action_activate)(void *, int);
    void (QT_THISCALL *menu_about_to_show)(void *);
    void (QT_THISCALL *menu_bar_set_visible)(void *, int);
    void (QT_THISCALL *widget_set_fixed_height)(void *, int);
    void (CDECL *qt4_string_free)(struct qt4_string_data *);
    void (CDECL *qt4_free)(void *);
    void (CDECL *qt5_list_dispose)(struct qt_list_data *);
    void (CDECL *array_deallocate)(void *, SIZE_T, SIZE_T);
} qt;

/* A 64-bit decorated name in the form of this build. */
static void *qt_proc(HMODULE module, const char *x64_name)
{
#ifdef __i386__
    static const struct { const char *from, *to; } changes[] =
    {
        { "QEBA", "QBE" }, { "QEAA", "QAE" }, { "UEAA", "UAE" }, { "AEBA", "ABE" }, { "IEAA", "IAE" },
        { "PEA", "PA" }, { "PEB", "PB" }, { "AEB", "AB" }, { "_K", "I" }, { "_J", "H" },
    };
    char name[256], *out = name;
    const char *in = x64_name;
    UINT i;

    while (*in && out < name + sizeof(name) - 4)
    {
        for (i = 0; i < ARRAY_SIZE(changes); i++)
        {
            int len = lstrlenA(changes[i].from);
            if (CompareStringA(LOCALE_INVARIANT, 0, in, min(len, lstrlenA(in)), changes[i].from, len) == CSTR_EQUAL)
            {
                lstrcpyA(out, changes[i].to);
                out += lstrlenA(changes[i].to);
                in += len;
                break;
            }
        }
        if (i == ARRAY_SIZE(changes)) *out++ = *in++;
    }
    *out = 0;
    return (void *)GetProcAddress(module, name);
#else
    return (void *)GetProcAddress(module, x64_name);
#endif
}

static HMODULE qt_module(const WCHAR *release, const WCHAR *debug)
{
    HMODULE module = GetModuleHandleW(release);
    return module ? module : GetModuleHandleW(debug);
}

static BOOL load_qt(void)
{
    HMODULE core, gui, widgets, action_module;

    if (qt.tried) return qt.ok;

    if ((widgets = qt_module(L"Qt6Widgets.dll", L"Qt6Widgetsd.dll")))
    {
        qt.version = 6;
        gui = qt_module(L"Qt6Gui.dll", L"Qt6Guid.dll");
        core = qt_module(L"Qt6Core.dll", L"Qt6Cored.dll");
        action_module = gui;  /* QAction and QActionGroup moved to Qt GUI */
    }
    else if ((widgets = qt_module(L"Qt5Widgets.dll", L"Qt5Widgetsd.dll")))
    {
        qt.version = 5;
        gui = qt_module(L"Qt5Gui.dll", L"Qt5Guid.dll");
        core = qt_module(L"Qt5Core.dll", L"Qt5Cored.dll");
        action_module = widgets;
    }
    else if ((widgets = qt_module(L"QtGui4.dll", L"QtGuid4.dll")))
    {
        qt.version = 4;
        gui = widgets;
        core = qt_module(L"QtCore4.dll", L"QtCored4.dll");
        action_module = widgets;
    }
    else return FALSE;  /* not yet: a program may load Qt later */

    qt.tried = TRUE;
    if (!gui || !core) return FALSE;

#define GET(mod, field, name) qt.field = qt_proc(mod, name)
    if (qt.version == 4)
        GET(widgets, widget_find, "?find@QWidget@@SAPEAV1@PEAUHWND__@@@Z");
    else
        GET(widgets, widget_find, "?find@QWidget@@SAPEAV1@_K@Z");
    GET(core, object_children, "?children@QObject@@QEBAAEBV?$QList@PEAVQObject@@@@XZ");
    GET(core, object_inherits, "?inherits@QObject@@QEBA_NPEBD@Z");
    GET(widgets, widget_actions, "?actions@QWidget@@QEBA?AV?$QList@PEAVQAction@@@@XZ");
    GET(action_module, action_text, "?text@QAction@@QEBA?AVQString@@XZ");
    if (qt.version == 6)
        GET(action_module, action_menu, "?menuObject@QAction@@AEBAPEAVQObject@@XZ");
    else
        GET(action_module, action_menu, "?menu@QAction@@QEBAPEAVQMenu@@XZ");
    GET(action_module, action_is_separator, "?isSeparator@QAction@@QEBA_NXZ");
    GET(action_module, action_is_enabled, "?isEnabled@QAction@@QEBA_NXZ");
    GET(action_module, action_is_visible, "?isVisible@QAction@@QEBA_NXZ");
    GET(action_module, action_is_checkable, "?isCheckable@QAction@@QEBA_NXZ");
    GET(action_module, action_is_checked, "?isChecked@QAction@@QEBA_NXZ");
    GET(action_module, action_group, "?actionGroup@QAction@@QEBAPEAVQActionGroup@@XZ");
    GET(action_module, group_is_exclusive, "?isExclusive@QActionGroup@@QEBA_NXZ");
    GET(action_module, action_shortcut, "?shortcut@QAction@@QEBA?AVQKeySequence@@XZ");
    GET(gui, key_sequence_to_string, "?toString@QKeySequence@@QEBA?AVQString@@W4SequenceFormat@1@@Z");
    GET(gui, key_sequence_destroy, "??1QKeySequence@@QEAA@XZ");
    GET(action_module, action_activate, "?activate@QAction@@QEAAXW4ActionEvent@1@@Z");
    if (qt.version == 4)
        GET(widgets, menu_about_to_show, "?aboutToShow@QMenu@@IEAAXXZ");
    else
        GET(widgets, menu_about_to_show, "?aboutToShow@QMenu@@QEAAXXZ");
    GET(widgets, menu_bar_set_visible, "?setVisible@QMenuBar@@UEAAX_N@Z");
    GET(widgets, widget_set_fixed_height, "?setFixedHeight@QWidget@@QEAAXH@Z");
    switch (qt.version)
    {
    case 4:
        GET(core, qt4_string_free, "?free@QString@@CAXPEAUData@1@@Z");
        GET(core, qt4_free, "?qFree@@YAXPEAX@Z");
        break;
    case 5:
        GET(core, qt5_list_dispose, "?dispose@QListData@@SAXPEAUData@1@@Z");
        GET(core, array_deallocate, "?deallocate@QArrayData@@SAXPEAU1@_K1@Z");
        break;
    case 6:
        GET(core, array_deallocate, "?deallocate@QArrayData@@SAXPEAU1@_J1@Z");
        break;
    }
#undef GET

    qt.ok = qt.widget_find && qt.object_children && qt.object_inherits && qt.widget_actions &&
            qt.action_text && qt.action_menu && qt.action_is_separator && qt.action_is_enabled &&
            qt.action_is_visible && qt.action_activate && qt.menu_bar_set_visible &&
            (qt.version == 4 ? qt.qt4_string_free && qt.qt4_free :
             qt.version == 5 ? qt.qt5_list_dispose && qt.array_deallocate : qt.array_deallocate != NULL);
    TRACE("Qt %d %s\n", qt.version, qt.ok ? "found" : "lacks functions");
    return qt.ok;
}

/* The count and items of a QList of pointers. */
static UINT qt_list_items(const void *list, void ***items)
{
    if (qt.version == 6)
    {
        const struct qt6_array *array = list;
        *items = array->ptr;
        return array->size;
    }
    else if (qt.version == 5)
    {
        struct qt_list_data *d = *(struct qt_list_data * const *)list;
        *items = d->array + d->begin;
        return d->end - d->begin;
    }
    else
    {
        struct qt4_list_data *d = *(struct qt4_list_data * const *)list;
        *items = d->array + d->begin;
        return d->end - d->begin;
    }
}

/* Drops a reference to a Qt 5 array; -1 marks static data, 0 data that is not shared. */
static BOOL qt5_deref(LONG *ref)
{
    if (*ref == -1) return FALSE;
    if (*ref == 0) return TRUE;
    return !InterlockedDecrement(ref);
}

static void qt_release_list(qt_value *list)
{
    switch (qt.version)
    {
    case 4:
    {
        struct qt4_list_data *d = list->p[0];
        if (d && !InterlockedDecrement(&d->ref)) qt.qt4_free(d);
        break;
    }
    case 5:
    {
        struct qt_list_data *d = list->p[0];
        if (d && qt5_deref(&d->ref)) qt.qt5_list_dispose(d);
        break;
    }
    case 6:
    {
        struct qt6_array *array = (struct qt6_array *)list;
        if (array->d && !InterlockedDecrement(array->d)) qt.array_deallocate(array->d, sizeof(void *), 8);
        break;
    }
    }
}

/* A copy of a returned QString's characters, with the QString released. */
static WCHAR *qt_take_string(qt_value *string)
{
    const WCHAR *chars = NULL;
    UINT len = 0;
    WCHAR *ret;

    switch (qt.version)
    {
    case 4:
    {
        struct qt4_string_data *d = string->p[0];
        chars = d->data;
        len = d->size;
        break;
    }
    case 5:
    {
        struct qt5_array_data *d = string->p[0];
        chars = (const WCHAR *)((const char *)d + d->offset);
        len = d->size;
        break;
    }
    case 6:
    {
        struct qt6_array *array = (struct qt6_array *)string;
        chars = array->ptr;
        len = array->size;
        break;
    }
    }

    if ((ret = HeapAlloc(GetProcessHeap(), 0, (len + 1) * sizeof(WCHAR))))
    {
        if (len) memcpy(ret, chars, len * sizeof(WCHAR));
        ret[len] = 0;
    }

    switch (qt.version)
    {
    case 4:
    {
        struct qt4_string_data *d = string->p[0];
        if (!InterlockedDecrement(&d->ref)) qt.qt4_string_free(d);
        break;
    }
    case 5:
    {
        struct qt5_array_data *d = string->p[0];
        if (qt5_deref(&d->ref)) qt.array_deallocate(d, sizeof(WCHAR), 8);
        break;
    }
    case 6:
    {
        struct qt6_array *array = (struct qt6_array *)string;
        if (array->d && !InterlockedDecrement(array->d)) qt.array_deallocate(array->d, sizeof(WCHAR), 8);
        break;
    }
    }
    return ret;
}

static void *qt_find_menu_bar_in(void *object, int depth)
{
    void **children, *ret = NULL;
    UINT count, i;

    if (depth > MAX_DEPTH || !object) return NULL;
    count = qt_list_items(qt.object_children(object), &children);
    for (i = 0; i < count && !ret; i++)
    {
        if (qt.object_inherits(children[i], "QMenuBar")) ret = children[i];
        else if (qt.object_inherits(children[i], "QWidget")) ret = qt_find_menu_bar_in(children[i], depth + 1);
    }
    return ret;
}

static void *qt_find_menu_bar(HWND hwnd)
{
    if (!integration_enabled(L"QTMENU") || !load_qt()) return NULL;
    return qt_find_menu_bar_in(qt.widget_find((ULONG_PTR)hwnd), 0);
}

static void **qt_get_items(void *menu, UINT *count)
{
    qt_value list = {{ 0 }};
    void **ret, **items;
    UINT n, i;

    /* a program may fill a menu as it is about to show */
    if (qt.menu_about_to_show && !qt.object_inherits(menu, "QMenuBar")) qt.menu_about_to_show(menu);

    qt.widget_actions(menu, &list);
    n = qt_list_items(&list, &items);
    if ((ret = HeapAlloc(GetProcessHeap(), 0, max(n, 1) * sizeof(*ret))))
        for (i = 0; i < n; i++) ret[i] = items[i];
    qt_release_list(&list);
    *count = ret ? n : 0;
    return ret;
}

static WCHAR *qt_item_text(void *item)
{
    qt_value text = {{ 0 }}, shortcut = {{ 0 }}, accel_text = {{ 0 }};
    WCHAR *label, *accel = NULL, *ret;

    if (qt.action_is_separator(item)) return NULL;
    qt.action_text(item, &text);
    if (!(label = qt_take_string(&text))) return NULL;

    if (qt.action_shortcut && qt.key_sequence_to_string && qt.key_sequence_destroy)
    {
        qt.action_shortcut(item, &shortcut);
        qt.key_sequence_to_string(&shortcut, &accel_text, 1 /* QKeySequence::PortableText */);
        qt.key_sequence_destroy(&shortcut);
        accel = qt_take_string(&accel_text);
    }

    /* Qt marks mnemonics with '&', as Win32 does */
    if ((ret = HeapAlloc(GetProcessHeap(), 0, (lstrlenW(label) + (accel ? lstrlenW(accel) + 1 : 0) + 1) * sizeof(WCHAR))))
    {
        lstrcpyW(ret, label);
        if (accel && *accel)
        {
            lstrcatW(ret, L"\t");
            lstrcatW(ret, accel);
        }
    }
    HeapFree(GetProcessHeap(), 0, label);
    HeapFree(GetProcessHeap(), 0, accel);
    return ret;
}

static void *qt_item_submenu(void *item)
{
    return qt.action_menu(item);
}

static BOOL qt_item_visible(void *item)
{
    return qt.action_is_visible(item);
}

static BOOL qt_item_enabled(void *item)
{
    return qt.action_is_enabled(item);
}

static UINT qt_item_check(void *item)
{
    void *group;
    UINT ret;

    if (!qt.action_is_checkable || !qt.action_is_checked || !qt.action_is_checkable(item)) return 0;
    ret = qt.action_is_checked(item) ? MF_CHECKED : 0;
    if (qt.action_group && (group = qt.action_group(item)) &&
        (!qt.group_is_exclusive || qt.group_is_exclusive(group)))
        ret |= MFT_RADIOCHECK;
    return ret;
}

static void qt_keep_item(void *item)
{
}

static void qt_activate(void *item)
{
    qt.action_activate(item, 0 /* QAction::Trigger */);
}

/* Hidden for good: with no height, the window's layout gives it no room even if it is shown again. */
static void qt_hide_menu_bar(void *bar)
{
    if (qt.widget_set_fixed_height) qt.widget_set_fixed_height(bar, 0);
    qt.menu_bar_set_visible(bar, FALSE);
}

static const struct toolkit qt_toolkit =
{
    "Qt", qt_find_menu_bar, qt_get_items, gtk_free_items, qt_item_text, qt_item_submenu,
    qt_item_visible, qt_item_enabled, qt_item_check, qt_keep_item, qt_activate, qt_hide_menu_bar,
};

/***********************************************************************
 *              Chromium
 *
 * Electron's Menu API gives a window a menu bar that Chromium's views draw in the window, with
 * nothing exported to reach it by. A program is taken for Electron when its executable exports
 * Node-API (napi_module_register, for native modules), which Chromium alone does not: asking a
 * Chromium window for its accessibility tree turns on Chromium's accessibility support, which
 * costs a browser time on every page, and a browser has no such menu bar. It is read through its accessibility tree, as a screen reader
 * reads it (MSAA): a menu bar holding a menu button for each menu. A menu's items exist only while
 * the menu is open, in a popup window of its own, and Chromium opens it in its message loop after
 * the call that asks for it has returned. So a menu is read by opening it with its popup kept off
 * screen (see show_window in window.c) and reading its items: each menu when the window is
 * activated, so that the Mac menu bar has their items and key equivalents, and a menu again as the
 * Mac menu bar opens it, which then shows what was read last until the new reading is in. Keys and
 * mouse buttons that come while a menu is open off screen are held back and sent again once it has
 * closed, so they never reach it. An item is chosen the same way: its menus are opened off screen
 * and the item's default action is done.
 *
 * Chromium's menu bar is a strip at the top of the window's client area, and the accessibility
 * interface has no way to hide it. The window is told to leave the strip out of what it shows
 * (see get_visible_rect in win32u): the Mac window is that much shorter at the top. The window's
 * Win32 rect stays as it is, as the program saves and restores it.
 */

#define CR_ROLE_MENUBAR     2
#define CR_ROLE_MENUPOPUP   11
#define CR_ROLE_MENUITEM    12
#define CR_ROLE_SEPARATOR   21
#define CR_ROLE_BUTTONMENU  57
#define CR_STATE_UNAVAILABLE 0x00000001
#define CR_STATE_CHECKED     0x00000010
#define CR_STATE_INVISIBLE   0x00008000
#define CR_STATE_HASPOPUP    0x40000000

/* the longest wait for a menu to open, and to close */
#define CR_OPEN_TIMEOUT  1500
#define CR_CLOSE_TIMEOUT 1000
#define CR_STEP_INTERVAL 15
/* A menu button that opens nothing (as while the program starts, or just after its menu closed) is
   pressed again after a delay that doubles each time. */
#define CR_RETRY_DELAY   250
#define CR_MAX_TRIES     5
/* a menu button opens no window this long after the press: it ignored the press */
#define CR_NO_WINDOW_TIMEOUT 300
/* the wait after menus closed before a menu button is pressed again, which Chromium ignores sooner */
#define CR_SETTLE_DELAY  150
/* Chromium presses a button at the middle of its bounds, and a button the menu bar has not laid out yet
   (no size, as just after the window was made) takes no press: the press waits for the layout, looking
   again at these intervals for up to CR_LAYOUT_TIMEOUT. */
#define CR_LAYOUT_INTERVAL 50
#define CR_LAYOUT_TIMEOUT  10000

static const GUID cr_IID_IAccessible = {0x618736e0, 0x3c3d, 0x11cf, {0x81, 0x0c, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};
static const WCHAR cr_unseen_propW[] = {'_','_','w','i','n','e','_','m','a','c','_','u','n','s','e','e','n',0};
static const WCHAR cr_hidden_top_propW[] =
    {'_','_','w','i','n','e','_','h','i','d','d','e','n','_','c','l','i','e','n','t','_','t','o','p',0};

static struct
{
    BOOL tried, ok;
    HRESULT (WINAPI *AccessibleObjectFromWindow)(HWND, DWORD, REFIID, void **);
    HRESULT (WINAPI *AccessibleChildren)(IAccessible *, LONG, LONG, VARIANT *, LONG *);
    void (WINAPI *SysFreeString)(BSTR);
    HRESULT (WINAPI *VariantClear)(VARIANT *);
} cr;

/* A menu bar, a menu or an item as last read. The nodes live as long as the process: the bridge
   keeps them as its items, and a reading updates them in place. */
struct cr_node
{
    struct cr_node *parent;
    HWND hwnd;              /* the window, for the menu bar */
    WCHAR *name;            /* the accessible name, by which the item is found again */
    WCHAR *text;            /* label and accelerator text, as make_item_text makes them */
    DWORD state;
    BOOL separator;
    BOOL submenu;           /* a menu button of the menu bar, or an item with a submenu */
    BOOL seen;              /* the user opened it in the Mac menu bar in this menu loop */
    BOOL read;              /* its items have been read */
    struct cr_node **kids;
    UINT count, capacity;
};

enum cr_op_kind { CR_READ, CR_INVOKE };

struct cr_op
{
    struct cr_op *next;
    enum cr_op_kind kind;
    struct cr_node *node;   /* the menu to read, or the item to choose */
    UINT tries;             /* presses of the menu button that opened nothing */
    DWORD layout_deadline;  /* when it stops waiting for the menu button's layout, or 0 */
};

/* The operation that runs. It opens path[0] (a menu button) and each next menu of the path, then
   reads the last menu or chooses the last item. */
static struct
{
    struct cr_op *op;
    struct cr_node *path[MAX_DEPTH + 1];
    UINT depth;             /* nodes in path */
    UINT menus;             /* menus to open: depth for reading, depth - 1 for choosing */
    UINT opened;            /* menus open so far */
    UINT popup_seen;        /* popups created when the last menu was asked to open */
    HWND popups[16];        /* the top-level windows created on this thread while it runs */
    UINT popup_count;
    HHOOK hook;
    HHOOK key_hook, mouse_hook;
    INPUT held[64];         /* the input held back */
    UINT held_count;
    DWORD thread;
    DWORD deadline;
    DWORD no_window_deadline;
    BOOL closing, done;
    BOOL changed;           /* the menu read shows something new */
} cr_run;

static struct cr_op *cr_queue;
static BOOL cr_in_menu_loop;
static UINT_PTR cr_kick_timer;

static void toolkit_menu_changed(HWND hwnd, void *menu);

static BOOL load_cr(void)
{
    HMODULE oleacc, oleaut32;

    if (cr.tried) return cr.ok;
    cr.tried = TRUE;
    if (!(oleacc = LoadLibraryW(L"oleacc.dll")) || !(oleaut32 = LoadLibraryW(L"oleaut32.dll"))) return FALSE;
    cr.AccessibleObjectFromWindow = (void *)GetProcAddress(oleacc, "AccessibleObjectFromWindow");
    cr.AccessibleChildren = (void *)GetProcAddress(oleacc, "AccessibleChildren");
    cr.SysFreeString = (void *)GetProcAddress(oleaut32, "SysFreeString");
    cr.VariantClear = (void *)GetProcAddress(oleaut32, "VariantClear");
    cr.ok = cr.AccessibleObjectFromWindow && cr.AccessibleChildren && cr.SysFreeString && cr.VariantClear;
    return cr.ok;
}

static VARIANT cr_self(void)
{
    VARIANT v;
    V_VT(&v) = VT_I4;
    V_I4(&v) = CHILDID_SELF;
    return v;
}

static LONG cr_role(IAccessible *acc)
{
    VARIANT role;
    LONG ret = 0;

    V_VT(&role) = VT_EMPTY;
    if (SUCCEEDED(IAccessible_get_accRole(acc, cr_self(), &role)) && V_VT(&role) == VT_I4) ret = V_I4(&role);
    cr.VariantClear(&role);
    return ret;
}

static DWORD cr_state(IAccessible *acc)
{
    VARIANT state;
    DWORD ret = 0;

    V_VT(&state) = VT_EMPTY;
    if (SUCCEEDED(IAccessible_get_accState(acc, cr_self(), &state)) && V_VT(&state) == VT_I4) ret = V_I4(&state);
    cr.VariantClear(&state);
    return ret;
}

/* a HeapAlloc'ed copy of a BSTR property, freeing the BSTR; "" for none */
static WCHAR *cr_take_string(HRESULT hr, BSTR str)
{
    WCHAR *ret = HeapAlloc(GetProcessHeap(), 0, ((SUCCEEDED(hr) && str ? lstrlenW(str) : 0) + 1) * sizeof(WCHAR));

    if (ret) lstrcpyW(ret, SUCCEEDED(hr) && str ? str : L"");
    if (str) cr.SysFreeString(str);
    return ret;
}

static WCHAR *cr_name(IAccessible *acc)
{
    BSTR name = NULL;
    HRESULT hr = IAccessible_get_accName(acc, cr_self(), &name);
    return cr_take_string(hr, name);
}

/* the accessible children of an object that are objects themselves; release them with cr_release_children */
static IAccessible **cr_children(IAccessible *acc, LONG *count)
{
    IAccessible **ret;
    VARIANT *kids;
    LONG total = 0, got = 0, i;

    *count = 0;
    if (FAILED(IAccessible_get_accChildCount(acc, &total)) || total <= 0 || total > 1000) return NULL;
    if (!(kids = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, total * sizeof(*kids)))) return NULL;
    if (!(ret = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, total * sizeof(*ret))))
    {
        HeapFree(GetProcessHeap(), 0, kids);
        return NULL;
    }
    if (SUCCEEDED(cr.AccessibleChildren(acc, 0, total, kids, &got)))
    {
        for (i = 0; i < got; i++)
        {
            if (V_VT(&kids[i]) == VT_DISPATCH && V_DISPATCH(&kids[i]) &&
                SUCCEEDED(IDispatch_QueryInterface(V_DISPATCH(&kids[i]), &cr_IID_IAccessible, (void **)&ret[*count])))
                (*count)++;
            cr.VariantClear(&kids[i]);
        }
    }
    HeapFree(GetProcessHeap(), 0, kids);
    return ret;
}

static void cr_release_children(IAccessible **kids, LONG count)
{
    LONG i;
    for (i = 0; i < count; i++) IAccessible_Release(kids[i]);
    HeapFree(GetProcessHeap(), 0, kids);
}

/* The first object with the role, depth first, whose children include one with child_role (0 for any
   children). Release it. */
static IAccessible *cr_find_role(IAccessible *acc, LONG role, LONG child_role, int depth)
{
    IAccessible **kids, *ret = NULL;
    LONG count, i;

    if (!(kids = cr_children(acc, &count))) return NULL;
    if (cr_role(acc) == role)
    {
        for (i = 0; i < count && !ret; i++)
            if (!child_role || cr_role(kids[i]) == child_role) ret = acc;
        if (ret)
        {
            IAccessible_AddRef(ret);
            cr_release_children(kids, count);
            return ret;
        }
    }
    for (i = 0; i < count && !ret && depth < 12; i++) ret = cr_find_role(kids[i], role, child_role, depth + 1);
    cr_release_children(kids, count);
    return ret;
}

/* the child with the name, released by the caller */
static IAccessible *cr_find_child(IAccessible *parent, const WCHAR *name)
{
    IAccessible **kids, *ret = NULL;
    LONG count, i;

    if (!(kids = cr_children(parent, &count))) return NULL;
    for (i = 0; i < count && !ret; i++)
    {
        WCHAR *kid_name = cr_name(kids[i]);
        if (kid_name && !lstrcmpW(kid_name, name))
        {
            ret = kids[i];
            IAccessible_AddRef(ret);
        }
        HeapFree(GetProcessHeap(), 0, kid_name);
    }
    cr_release_children(kids, count);
    return ret;
}

static IAccessible *cr_window_object(HWND hwnd)
{
    IAccessible *acc;
    if (FAILED(cr.AccessibleObjectFromWindow(hwnd, OBJID_CLIENT, &cr_IID_IAccessible, (void **)&acc))) return NULL;
    return acc;
}

/* the window's menu bar (with menu buttons), released by the caller */
static IAccessible *cr_menu_bar_object(HWND hwnd)
{
    IAccessible *root, *bar;
    if (!(root = cr_window_object(hwnd))) return NULL;
    bar = cr_find_role(root, CR_ROLE_MENUBAR, CR_ROLE_BUTTONMENU, 0);
    IAccessible_Release(root);
    return bar;
}

/* Whether text is an accelerator: modifiers and a key joined by '+' ("Ctrl+Shift+R", "Ctrl++"), or
   a function key. */
static BOOL cr_is_accelerator(const WCHAR *text)
{
    static const WCHAR *modifiers[] = { L"ctrl", L"control", L"ctl", L"strg", L"shift", L"umschalt", L"umsch",
                                        L"maj", L"alt" };
    const WCHAR *p = text, *plus;
    UINT i, count = 0;

    if ((text[0] == 'F' || text[0] == 'f') && text[1] >= '1' && text[1] <= '9' &&
        (!text[2] || (text[2] >= '0' && text[2] <= '9' && !text[3])))
        return TRUE;
    while ((plus = wcschr(p, '+')) && plus[1])
    {
        BOOL known = FALSE;
        for (i = 0; i < ARRAY_SIZE(modifiers); i++)
            if ((size_t)(plus - p) == wcslen(modifiers[i]) && !_wcsnicmp(p, modifiers[i], plus - p)) known = TRUE;
        if (!known) return FALSE;
        count++;
        p = plus + 1;
    }
    return count && *p && !wcschr(p, ' ');
}

/* the accelerator text at the end of a menu item's accessible name, after a space; HeapFree it */
static WCHAR *cr_accelerator_suffix(const WCHAR *name)
{
    const WCHAR *space = wcsrchr(name, ' ');
    WCHAR *ret;

    if (!space || space == name || !cr_is_accelerator(space + 1)) return NULL;
    if ((ret = HeapAlloc(GetProcessHeap(), 0, (lstrlenW(space + 1) + 1) * sizeof(WCHAR)))) lstrcpyW(ret, space + 1);
    return ret;
}

static struct cr_node *cr_new_node(struct cr_node *parent, const WCHAR *name)
{
    struct cr_node *node = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*node));

    if (!node) return NULL;
    node->parent = parent;
    if ((node->name = HeapAlloc(GetProcessHeap(), 0, (lstrlenW(name) + 1) * sizeof(WCHAR))))
        lstrcpyW(node->name, name);
    return node;
}

/* Sets the children of a node from the objects in a menu bar or menu, keeping the nodes of items
   that are still there. Returns whether anything they show changed. */
static BOOL cr_update_kids(struct cr_node *node, IAccessible **kids, LONG count)
{
    struct cr_node **old = node->kids, **new;
    UINT old_count = node->count, i, j;
    BOOL changed = FALSE;
    LONG k;

    if (!(new = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, (count ? count : 1) * sizeof(*new)))) return FALSE;
    node->kids = new;
    node->count = 0;
    node->capacity = count;
    for (k = 0; k < count; k++)
    {
        LONG role = cr_role(kids[k]);
        struct cr_node *kid = NULL;
        WCHAR *name, *label, *accel = NULL, *text;
        BSTR shortcut = NULL;
        HRESULT hr;
        SIZE_T len;

        if (role != CR_ROLE_MENUITEM && role != CR_ROLE_SEPARATOR && role != CR_ROLE_BUTTONMENU) continue;
        name = cr_name(kids[k]);
        if (!name) continue;
        for (i = 0; i < old_count && !kid; i++)
        {
            if (old[i] && old[i]->name && !lstrcmpW(old[i]->name, name))
            {
                kid = old[i];
                old[i] = NULL;
                if (i != node->count) changed = TRUE;  /* moved */
            }
        }
        if (!kid) changed = TRUE;  /* new */
        if (!kid && !(kid = cr_new_node(node, name)))
        {
            HeapFree(GetProcessHeap(), 0, name);
            continue;
        }
        if (kid->state != cr_state(kids[k])) changed = TRUE;
        kid->separator = role == CR_ROLE_SEPARATOR;
        kid->state = cr_state(kids[k]);
        kid->submenu = role == CR_ROLE_BUTTONMENU || (kid->state & CR_STATE_HASPOPUP);

        /* the name is the label followed by the accelerator text, which is the keyboard shortcut
           when Chromium gives one */
        hr = IAccessible_get_accKeyboardShortcut(kids[k], cr_self(), &shortcut);
        accel = cr_take_string(hr, shortcut);
        if (accel && !*accel)
        {
            HeapFree(GetProcessHeap(), 0, accel);
            accel = cr_accelerator_suffix(name);
        }
        label = name;
        len = lstrlenW(name);
        if (accel && *accel && len > (SIZE_T)lstrlenW(accel) &&
            !lstrcmpW(name + len - lstrlenW(accel), accel) && name[len - lstrlenW(accel) - 1] == ' ')
        {
            if ((label = HeapAlloc(GetProcessHeap(), 0, (len + 1) * sizeof(WCHAR))))
            {
                lstrcpyW(label, name);
                label[len - lstrlenW(accel) - 1] = 0;
            }
            else label = name;
        }
        text = make_item_text(label, 0, kid->submenu ? NULL : accel);
        if (!text || !kid->text || lstrcmpW(text, kid->text)) changed = TRUE;
        HeapFree(GetProcessHeap(), 0, kid->text);
        kid->text = text;
        if (label != name) HeapFree(GetProcessHeap(), 0, label);
        HeapFree(GetProcessHeap(), 0, accel);
        HeapFree(GetProcessHeap(), 0, name);
        node->kids[node->count++] = kid;
    }
    /* items the menu has dropped stay allocated: the bridge may still hold them as commands */
    for (j = 0; j < old_count; j++)
    {
        if (!old[j]) continue;
        old[j]->parent = NULL;
        changed = TRUE;
    }
    HeapFree(GetProcessHeap(), 0, old);
    return changed;
}

static struct cr_node *cr_root(struct cr_node *node)
{
    while (node->parent) node = node->parent;
    return node;
}

/* the popup menu in the last window created since the last menu was asked to open, or NULL */
static IAccessible *cr_new_popup(void)
{
    IAccessible *root, *popup;
    HWND hwnd;

    if (cr_run.popup_count <= cr_run.popup_seen) return NULL;
    hwnd = cr_run.popups[cr_run.popup_count - 1];
    if (!IsWindow(hwnd) || !(root = cr_window_object(hwnd))) return NULL;
    popup = cr_find_role(root, CR_ROLE_MENUPOPUP, 0, 0);
    IAccessible_Release(root);
    return popup;
}

static LRESULT CALLBACK cr_cbt_hook(int code, WPARAM wparam, LPARAM lparam)
{
    if (code == HCBT_CREATEWND && !(((CBT_CREATEWNDW *)lparam)->lpcs->style & WS_CHILD))
    {
        HWND hwnd = (HWND)wparam;
        TRACE("popup %p stays off screen\n", hwnd);
        SetPropW(hwnd, cr_unseen_propW, (HANDLE)1);
        if (cr_run.popup_count < ARRAY_SIZE(cr_run.popups)) cr_run.popups[cr_run.popup_count++] = hwnd;
    }
    return CallNextHookEx(cr_run.hook, code, wparam, lparam);
}

static void hold_input(const INPUT *input)
{
    if (cr_run.held_count < ARRAY_SIZE(cr_run.held)) cr_run.held[cr_run.held_count++] = *input;
}

static LRESULT CALLBACK cr_key_hook(int code, WPARAM wparam, LPARAM lparam)
{
    INPUT input = { .type = INPUT_KEYBOARD };

    if (code != HC_ACTION) return CallNextHookEx(cr_run.key_hook, code, wparam, lparam);
    input.ki.wVk = wparam;
    input.ki.wScan = (lparam >> 16) & 0xff;
    if (lparam & 0x01000000) input.ki.dwFlags |= KEYEVENTF_EXTENDEDKEY;
    if (lparam & 0x80000000) input.ki.dwFlags |= KEYEVENTF_KEYUP;
    hold_input(&input);
    TRACE("holding key %Ix\n", wparam);
    return 1;
}

static LRESULT CALLBACK cr_mouse_hook(int code, WPARAM wparam, LPARAM lparam)
{
    const MOUSEHOOKSTRUCT *info = (const MOUSEHOOKSTRUCT *)lparam;
    INPUT input = { .type = INPUT_MOUSE };

    if (code != HC_ACTION) return CallNextHookEx(cr_run.mouse_hook, code, wparam, lparam);
    switch (wparam)
    {
    case WM_MOUSEMOVE: case WM_NCMOUSEMOVE: return 1;  /* the next move puts the pointer where it is */
    case WM_LBUTTONDOWN: case WM_NCLBUTTONDOWN: input.mi.dwFlags = MOUSEEVENTF_LEFTDOWN; break;
    case WM_LBUTTONUP: case WM_NCLBUTTONUP: input.mi.dwFlags = MOUSEEVENTF_LEFTUP; break;
    case WM_RBUTTONDOWN: case WM_NCRBUTTONDOWN: input.mi.dwFlags = MOUSEEVENTF_RIGHTDOWN; break;
    case WM_RBUTTONUP: case WM_NCRBUTTONUP: input.mi.dwFlags = MOUSEEVENTF_RIGHTUP; break;
    case WM_MBUTTONDOWN: case WM_NCMBUTTONDOWN: input.mi.dwFlags = MOUSEEVENTF_MIDDLEDOWN; break;
    case WM_MBUTTONUP: case WM_NCMBUTTONUP: input.mi.dwFlags = MOUSEEVENTF_MIDDLEUP; break;
    case WM_LBUTTONDBLCLK: case WM_NCLBUTTONDBLCLK: input.mi.dwFlags = MOUSEEVENTF_LEFTDOWN; break;
    case WM_RBUTTONDBLCLK: case WM_NCRBUTTONDBLCLK: input.mi.dwFlags = MOUSEEVENTF_RIGHTDOWN; break;
    case WM_MBUTTONDBLCLK: case WM_NCMBUTTONDBLCLK: input.mi.dwFlags = MOUSEEVENTF_MIDDLEDOWN; break;
    default: return 1;  /* the wheel: not worth sending again */
    }
    input.mi.dx = MulDiv(info->pt.x, 65535, GetSystemMetrics(SM_CXSCREEN) - 1);
    input.mi.dy = MulDiv(info->pt.y, 65535, GetSystemMetrics(SM_CYSCREEN) - 1);
    input.mi.dwFlags |= MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_MOVE;
    hold_input(&input);
    TRACE("holding mouse message %Ix\n", wparam);
    return 1;
}

static void cr_unhook(void)
{
    if (cr_run.hook) UnhookWindowsHookEx(cr_run.hook);
    if (cr_run.key_hook) UnhookWindowsHookEx(cr_run.key_hook);
    if (cr_run.mouse_hook) UnhookWindowsHookEx(cr_run.mouse_hook);
    cr_run.hook = cr_run.key_hook = cr_run.mouse_hook = NULL;
}

static void CALLBACK cr_step(HWND hwnd, UINT msg, UINT_PTR id, DWORD time);
static void cr_start_next(void);

/* whether the menu bar has laid out the button, which takes a press only then (see CR_LAYOUT_INTERVAL) */
static BOOL cr_laid_out(IAccessible *button)
{
    LONG x, y, cx = 0, cy = 0;

    if (cr_state(button) & CR_STATE_INVISIBLE) return FALSE;
    return SUCCEEDED(IAccessible_accLocation(button, &x, &y, &cx, &cy, cr_self())) && cx > 0 && cy > 0;
}

static void CALLBACK cr_kick_proc(HWND hwnd, UINT msg, UINT_PTR id, DWORD time)
{
    KillTimer(NULL, id);
    cr_kick_timer = 0;
    cr_start_next();
}

/* starts the next operation after a delay */
static void cr_kick(UINT delay)
{
    if (cr_kick_timer) KillTimer(NULL, cr_kick_timer);
    cr_kick_timer = SetTimer(NULL, 0, delay, cr_kick_proc);
}

static void cr_schedule(UINT delay)
{
    SetTimer(NULL, 0, delay, cr_step);
}

/* Starts the first operation in the queue; in a menu loop of the Mac menu bar, the first reading (a choice
   waits for the loop's end). */
static void cr_start_next(void)
{
    struct cr_op *op, **p = &cr_queue;
    struct cr_node *node;
    UINT i;

    if (cr_in_menu_loop) while (*p && (*p)->kind != CR_READ) p = &(*p)->next;
    if (cr_run.op || !(op = *p)) return;
    *p = op->next;
    memset(&cr_run, 0, sizeof(cr_run));
    cr_run.op = op;
    cr_run.thread = GetCurrentThreadId();

    /* the path from the menu button down; a node whose menu is gone is not looked for */
    for (node = op->node; node && node->parent; node = node->parent) cr_run.depth++;
    if (!node || !node->hwnd || cr_run.depth > ARRAY_SIZE(cr_run.path))
    {
        cr_run.depth = 0;
        cr_run.done = TRUE;
    }
    for (node = op->node, i = cr_run.depth; i; node = node->parent) cr_run.path[--i] = node;
    cr_run.menus = op->kind == CR_READ ? cr_run.depth : cr_run.depth - 1;
    if (!cr_run.menus) cr_run.done = TRUE;

    TRACE("%s %s, %u menus\n", op->kind == CR_READ ? "reading" : "choosing",
          op->node->name ? debugstr_w(op->node->name) : "?", cr_run.menus);
    if (!cr_run.done)
    {
        IAccessible *bar = cr_menu_bar_object(cr_root(op->node)->hwnd), *button = NULL;
        VARIANT self = cr_self();

        if (bar && (button = cr_find_child(bar, cr_run.path[0]->name)) && !cr_laid_out(button))
        {
            if (!op->layout_deadline) op->layout_deadline = GetTickCount() + CR_LAYOUT_TIMEOUT;
            IAccessible_Release(button);
            IAccessible_Release(bar);
            cr_run.op = NULL;
            if ((int)(GetTickCount() - op->layout_deadline) < 0)
            {
                TRACE("menu button %s is not laid out yet\n", debugstr_w(cr_run.path[0]->name));
                op->next = cr_queue;
                cr_queue = op;
                cr_kick(CR_LAYOUT_INTERVAL);
            }
            else
            {
                TRACE("menu button %s was never laid out\n", debugstr_w(cr_run.path[0]->name));
                HeapFree(GetProcessHeap(), 0, op);
                cr_kick(0);
            }
            return;
        }
        if (button)
        {
            cr_run.hook = SetWindowsHookExW(WH_CBT, cr_cbt_hook, NULL, cr_run.thread);
            cr_run.key_hook = SetWindowsHookExW(WH_KEYBOARD, cr_key_hook, NULL, cr_run.thread);
            cr_run.mouse_hook = SetWindowsHookExW(WH_MOUSE, cr_mouse_hook, NULL, cr_run.thread);
            cr_run.popup_seen = cr_run.popup_count;
            IAccessible_accDoDefaultAction(button, self);
            cr_run.deadline = GetTickCount() + CR_OPEN_TIMEOUT;
            cr_run.no_window_deadline = GetTickCount() + CR_NO_WINDOW_TIMEOUT;
        }
        else
        {
            TRACE("menu button %s not found\n", debugstr_w(cr_run.path[0]->name));
            cr_run.done = TRUE;
        }
        if (button) IAccessible_Release(button);
        if (bar) IAccessible_Release(bar);
    }
    cr_schedule(CR_STEP_INTERVAL);
}

/* Queues an operation: a choice ahead of the reads, a read that is wanted now (first) ahead of the other
   reads, any other at the end. */
static struct cr_op *cr_add_op(enum cr_op_kind kind, struct cr_node *node, BOOL first)
{
    struct cr_op *op = NULL, **p;

    for (p = &cr_queue; *p; p = &(*p)->next)
    {
        if ((*p)->kind != kind || (*p)->node != node) continue;
        if (kind == CR_READ && !first) return *p;
        op = *p;
        *p = op->next;
        break;
    }
    if (!op)
    {
        if (kind == CR_READ && cr_run.op && cr_run.op->kind == kind && cr_run.op->node == node && !cr_run.closing)
            return NULL;
        if (!(op = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*op)))) return NULL;
        op->kind = kind;
        op->node = node;
    }
    for (p = &cr_queue; *p; p = &(*p)->next)
    {
        if (kind == CR_INVOKE && (*p)->kind == CR_READ) break;
        if (kind == CR_READ && first && (*p)->kind == CR_READ) break;
    }
    op->next = *p;
    *p = op;
    return op;
}

/* Queues an operation, which starts from a timer once the message that asked for it has been handled: Chromium
   cancels a menu opened inside WM_ACTIVATE as the activation goes on (WM_SETFOCUS). */
static void cr_queue_op(enum cr_op_kind kind, struct cr_node *node)
{
    if (cr_add_op(kind, node, FALSE) && !cr_run.op && !cr_kick_timer) cr_kick(0);
}

/* reads the menu bar's menus ahead */
static void cr_read_all(struct cr_node *bar)
{
    UINT i;
    for (i = 0; i < bar->count; i++) cr_queue_op(CR_READ, bar->kids[i]);
}

static void cr_update_bar(HWND hwnd, struct cr_node *root, BOOL read_all);

static void cr_finish(void)
{
    struct cr_op *op = cr_run.op;
    BOOL read = op->kind == CR_READ && cr_run.done && cr_run.opened == cr_run.menus && cr_run.changed;
    BOOL retry = cr_run.menus && !cr_run.popup_count && ++op->tries < CR_MAX_TRIES;
    struct cr_node *root = cr_root(op->node);
    UINT i;

    cr_unhook();
    if (cr_run.held_count)
    {
        TRACE("sending %u held inputs\n", cr_run.held_count);
        SendInput(cr_run.held_count, cr_run.held, sizeof(INPUT));
    }
    /* a popup that would not close is shown after all */
    for (i = 0; i < cr_run.popup_count; i++)
        if (IsWindow(cr_run.popups[i])) RemovePropW(cr_run.popups[i], cr_unseen_propW);
    TRACE("%s %s: %s\n", op->kind == CR_READ ? "read" : "chose", debugstr_w(op->node->name),
          cr_run.done && cr_run.opened == cr_run.menus ? "done" : "failed");
    cr_run.op = NULL;
    if (read) toolkit_menu_changed(root->hwnd, op->node);
    if (retry)
    {
        op->next = cr_queue;
        cr_queue = op;
        cr_kick(CR_RETRY_DELAY << (op->tries - 1));
    }
    else
    {
        HeapFree(GetProcessHeap(), 0, op);
        cr_kick(cr_run.popup_count ? CR_SETTLE_DELAY : 0);
    }
    /* Chromium may know where its menu bar is, and what is in it, only once it has laid it out */
    if (root->hwnd) cr_update_bar(root->hwnd, root, FALSE);
}

/* Opens the next menu of the path, reads the last one or chooses the item, or closes the menus. */
static void CALLBACK cr_step(HWND hwnd, UINT msg, UINT_PTR id, DWORD time)
{
    IAccessible *popup, *item, **kids;
    VARIANT self = cr_self();
    LONG count;
    UINT i;

    KillTimer(NULL, id);
    if (!cr_run.op) return;

    if (!cr_run.done && !cr_run.closing)
    {
        if (!(popup = cr_new_popup()))
        {
            if ((int)(GetTickCount() - cr_run.deadline) > 0 ||
                (!cr_run.opened && !cr_run.popup_count && (int)(GetTickCount() - cr_run.no_window_deadline) > 0))
            {
                TRACE("menu %u did not open\n", cr_run.opened);
                cr_run.closing = TRUE;
                cr_run.deadline = GetTickCount() + CR_CLOSE_TIMEOUT;
            }
            cr_schedule(CR_STEP_INTERVAL);
            return;
        }
        cr_run.opened++;
        if (cr_run.opened < cr_run.menus || cr_run.op->kind == CR_INVOKE)
        {
            struct cr_node *next = cr_run.path[cr_run.opened];

            if ((item = cr_find_child(popup, next->name)) && !(cr_state(item) & CR_STATE_UNAVAILABLE))
            {
                cr_run.popup_seen = cr_run.popup_count;
                cr_run.deadline = GetTickCount() + CR_OPEN_TIMEOUT;
                if (cr_run.opened == cr_run.menus)
                {
                    /* the item: what it opens or does is the program's, and is shown */
                    UnhookWindowsHookEx(cr_run.hook);
                    cr_run.hook = NULL;
                    TRACE("choosing %s\n", debugstr_w(next->name));
                    IAccessible_accDoDefaultAction(item, self);
                    cr_run.done = TRUE;
                }
                else IAccessible_accDoDefaultAction(item, self);
            }
            else
            {
                TRACE("item %s not found or disabled\n", debugstr_w(next->name));
                cr_run.closing = TRUE;
                cr_run.deadline = GetTickCount() + CR_CLOSE_TIMEOUT;
            }
            if (item) IAccessible_Release(item);
        }
        else
        {
            kids = cr_children(popup, &count);
            cr_run.changed = cr_update_kids(cr_run.op->node, kids, count);
            cr_run.op->node->read = TRUE;
            if (kids) cr_release_children(kids, count);
            cr_run.done = TRUE;
        }
        IAccessible_Release(popup);
        if (cr_run.done)
        {
            cr_run.closing = TRUE;
            cr_run.deadline = GetTickCount() + CR_CLOSE_TIMEOUT;
        }
        cr_schedule(CR_STEP_INTERVAL);
        return;
    }

    /* closing: Escape closes the innermost open menu */
    for (i = cr_run.popup_count; i; i--)
    {
        HWND popup_hwnd = cr_run.popups[i - 1];
        if (!IsWindow(popup_hwnd) || !IsWindowVisible(popup_hwnd)) continue;
        if ((int)(GetTickCount() - cr_run.deadline) > 0) break;
        PostMessageW(popup_hwnd, WM_KEYDOWN, VK_ESCAPE, 0x00010001);
        PostMessageW(popup_hwnd, WM_KEYUP, VK_ESCAPE, 0xc0010001);
        cr_schedule(CR_STEP_INTERVAL * 2);
        return;
    }
    cr_finish();
}

static void *cr_find_menu_bar(HWND hwnd)
{
    static const WCHAR chromium_classW[] = L"Chrome_WidgetWin_";
    static int electron = -1;
    struct cr_node *root;
    IAccessible *bar, **kids;
    WCHAR class[64];
    LONG count;

    if (electron < 0)
        electron = GetProcAddress(GetModuleHandleW(NULL), "napi_module_register") && integration_enabled(L"ELECTRONMENU");
    if (!electron || !GetClassNameW(hwnd, class, ARRAY_SIZE(class)) ||
        wcsncmp(class, chromium_classW, ARRAY_SIZE(chromium_classW) - 1))
        return NULL;
    if (!load_cr() || !(bar = cr_menu_bar_object(hwnd))) return NULL;
    if ((root = cr_new_node(NULL, L"")))
    {
        root->hwnd = hwnd;
        if ((kids = cr_children(bar, &count)))
        {
            cr_update_kids(root, kids, count);
            cr_release_children(kids, count);
        }
    }
    IAccessible_Release(bar);
    if (root) cr_read_all(root);
    return root;
}

static void **cr_get_items(void *menu, UINT *count)
{
    struct cr_node *node = menu;
    void **items = HeapAlloc(GetProcessHeap(), 0, (node->count ? node->count : 1) * sizeof(*items));

    *count = 0;
    if (!items) return NULL;
    memcpy(items, node->kids, node->count * sizeof(*items));
    *count = node->count;
    return items;
}

static WCHAR *cr_item_text(void *item)
{
    struct cr_node *node = item;
    WCHAR *ret;

    if (node->separator || !node->text) return NULL;
    if ((ret = HeapAlloc(GetProcessHeap(), 0, (lstrlenW(node->text) + 1) * sizeof(WCHAR)))) lstrcpyW(ret, node->text);
    return ret;
}

static void *cr_item_submenu(void *item)
{
    struct cr_node *node = item;
    return node->submenu ? node : NULL;
}

static BOOL cr_item_visible(void *item)
{
    return !(((struct cr_node *)item)->state & CR_STATE_INVISIBLE);
}

static BOOL cr_item_enabled(void *item)
{
    return !(((struct cr_node *)item)->state & CR_STATE_UNAVAILABLE);
}

static UINT cr_item_check(void *item)
{
    return ((struct cr_node *)item)->state & CR_STATE_CHECKED ? MF_CHECKED : 0;
}

static void cr_keep_item(void *item)
{
}

static void cr_activate(void *item)
{
    cr_queue_op(CR_INVOKE, item);
}

/* leaves the strip of the menu bar object (NULL: none) out of what the window shows */
static void cr_hide_strip(HWND hwnd, IAccessible *bar_object)
{
    LONG x, y, cx, cy;
    UINT height = 0, old;
    POINT pt;

    if (bar_object && SUCCEEDED(IAccessible_accLocation(bar_object, &x, &y, &cx, &cy, cr_self())) && cy > 0)
    {
        pt.x = x;
        pt.y = y + cy;
        if (ScreenToClient(hwnd, &pt) && pt.y > 0) height = pt.y;
    }
    old = HandleToUlong(GetPropW(hwnd, cr_hidden_top_propW));
    if (height == old) return;

    TRACE("win %p: hiding %u pixels of the client area\n", hwnd, height);
    if (height) SetPropW(hwnd, cr_hidden_top_propW, ULongToHandle(height));
    else RemovePropW(hwnd, cr_hidden_top_propW);
    SetWindowPos(hwnd, 0, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
}

static void cr_hide_menu_bar(void *bar)
{
    HWND hwnd = ((struct cr_node *)bar)->hwnd;
    IAccessible *bar_object = cr_menu_bar_object(hwnd);

    cr_hide_strip(hwnd, bar_object);
    if (bar_object) IAccessible_Release(bar_object);
}

/* The Mac menu bar opens the menu (not a key equivalent, which also initializes its menu, outside a menu
   loop): it shows what was read last, and the menu is read again ahead of the other reads; what the reading
   finds is shown in the open menu (toolkit_menu_changed). The reading starts once the window's thread is back
   in its message loop, after the Mac menu bar has its reply, or once a wait before the next press ends. */
static void cr_popup_opened(HWND hwnd, void *menu)
{
    struct cr_node *node = menu;

    if (!cr_in_menu_loop) return;
    node->seen = TRUE;
    if (cr_add_op(CR_READ, node, TRUE) && !cr_run.op && !cr_kick_timer) cr_kick(0);
}

static void cr_mark_seen_read(struct cr_node *node)
{
    UINT i;
    if (node->seen)
    {
        node->seen = FALSE;
        cr_add_op(CR_READ, node, FALSE);
    }
    for (i = 0; i < node->count; i++) cr_mark_seen_read(node->kids[i]);
}

/* The menus the user looked at are read again once the menu loop has ended, as the command chosen may change
   them. They start from a timer: a command chosen in the menu, already posted, is queued ahead of them. */
static void cr_menu_loop(HWND hwnd, void *bar, BOOL entering)
{
    cr_in_menu_loop = entering;
    if (!entering)
    {
        cr_mark_seen_read(bar);
        if (!cr_run.op && !cr_kick_timer) cr_kick(0);
    }
}

/* Reads the window's menu buttons again and hides the menu bar's strip; reads all the menus, or
   only those never read. */
static void cr_update_bar(HWND hwnd, struct cr_node *root, BOOL read_all)
{
    IAccessible *bar_object, **kids;
    BOOL changed = FALSE;
    LONG count = 0;
    UINT i;

    bar_object = cr_menu_bar_object(hwnd);
    cr_hide_strip(hwnd, bar_object);
    if (!bar_object) return;
    if ((kids = cr_children(bar_object, &count)))
    {
        changed = cr_update_kids(root, kids, count);
        cr_release_children(kids, count);
    }
    IAccessible_Release(bar_object);
    if (changed)
    {
        TRACE("win %p: menu buttons changed\n", hwnd);
        toolkit_menu_changed(hwnd, root);
    }
    for (i = 0; i < root->count; i++)
        if (read_all || !root->kids[i]->read) cr_queue_op(CR_READ, root->kids[i]);
}

/* the window is active: its menu buttons are read again, and its menus */
static void cr_refresh(HWND hwnd, void *bar)
{
    cr_update_bar(hwnd, bar, TRUE);
}

static const struct toolkit chromium_toolkit =
{
    "Electron", cr_find_menu_bar, cr_get_items, gtk_free_items, cr_item_text, cr_item_submenu,
    cr_item_visible, cr_item_enabled, cr_item_check, cr_keep_item, cr_activate, cr_hide_menu_bar,
    cr_popup_opened, cr_menu_loop, cr_refresh,
};


/***********************************************************************
 *              building the Win32 menus
 */

static const struct toolkit *toolkits[] = { &gtk_toolkit, &qt_toolkit, &chromium_toolkit };

static struct bridged_window *find_bridged_window(HWND hwnd)
{
    struct bridged_window *win;
    for (win = bridged_windows; win; win = win->next) if (win->hwnd == hwnd) return win;
    return NULL;
}

static UINT command_id_for_item(struct bridged_window *win, void *item)
{
    UINT i;
    void **items;

    for (i = 0; i < win->item_count; i++) if (win->items[i] == item) return FIRST_COMMAND_ID + i;
    if (!(items = grow(win->items, &win->item_capacity, win->item_count, sizeof(*items)))) return 0;
    win->items = items;
    win->toolkit->keep_item(item);
    win->items[win->item_count] = item;
    return FIRST_COMMAND_ID + win->item_count++;
}

static void remember_popup(struct bridged_window *win, HMENU hmenu, void *menu)
{
    struct popup *popups;
    UINT i, j;

    for (i = 0; i < win->popup_count; i++)
    {
        if (win->popups[i].hmenu == hmenu)
        {
            win->popups[i].menu = menu;
            return;
        }
    }
    /* menus destroyed with the items that held them */
    for (i = j = 0; i < win->popup_count; i++)
        if (IsMenu(win->popups[i].hmenu)) win->popups[j++] = win->popups[i];
    win->popup_count = j;
    if (!(popups = grow(win->popups, &win->popup_capacity, win->popup_count, sizeof(*popups)))) return;
    win->popups = popups;
    win->popups[win->popup_count].hmenu = hmenu;
    win->popups[win->popup_count++].menu = menu;
}

static void *menu_for_popup(struct bridged_window *win, HMENU hmenu)
{
    UINT i;
    for (i = 0; i < win->popup_count; i++) if (win->popups[i].hmenu == hmenu) return win->popups[i].menu;
    return NULL;
}

/* Fills a Win32 menu from the toolkit's menu, with no separator first, last or doubled. The items it has are
   updated in place where they are of the same kind (a command, or an item with a submenu, which keeps its
   handle), so that a menu shown in the Mac menu bar keeps its handles while only its contents change. */
static void fill_menu(struct bridged_window *win, HMENU hmenu, void *menu, int depth)
{
    const struct toolkit *tk = win->toolkit;
    BOOL separator = FALSE;
    void **items;
    UINT count = 0, i, n, pos = 0;

    items = tk->get_items(menu, &count);
    for (i = 0; i < count; i++)
    {
        MENUITEMINFOW info = { sizeof(info) }, old = { sizeof(old) };
        void *item = items[i], *submenu;
        BOOL have_old;
        WCHAR *text;
        UINT check;

        if (!tk->item_visible(item)) continue;
        if (!(text = tk->item_text(item)))
        {
            if (pos) separator = TRUE;
            continue;
        }
        if (separator)
        {
            old.fMask = MIIM_FTYPE;
            if (!GetMenuItemInfoW(hmenu, pos, TRUE, &old) || !(old.fType & MFT_SEPARATOR))
                InsertMenuW(hmenu, pos, MF_BYPOSITION | MF_SEPARATOR, 0, NULL);
            pos++;
            separator = FALSE;
        }

        info.fMask = MIIM_STRING | MIIM_STATE | MIIM_FTYPE | MIIM_ID | MIIM_SUBMENU;
        info.fType = MFT_STRING;
        info.dwTypeData = text;
        info.fState = tk->item_enabled(item) ? MFS_ENABLED : MFS_GRAYED;
        check = tk->item_check(item);
        if (check & MF_CHECKED) info.fState |= MFS_CHECKED;
        if (check & MFT_RADIOCHECK) info.fType |= MFT_RADIOCHECK;
        submenu = depth < MAX_DEPTH ? tk->item_submenu(item) : NULL;

        /* a separator no longer wanted here goes; an item of the other kind is made again */
        for (;;)
        {
            old.fMask = MIIM_FTYPE | MIIM_SUBMENU;
            if (!(have_old = GetMenuItemInfoW(hmenu, pos, TRUE, &old))) break;
            if (!(old.fType & MFT_SEPARATOR) && !old.hSubMenu == !submenu) break;
            DeleteMenu(hmenu, pos, MF_BYPOSITION);
        }

        if (submenu)
        {
            HMENU popup = have_old ? old.hSubMenu : CreatePopupMenu();
            fill_menu(win, popup, submenu, depth + 1);
            remember_popup(win, popup, submenu);
            info.hSubMenu = popup;
        }
        else info.wID = command_id_for_item(win, item);

        if (have_old) SetMenuItemInfoW(hmenu, pos, TRUE, &info);
        else InsertMenuItemW(hmenu, pos, TRUE, &info);
        pos++;
        HeapFree(GetProcessHeap(), 0, text);
    }

    while ((n = GetMenuItemCount(hmenu)) != (UINT)-1 && n > pos) DeleteMenu(hmenu, n - 1, MF_BYPOSITION);
    if (items) tk->free_items(items, count);
}

static LRESULT WINAPI bridged_window_proc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam)
{
    struct bridged_window *win;
    WNDPROC old_proc;
    void *menu, *item;

    EnterCriticalSection(&bridge_cs);
    if (!(win = find_bridged_window(hwnd)))
    {
        LeaveCriticalSection(&bridge_cs);
        return DefWindowProcW(hwnd, msg, wparam, lparam);
    }
    old_proc = win->old_proc;

    switch (msg)
    {
    case WM_INITMENUPOPUP:
        if ((menu = menu_for_popup(win, (HMENU)wparam)))
        {
            fill_menu(win, (HMENU)wparam, menu, 0);
            if (win->toolkit->popup_opened) win->toolkit->popup_opened(hwnd, menu);
            LeaveCriticalSection(&bridge_cs);
            return 0;
        }
        break;
    case WM_ENTERMENULOOP:
    case WM_EXITMENULOOP:
        if (win->toolkit->menu_loop) win->toolkit->menu_loop(hwnd, win->bar, msg == WM_ENTERMENULOOP);
        break;
    case WM_ACTIVATE:
        if (LOWORD(wparam) != WA_INACTIVE && win->toolkit->refresh) win->toolkit->refresh(hwnd, win->bar);
        break;
    case WM_COMMAND:
        if (!lparam && LOWORD(wparam) >= FIRST_COMMAND_ID &&
            LOWORD(wparam) - FIRST_COMMAND_ID < win->item_count)
        {
            item = win->items[LOWORD(wparam) - FIRST_COMMAND_ID];
            TRACE("win %p command %u item %p\n", hwnd, LOWORD(wparam), item);
            win->toolkit->activate(item);
            LeaveCriticalSection(&bridge_cs);
            return 0;
        }
        break;
    case WM_NCDESTROY:
    {
        struct bridged_window **p;
        for (p = &bridged_windows; *p; p = &(*p)->next)
        {
            if (*p == win)
            {
                *p = win->next;
                break;
            }
        }
        SetWindowLongPtrW(hwnd, GWLP_WNDPROC, (LONG_PTR)old_proc);
        HeapFree(GetProcessHeap(), 0, win->items);
        HeapFree(GetProcessHeap(), 0, win->popups);
        HeapFree(GetProcessHeap(), 0, win);
        break;
    }
    }

    LeaveCriticalSection(&bridge_cs);
    return CallWindowProcW(old_proc, hwnd, msg, wparam, lparam);
}

/* The toolkit's menu has changed: the Win32 menu made from it is filled again, and the Mac menu
   bar shows it even while the menu is open. */
static void toolkit_menu_changed(HWND hwnd, void *menu)
{
    struct bridged_window *win;
    UINT i;

    EnterCriticalSection(&bridge_cs);
    if ((win = find_bridged_window(hwnd)) && menu == win->bar)
    {
        fill_menu(win, GetMenu(hwnd), menu, 0);
        DrawMenuBar(hwnd);
    }
    else if (win)
    {
        BOOL found = FALSE;

        for (i = 0; i < win->popup_count; i++)
        {
            if (win->popups[i].menu != menu || !IsMenu(win->popups[i].hmenu)) continue;
            fill_menu(win, win->popups[i].hmenu, menu, 0);
            found = TRUE;
        }
        if (found) DrawMenuBar(hwnd);
    }
    LeaveCriticalSection(&bridge_cs);
}

static void bridge_window(HWND hwnd)
{
    const struct toolkit *tk = NULL;
    struct bridged_window *win;
    void *bar = NULL, **items;
    HMENU hbar;
    UINT i, count;

    if (GetMenu(hwnd) || find_bridged_window(hwnd)) return;

    for (i = 0; i < ARRAY_SIZE(toolkits) && !bar; i++)
        if ((bar = toolkits[i]->find_menu_bar(hwnd))) tk = toolkits[i];
    if (!bar) return;

    if (!(items = tk->get_items(bar, &count))) return;
    tk->free_items(items, count);
    if (!count) return;

    if (!(win = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*win)))) return;
    win->hwnd = hwnd;
    win->toolkit = tk;
    win->bar = bar;

    hbar = CreateMenu();
    fill_menu(win, hbar, bar, 0);
    if (!GetMenuItemCount(hbar))
    {
        DestroyMenu(hbar);
        HeapFree(GetProcessHeap(), 0, win->items);
        HeapFree(GetProcessHeap(), 0, win->popups);
        HeapFree(GetProcessHeap(), 0, win);
        return;
    }

    TRACE("win %p: %s menu bar %p, %u items\n", hwnd, tk->name, bar, GetMenuItemCount(hbar));
    win->old_proc = (WNDPROC)SetWindowLongPtrW(hwnd, GWLP_WNDPROC, (LONG_PTR)bridged_window_proc);
    win->next = bridged_windows;
    bridged_windows = win;

    tk->hide_menu_bar(bar);
    SetMenu(hwnd, hbar);
}


/***********************************************************************
 *              macdrv_toolkit_menu
 *
 * Callback for macdrv_toolkit_menu_check (menu.c).
 */
NTSTATUS WINAPI macdrv_toolkit_menu(void *arg, ULONG size)
{
    struct toolkit_menu_params *params = arg;
    HWND hwnd = UlongToHandle(params->hwnd);

    EnterCriticalSection(&bridge_cs);
    bridge_window(hwnd);
    LeaveCriticalSection(&bridge_cs);
    return STATUS_SUCCESS;
}
