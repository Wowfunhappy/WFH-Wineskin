/*
 * WINESKIN: the WebKit view for the WebBrowser control (include/wine/wineskin_web_view.h)
 *
 * The view (cocoa_web_view.m) fills the Cocoa view of a client surface of its window: win32u keeps the
 * surface at the window's geometry while it is used (use_window_client_surface()), and detaches it when
 * the window is destroyed, which disposes of both views.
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

#if 0
#pragma makedep unix
#endif

#include "config.h"

#include "macdrv.h"
#include "wine/wineskin_web_view.h"
#include "wine/debug.h"

WINE_DEFAULT_DEBUG_CHANNEL(macdrv);

struct web_view_surface
{
    struct client_surface client;
    WineContentView      *cocoa_view;
    macdrv_webkit_view    web_view;     /* NULL while the window shows no page */
    volatile int          load_state;   /* of its page: an enum wineskin_web_view_load in two bits, which
                                           cocoa_web_view.m sets, with the number of the load above them */
    int                   load_number;  /* of the current load */
    struct list           entry;        /* in web_views, or in detached_web_views */
};

C_ASSERT( MACDRV_WEB_VIEW_LOADING == WINESKIN_WEB_VIEW_LOADING );
C_ASSERT( MACDRV_WEB_VIEW_LOADED == WINESKIN_WEB_VIEW_LOADED );
C_ASSERT( MACDRV_WEB_VIEW_FAILED == WINESKIN_WEB_VIEW_FAILED );

/* The views of windows that are there, and the surfaces of windows that went, each with the reference
 * macdrv_web_view() took when it made it. win32u calls the surfaces' functions with its own lock held,
 * and they take this one: nothing done with this one held takes win32u's. */
static pthread_mutex_t web_views_lock = PTHREAD_MUTEX_INITIALIZER;
static struct list web_views = LIST_INIT(web_views);
static struct list detached_web_views = LIST_INIT(detached_web_views);

static struct web_view_surface *impl_from_client_surface_web_view(struct client_surface *client)
{
    return CONTAINING_RECORD(client, struct web_view_surface, client);
}

static void web_view_surface_destroy(struct client_surface *client)
{
    TRACE("%s\n", debugstr_client_surface(client));
}

/* The window went: the views go now, and the surface's reference is released by the next
 * macdrv_web_view(), as releasing it here would take win32u's lock again. */
static void web_view_surface_detach(struct client_surface *client)
{
    struct web_view_surface *surface = impl_from_client_surface_web_view(client);
    macdrv_webkit_view web_view;
    WineContentView *cocoa_view;

    TRACE("%s\n", debugstr_client_surface(client));

    pthread_mutex_lock(&web_views_lock);
    list_remove(&surface->entry);
    list_add_tail(&detached_web_views, &surface->entry);
    web_view = surface->web_view;
    cocoa_view = surface->cocoa_view;
    surface->web_view = NULL;
    surface->cocoa_view = NULL;
    pthread_mutex_unlock(&web_views_lock);

    if (web_view) macdrv_dispose_web_view(web_view);
    if (cocoa_view) macdrv_dispose_view(cocoa_view);
}

/* The window moved, was resized, shown or hidden, or its ancestors were. */
static void web_view_surface_update(struct client_surface *client)
{
    struct web_view_surface *surface = impl_from_client_surface_web_view(client);
    HWND hwnd = client->hwnd, toplevel = client->toplevel;
    struct macdrv_win_data *data;

    TRACE("%s\n", debugstr_client_surface(client));

    if (!surface->cocoa_view || !(data = get_win_data(toplevel))) return;
    /* A minimized window has an empty client rect: the view keeps its frame until the window is restored. */
    if (!(NtUserGetWindowLongW(toplevel, GWL_STYLE) & WS_MINIMIZE))
    {
        macdrv_set_view_frame(surface->cocoa_view, cgrect_from_rect(client->monitor_rect));
        macdrv_set_view_superview(surface->cocoa_view, toplevel == hwnd ? NULL : data->client_view,
                                  data->cocoa_window, NULL, NULL);
    }
    macdrv_set_view_hidden(surface->cocoa_view, !surface->web_view || !NtUserIsWindowVisible(hwnd));
    release_win_data(data);
}

static void web_view_surface_present(struct client_surface *client, HDC hdc)
{
}

static const struct client_surface_funcs web_view_surface_funcs =
{
    .size = sizeof(struct web_view_surface),
    .destroy = web_view_surface_destroy,
    .detach = web_view_surface_detach,
    .update = web_view_surface_update,
    .present = web_view_surface_present,
};

