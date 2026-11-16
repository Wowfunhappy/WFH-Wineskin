/*
 * WINESKIN: OpenGL in a child window of another process's window
 *
 * A Windows program can draw with OpenGL (and so with Direct3D) into a child window whose
 * top-level window belongs to another process, as a launcher that starts the game in a
 * window of its own does (Rez Infinite). The Cocoa window is the other process's, so the
 * drawing process has no view of it to attach its context to.
 *
 * The program draws into a framebuffer object (win32u's framebuffer surface, which win32u uses for
 * such windows), and at each buffer swap the drawing process copies the frame into an IOSurface:
 * win32u has the framebuffer bound for reading when it swaps the window's drawable. A context
 * drawing for such a window has no drawable of its own; it is current without one and remembers the
 * surface it presents to: the NVIDIA driver faults on the GPU when a context moves between the
 * drawables of off-screen windows, several of them in one process (Steam's web views), and the
 * process's OpenGL is dead after such a channel exception ("MMU Error"). A layer of a CAContext shows the
 * IOSurfaces; the process that owns the top-level window hosts that context in its window's
 * content view (a CALayerHost, as for the Metal swap chains of such windows) once a
 * WM_MACDRV_CREATE_REMOTE_LAYER message reaches it. Frames then go from the drawing process to
 * the window server without passing through the owner.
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

#import "config.h"

#import <AppKit/AppKit.h>
#import <QuartzCore/QuartzCore.h>
#import <IOSurface/IOSurface.h>
#import <OpenGL/OpenGL.h>
#import <OpenGL/CGLIOSurface.h>
#import <OpenGL/gl3.h>
#import <objc/runtime.h>

#import "macdrv_cocoa.h"
#import "cocoa_app.h"
#import "cocoa_event.h"
#import "cocoa_opengl.h"

#pragma GCC diagnostic ignored "-Wdeclaration-after-statement"

typedef uint32_t CGSConnectionID;
extern CGSConnectionID CGSMainConnectionID(void);

@interface CAContext : NSObject
+ (id) contextWithCGSConnection:(CGSConnectionID)connection options:(NSDictionary*)options;
@property(readonly) uint32_t contextId;
@property(retain) CALayer* layer;
@end

#define REMOTE_GL_BUFFERS 3

@class WineRemoteGLSurface;

/* The key of the surface a context presents to (objc_setAssociatedObject(), retained). */
static char remote_surface_key;


@interface WineRemoteGLSurface : NSObject
{
@public
    CAContext* caContext;
    CALayer* layer;
    uint32_t contextId;

    /* What the drawing threads read; @synchronized(self). */
    int width, height;              /* the drawable's size in pixels */
    BOOL hidden;
    BOOL destroyed;

    /* The IOSurfaces and the OpenGL objects that draw into them, in one context. */
    IOSurfaceRef surfaces[REMOTE_GL_BUFFERS];
    int surfaceWidth, surfaceHeight;
    CGLContextObj glContext;
    GLuint textures[REMOTE_GL_BUFFERS];
    GLuint fbos[REMOTE_GL_BUFFERS];
    int glWidth, glHeight;
    unsigned int next;
}
@end

@implementation WineRemoteGLSurface

    - (void) dealloc
    {
        unsigned int i;

        for (i = 0; i < REMOTE_GL_BUFFERS; i++)
            if (surfaces[i]) CFRelease(surfaces[i]);
        [super dealloc];
    }

@end


/***********************************************************************
 *              macdrv_remote_gl_create
 *
 * Creates the drawable and the layer for a child window of another process's window. The
 * caller sends the owner macdrv_remote_gl_context_id() to host.
 */
WineRemoteGLSurface *macdrv_remote_gl_create(void)
{
@autoreleasepool
{
    WineRemoteGLSurface *remote = [[WineRemoteGLSurface alloc] init];

    OnMainThread(^{
        [CATransaction begin];
        [CATransaction setDisableActions:YES];
        remote->layer = [[CALayer alloc] init];
        remote->layer.anchorPoint = CGPointMake(0, 0);
        remote->layer.opaque = YES;
        remote->layer.hidden = YES;
        remote->layer.contentsGravity = kCAGravityResize;
        remote->layer.backgroundColor = CGColorGetConstantColor(kCGColorBlack);
        remote->caContext = [[CAContext contextWithCGSConnection:CGSMainConnectionID()
                                                         options:[NSDictionary dictionary]] retain];
        remote->caContext.layer = remote->layer;
        remote->contextId = remote->caContext.contextId;
        [CATransaction commit];
    });

    if (!remote->contextId)
    {
        macdrv_remote_gl_destroy(remote);
        return NULL;
    }
    return remote;
}
}

