/*
 * WINESKIN: OpenGL buffer swaps on a context and thread of their own
 *
 * A buffer swap with a swap interval is queued on the GPU for the display's next refresh, and the GPU runs
 * nothing that the swapping context issues after it until then. A program whose frames take longer than a
 * refresh and that swaps on the context it draws with therefore runs at every second refresh, the GPU idle
 * in between (Nex Machina at 60 Hz: 32-34 frames a second, the GPU 65 % busy, against 46 and 93 % without
 * vertical sync; ~/WineskinTests/swap3).
 *
 * With a presenter the program draws into a framebuffer object (win32u's framebuffer surface). At a swap the
 * frame is copied into an IOSurface and given to the presenter's thread, which draws it into the window with
 * a context that does nothing else and swaps with the program's swap interval. The swap waits for the display
 * as any other does, and the program's context goes on with the next frame meanwhile.
 *
 * - The presenter's context has a share group of its own: two contexts of one share group making OpenGL calls
 *   at once can deadlock in macOS's engine.
 * - A frame is given to the thread only when it has issued the last one's swap, so at most one swap waits, as
 *   with a swap on the program's own context. A program that is faster than the display waits here.
 * - The presenter issues nothing to the window between a swap and the next frame: that would hold up the GPU
 *   until the refresh, the program's work included.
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
#import <IOSurface/IOSurface.h>
#import <OpenGL/OpenGL.h>
#import <OpenGL/CGLIOSurface.h>
#import <OpenGL/gl3.h>
#include <errno.h>
#include <pthread.h>
#include <sys/time.h>

#import "macdrv_cocoa.h"
#import "cocoa_app.h"
#import "cocoa_event.h"
#import "cocoa_opengl.h"

#pragma GCC diagnostic ignored "-Wdeclaration-after-statement"

/* One that the display or the presenter's last copy reads, one given to the thread, one the program's frame goes into. */
#define PRESENT_BUFFERS 3

struct present_frame
{
    IOSurfaceRef surface;   /* NULL: none */
    int width, height;      /* of the surface */
    CGRect rect;            /* the window's client area; its size is the drawable's */
    int interval;
};

struct macdrv_gl_presenter
{
    pthread_mutex_t mutex;
    pthread_cond_t cond;
    struct present_frame frame;     /* given to the thread, which takes it away once its swap is issued */
    BOOL stop;                      /* the thread is to end */
    BOOL ended;                     /* its context has left the view */
    int refs;                       /* the creator's, the thread's and those of threads that present */
    WineContentView *view;

    /* The program's side: the IOSurfaces and the OpenGL objects that draw into them, in one share group. */
    IOSurfaceRef surfaces[PRESENT_BUFFERS];
    int width, height;
    unsigned int next;
    CGLShareGroupObj draw_group;
    GLuint draw_textures[PRESENT_BUFFERS], draw_fbos[PRESENT_BUFFERS];

    /* The thread's side. */
    GLint renderer;
    WineOpenGLContext *context;
    IOSurfaceRef shown[PRESENT_BUFFERS]; /* retained; the surface of each texture */
    GLuint textures[PRESENT_BUFFERS], fbos[PRESENT_BUFFERS];
    unsigned int next_shown;
    int interval;
};

/* OpenGL objects of presenters that are gone, for the next presentation in their share group to delete: a presenter can end
 * on a thread without a context of the group. win32u's root contexts keep a group for as long as the process runs. */
struct dead_objects
{
    struct dead_objects *next;
    CGLShareGroupObj group;
    GLuint textures[PRESENT_BUFFERS], fbos[PRESENT_BUFFERS];
};
static struct dead_objects *dead_objects;
static pthread_mutex_t dead_objects_mutex = PTHREAD_MUTEX_INITIALIZER;

