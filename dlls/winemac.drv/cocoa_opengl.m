/*
 * MACDRV Cocoa OpenGL code
 *
 * Copyright 2012, 2013 Ken Thomases for CodeWeavers Inc.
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

#import "cocoa_opengl.h"
#include <mach/mach_time.h> /* WINESKIN */
#include <pthread.h> /* WINESKIN */
#include <CoreVideo/CoreVideo.h> /* WINESKIN */
#include <OpenGL/CGLContext.h> /* WINESKIN */
#import "cocoa_window.h" /* WINESKIN */

#include "cocoa_app.h"
#include "cocoa_event.h"

#pragma GCC diagnostic ignored "-Wdeclaration-after-statement"

WINE_DEFAULT_DEBUG_CHANNEL(macdrv); /* WINESKIN */


/* WINESKIN: the time of a display's latest refresh, kept by a display link of its own that runs from
   the first paced buffer swap on the display (-[WineOpenGLContext wine_paceToDisplay:]) on. */
struct display_refresh
{
    CGDirectDisplayID display;
    CVDisplayLinkRef link;
    uint64_t last;   /* mach_absolute_time() of the latest refresh, 0 until the first */
    uint64_t period; /* the refresh period in mach_absolute_time() units */
};

#define MAX_REFRESH_DISPLAYS 16
static struct display_refresh display_refreshes[MAX_REFRESH_DISPLAYS];
static unsigned int display_refresh_count;
static pthread_mutex_t display_refresh_mutex = PTHREAD_MUTEX_INITIALIZER;

static CVReturn display_refresh_callback(CVDisplayLinkRef link, const CVTimeStamp *now, const CVTimeStamp *output,
                                         CVOptionFlags flags, CVOptionFlags *flags_out, void *context)
{
    struct display_refresh *refresh = context;

    if (now->videoTimeScale > 0 && now->videoRefreshPeriod > 0)
    {
        static mach_timebase_info_data_t timebase;
        uint64_t period;

        if (!timebase.denom) mach_timebase_info(&timebase);
        period = (uint64_t)((double)now->videoRefreshPeriod / now->videoTimeScale * 1e9 * timebase.denom / timebase.numer);
        /* under the mutex: a 64-bit atomic store is a library call in a 32-bit process, and with OS X 10.9's
           library the values never arrived (the pacing then ran on its timer, at 58 frames a second) */
        pthread_mutex_lock(&display_refresh_mutex);
        refresh->period = period;
        refresh->last = now->hostTime;
        pthread_mutex_unlock(&display_refresh_mutex);
    }
    return kCVReturnSuccess;
}

/* The latest refresh of a display and the refresh period; FALSE while they aren't known. */
static BOOL get_display_refresh(CGDirectDisplayID display, uint64_t *last, uint64_t *period)
{
    struct display_refresh *refresh = NULL;
    unsigned int i;

    pthread_mutex_lock(&display_refresh_mutex);
    for (i = 0; i < display_refresh_count; i++)
    {
        if (display_refreshes[i].display == display)
        {
            refresh = &display_refreshes[i];
            break;
        }
    }
    if (!refresh && display_refresh_count < MAX_REFRESH_DISPLAYS)
    {
        CVDisplayLinkRef link;

        if (CVDisplayLinkCreateWithCGDisplay(display, &link) == kCVReturnSuccess)
        {
            refresh = &display_refreshes[display_refresh_count++];
            refresh->display = display;
            refresh->link = link;
            if (CVDisplayLinkSetOutputCallback(link, display_refresh_callback, refresh) != kCVReturnSuccess ||
                CVDisplayLinkStart(link) != kCVReturnSuccess)
                WARN("couldn't start a display link for display %u\n", display);
        }
    }
    if (refresh)
    {
        *last = refresh->last;
        *period = refresh->period;
    }
    pthread_mutex_unlock(&display_refresh_mutex);

    return refresh && *last && *period;
}


@interface WineOpenGLContext ()
@property (nullable, weak) NSView *view;    /* redeclare this to avoid NSOpenGLContext's deprecation warnings */

    + (NSView*) dummyView;
    - (void) wine_updateBackingSize:(const CGSize*)size;
    - (void) wine_reattach; /* WINESKIN */
    - (void) wine_waitIfRefusedByView:(NSView*)view; /* WINESKIN */

@end


