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
#import "cocoa_window.h" /* WINESKIN */

#include "cocoa_app.h"
#include "cocoa_event.h"

#pragma GCC diagnostic ignored "-Wdeclaration-after-statement"


@interface WineOpenGLContext ()
@property (retain, nonatomic) NSView* latentView;
@property (nullable, weak) NSView *view;    /* redeclare this to avoid NSOpenGLContext's deprecation warnings */

    + (NSView*) dummyView;
    - (void) wine_updateBackingSize:(const CGSize*)size;
    - (void) wine_reattach; /* WINESKIN */

@end


@implementation WineOpenGLContext
@dynamic view;
@synthesize latentView, needsUpdate, needsReattach;
@synthesize backingSizeEnabled; /* WINESKIN */
@synthesize lastFlushTime; /* WINESKIN */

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

    /* WINESKIN: while a window animates into or out of its full-screen Space, macOS shows a picture of it and
       a buffer swap doesn't wait for the display, whatever the swap interval: a program presenting with
       vertical sync runs at thousands of frames a second for the second and a half the animation takes. A
       context with a swap interval waits then until its interval of display refreshes has passed since its
       last swap, as a presentation with vertical sync does on Windows. */
    - (void) wine_paceToDisplay:(NSWindow*)window
    {
        GLint interval = 0;
        double refresh = 0;
        CGDirectDisplayID display = CGMainDisplayID();
        NSNumber *number = [[[window screen] deviceDescription] objectForKey:@"NSScreenNumber"];
        CGDisplayModeRef mode;
        mach_timebase_info_data_t timebase;
        uint64_t period, elapsed;

        if (!self.lastFlushTime || CGLGetParameter(self.CGLContextObj, kCGLCPSwapInterval, &interval) != kCGLNoError ||
            interval <= 0)
            return;
        if (number) display = [number unsignedIntValue];
        if ((mode = CGDisplayCopyDisplayMode(display)))
        {
            refresh = CGDisplayModeGetRefreshRate(mode);
            CGDisplayModeRelease(mode);
        }
        if (refresh <= 0) refresh = 60;

        mach_timebase_info(&timebase);
        period = (uint64_t)(interval / refresh * 1e9) * timebase.denom / timebase.numer;
        elapsed = mach_absolute_time() - self.lastFlushTime;
        if (elapsed < period)
            usleep((useconds_t)((period - elapsed) * timebase.numer / timebase.denom / 1000));
    }

    - (void) setView:(NSView*)newView
    {
        NSView* oldView = [self view];
        if ([NSThread isMainThread])
            [super setView:newView];
        else OnMainThread(^{
            [super setView:newView];
        });
        [newView retain];
        [oldView release];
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
       as -[WineOpenGLContext setView:] does when a context changes views. */
    - (void) wine_reattach
    {
        NSView* view = [[self.view retain] autorelease];

        [self setView:[[self class] dummyView]];
        self.view = view;
    }

    - (void) removeFromViews:(BOOL)removeViews
    {
        if ([self view])
        {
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
    return [[WineOpenGLContext alloc] initWithCGLContextObj:cglctx];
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
    if (context.needsUpdate)
    {
        BOOL reattach = context.needsReattach;
        context.needsUpdate = FALSE;
        context.needsReattach = FALSE;
        if (context.latentView)
        {
            [context setView:context.latentView];
            context.latentView = nil;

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
    macdrv_update_opengl_context(context);
    macdrv_remote_gl_present(context); /* WINESKIN: see cocoa_remote_gl.m */
    [context flushBuffer];

    /* WINESKIN: see -[WineWindow wine_openGLContentDrawn] and -[WineOpenGLContext wine_paceToDisplay:]. */
    {
        WineWindow *window = (WineWindow*)[context.view window];
        if ([window isKindOfClass:[WineWindow class]])
        {
            [window wine_openGLContentDrawn];
            if ([window wine_inFullScreenTransition]) [context wine_paceToDisplay:window];
        }
        context.lastFlushTime = mach_absolute_time();
    }
}
}