unsigned int macdrv_remote_gl_context_id(WineRemoteGLSurface *remote)
{
    return remote->contextId;
}

/***********************************************************************
 *              macdrv_remote_gl_destroy
 */
void macdrv_remote_gl_destroy(WineRemoteGLSurface *remote)
{
@autoreleasepool
{
    /* A context that presented to the surface keeps it (macdrv_remote_gl_make_current) and
       presents to it no more. */
    @synchronized(remote) { remote->destroyed = YES; }

    OnMainThread(^{
        CALayer *layer;

        [CATransaction begin];
        remote->caContext.layer = nil;
        [CATransaction commit];
        [remote->caContext release];
        remote->caContext = nil;
        /* a presentation on another thread holds the layer it took (macdrv_remote_gl_present) */
        @synchronized(remote)
        {
            layer = remote->layer;
            remote->layer = nil;
        }
        [layer release];
    });
    /* The OpenGL objects die with their context; a context still alive keeps a texture and a
       framebuffer per buffer until it goes. */
    [remote release];
}
}

/***********************************************************************
 *              macdrv_remote_gl_set_geometry
 *
 * frame: the child's client area in the top-level window's content view, in Windows'
 * raw coordinates (top-left origin); width, height: the drawable's size in pixels.
 */
void macdrv_remote_gl_set_geometry(WineRemoteGLSurface *remote, CGRect frame, int width, int height, bool hidden)
{
@autoreleasepool
{
    if (width < 1) width = 1;
    if (height < 1) height = 1;

    @synchronized(remote)
    {
        remote->width = width;
        remote->height = height;
        remote->hidden = hidden;
    }

    OnMainThread(^{
        [CATransaction begin];
        [CATransaction setDisableActions:YES];
        /* The layer has the size of the frame it shows (macdrv_remote_gl_present()): the window's size
           gives it its place, and its size until it has a frame. */
        if (remote->layer.contents) remote->layer.position = cgrect_mac_from_win(frame).origin;
        else remote->layer.frame = cgrect_mac_from_win(frame);
        if (hidden || remote->layer.contents) remote->layer.hidden = hidden;
        [CATransaction commit];
    });
}
}

/***********************************************************************
 *              macdrv_remote_gl_set_image
 *
 * WINESKIN: shows an image (GDI drawing of another process's window, see remote_gl.c) in the
 * layer; rect is where it goes in the window, in Windows' raw coordinates (top-left origin).
 */
void macdrv_remote_gl_set_image(WineRemoteGLSurface *remote, CGImageRef image, CGRect rect)
{
@autoreleasepool
{
    CALayer *layer = remote->layer;

    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    layer.contents = (id)image;
    layer.position = cgrect_mac_from_win(rect).origin;
    layer.bounds = (CGRect){CGPointZero, cgrect_mac_from_win(rect).size};
    layer.hidden = NO;
    [CATransaction commit];
    [CATransaction flush];
}
}

/***********************************************************************
 *              macdrv_remote_gl_set_opaque
 *
 * Whether the layer is opaque, on black, or shows its frames' alpha.
 */
void macdrv_remote_gl_set_opaque(WineRemoteGLSurface *remote, bool opaque)
{
@autoreleasepool
{
    OnMainThread(^{
        if (remote->layer.opaque == opaque) return;
        [CATransaction begin];
        [CATransaction setDisableActions:YES];
        remote->layer.opaque = opaque;
        remote->layer.backgroundColor = opaque ? CGColorGetConstantColor(kCGColorBlack) : NULL;
        [CATransaction commit];
    });
}
}

/***********************************************************************
 *              macdrv_remote_gl_make_current
 *
 * Makes the context current, without a drawable, to present to the surface.
 */
void macdrv_remote_gl_make_current(WineOpenGLContext *context, WineRemoteGLSurface *remote)
{
@autoreleasepool
{
    if ([context view]) macdrv_make_context_current(context, NULL, CGRectNull);
    if (objc_getAssociatedObject(context, &remote_surface_key) != remote)
        objc_setAssociatedObject(context, &remote_surface_key, remote, OBJC_ASSOCIATION_RETAIN);
    [context makeCurrentContext];
}
}