@implementation WineOpenGLContext
@dynamic view;
@synthesize latentView, needsUpdate, needsReattach;
@synthesize backingSizeEnabled; /* WINESKIN */
@synthesize lastFlushTime; /* WINESKIN */
@synthesize pacesSwaps; /* WINESKIN */
@synthesize hostSwapInterval; /* WINESKIN */
@synthesize swapInterval; /* WINESKIN */

    - (void) dealloc
    {
        [[self view] release];
        [latentView release];
        [super dealloc];
    }

    + (NSView*) dummyView
    {
        static NSWindow* dummyWindow;
        static NSView* dummyWindowContentView;
        static dispatch_once_t once;

        dispatch_once(&once, ^{
            OnMainThread(^{
                dummyWindow = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 100, 100)
                                                          styleMask:NSWindowStyleMaskBorderless
                                                            backing:NSBackingStoreBuffered
                                                              defer:NO];
                dummyWindowContentView = dummyWindow.contentView;
            });
        });

        return dummyWindowContentView;
    }

    // Normally, we take care that disconnecting a context from a view doesn't
    // destroy that view's GL surface (see -clearDrawableLeavingSurfaceOnScreen).
    // However, if we're using a surface backing size and that size changes, we
    // need to destroy and recreate the surface or we get weird behavior.
    - (void) resetSurfaceIfBackingSizeChanged
    {
        int view_backing[2];
        if (macdrv_get_view_backing_size((WineContentView *)self.view, view_backing) &&
            (view_backing[0] != backing_size[0] || view_backing[1] != backing_size[1]))
        {
            view_backing[0] = backing_size[0];
            view_backing[1] = backing_size[1];
            macdrv_set_view_backing_size((WineContentView *)self.view, view_backing);

            NSView* save = self.view;
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
            if ([NSThread isMainThread])
            {
                [super clearDrawable];
                [super setView:save];
            }
            else OnMainThread(^{
                [super clearDrawable];
                [super setView:save];
            });
            /* WINESKIN: the next -wine_updateBackingSize: sets and enables the size again, whatever
             * became of it with the drawable. */
            backingSizeEnabled = NO;
#pragma clang diagnostic pop
        }
    }

    /* This is a no-op if either dimension of the size is zero. */
    - (void) wine_updateBackingSize:(const CGSize*)size
    {
        GLint enabled;

        if (size)
        {
            if (size->width == 0 || size->height == 0)
                return;

            /* WINESKIN: see backingSizeEnabled. Without the multithreaded engine the context is asked, as
             * it costs nothing then and also sees what other code (a display mode change) did to the size. */
            if (!mpEngineKnown)
            {
                GLint mp = 0;

                if (CGLIsEnabled(self.CGLContextObj, kCGLCEMPEngine, &mp) != kCGLNoError)
                    mp = 0;
                mpEngine = mp != 0;
                mpEngineKnown = YES;
            }
            if (mpEngine)
                enabled = backingSizeEnabled;
            else if (CGLIsEnabled(self.CGLContextObj, kCGLCESurfaceBackingSize, &enabled) != kCGLNoError)
                enabled = 0;

            if (!enabled || backing_size[0] != size->width || backing_size[1] != size->height)
            {
                backing_size[0] = size->width;
                backing_size[1] = size->height;
                CGLSetParameter(self.CGLContextObj, kCGLCPSurfaceBackingSize, backing_size);
            }

            if (!enabled)
                CGLEnable(self.CGLContextObj, kCGLCESurfaceBackingSize);
            backingSizeEnabled = YES; /* WINESKIN */

            [self resetSurfaceIfBackingSizeChanged];
        }
        else
        {
            backing_size[0] = 0;
            backing_size[1] = 0;

            if (CGLIsEnabled(self.CGLContextObj, kCGLCESurfaceBackingSize, &enabled) == kCGLNoError && enabled)
               CGLDisable(self.CGLContextObj, kCGLCESurfaceBackingSize);
            backingSizeEnabled = NO; /* WINESKIN */
        }
    }

    /* WINESKIN: a context with a swap interval swaps its buffers at most once in that many refreshes of the
       display, as a presentation with vertical sync does on Windows: before a swap it waits, if need be,
       until that many refreshes have begun since the refresh during which it last swapped.

       A swap with the context's own swap interval waits for the display itself, and what is shown is
       whole frames. That is how a swap interval works, except while a window animates into or out of its
       full-screen Space: macOS shows a picture of it then and a buffer swap returns at once, so a program
       presenting with vertical sync would run at thousands of frames a second for the second and a half
       the animation takes; the context paces its swaps meanwhile.

       With PacedVerticalSync (off unless set on) the context's own swap interval is 0 in a window that
       does not cover its screen (-[WineWindow wine_updateCoversScreen]) and the context paces its swaps
       there too. A swap with an interval makes the multithreaded OpenGL engine wait for the display
       inside the swap, and every call that waits for the engine (glFlush() before OpenCL takes OpenGL
       objects, queries, maps) waits with it; paced, a frame that takes longer than a refresh is swapped
       when it is done (The Witness in a window: 50.3 frames a second paced, 46.6 with the swap interval).
       But a swap between two refreshes reaches the display between them: the picture tears, in a window
       as on a covered screen. */
    - (void) wine_paceToDisplay:(CGDirectDisplayID)display
    {
        int interval = self.swapInterval;
        uint64_t last, period, allowed, now;
        mach_timebase_info_data_t timebase;

        if (interval <= 0 || !self.lastFlushTime) return;

        mach_timebase_info(&timebase);
        if (get_display_refresh(display, &last, &period))
        {
            /* the start of the refresh during which the context last swapped */
            int64_t since = (int64_t)(self.lastFlushTime - last);
            int64_t refreshes = since >= 0 ? since / (int64_t)period : -((-since + (int64_t)period - 1) / (int64_t)period);

            /* a quarter of a millisecond into the refresh: the swap is shown at the refresh after */
            allowed = last + (refreshes + interval) * period + 250000ull * timebase.denom / timebase.numer;
        }
        else
        {
            double refresh = 0;
            CGDisplayModeRef mode;

            if ((mode = CGDisplayCopyDisplayMode(display)))
            {
                refresh = CGDisplayModeGetRefreshRate(mode);
                CGDisplayModeRelease(mode);
            }
            if (refresh <= 0) refresh = 60;
            allowed = self.lastFlushTime + (uint64_t)(interval / refresh * 1e9) * timebase.denom / timebase.numer;
        }

        now = mach_absolute_time();
        if (now < allowed) mach_wait_until(allowed);
    }

    - (void) setView:(NSView*)newView
    {
        NSView* oldView = [self view];
        if ([NSThread isMainThread])
            [super setView:newView];
        else OnMainThread(^{
            [super setView:newView];
        });
        /* WINESKIN: a view that refuses the context ("invalid drawable") leaves it on its
           old view, which keeps its reference. */
        if ([self view] != oldView)
        {
            [[self view] retain];
            [oldView release];
        }
        /* WINESKIN: a new drawable may come without the backing size (see backingSizeEnabled). */
        backingSizeEnabled = NO;
    }

    - (void) clearDrawable
    {
        NSView* oldView = [self view];
        if ([NSThread isMainThread])
            [super clearDrawable];
        else OnMainThread(^{
            [super clearDrawable];
        });
        if ([self view] != oldView)
            [oldView release];

        [self wine_updateBackingSize:NULL];
    }

    /* On at least some versions of Mac OS X, -[NSOpenGLContext clearDrawable] has the
       undesirable side effect of ordering the view's GL surface off-screen.  This isn't
       done when just changing the context's view to a different view (which I would
       think would be analogous, since the old view and surface end up without a
       context attached).  So, we finesse things by first setting the context's view to
       a different view (the content view of an off-screen window) and then letting the
       original implementation proceed. */
    - (void) clearDrawableLeavingSurfaceOnScreen
    {
        [self setView:[[self class] dummyView]];
        [self clearDrawable];
    }

    /* WINESKIN: on 10.9 a context that -clearDrawable detached from its view and that is then
       attached to the same view again draws into a surface that doesn't follow the view: the
       drawing shows scaled down at the screen's top-left corner, over the view's last frame.
       Moving the context to the off-screen dummy view and back gives the view a working surface,
       as -[WineOpenGLContext setView:] does when a context changes views. A context without a view
       of its own has nothing to reattach; it attaches through its latent view. */
    - (void) wine_reattach
    {
        NSView* view = [[self.view retain] autorelease];

        if (!view || view == [[self class] dummyView])
            return;
        [self setView:[[self class] dummyView]];
        self.view = view;
        [self wine_waitIfRefusedByView:view];
    }

    /* WINESKIN: a view whose window has no drawable yet (off the active Space, or still entering a
       full-screen Space) refuses a context ("invalid drawable"), which -setView: then leaves where it
       was: on the off-screen dummy view, or on no view. Such a context leaves the dummy view and waits
       for the view as its latent view; -[WineContentView wine_reattachGLContextsOfTree] attaches it
       when the window is visible. */
    - (void) wine_waitIfRefusedByView:(NSView*)view
    {
        if (self.view == view)
            return;
        if (self.view)
            [self clearDrawable];
        self.latentView = view;
    }

    - (void) removeFromViews:(BOOL)removeViews
    {
        if ([self view])
        {
            /* WINESKIN: the dummy view holds no contexts of its own. */
            if ([self view] != [[self class] dummyView])
                macdrv_remove_view_opengl_context((WineContentView *)[self view], self);
            if (removeViews)
                [self clearDrawableLeavingSurfaceOnScreen];
        }
        if ([self latentView])
        {
            macdrv_remove_view_opengl_context((WineContentView *)[self latentView], self);
            if (removeViews)
                [self setLatentView:nil];
        }
        needsUpdate = FALSE;
        needsReattach = FALSE;
    }