static void abandon_draw_objects(struct macdrv_gl_presenter *presenter)
{
    struct dead_objects *dead;

    if (presenter->draw_group && presenter->draw_textures[0] && (dead = malloc(sizeof(*dead))))
    {
        dead->group = presenter->draw_group;
        memcpy(dead->textures, presenter->draw_textures, sizeof(dead->textures));
        memcpy(dead->fbos, presenter->draw_fbos, sizeof(dead->fbos));
        pthread_mutex_lock(&dead_objects_mutex);
        dead->next = dead_objects;
        dead_objects = dead;
        pthread_mutex_unlock(&dead_objects_mutex);
    }
    memset(presenter->draw_textures, 0, sizeof(presenter->draw_textures));
    memset(presenter->draw_fbos, 0, sizeof(presenter->draw_fbos));
    presenter->draw_group = NULL;
}

/* Deletes the abandoned objects of the current context's share group. */
static void delete_dead_objects(CGLShareGroupObj group)
{
    struct dead_objects **link, *dead, *mine = NULL;

    pthread_mutex_lock(&dead_objects_mutex);
    for (link = &dead_objects; (dead = *link);)
    {
        if (dead->group != group) link = &dead->next;
        else
        {
            *link = dead->next;
            dead->next = mine;
            mine = dead;
        }
    }
    pthread_mutex_unlock(&dead_objects_mutex);
    while ((dead = mine))
    {
        mine = dead->next;
        glDeleteFramebuffers(PRESENT_BUFFERS, dead->fbos); /* 0 is ignored */
        glDeleteTextures(PRESENT_BUFFERS, dead->textures);
        free(dead);
    }
}

void macdrv_gl_presenter_retain(struct macdrv_gl_presenter *presenter)
{
    pthread_mutex_lock(&presenter->mutex);
    presenter->refs++;
    pthread_mutex_unlock(&presenter->mutex);
}

void macdrv_gl_presenter_release(struct macdrv_gl_presenter *presenter)
{
    unsigned int i;
    BOOL last;

    pthread_mutex_lock(&presenter->mutex);
    last = !--presenter->refs;
    pthread_mutex_unlock(&presenter->mutex);
    if (!last) return;

    abandon_draw_objects(presenter);
    for (i = 0; i < PRESENT_BUFFERS; i++)
    {
        if (presenter->surfaces[i]) CFRelease(presenter->surfaces[i]);
        if (presenter->shown[i]) CFRelease(presenter->shown[i]);
    }
    if (presenter->frame.surface) CFRelease(presenter->frame.surface);
    [(NSView *)presenter->view release];
    pthread_cond_destroy(&presenter->cond);
    pthread_mutex_destroy(&presenter->mutex);
    free(presenter);
}

static BOOL attach_surface(GLuint *texture, GLuint *fbo, GLenum target, IOSurfaceRef surface, int width, int height)
{
    CGLError err;

    if (!*texture) glGenTextures(1, texture);
    if (!*fbo) glGenFramebuffers(1, fbo);
    glBindTexture(GL_TEXTURE_RECTANGLE, *texture);
    err = CGLTexImageIOSurface2D(CGLGetCurrentContext(), GL_TEXTURE_RECTANGLE, GL_RGBA8, width, height,
                                 GL_BGRA, GL_UNSIGNED_INT_8_8_8_8_REV, surface, 0);
    glBindFramebuffer(target, *fbo);
    glFramebufferTexture2D(target, GL_COLOR_ATTACHMENT0, GL_TEXTURE_RECTANGLE, *texture, 0);
    return err == kCGLNoError && glCheckFramebufferStatus(target) == GL_FRAMEBUFFER_COMPLETE;
}

/* The thread's framebuffer for an IOSurface of the program's side. */
static GLuint shown_framebuffer(struct macdrv_gl_presenter *presenter, const struct present_frame *frame)
{
    unsigned int i;

    for (i = 0; i < PRESENT_BUFFERS; i++)
        if (presenter->shown[i] == frame->surface) return presenter->fbos[i];

    i = presenter->next_shown;
    presenter->next_shown = (i + 1) % PRESENT_BUFFERS;
    if (presenter->shown[i]) CFRelease(presenter->shown[i]);
    presenter->shown[i] = NULL;
    if (!attach_surface(&presenter->textures[i], &presenter->fbos[i], GL_READ_FRAMEBUFFER, frame->surface,
                        frame->width, frame->height))
        return 0;
    presenter->shown[i] = (IOSurfaceRef)CFRetain(frame->surface);
    return presenter->fbos[i];
}