/***********************************************************************
 *              macdrv_web_view
 *
 * Shows a page in the WebKit view of a window, made the first time; with neither a URL nor
 * data, the window shows no page.
 */
NTSTATUS macdrv_web_view(void *arg)
{
    struct web_view_params *params = arg;
    HWND hwnd = UlongToHandle(params->hwnd);
    struct web_view_surface *surface, *found = NULL, *next;
    struct list detached = LIST_INIT(detached);
    macdrv_webkit_view web_view = NULL, old_web_view = NULL;
    BOOL show = params->url || params->data, visible;

    TRACE("hwnd %p, url %s, %u bytes\n", hwnd, debugstr_a((const char *)(UINT_PTR)params->url), params->size);

    /* On the window's thread, which alone destroys the window: its views stay for this call. */
    if (NtUserGetWindowThread(hwnd, NULL) != GetCurrentThreadId()) return STATUS_INVALID_PARAMETER;

    pthread_mutex_lock(&web_views_lock);
    list_move_tail(&detached, &detached_web_views);
    LIST_FOR_EACH_ENTRY(surface, &web_views, struct web_view_surface, entry)
    {
        if (surface->client.hwnd != hwnd) continue;
        found = surface;
        break;
    }
    if (found) client_surface_add_ref(&found->client);
    pthread_mutex_unlock(&web_views_lock);

    LIST_FOR_EACH_ENTRY_SAFE(surface, next, &detached, struct web_view_surface, entry)
    {
        list_remove(&surface->entry);
        client_surface_release(&surface->client);
    }

    if (!found)
    {
        if (!show) return STATUS_SUCCESS;
        if (!(found = client_surface_create(&web_view_surface_funcs, hwnd, 0, FALSE))) return STATUS_NO_MEMORY;
        found->cocoa_view = macdrv_create_view(cgrect_from_rect(found->client.monitor_rect));
        pthread_mutex_lock(&web_views_lock);
        list_add_tail(&web_views, &found->entry);
        pthread_mutex_unlock(&web_views_lock);
        /* The list's reference is the one client_surface_create() gave; this call's is another. */
        client_surface_add_ref(&found->client);
        use_window_client_surface(&found->client, TRUE);
    }

    if (show && !found->web_view && found->cocoa_view)
    {
        web_view = macdrv_create_web_view(found->cocoa_view, &found->load_state);
        pthread_mutex_lock(&web_views_lock);
        found->web_view = web_view;
        pthread_mutex_unlock(&web_views_lock);
    }

    visible = NtUserIsWindowVisible(hwnd);
    pthread_mutex_lock(&web_views_lock);
    if (show)
    {
        if ((web_view = found->web_view))
        {
            int number = found->load_number = (found->load_number + 1) & 0x1fffffff;

            found->load_state = (number << 2) | WINESKIN_WEB_VIEW_LOADING;
            if (!macdrv_web_view_load(web_view, (const char *)(UINT_PTR)params->url,
                                      (const void *)(UINT_PTR)params->data, params->size, number))
                found->load_state = (number << 2) | WINESKIN_WEB_VIEW_FAILED;
        }
    }
    else
    {
        old_web_view = found->web_view;
        found->web_view = NULL;
        found->load_state = WINESKIN_WEB_VIEW_NONE;
    }
    if (found->cocoa_view)
        macdrv_set_view_hidden(found->cocoa_view, !found->web_view || !visible);
    pthread_mutex_unlock(&web_views_lock);

    if (old_web_view) macdrv_dispose_web_view(old_web_view);
    client_surface_release(&found->client);

    return !show || web_view ? STATUS_SUCCESS : STATUS_UNSUCCESSFUL;
}


/***********************************************************************
 *              macdrv_web_view_state
 *
 * How the page shown in a window's WebKit view has loaded.
 */
NTSTATUS macdrv_web_view_state(void *arg)
{
    struct web_view_state_params *params = arg;
    HWND hwnd = UlongToHandle(params->hwnd);
    struct web_view_surface *surface;

    params->state = WINESKIN_WEB_VIEW_NONE;
    pthread_mutex_lock(&web_views_lock);
    LIST_FOR_EACH_ENTRY(surface, &web_views, struct web_view_surface, entry)
    {
        if (surface->client.hwnd != hwnd) continue;
        if (surface->web_view)
        {
            int state = surface->load_state;
            /* an end reported for an earlier load: the current one is still loading */
            params->state = (state >> 2) == surface->load_number ? state & 3 : WINESKIN_WEB_VIEW_LOADING;
        }
        break;
    }
    pthread_mutex_unlock(&web_views_lock);
    return STATUS_SUCCESS;
}
