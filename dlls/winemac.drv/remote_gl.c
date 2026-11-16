/*
 * WINESKIN: OpenGL in a child window of another process's window
 *
 * The Unix side of cocoa_remote_gl.m: a client surface whose top-level window belongs to another
 * process gets an off-screen drawable and a layer the owner hosts at the child's place.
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

WINE_DEFAULT_DEBUG_CHANNEL(macdrv);

/* The layer of each child window of another process's top-level window. A window has one layer, as it
 * has one set of buffers on Windows, whichever of its client surfaces draws: win32u gives a window a
 * new surface while another is in use (a program that makes a new swapchain for the window), keeps the
 * unused ones, and discards them from the window's own process only. The owner of the top-level window
 * hosts the layer from the window's first surface to its last. */
static struct window_remote
{
    HWND hwnd, toplevel;
    WineRemoteGLSurface *remote;
    unsigned int surfaces;      /* client surfaces that have the layer */
} window_remotes[64];
static pthread_mutex_t window_remotes_mutex = PTHREAD_MUTEX_INITIALIZER;

static void remote_gl_release(struct macdrv_client_surface *surface)
{
    WineRemoteGLSurface *remote = surface->remote;
    unsigned int i;

    if (!remote) return;
    TRACE("%s toplevel %p\n", debugstr_client_surface(&surface->client), surface->remote_toplevel);
    surface->remote = NULL;

    pthread_mutex_lock(&window_remotes_mutex);
    for (i = 0; i < ARRAY_SIZE(window_remotes); i++)
    {
        if (window_remotes[i].remote != remote) continue;
        if (--window_remotes[i].surfaces) remote = NULL;
        else memset(&window_remotes[i], 0, sizeof(window_remotes[i]));
        break;
    }
    pthread_mutex_unlock(&window_remotes_mutex);

    if (remote)
    {
        macdrv_release_remote_layer(surface->remote_toplevel, macdrv_remote_gl_context_id(remote));
        macdrv_remote_gl_destroy(remote);
    }
    surface->remote_toplevel = 0;
}

/* Gives a client surface its window's layer, which is made for the window's first surface. */
static void remote_gl_acquire(struct macdrv_client_surface *surface)
{
    struct client_surface *client = &surface->client;
    unsigned int i, slot = ARRAY_SIZE(window_remotes);

    pthread_mutex_lock(&window_remotes_mutex);
    for (i = 0; i < ARRAY_SIZE(window_remotes); i++)
    {
        if (window_remotes[i].remote && window_remotes[i].hwnd == client->hwnd &&
            window_remotes[i].toplevel == client->toplevel)
        {
            window_remotes[i].surfaces++;
            surface->remote = window_remotes[i].remote;
            break;
        }
        if (!window_remotes[i].remote && slot == ARRAY_SIZE(window_remotes)) slot = i;
    }
    if (!surface->remote && slot < ARRAY_SIZE(window_remotes) && (surface->remote = macdrv_remote_gl_create()))
    {
        window_remotes[slot].hwnd = client->hwnd;
        window_remotes[slot].toplevel = client->toplevel;
        window_remotes[slot].remote = surface->remote;
        window_remotes[slot].surfaces = 1;
        TRACE("%s toplevel %p context id %u\n", debugstr_client_surface(client), client->toplevel,
              macdrv_remote_gl_context_id(surface->remote));
        macdrv_create_remote_layer(client->toplevel, macdrv_remote_gl_context_id(surface->remote));
    }
    pthread_mutex_unlock(&window_remotes_mutex);
    if (surface->remote) surface->remote_toplevel = client->toplevel;
}

/***********************************************************************
 *              macdrv_remote_gl_update
 *
 * Called for a client surface whose top-level window has no data in this process.
 */
void macdrv_remote_gl_update(struct macdrv_client_surface *surface)
{
    struct client_surface *client = &surface->client;
    DWORD pid = 0;
    int width, height;

    /* the top-level window itself too: Chrome's GPU process draws into the browser's window, and into
     * its pop-ups (with --in-process-gpu, the browser process draws them itself) */
    if (!NtUserGetWindowThread(client->toplevel, &pid) ||
        pid == HandleToULong(NtCurrentTeb()->ClientId.UniqueProcess))
    {
        remote_gl_release(surface);
        return;
    }

    if (surface->remote && surface->remote_toplevel != client->toplevel) remote_gl_release(surface);
    if (!surface->remote)
    {
        remote_gl_acquire(surface);
        if (!surface->remote)
        {
            WARN("no remote drawable for %s\n", debugstr_client_surface(client));
            return;
        }
    }

    width = client->virtual_rect.right - client->virtual_rect.left;
    height = client->virtual_rect.bottom - client->virtual_rect.top;
    TRACE("%s monitor_rect %s size %dx%d\n", debugstr_client_surface(client),
          wine_dbgstr_rect(&client->monitor_rect), width, height);
    macdrv_remote_gl_set_geometry(surface->remote, cgrect_from_rect(client->monitor_rect), width, height,
                                  !NtUserIsWindowVisible(client->hwnd));
    /* the frames' alpha shows through in a window made glass (window.c's macdrv_dwm_glass_propW) */
    macdrv_remote_gl_set_opaque(surface->remote, !NtUserGetProp(client->toplevel, macdrv_dwm_glass_propW));
}

/***********************************************************************
 *              macdrv_remote_gl_detach
 */
void macdrv_remote_gl_detach(struct macdrv_client_surface *surface)
{
    remote_gl_release(surface);
}