@end


/***********************************************************************
 *              macdrv_create_opengl_context
 *
 * Returns a Cocoa OpenGL context created from a CoreGL context.  The
 * caller is responsible for calling macdrv_dispose_opengl_context()
 * when done with the context object.
 */
WineOpenGLContext *macdrv_create_opengl_context(void* cglctx)
{
@autoreleasepool
{
    WineOpenGLContext *context = [[WineOpenGLContext alloc] initWithCGLContextObj:cglctx];

    /* WINESKIN: 10.9's NVIDIA driver resolves a multisample framebuffer with glBlitFramebuffer() to one sample of each
       pixel instead of their average in a context that never had a drawable, unless the last thing it drew was
       multisampled (~/WineskinTests/swap3/msdrawable3.m). A context can work without one: its window's frames are
       shown by a presenter (cocoa_present_gl.m), or the window isn't on screen yet. One that had a drawable before its
       first use resolves as it should from then on. */
    [context clearDrawableLeavingSurfaceOnScreen];
    return context;
}
}

/***********************************************************************
 *              macdrv_dispose_opengl_context
 *
 * Destroys a Cocoa OpenGL context previously created by
 * macdrv_create_opengl_context();
 */
void macdrv_dispose_opengl_context(WineOpenGLContext *context)
{
@autoreleasepool
{
    [context removeFromViews:YES];
    [context release];
}
}

