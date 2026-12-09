/*
 * winemac.drv entry points
 *
 * Copyright 2022 Jacek Caban for CodeWeavers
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
#include <stdio.h>
#include <wchar.h>
#include "ntstatus.h"
#include "windef.h"
#include "winbase.h"
#include "winreg.h"
#include "winuser.h"
#include "ntgdi.h"
#include "macdrv_res.h"
#include "shellapi.h"
#include "shlwapi.h"
#include "unixlib.h"
#include "wine/debug.h"
#include "wine/wineskin_file_panel.h" /* WINESKIN */
#include "wine/wineskin_web_view.h" /* WINESKIN */

extern NTSTATUS WINAPI macdrv_toolkit_menu(void *arg, ULONG size); /* WINESKIN: toolkit_menu.c */

WINE_DEFAULT_DEBUG_CHANNEL(macdrv);


static HMODULE macdrv_module = 0;

struct quit_info {
    HWND               *wins;
    UINT                capacity;
    UINT                count;
    UINT                done;
    DWORD               flags;
    BOOL                result;
    BOOL                replied;
};


static BOOL CALLBACK get_process_windows(HWND hwnd, LPARAM lp)
{
    struct quit_info *qi = (struct quit_info*)lp;
    DWORD pid;

    NtUserGetWindowThread(hwnd, &pid);
    if (pid == GetCurrentProcessId())
    {
        if (qi->count >= qi->capacity)
        {
            UINT new_cap = qi->capacity * 2;
            HWND *new_wins = HeapReAlloc(GetProcessHeap(), 0, qi->wins, new_cap * sizeof(*qi->wins));
            if (!new_wins) return FALSE;
            qi->wins = new_wins;
            qi->capacity = new_cap;
        }

        qi->wins[qi->count++] = hwnd;
    }

    return TRUE;
}

#pragma pack(push,1)

typedef struct
{
    BYTE bWidth;
    BYTE bHeight;
    BYTE bColorCount;
    BYTE bReserved;
    WORD wPlanes;
    WORD wBitCount;
    DWORD dwBytesInRes;
    WORD nID;
} GRPICONDIRENTRY;

typedef struct
{
    WORD idReserved;
    WORD idType;
    WORD idCount;
    GRPICONDIRENTRY idEntries[1];
} GRPICONDIR;

#pragma pack(pop)

static void quit_reply(int reply)
{
    struct quit_result_params params = { .result = reply };
    MACDRV_CALL(quit_result, &params);
}


static void CALLBACK quit_callback(HWND hwnd, UINT msg, ULONG_PTR data, LRESULT result)
{
    struct quit_info *qi = (struct quit_info*)data;

    qi->done++;

    if (msg == WM_QUERYENDSESSION)
    {
        TRACE("got WM_QUERYENDSESSION result %Id from win %p (%u of %u done)\n", result,
              hwnd, qi->done, qi->count);

        if (!result && !IsWindow(hwnd))
        {
            TRACE("win %p no longer exists; ignoring apparent refusal\n", hwnd);
            result = TRUE;
        }

        if (!result && qi->result)
        {
            qi->result = FALSE;

            /* On the first FALSE from WM_QUERYENDSESSION, we already know the
               ultimate reply.  Might as well tell Cocoa now. */
            if (!qi->replied)
            {
                qi->replied = TRUE;
                TRACE("giving quit reply %d\n", qi->result);
                quit_reply(qi->result);
            }
        }

        if (qi->done >= qi->count)
        {
            UINT i;

            qi->done = 0;
            for (i = 0; i < qi->count; i++)
            {
                TRACE("sending WM_ENDSESSION to win %p result %d flags 0x%08lx\n", qi->wins[i],
                      qi->result, qi->flags);
                if (!SendMessageCallbackW(qi->wins[i], WM_ENDSESSION, qi->result, qi->flags,
                                          quit_callback, (ULONG_PTR)qi))
                {
                    DWORD error = RtlGetLastWin32Error();
                    BOOL invalid = (error == ERROR_INVALID_WINDOW_HANDLE);
                    if (invalid)
                        TRACE("failed to send WM_ENDSESSION to win %p because it's invalid; assuming success\n",
                            qi->wins[i]);
                    else
                        WARN("failed to send WM_ENDSESSION to win %p; error 0x%08lx; assuming refusal\n",
                            qi->wins[i], error);
                    quit_callback(qi->wins[i], WM_ENDSESSION, (ULONG_PTR)qi, invalid);
                }
            }
        }
    }
    else /* WM_ENDSESSION */
    {
        TRACE("finished WM_ENDSESSION for win %p (%u of %u done)\n", hwnd, qi->done, qi->count);

        if (qi->done >= qi->count)
        {
            if (!qi->replied)
            {
                TRACE("giving quit reply %d\n", qi->result);
                quit_reply(qi->result);
            }

            TRACE("%sterminating process\n", qi->result ? "" : "not ");
            if (qi->result)
                TerminateProcess(GetCurrentProcess(), 0);

            HeapFree(GetProcessHeap(), 0, qi->wins);
            HeapFree(GetProcessHeap(), 0, qi);
        }
    }
}