/***********************************************************************
 *              macdrv_remote_gl_forget
 *
 * The context draws to something else than a remote surface from now on.
 */
void macdrv_remote_gl_forget(WineOpenGLContext *context)
{
    if (objc_getAssociatedObject(context, &remote_surface_key))
        objc_setAssociatedObject(context, &remote_surface_key, nil, OBJC_ASSOCIATION_RETAIN);
}

/***********************************************************************
 *              macdrv_remote_gl_context_attached
 *
 * Whether the context presents to a remote surface. Such a context stays current when it is made
 * current without a window: it draws to framebuffer objects either way.
 */
bool macdrv_remote_gl_context_attached(WineOpenGLContext *context)
{
    WineOpenGLContext *current = (WineOpenGLContext *)[NSOpenGLContext currentContext];

    /* Making a context current without a view takes the view from the thread's current context
       too (macdrv_make_context_current): that one is asked about as well. */
    return objc_getAssociatedObject(context, &remote_surface_key)
            || ([current isKindOfClass:[WineOpenGLContext class]] && objc_getAssociatedObject(current, &remote_surface_key));
}

static void create_surfaces(WineRemoteGLSurface *remote, int width, int height)
{
    NSDictionary *props = @{
        (id)kIOSurfaceWidth: @(width),
        (id)kIOSurfaceHeight: @(height),
        (id)kIOSurfaceBytesPerElement: @4,
        (id)kIOSurfacePixelFormat: @((unsigned int)'BGRA'),
        (id)kIOSurfaceIsGlobal: @YES,
    };
    unsigned int i;

    for (i = 0; i < REMOTE_GL_BUFFERS; i++)
    {
        if (remote->surfaces[i]) CFRelease(remote->surfaces[i]);
        remote->surfaces[i] = IOSurfaceCreate((CFDictionaryRef)props);
        /* A new IOSurface holds whatever its memory held before, other programs' pixels included,
           until the first frame is copied in; it starts black. */
        if (remote->surfaces[i] && IOSurfaceLock(remote->surfaces[i], 0, NULL) == kIOReturnSuccess)
        {
            memset(IOSurfaceGetBaseAddress(remote->surfaces[i]), 0, IOSurfaceGetAllocSize(remote->surfaces[i]));
            IOSurfaceUnlock(remote->surfaces[i], 0, NULL);
        }
    }
    remote->surfaceWidth = width;
    remote->surfaceHeight = height;
}

/* Makes a texture on each IOSurface and a framebuffer for it, in the current context. */
static BOOL create_gl_objects(WineRemoteGLSurface *remote, CGLContextObj cgl)
{
    GLint old_texture, old_draw_fbo;
    unsigned int i;
    BOOL ok = YES;

    if (remote->glContext == cgl && remote->textures[0])
    {
        glDeleteFramebuffers(REMOTE_GL_BUFFERS, remote->fbos);
        glDeleteTextures(REMOTE_GL_BUFFERS, remote->textures);
    }

    glGetIntegerv(GL_TEXTURE_BINDING_RECTANGLE, &old_texture);
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &old_draw_fbo);
    glGenTextures(REMOTE_GL_BUFFERS, remote->textures);
    glGenFramebuffers(REMOTE_GL_BUFFERS, remote->fbos);
    for (i = 0; i < REMOTE_GL_BUFFERS; i++)
    {
        CGLError err;

        glBindTexture(GL_TEXTURE_RECTANGLE, remote->textures[i]);
        err = CGLTexImageIOSurface2D(cgl, GL_TEXTURE_RECTANGLE, GL_RGBA, remote->surfaceWidth, remote->surfaceHeight,
                                     GL_BGRA, GL_UNSIGNED_INT_8_8_8_8_REV, remote->surfaces[i], 0);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, remote->fbos[i]);
        glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_RECTANGLE, remote->textures[i], 0);
        if (err != kCGLNoError || glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
            ok = NO;
    }
    glBindTexture(GL_TEXTURE_RECTANGLE, old_texture);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, old_draw_fbo);

    remote->glContext = cgl;
    remote->glWidth = remote->surfaceWidth;
    remote->glHeight = remote->surfaceHeight;
    return ok;
}