/***********************************************************************
 *              macdrv_context_backing_size_disabled
 *
 * WINESKIN: the caller disabled kCGLCESurfaceBackingSize on the context.
 */
void macdrv_context_backing_size_disabled(WineOpenGLContext *c)
{
    c.backingSizeEnabled = NO;
}

/***********************************************************************
 *              macdrv_make_context_current
 */
void macdrv_make_context_current(WineOpenGLContext *context, WineContentView *view, CGRect r)
{
@autoreleasepool
{
    if (context && view)
    {
        if (view == (WineContentView *)[context view] || view == (WineContentView *)[context latentView])
        {
            /* WINESKIN: a context still waiting for its view to come on screen attaches once the
               view is there (macdrv_attach_pending_view_opengl_context). */
            if (view == (WineContentView *)[context latentView] && !context.needsUpdate)
                macdrv_attach_pending_view_opengl_context(view, context);
            [context wine_updateBackingSize:&r.size];
            macdrv_update_opengl_context(context);
        }
        else
        {
            [context removeFromViews:NO];
            macdrv_add_view_opengl_context(view, context);

            if (context.needsUpdate)
            {
                context.needsUpdate = FALSE;
                context.needsReattach = FALSE;
                if (context.view)
                    [context setView:[[context class] dummyView]];
                [context wine_updateBackingSize:&r.size];
                [context setView:(NSView *)view];
                [context setLatentView:nil];
                [context wine_waitIfRefusedByView:(NSView *)view];
                [context resetSurfaceIfBackingSizeChanged];
            }
            else
            {
                if ([context view])
                    [context clearDrawableLeavingSurfaceOnScreen];
                [context wine_updateBackingSize:&r.size];
                [context setLatentView:(NSView *)view];
            }
        }

        [context makeCurrentContext];
        macdrv_update_opengl_context(context); /* WINESKIN: its waiting view; see there */
    }
    else
    {
        WineOpenGLContext* currentContext = (WineOpenGLContext*)[WineOpenGLContext currentContext];

        if ([currentContext isKindOfClass:[WineOpenGLContext class]])
        {
            [WineOpenGLContext clearCurrentContext];
            if (currentContext != context)
                [currentContext removeFromViews:YES];
        }

        if (context)
            [context removeFromViews:YES];
    }
}
}