/***********************************************************************
 *              macdrv_app_quit_request
 */
NTSTATUS WINAPI macdrv_app_quit_request(void *arg, ULONG size)
{
    struct app_quit_request_params *params = arg;
    struct quit_info *qi;
    UINT i;

    qi = HeapAlloc(GetProcessHeap(), 0, sizeof(*qi));
    if (!qi)
        goto fail;

    qi->capacity = 32;
    qi->wins = HeapAlloc(GetProcessHeap(), 0, qi->capacity * sizeof(*qi->wins));
    qi->count = qi->done = 0;

    if (!qi->wins || !EnumWindows(get_process_windows, (LPARAM)qi))
        goto fail;

    qi->flags = params->flags;
    qi->result = TRUE;
    qi->replied = FALSE;

    for (i = 0; i < qi->count; i++)
    {
        TRACE("sending WM_QUERYENDSESSION to win %p\n", qi->wins[i]);
        if (!SendMessageCallbackW(qi->wins[i], WM_QUERYENDSESSION, 0, qi->flags,
                                  quit_callback, (ULONG_PTR)qi))
        {
            DWORD error = RtlGetLastWin32Error();
            BOOL invalid = (error == ERROR_INVALID_WINDOW_HANDLE);
            if (invalid)
                TRACE("failed to send WM_QUERYENDSESSION to win %p because it's invalid; assuming success\n",
                     qi->wins[i]);
            else
                WARN("failed to send WM_QUERYENDSESSION to win %p; error 0x%08lx; assuming refusal\n",
                     qi->wins[i], error);
            quit_callback(qi->wins[i], WM_QUERYENDSESSION, (ULONG_PTR)qi, invalid);
        }
    }

    /* quit_callback() will clean up qi */
    return STATUS_SUCCESS;

fail:
    WARN("failed to allocate window list\n");
    if (qi)
    {
        HeapFree(GetProcessHeap(), 0, qi->wins);
        HeapFree(GetProcessHeap(), 0, qi);
    }
    quit_reply(FALSE);
    return STATUS_SUCCESS;
}

/***********************************************************************
 *              get_first_resource
 *
 * Helper for create_app_icon_images().  Enum proc for EnumResourceNamesW()
 * which just gets the handle for the first resource and stops further
 * enumeration.
 */
/***********************************************************************
 *              macdrv_appearance
 *
 * WINESKIN: makes the Mac's appearance (System Preferences > General) the session's: the active
 * visual style takes its colour variant named after the appearance ("Blue" or "Graphite") when it
 * has one, which also gives the session that variant's system colours, and COLOR_HIGHLIGHT and
 * COLOR_HIGHLIGHTTEXT are the Mac's selected text colours. SetSysColors() tells every window.
 */