/* The size of the read framebuffer's first color attachment. */
static BOOL read_framebuffer_size(int *width, int *height)
{
    GLint type = GL_NONE, name = 0, binding = 0, w = 0, h = 0;

    glGetFramebufferAttachmentParameteriv(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                                          GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE, &type);
    glGetFramebufferAttachmentParameteriv(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                                          GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME, &name);
    if (type == GL_TEXTURE)
    {
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &binding);
        glBindTexture(GL_TEXTURE_2D, name);
        glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH, &w);
        glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_HEIGHT, &h);
        glBindTexture(GL_TEXTURE_2D, binding);
    }
    else if (type == GL_RENDERBUFFER)
    {
        glGetIntegerv(GL_RENDERBUFFER_BINDING, &binding);
        glBindRenderbuffer(GL_RENDERBUFFER, name);
        glGetRenderbufferParameteriv(GL_RENDERBUFFER, GL_RENDERBUFFER_WIDTH, &w);
        glGetRenderbufferParameteriv(GL_RENDERBUFFER, GL_RENDERBUFFER_HEIGHT, &h);
        glBindRenderbuffer(GL_RENDERBUFFER, binding);
    }
    if (w <= 0 || h <= 0) return FALSE;
    *width = w;
    *height = h;
    return TRUE;
}

/***********************************************************************
 *              macdrv_remote_gl_present
 *
 * Called with the context current, before it swaps its buffers: copies the back buffer into the
 * next IOSurface and shows that.
 */
void macdrv_remote_gl_present(WineOpenGLContext *context)
{
@autoreleasepool
{
    WineRemoteGLSurface *remote = objc_getAssociatedObject(context, &remote_surface_key);
    CGLContextObj cgl = context.CGLContextObj;
    GLint read_fbo, draw_fbo, read_buffer;
    GLboolean scissor, srgb, discard = GL_FALSE, mask[4];
    unsigned int i;
    int width, height;
    BOOL core, hidden;
    CALayer *layer = nil;

    if (!remote) return;

    @synchronized(remote)
    {
        width = remote->width;
        height = remote->height;
        hidden = remote->hidden;
        if (!remote->destroyed) layer = [remote->layer retain];
    }
    if (!layer) return;
    [layer autorelease];
    /* the frame is in the framebuffer win32u has bound for reading; the context has no other */
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &read_fbo);
    if (!read_fbo) return;

    /* The frame has the size of the framebuffer it was drawn into, which is the window's size when the
       program started the frame: the window can have another by now. */
    if (!read_framebuffer_size(&width, &height)) return;

    if (remote->surfaceWidth != width || remote->surfaceHeight != height)
        create_surfaces(remote, width, height);
    if (!remote->surfaces[0]) return;
    if ((remote->glContext != cgl || remote->glWidth != width || remote->glHeight != height) &&
        !create_gl_objects(remote, cgl))
        return;

    core = atoi((const char*)glGetString(GL_VERSION)) >= 3;
    i = remote->next;
    remote->next = (i + 1) % REMOTE_GL_BUFFERS;

    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &draw_fbo);
    glGetBooleanv(GL_COLOR_WRITEMASK, mask);
    scissor = glIsEnabled(GL_SCISSOR_TEST);
    srgb = glIsEnabled(GL_FRAMEBUFFER_SRGB);
    if (core) discard = glIsEnabled(GL_RASTERIZER_DISCARD);

    glGetIntegerv(GL_READ_BUFFER, &read_buffer);
    glReadBuffer(GL_COLOR_ATTACHMENT0);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, remote->fbos[i]);
    if (scissor) glDisable(GL_SCISSOR_TEST);
    if (srgb) glDisable(GL_FRAMEBUFFER_SRGB);
    if (discard) glDisable(GL_RASTERIZER_DISCARD);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);

    /* The back buffer is bottom-up, the IOSurface top-down. */
    glBlitFramebuffer(0, 0, width, height, 0, height, width, 0, GL_COLOR_BUFFER_BIT, GL_NEAREST);

    glColorMask(mask[0], mask[1], mask[2], mask[3]);
    if (discard) glEnable(GL_RASTERIZER_DISCARD);
    if (srgb) glEnable(GL_FRAMEBUFFER_SRGB);
    if (scissor) glEnable(GL_SCISSOR_TEST);
    glReadBuffer(read_buffer);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, read_fbo);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, draw_fbo);
    glFlush();

    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    layer.contents = (id)remote->surfaces[i];
    layer.bounds = (CGRect){CGPointZero, cgrect_mac_from_win(CGRectMake(0, 0, width, height)).size};
    layer.hidden = hidden;
    [CATransaction commit];
    [CATransaction flush];
}
}