static WineOpenGLContext *create_context(GLint renderer)
{
    CGLPixelFormatAttribute attribs[] =
    {
        kCGLPFADoubleBuffer, kCGLPFAAccelerated, kCGLPFANoRecovery,
        kCGLPFAColorSize, (CGLPixelFormatAttribute)24,
        kCGLPFAOpenGLProfile, (CGLPixelFormatAttribute)kCGLOGLPVersion_3_2_Core,
        kCGLPFARendererID, (CGLPixelFormatAttribute)renderer,
        (CGLPixelFormatAttribute)0
    };
    WineOpenGLContext *context = nil;
    CGLPixelFormatObj format = NULL;
    CGLContextObj cgl = NULL;
    GLint count;

    if (CGLChoosePixelFormat(attribs, &format, &count) || !format) return nil;
    if (!CGLCreateContext(format, NULL, &cgl) && cgl)
    {
        context = macdrv_create_opengl_context(cgl);
        CGLReleaseContext(cgl); /* the Cocoa context keeps it */
    }
    CGLReleasePixelFormat(format);
    return context;
}

static void show_frame(struct macdrv_gl_presenter *presenter, const struct present_frame *frame)
{
    GLsizei width = frame->rect.size.width, height = frame->rect.size.height;
    GLuint fbo;

    if (presenter->interval != frame->interval)
    {
        GLint interval = frame->interval;

        CGLSetParameter([presenter->context CGLContextObj], kCGLCPSwapInterval, &interval);
        macdrv_set_opengl_context_swap_interval(presenter->context, interval, 0);
        presenter->interval = interval;
    }

    macdrv_make_context_current(presenter->context, presenter->view, frame->rect);
    if ((fbo = shown_framebuffer(presenter, frame)))
    {
        glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
        /* a view that isn't on screen yet gives the context no drawable */
        if (glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE)
            glBlitFramebuffer(0, 0, frame->width, frame->height, 0, 0, width, height, GL_COLOR_BUFFER_BIT,
                              frame->width == width && frame->height == height ? GL_NEAREST : GL_LINEAR);
    }
    macdrv_flush_opengl_context(presenter->context);
}

static void *presenter_thread(void *arg)
{
    struct macdrv_gl_presenter *presenter = arg;

    pthread_setname_np("wine-gl-presenter");

    @autoreleasepool { presenter->context = create_context(presenter->renderer); }

    pthread_mutex_lock(&presenter->mutex);
    for (;;)
    {
        struct present_frame frame;

        while (!presenter->stop && !presenter->frame.surface) pthread_cond_wait(&presenter->cond, &presenter->mutex);
        if (presenter->stop) break;
        frame = presenter->frame;
        pthread_mutex_unlock(&presenter->mutex);

        @autoreleasepool { if (presenter->context) show_frame(presenter, &frame); }

        pthread_mutex_lock(&presenter->mutex);
        CFRelease(presenter->frame.surface);
        presenter->frame.surface = NULL;
        pthread_cond_broadcast(&presenter->cond);
    }
    pthread_mutex_unlock(&presenter->mutex);

    @autoreleasepool
    {
        if (presenter->context)
        {
            macdrv_make_context_current(presenter->context, NULL, CGRectNull);
            macdrv_dispose_opengl_context(presenter->context);
            presenter->context = nil;
        }
    }

    pthread_mutex_lock(&presenter->mutex);
    presenter->ended = TRUE;
    pthread_cond_broadcast(&presenter->cond);
    pthread_mutex_unlock(&presenter->mutex);
    macdrv_gl_presenter_release(presenter);
    return NULL;
}

/* Waits on the presenter's condition, with its mutex held, for at most half a second from *end's first use;
 * FALSE when that has passed. */
static BOOL wait_presenter(struct macdrv_gl_presenter *presenter, struct timespec *end)
{
    if (!end->tv_sec)
    {
        struct timeval now;

        gettimeofday(&now, NULL);
        end->tv_sec = now.tv_sec + (now.tv_usec + 500000) / 1000000;
        end->tv_nsec = (now.tv_usec + 500000) % 1000000 * 1000;
    }
    return pthread_cond_timedwait(&presenter->cond, &presenter->mutex, end) != ETIMEDOUT;
}