static NTSTATUS WINAPI macdrv_appearance(void *arg, ULONG size)
{
    static const WCHAR * const color_names[] =
    {
        L"Scrollbar", L"Background", L"ActiveTitle", L"InactiveTitle", L"Menu", L"Window",
        L"WindowFrame", L"MenuText", L"WindowText", L"TitleText", L"ActiveBorder", L"InactiveBorder",
        L"AppWorkSpace", L"Hilight", L"HilightText", L"ButtonFace", L"ButtonShadow", L"GrayText",
        L"ButtonText", L"InactiveTitleText", L"ButtonHilight", L"ButtonDkShadow", L"ButtonLight",
        L"InfoText", L"InfoWindow", L"ButtonAlternateFace", L"HotTrackingColor",
        L"GradientActiveTitle", L"GradientInactiveTitle", L"MenuHilight", L"MenuBar",
    };
    const struct appearance_params *params = arg;
    const WCHAR *variant = params->graphite ? L"Graphite" : L"Blue";
    BOOL (WINAPI *pIsThemeActive)(void);
    HRESULT (WINAPI *pGetCurrentThemeName)(WCHAR *, int, WCHAR *, int, WCHAR *, int);
    HRESULT (WINAPI *pOpenThemeFile)(const WCHAR *, const WCHAR *, const WCHAR *, HANDLE *, DWORD);
    HRESULT (WINAPI *pApplyTheme)(HANDLE, char *, HWND);
    HRESULT (WINAPI *pCloseThemeFile)(HANDLE);
    WCHAR file[MAX_PATH], color[MAX_PATH], size_name[MAX_PATH];
    INT indices[ARRAY_SIZE(color_names)];
    COLORREF values[ARRAY_SIZE(color_names)];
    BOOL themed = FALSE;
    HMODULE uxtheme;
    int i;

    if ((uxtheme = LoadLibraryW(L"uxtheme.dll")))
    {
        pIsThemeActive = (void *)GetProcAddress(uxtheme, "IsThemeActive");
        pGetCurrentThemeName = (void *)GetProcAddress(uxtheme, "GetCurrentThemeName");
        pOpenThemeFile = (void *)GetProcAddress(uxtheme, MAKEINTRESOURCEA(2));
        pCloseThemeFile = (void *)GetProcAddress(uxtheme, MAKEINTRESOURCEA(3));
        pApplyTheme = (void *)GetProcAddress(uxtheme, MAKEINTRESOURCEA(4));
        if (pIsThemeActive && pGetCurrentThemeName && pOpenThemeFile && pCloseThemeFile && pApplyTheme &&
            pIsThemeActive() &&
            SUCCEEDED(pGetCurrentThemeName(file, MAX_PATH, color, MAX_PATH, size_name, MAX_PATH)) &&
            wcsicmp(color, variant))
        {
            HANDLE theme_file;

            /* fails when the style has no such variant */
            if (SUCCEEDED(pOpenThemeFile(file, variant, size_name, &theme_file, 0)))
            {
                TRACE("visual style %s colour %s -> %s\n", debugstr_w(file), debugstr_w(color), debugstr_w(variant));
                themed = SUCCEEDED(pApplyTheme(theme_file, (char *)"", NULL));
                pCloseThemeFile(theme_file);
            }
        }
    }

    for (i = 0; i < ARRAY_SIZE(color_names); i++)
    {
        indices[i] = i;
        values[i] = GetSysColor(i);
    }
    /* the new variant's colours are in the registry; this process has the old ones */
    if (themed)
    {
        HKEY key;

        if (!RegOpenKeyExW(HKEY_CURRENT_USER, L"Control Panel\\Colors", 0, KEY_READ, &key))
        {
            for (i = 0; i < ARRAY_SIZE(color_names); i++)
            {
                WCHAR buf[32];
                DWORD len = sizeof(buf) - sizeof(WCHAR), type, r, g, b;

                if (RegQueryValueExW(key, color_names[i], NULL, &type, (BYTE *)buf, &len) || type != REG_SZ)
                    continue;
                buf[len / sizeof(WCHAR)] = 0;
                if (swscanf(buf, L"%lu %lu %lu", &r, &g, &b) == 3 && r < 256 && g < 256 && b < 256)
                    values[i] = RGB(r, g, b);
            }
            RegCloseKey(key);
        }
    }
    else if (values[COLOR_HIGHLIGHT] == params->highlight && values[COLOR_HIGHLIGHTTEXT] == params->highlight_text)
        return STATUS_SUCCESS;

    TRACE("highlight %06lx text %06lx\n", (long)params->highlight, (long)params->highlight_text);
    values[COLOR_HIGHLIGHT] = params->highlight;
    values[COLOR_HIGHLIGHTTEXT] = params->highlight_text;
    SetSysColors(ARRAY_SIZE(color_names), indices, values);
    return STATUS_SUCCESS;
}

