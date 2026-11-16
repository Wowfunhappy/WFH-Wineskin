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


/* WINESKIN: GDI drawing into a top-level window of another process (win32u dce.c, struct
 * foreign_surface): a surface whose flushed pixels go to a layer of this process, which the window's
 * owner hosts as it hosts a remote OpenGL layer. The layer covers the part of the window drawn so far. */
struct foreign_window_surface
{
    struct window_surface header;
    WineRemoteGLSurface *remote;
    HWND toplevel;
    RECT drawn;
};

static struct foreign_window_surface *get_foreign_surface(struct window_surface *surface)
{
    return CONTAINING_RECORD(surface, struct foreign_window_surface, header);
}

static void foreign_surface_set_clip(struct window_surface *window_surface, const RECT *rects, UINT count)
{
}

static BOOL foreign_surface_flush(struct window_surface *window_surface, const RECT *rect, const RECT *dirty,
                                  const BITMAPINFO *color_info, const void *color_bits, BOOL shape_changed,
                                  const BITMAPINFO *shape_info, const void *shape_bits)
{
    struct foreign_window_surface *surface = get_foreign_surface(window_surface);
    int width = color_info->bmiHeader.biWidth, height = abs(color_info->bmiHeader.biHeight);
    size_t stride = width * 4; /* 32 bpp (biSizeImage can be 0) */
    CGColorSpaceRef colorspace;
    CGDataProviderRef provider;
    CGImageRef image;
    CFDataRef data;
    RECT drawn;

    TRACE("surface %p dirty %s\n", surface, wine_dbgstr_rect(dirty));
    if (surface->drawn.left >= surface->drawn.right || surface->drawn.top >= surface->drawn.bottom)
        surface->drawn = *dirty;
    else
    {
        surface->drawn.left = min(surface->drawn.left, dirty->left);
        surface->drawn.top = min(surface->drawn.top, dirty->top);
        surface->drawn.right = max(surface->drawn.right, dirty->right);
        surface->drawn.bottom = max(surface->drawn.bottom, dirty->bottom);
    }
    drawn.left = max(surface->drawn.left, 0);
    drawn.top = max(surface->drawn.top, 0);
    drawn.right = min(surface->drawn.right, width);
    drawn.bottom = min(surface->drawn.bottom, height);
    if (drawn.left >= drawn.right || drawn.top >= drawn.bottom) return TRUE;

    /* a copy of the part drawn: the bits change with the next drawing */
    {
        size_t row = (drawn.right - drawn.left) * 4, rows = drawn.bottom - drawn.top, y;
        CFMutableDataRef copy = CFDataCreateMutable(NULL, row * rows);
        UInt8 *dst;

        if (!copy) return TRUE;
        CFDataSetLength(copy, row * rows);
        dst = CFDataGetMutableBytePtr(copy);
        for (y = 0; y < rows; y++)
            memcpy(dst + y * row, (const char *)color_bits + (drawn.top + y) * stride + drawn.left * 4, row);
        data = copy;
    }
    provider = CGDataProviderCreateWithCFData(data);
    CFRelease(data);
    if (!provider) return TRUE;
    colorspace = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    image = CGImageCreate(drawn.right - drawn.left, drawn.bottom - drawn.top, 8, 32, (drawn.right - drawn.left) * 4,
                          colorspace, kCGImageAlphaNoneSkipFirst | kCGBitmapByteOrder32Little, provider, NULL, FALSE,
                          kCGRenderingIntentDefault);
    CGColorSpaceRelease(colorspace);
    CGDataProviderRelease(provider);
    if (!image) return TRUE;

    macdrv_remote_gl_set_image(surface->remote, image, cgrect_from_rect(drawn));
    CGImageRelease(image);
    return TRUE;
}

static void foreign_surface_destroy(struct window_surface *window_surface)
{
    struct foreign_window_surface *surface = get_foreign_surface(window_surface);

    TRACE("freeing %p\n", surface);
    macdrv_release_remote_layer(surface->toplevel, macdrv_remote_gl_context_id(surface->remote));
    macdrv_remote_gl_destroy(surface->remote);
}

static const struct window_surface_funcs foreign_surface_funcs =
{
    .size = sizeof(struct foreign_window_surface),
    .set_clip = foreign_surface_set_clip,
    .flush = foreign_surface_flush,
    .destroy = foreign_surface_destroy,
};

/***********************************************************************
 *              CreateForeignWindowSurface   (MACDRV.@)
 */
BOOL macdrv_CreateForeignWindowSurface(HWND hwnd, const RECT *rect, struct window_surface **ret)
{
    char buffer[FIELD_OFFSET(BITMAPINFO, bmiColors[256])];
    BITMAPINFO *info = (BITMAPINFO *)buffer;
    struct foreign_window_surface *surface;
    struct window_surface *window_surface;
    WineRemoteGLSurface *remote;

    if (!(remote = macdrv_remote_gl_create())) return FALSE;

    memset(info, 0, sizeof(*info));
    info->bmiHeader.biSize        = sizeof(info->bmiHeader);
    info->bmiHeader.biWidth       = rect->right - rect->left;
    info->bmiHeader.biHeight      = -(rect->bottom - rect->top); /* top-down */
    info->bmiHeader.biPlanes      = 1;
    info->bmiHeader.biBitCount    = 32;
    info->bmiHeader.biSizeImage   = info->bmiHeader.biWidth * 4 * (rect->bottom - rect->top);
    info->bmiHeader.biCompression = BI_RGB;

    if (!(window_surface = window_surface_create(&foreign_surface_funcs, hwnd, rect, info, 0)))
    {
        macdrv_remote_gl_destroy(remote);
        return FALSE;
    }
    surface = get_foreign_surface(window_surface);
    surface->remote = remote;
    surface->toplevel = hwnd;
    SetRectEmpty(&surface->drawn);
    TRACE("hwnd %p rect %s surface %p context id %u\n", hwnd, wine_dbgstr_rect(rect), surface,
          macdrv_remote_gl_context_id(remote));
    macdrv_create_remote_layer(hwnd, macdrv_remote_gl_context_id(remote));
    *ret = window_surface;
    return TRUE;
}