/***********************************************************************
 *              macdrv_gl_presenter_create
 *
 * Creates the presenter for a view. Called with a context of the program's current, whose renderer the
 * presenter's context uses, or without one.
 */
struct macdrv_gl_presenter *macdrv_gl_presenter_create(WineContentView *view)
{
    struct macdrv_gl_presenter *presenter;
    CGLContextObj cgl = CGLGetCurrentContext();
    pthread_attr_t attr;
    pthread_t thread;
    GLint screen = 0;
    int err;

    if (!(presenter = calloc(1, sizeof(*presenter)))) return NULL;
    pthread_mutex_init(&presenter->mutex, NULL);
    pthread_cond_init(&presenter->cond, NULL);
    presenter->refs = 2;
    presenter->view = (WineContentView *)[(NSView *)view retain];
    presenter->interval = -1;
    if (!cgl || CGLGetVirtualScreen(cgl, &screen) ||
        CGLDescribePixelFormat(CGLGetPixelFormat(cgl), screen, kCGLPFARendererID, &presenter->renderer))
    {
        /* the renderer of the main display, as a new context without a choice gets it */
        CGLRendererInfoObj info;
        GLint count;

        if (!CGLQueryRendererInfo(CGDisplayIDToOpenGLDisplayMask(CGMainDisplayID()), &info, &count))
        {
            CGLDescribeRenderer(info, 0, kCGLRPRendererID, &presenter->renderer);
            CGLDestroyRendererInfo(info);
        }
    }

    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    err = pthread_create(&thread, &attr, presenter_thread, presenter);
    pthread_attr_destroy(&attr);
    if (err)
    {
        presenter->refs = 1;
        macdrv_gl_presenter_release(presenter);
        return NULL;
    }
    return presenter;
}

/***********************************************************************
 *              macdrv_gl_presenter_destroy
 *
 * Ends the presenter's thread and waits until its context has left the view (not without end: the thread
 * keeps the view, and a frame of it can need the main thread). Takes the creator's reference; a thread
 * that presents meanwhile has its own.
 */
void macdrv_gl_presenter_destroy(struct macdrv_gl_presenter *presenter)
{
    struct timespec end = {0};

    if (!presenter) return;
    pthread_mutex_lock(&presenter->mutex);
    presenter->stop = TRUE;
    pthread_cond_broadcast(&presenter->cond);
    while (!presenter->ended && wait_presenter(presenter, &end)) /* nothing */;
    pthread_mutex_unlock(&presenter->mutex);
    macdrv_gl_presenter_release(presenter);
}

/***********************************************************************
 *              macdrv_gl_presenter_make_current
 *
 * Makes the context current without a drawable: the window is the presenter's.
 */
void macdrv_gl_presenter_make_current(WineOpenGLContext *context)
{
@autoreleasepool
{
    if ([context view] || [context latentView]) macdrv_make_context_current(context, NULL, CGRectNull);
    [context makeCurrentContext];
}
}