static BOOL CALLBACK get_first_resource(HMODULE module, LPCWSTR type, LPWSTR name, LONG_PTR lparam)
{
    HRSRC *res_info = (HRSRC*)lparam;

    *res_info = FindResourceW(module, name, (LPCWSTR)RT_GROUP_ICON);
    return FALSE;
}


/***********************************************************************
 *              macdrv_app_icon
 */
static NTSTATUS WINAPI macdrv_app_icon(void *arg, ULONG size)
{
    struct app_icon_entry entries[64];
    HRSRC res_info;
    HGLOBAL res_data;
    GRPICONDIR *icon_dir;
    unsigned count;
    int i;

    TRACE("()\n");

    count = 0;

    res_info = NULL;
    EnumResourceNamesW(NULL, (LPCWSTR)RT_GROUP_ICON, get_first_resource, (LONG_PTR)&res_info);
    if (!res_info)
    {
        WARN("found no RT_GROUP_ICON resource\n");
        return STATUS_SUCCESS;
    }

    if (!(res_data = LoadResource(NULL, res_info)))
    {
        WARN("failed to load RT_GROUP_ICON resource\n");
        return STATUS_SUCCESS;
    }

    if (!(icon_dir = LockResource(res_data)))
    {
        WARN("failed to lock RT_GROUP_ICON resource\n");
        goto cleanup;
    }

    for (i = 0; i < icon_dir->idCount && count < ARRAYSIZE(entries); i++)
    {
        struct app_icon_entry *entry = &entries[count];
        int width = icon_dir->idEntries[i].bWidth;
        int height = icon_dir->idEntries[i].bHeight;
        BOOL found_better_bpp = FALSE;
        int j;
        LPCWSTR name;
        HGLOBAL icon_res_data;
        BYTE *icon_bits;

        if (!width) width = 256;
        if (!height) height = 256;

        /* If there's another icon at the same size but with better
           color depth, skip this one.  We end up making CGImages that
           are all 32 bits per pixel, so Cocoa doesn't get the original
           color depth info to pick the best representation itself. */
        for (j = 0; j < icon_dir->idCount; j++)
        {
            int jwidth = icon_dir->idEntries[j].bWidth;
            int jheight = icon_dir->idEntries[j].bHeight;

            if (!jwidth) jwidth = 256;
            if (!jheight) jheight = 256;

            if (j != i && jwidth == width && jheight == height &&
                icon_dir->idEntries[j].wBitCount > icon_dir->idEntries[i].wBitCount)
            {
                found_better_bpp = TRUE;
                break;
            }
        }

        if (found_better_bpp) continue;

        name = MAKEINTRESOURCEW(icon_dir->idEntries[i].nID);
        res_info = FindResourceW(NULL, name, (LPCWSTR)RT_ICON);
        if (!res_info)
        {
            WARN("failed to find RT_ICON resource %d with ID %hd\n", i, icon_dir->idEntries[i].nID);
            continue;
        }

        icon_res_data = LoadResource(NULL, res_info);
        if (!icon_res_data)
        {
            WARN("failed to load icon %d with ID %hd\n", i, icon_dir->idEntries[i].nID);
            continue;
        }

        icon_bits = LockResource(icon_res_data);
        if (icon_bits)
        {
            HICON icon;

            entry->width = width;
            entry->height = height;

            /* dwBytesInRes from the icon_dir entry is wrong in some apps; use
               SizeofResource instead. */
            icon = CreateIconFromResourceEx(icon_bits, SizeofResource(NULL, res_info),
                                            TRUE, 0x00030000, width, height, 0);
            if (icon)
            {
                entry->icon = HandleToUlong(icon);
                count++;
            }
            else
                WARN("failed to create icon %d from resource with ID %hd\n", i, icon_dir->idEntries[i].nID);
        }
        else
            WARN("failed to lock RT_ICON resource %d with ID %hd\n", i, icon_dir->idEntries[i].nID);

        FreeResource(icon_res_data);
    }

cleanup:
    FreeResource(res_data);

    return NtCallbackReturn(entries, count * sizeof(entries[0]), 0);
}