/***********************************************************************
 *              macdrv_update_opengl_context
 */
void macdrv_update_opengl_context(WineOpenGLContext *context)
{
@autoreleasepool
{
    /* WINESKIN: a context gets its waiting view on the thread it is current on (the next time it is
     * made current or flushed there), where its viewport can be kept; see below. */
    if (context.needsUpdate && context.latentView && [NSOpenGLContext currentContext] != context)
        return;
    if (context.needsUpdate)
    {
        BOOL reattach = context.needsReattach;
        /* WINESKIN: the GL sets a context's viewport and scissor box to the size of a drawable it gets
         * anew, and a drawable can come after the program began to use the context: both stay as the
         * program (or the context's initialization, for the window's size in Windows pixels) left
         * them. The drawable's own size differs from the window's in an emulated display mode. */
        CGLContextObj cgl = [NSOpenGLContext currentContext] == context ? [context CGLContextObj] : NULL;
        GLint viewport[4], scissor[4];

        if (cgl)
        {
            cgl->disp.get_integerv(cgl->rend, 0x0BA2 /* GL_VIEWPORT */, viewport);
            cgl->disp.get_integerv(cgl->rend, 0x0C10 /* GL_SCISSOR_BOX */, scissor);
        }
        context.needsUpdate = FALSE;
        context.needsReattach = FALSE;
        if (context.latentView)
        {
            NSView* view = [[context.latentView retain] autorelease];

            [context setView:view];
            context.latentView = nil;
            [context wine_waitIfRefusedByView:view];

            [context resetSurfaceIfBackingSizeChanged];
        }
        else
        {
            if (reattach)
            {
                /* WINESKIN: see -wine_reattach. */
                // NSView* view = [[context.view retain] autorelease];
                // [context clearDrawableLeavingSurfaceOnScreen];
                // context.view = view;
                [context wine_reattach];
            }
            /* WINESKIN: -[WineContentView viewWillDraw] updates its pending contexts on the main thread. */
            else if ([NSThread isMainThread])
                [context update];
            else OnMainThread(^{
                [context update];
            });
            /* WINESKIN: an update may leave the drawable without the backing size (see backingSizeEnabled). */
            context.backingSizeEnabled = NO;
            [context resetSurfaceIfBackingSizeChanged];
        }
        if (cgl)
        {
            cgl->disp.viewport(cgl->rend, viewport[0], viewport[1], viewport[2], viewport[3]);
            cgl->disp.scissor(cgl->rend, scissor[0], scissor[1], scissor[2], scissor[3]);
        }
    }
}
}

/***********************************************************************
 *              macdrv_flush_opengl_context
 *
 * Performs an implicit glFlush() and then swaps the back buffer to the
 * front (if the context is double-buffered).
 */
void macdrv_flush_opengl_context(WineOpenGLContext *context)
{
@autoreleasepool
{
    WineWindow *window; /* WINESKIN */

    macdrv_update_opengl_context(context);
    macdrv_remote_gl_present(context); /* WINESKIN: see cocoa_remote_gl.m */

    /* WINESKIN: see -[WineOpenGLContext wine_paceToDisplay:]. */
    window = (WineWindow*)[context.view window];
    if ([window isKindOfClass:[WineWindow class]])
    {
        CGDirectDisplayID display = [window wine_fullScreenTransitionDisplay];

        /* a paced context in a window that covers its screen swaps with its swap interval */
        if (context.pacesSwaps)
        {
            GLint interval = window.wine_coversScreen ? context.swapInterval : 0;

            if (interval != context.hostSwapInterval &&
                CGLSetParameter([context CGLContextObj], kCGLCPSwapInterval, &interval) == kCGLNoError)
                context.hostSwapInterval = interval;
        }
        if (!display && context.pacesSwaps && !context.hostSwapInterval && !(display = window.wine_display))
            display = CGMainDisplayID();
        if (display) [context wine_paceToDisplay:display];
    }
    else
        window = nil;

    [context flushBuffer];

    /* WINESKIN: see -[WineWindow wine_openGLContentDrawn]. */
    if (window) [window wine_openGLContentDrawn];
    context.lastFlushTime = mach_absolute_time();
}
}

/* WINESKIN: see -[WineOpenGLContext wine_paceToDisplay:]. */
void macdrv_set_opengl_context_swap_interval(WineOpenGLContext *context, int interval, int paced)
{
    context.swapInterval = interval;
    context.pacesSwaps = paced;
    context.hostSwapInterval = paced ? 0 : interval;
}