static BOOL update_surfaces(struct macdrv_gl_presenter *presenter, CGLContextObj cgl, int width, int height)
{
    GLint texture;
    unsigned int i;
    BOOL ok = TRUE, resized = presenter->width != width || presenter->height != height;
    CGLShareGroupObj group = CGLGetShareGroup(cgl);

    if (!resized && presenter->draw_group == group) return presenter->surfaces[0] != NULL;

    if (resized)
    {
        NSDictionary *props = @{
            (id)kIOSurfaceWidth: @(width),
            (id)kIOSurfaceHeight: @(height),
            (id)kIOSurfaceBytesPerElement: @4,
            (id)kIOSurfacePixelFormat: @((unsigned int)'BGRA'),
        };

        for (i = 0; i < PRESENT_BUFFERS; i++)
        {
            if (presenter->surfaces[i]) CFRelease(presenter->surfaces[i]);
            presenter->surfaces[i] = IOSurfaceCreate((CFDictionaryRef)props);
        }
        presenter->width = width;
        presenter->height = height;
    }
    if (presenter->draw_group != group)
    {
        abandon_draw_objects(presenter);
        presenter->draw_group = group;
    }
    delete_dead_objects(group);

    glGetIntegerv(GL_TEXTURE_BINDING_RECTANGLE, &texture);
    for (i = 0; i < PRESENT_BUFFERS && ok; i++)
        ok = presenter->surfaces[i] && attach_surface(&presenter->draw_textures[i], &presenter->draw_fbos[i],
                                                     GL_DRAW_FRAMEBUFFER, presenter->surfaces[i], width, height);
    glBindTexture(GL_TEXTURE_RECTANGLE, texture);
    if (!ok)
    {
        /* tried again at the next frame */
        if (presenter->surfaces[0]) CFRelease(presenter->surfaces[0]);
        presenter->surfaces[0] = NULL;
        presenter->width = presenter->height = 0;
    }
    return ok;
}

/***********************************************************************
 *              macdrv_gl_presenter_present
 *
 * Called with the context current and the frame in the framebuffer bound for reading: copies the frame and
 * gives it to the presenter's thread, waiting until the thread has issued the last frame's swap.
 */
void macdrv_gl_presenter_present(struct macdrv_gl_presenter *presenter, WineOpenGLContext *context,
                                 CGRect rect, int interval)
{
@autoreleasepool
{
    GLint read_fbo, draw_fbo, read_buffer;
    GLboolean scissor, srgb, discard = GL_FALSE, mask[4];
    struct timespec end = {0};
    unsigned int i;
    int width, height;
    BOOL idle = TRUE;

    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &read_fbo);
    if (!read_fbo || !macdrv_read_framebuffer_size(&width, &height)) return;
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &draw_fbo);
    if (!update_surfaces(presenter, [context CGLContextObj], width, height))
    {
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, draw_fbo);
        return;
    }

    i = presenter->next;
    presenter->next = (i + 1) % PRESENT_BUFFERS;

    glGetBooleanv(GL_COLOR_WRITEMASK, mask);
    scissor = glIsEnabled(GL_SCISSOR_TEST);
    srgb = glIsEnabled(GL_FRAMEBUFFER_SRGB);
    if (atoi((const char *)glGetString(GL_VERSION)) >= 3) discard = glIsEnabled(GL_RASTERIZER_DISCARD);
    glGetIntegerv(GL_READ_BUFFER, &read_buffer);

    glReadBuffer(GL_COLOR_ATTACHMENT0);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, presenter->draw_fbos[i]);
    if (scissor) glDisable(GL_SCISSOR_TEST);
    if (srgb) glDisable(GL_FRAMEBUFFER_SRGB);
    if (discard) glDisable(GL_RASTERIZER_DISCARD);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glBlitFramebuffer(0, 0, width, height, 0, 0, width, height, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    glColorMask(mask[0], mask[1], mask[2], mask[3]);
    if (discard) glEnable(GL_RASTERIZER_DISCARD);
    if (srgb) glEnable(GL_FRAMEBUFFER_SRGB);
    if (scissor) glEnable(GL_SCISSOR_TEST);
    glReadBuffer(read_buffer);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, draw_fbo);

    /* The frame's commands must be on their way to the GPU before the presenter's: the GPU then runs them in
     * that order. The flush is queued with the multithreaded engine; glGetError() answers once it is done. */
    glFlush();
    glGetError();

    pthread_mutex_lock(&presenter->mutex);
    while (presenter->frame.surface && !presenter->stop && idle) idle = wait_presenter(presenter, &end);
    if (!presenter->frame.surface && !presenter->stop)
    {
        presenter->frame.surface = (IOSurfaceRef)CFRetain(presenter->surfaces[i]);
        presenter->frame.width = width;
        presenter->frame.height = height;
        presenter->frame.rect = rect;
        presenter->frame.interval = interval;
        pthread_cond_broadcast(&presenter->cond);
    }
    pthread_mutex_unlock(&presenter->mutex);
}
}