/***********************************************************************
 *              wineskin_system_icon   (MACDRV.@)
 *
 * WINESKIN: the Mac's alert icons for Windows' stock icons (include/wine/wineskin_system_icon.h)
 */
BOOL CDECL wineskin_system_icon(UINT id, UINT width, UINT height, DWORD *bits)
{
    struct system_icon_params params = { id, width, height, 0, (UINT_PTR)bits };
    return !MACDRV_CALL(system_icon, &params);
}

/***********************************************************************
 *              wineskin_web_view   (MACDRV.@)
 *
 * WINESKIN: a WebKit view for the WebBrowser control (include/wine/wineskin_web_view.h). A file
 * URL is passed on as the Unix path of its file, which cocoa_web_view.m makes a URL of again.
 */
HRESULT CDECL wineskin_web_view(const struct wineskin_web_view *view)
{
    struct web_view_params params = { HandleToUlong(view->hwnd), view->size, 0, (UINT_PTR)view->data };
    char *url = NULL;
    NTSTATUS status;

    if (view->url && UrlIsFileUrlW(view->url))
    {
        WCHAR path[MAX_PATH];
        DWORD len = ARRAY_SIZE(path);

        if (FAILED(PathCreateFromUrlW(view->url, path, &len, 0)) || !(url = wine_get_unix_file_name(path)))
            return HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND);
    }
    else if (view->url)
    {
        int len = WideCharToMultiByte(CP_UTF8, 0, view->url, -1, NULL, 0, NULL, NULL);

        if (!(url = HeapAlloc(GetProcessHeap(), 0, len))) return E_OUTOFMEMORY;
        WideCharToMultiByte(CP_UTF8, 0, view->url, -1, url, len, NULL, NULL);
    }
    else if (!view->data) params.size = 0;

    params.url = (UINT_PTR)url;
    status = MACDRV_CALL(web_view, &params);
    HeapFree(GetProcessHeap(), 0, url);
    return status ? HRESULT_FROM_NT(status) : S_OK;
}

/***********************************************************************
 *              wineskin_web_view_state   (MACDRV.@)
 *
 * WINESKIN: how the page shown in a window's WebKit view has loaded (enum wineskin_web_view_load).
 */
UINT CDECL wineskin_web_view_state(HWND hwnd)
{
    struct web_view_state_params params = { HandleToUlong(hwnd) };

    if (MACDRV_CALL(web_view_state, &params)) return WINESKIN_WEB_VIEW_NONE;
    return params.state;
}

/* WINESKIN: the native file panel (include/wine/wineskin_file_panel.h) */

/***********************************************************************
 *              file_panel_paths
 *
 * Convert the panel's null-separated Unix paths to Windows paths.
 */
static WCHAR *file_panel_paths(const char *unix_paths)
{
    const char *path;
    WCHAR *ret, *p;
    SIZE_T size = 1, used = 0;

    if (!(ret = HeapAlloc(GetProcessHeap(), 0, size * sizeof(WCHAR)))) return NULL;

    for (path = unix_paths; *path; path += strlen(path) + 1)
    {
        WCHAR *dos_path = wine_get_dos_file_name(path);
        SIZE_T len;

        if (!dos_path)
        {
            WARN("no Windows path for %s\n", debugstr_a(path));
            continue;
        }
        len = lstrlenW(dos_path) + 1;
        if (!(p = HeapReAlloc(GetProcessHeap(), 0, ret, (size + len) * sizeof(WCHAR))))
        {
            HeapFree(GetProcessHeap(), 0, dos_path);
            HeapFree(GetProcessHeap(), 0, ret);
            return NULL;
        }
        ret = p;
        memcpy(ret + used, dos_path, len * sizeof(WCHAR));
        used += len;
        size += len;
        HeapFree(GetProcessHeap(), 0, dos_path);
    }

    ret[used] = 0;
    return ret;
}


/***********************************************************************
 *              wineskin_file_panel   (MACDRV.@)
 *
 * Show an NSOpenPanel or NSSavePanel and wait for the user, processing this thread's messages
 * as a modal dialog's message loop does. The owner's top-level window is disabled meanwhile.
 */
HRESULT CDECL wineskin_file_panel(struct wineskin_file_panel *panel)
{
    struct file_panel_begin_params begin = { 0 };
    struct file_panel_poll_params poll = { 0 };
    WCHAR *filters = NULL, *p;
    char *unix_dir = NULL, *paths = NULL;
    HWND root = NULL;
    BOOL reenable = FALSE, quit = FALSE;
    WPARAM quit_code = 0;
    SIZE_T size = 1;
    HRESULT hr = E_FAIL;
    UINT i;
    MSG msg;

    TRACE("owner %p flags 0x%x title %s directory %s name %s filters %u index %u\n", panel->owner,
          panel->flags, debugstr_w(panel->title), debugstr_w(panel->directory),
          debugstr_w(panel->file_name), panel->filter_count, panel->filter_index);

    panel->results = NULL;

    for (i = 0; i < panel->filter_count; i++)
        size += lstrlenW(panel->filters[i].name) + lstrlenW(panel->filters[i].spec) + 2;
    if (!(filters = HeapAlloc(GetProcessHeap(), 0, size * sizeof(WCHAR)))) return E_OUTOFMEMORY;
    for (i = 0, p = filters; i < panel->filter_count; i++)
    {
        lstrcpyW(p, panel->filters[i].name);
        p += lstrlenW(p) + 1;
        lstrcpyW(p, panel->filters[i].spec);
        p += lstrlenW(p) + 1;
    }
    *p = 0;

    if (panel->directory && panel->directory[0])
        unix_dir = wine_get_unix_file_name(panel->directory);

    if (panel->owner) root = GetAncestor(panel->owner, GA_ROOT);

    begin.title = (UINT_PTR)panel->title;
    begin.prompt = (UINT_PTR)panel->prompt;
    begin.directory = (UINT_PTR)unix_dir;
    begin.file_name = (UINT_PTR)panel->file_name;
    begin.filters = (UINT_PTR)filters;
    begin.owner = HandleToUlong(root);
    begin.flags = panel->flags;
    begin.filter_count = panel->filter_count;
    begin.filter_index = panel->filter_index;

    if (GetCapture()) ReleaseCapture();

    if (MACDRV_CALL(file_panel_begin, &begin))
    {
        TRACE("no native panel\n");
        hr = E_NOTIMPL;
        goto done;
    }
    poll.panel = begin.panel;

    if (root && IsWindowEnabled(root))
    {
        EnableWindow(root, FALSE);
        reenable = TRUE;
    }

    for (;;)
    {
        MACDRV_CALL(file_panel_poll, &poll);
        if (poll.done || quit) break;

        /* The main thread signals the event queue when the panel ends; the timeout covers a
           signal this thread's driver events consumed just before the wait. */
        MsgWaitForMultipleObjectsEx(0, NULL, 250, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
        while (PeekMessageW(&msg, 0, 0, 0, PM_REMOVE))
        {
            if (msg.message == WM_QUIT)
            {
                quit = TRUE;
                quit_code = msg.wParam;
                break;
            }
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }

    if (poll.done && poll.chosen)
    {
        if ((paths = HeapAlloc(GetProcessHeap(), 0, poll.needed)))
        {
            poll.buffer = (UINT_PTR)paths;
            poll.size = poll.needed;
            MACDRV_CALL(file_panel_poll, &poll);
        }
        if (poll.copied && (panel->results = file_panel_paths(paths)) && panel->results[0])
            hr = S_OK;
        else
        {
            HeapFree(GetProcessHeap(), 0, panel->results);
            panel->results = NULL;
            hr = E_FAIL;
        }
    }
    else
        hr = S_FALSE;

    if (poll.done) panel->filter_index = poll.filter_index;

    /* Released once the owner is enabled again, so that it can become key (-restoreOwner). */
    if (reenable) EnableWindow(root, TRUE);
    MACDRV_CALL(file_panel_release, &poll);
    if (root && IsWindow(root)) SetForegroundWindow(root);
    if (quit) PostQuitMessage(quit_code);

done:
    HeapFree(GetProcessHeap(), 0, paths);
    HeapFree(GetProcessHeap(), 0, unix_dir);
    HeapFree(GetProcessHeap(), 0, filters);
    TRACE("returning 0x%08lx\n", hr);
    return hr;
}


static BOOL process_attach(void)
{
    struct init_params params;

    struct localized_string *str;
    struct localized_string strings[] = {
        { .id = STRING_MENU_WINE },
        { .id = STRING_MENU_ITEM_HIDE_APPNAME },
        { .id = STRING_MENU_ITEM_HIDE },
        { .id = STRING_MENU_ITEM_HIDE_OTHERS },
        { .id = STRING_MENU_ITEM_SHOW_ALL },
        { .id = STRING_MENU_ITEM_QUIT_APPNAME },
        { .id = STRING_MENU_ITEM_QUIT },

        { .id = STRING_MENU_WINDOW },
        { .id = STRING_MENU_ITEM_MINIMIZE },
        { .id = STRING_MENU_ITEM_ZOOM },
        { .id = STRING_MENU_ITEM_ENTER_FULL_SCREEN },
        { .id = STRING_MENU_ITEM_BRING_ALL_TO_FRONT },

        { .id = 0 }
    };

    if (__wine_init_unix_call()) return FALSE;

    for (str = strings; str->id; str++)
        str->len = LoadStringW(macdrv_module, str->id, (WCHAR *)&str->str, 0);
    params.strings = strings;
    params.app_icon_callback = (UINT_PTR)macdrv_app_icon;
    params.app_quit_request_callback = (UINT_PTR)macdrv_app_quit_request;
    params.toolkit_menu_callback = (UINT_PTR)macdrv_toolkit_menu; /* WINESKIN */
    params.appearance_callback = (UINT_PTR)macdrv_appearance; /* WINESKIN */

    if (MACDRV_CALL(init, &params)) return FALSE;

    return TRUE;
}

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, void *reserved)
{
    if (reason != DLL_PROCESS_ATTACH) return TRUE;

    DisableThreadLibraryCalls(instance);
    macdrv_module = instance;
    return process_attach();
}
