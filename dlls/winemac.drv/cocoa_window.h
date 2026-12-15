/*
 * MACDRV Cocoa window declarations
 *
 * Copyright 2011, 2012, 2013 Ken Thomases for CodeWeavers Inc.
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

#import <AppKit/AppKit.h>
#import <QuartzCore/QuartzCore.h>


@class WineEventQueue;


@interface WineWindow : NSPanel <NSWindowDelegate>
{
    BOOL disabled;
    BOOL noForeground;
    BOOL preventsAppActivation;
    BOOL floating;
    BOOL resizable;
    BOOL maximized;
    BOOL fullscreen;
    BOOL pendingMinimize;
    BOOL pendingOrderOut;
    BOOL savedVisibleState;
    BOOL drawnSinceShown;
    BOOL closing;
    WineWindow* latentParentWindow;
    NSMutableArray* latentChildWindows;

    void* hwnd;
    WineEventQueue* queue;

    NSRect wineFrame;
    NSRect roundedWineFrame;

    BOOL shapeChangedSinceLastDraw;

    BOOL usePerPixelAlpha;

    NSUInteger lastModifierFlags;

    NSRect frameAtResizeStart;
    BOOL resizingFromLeft, resizingFromTop;

    void* ime_update;
    BOOL commandDone;

    NSSize savedContentMinSize;
    NSSize savedContentMaxSize;

    BOOL enteringFullScreen;
    BOOL exitingFullScreen;
    CGDirectDisplayID fullScreenTransitionDisplay; /* WINESKIN: see wine_fullScreenTransitionDisplay */
    CGDirectDisplayID wine_display; /* WINESKIN: see wine_display */
    BOOL wine_coversScreen; /* WINESKIN: see -wine_updateCoversScreen */
    NSRect nonFullscreenFrame;
    NSTimeInterval enteredFullScreenTime;

    int draggingPhase;
    NSPoint dragStartPosition;
    NSPoint dragWindowStartPosition;

    NSTimeInterval lastDockIconSnapshot;

    BOOL allowKeyRepeats;
    BOOL keyDownReachedWindow; /* WINESKIN: the key-down being sent came to -keyDown: (see -sendEvent:) */

    BOOL ignore_windowDeminiaturize;
    BOOL ignore_windowResize;
    BOOL fakingClose;

    CAShapeLayer* contentViewMaskLayer;
    /* WINESKIN: see wineskin_layer_views in cocoa_window.m */
    CGPathRef wineskinShape;
    CGRect wineskinLetterbox;
    /* WINESKIN: see -wine_setGlassClient:inner: */
    CGRect wineskinGlassClient, wineskinGlassInner;
    NSView* wineskinLayerHostView;

    /* WINESKIN: see -wine_updateFullScreenSpace. */
    BOOL wantsFullScreenSpace;      /* should be in (or entering) a full-screen Space of its own */
    BOOL ownsFullScreen;            /* full screen because winemac put it there */
    BOOL fullScreenSpacePending;    /* waiting to enter */
    BOOL fullScreenSpaceLeavePending; /* waiting to leave */
    BOOL fullScreenSpaceDeclined;   /* the user took it out; it stays out while it covers the screen */
    BOOL minimizedForWine;          /* Windows has it minimized */
    BOOL minimizedInFullScreenSpace; /* minimized by Windows while its Space was in the background */
    BOOL miniaturizeAfterFullScreen;
    /* WINESKIN: see -wine_maximizeToFullScreen. */
    BOOL maximizeToFullScreen;      /* its maximize goes full screen */
    BOOL maximizedFullScreen;       /* full screen because Windows maximized it */
    BOOL restoringFromWine;         /* leaving because Windows restored it */
}

@property (retain, readonly, nonatomic) WineEventQueue* queue;
@property (readonly, nonatomic) BOOL disabled;
@property (readonly, nonatomic) BOOL noForeground;
@property (readonly, nonatomic) BOOL preventsAppActivation;
@property (readonly, nonatomic) BOOL floating;
@property (readonly, getter=isFullscreen, nonatomic) BOOL fullscreen;
@property (readonly, getter=isFakingClose, nonatomic) BOOL fakingClose;
@property (readonly, nonatomic) NSRect wine_fractionalFrame;

/* Whether this window, when ordered in and not miniaturized, would appear to
   the user on-screen. That means it has a non-zero size and is not empty-
   shaped, or has a child window that meets those criteria. */
@property (readonly, nonatomic) BOOL presentsVisibleContent;

    - (NSInteger) minimumLevelForActive:(BOOL)active;
    - (void) updateFullscreen;

    - (void) postKeyEvent:(NSEvent *)theEvent;
    - (void) postBroughtForwardEvent;

    - (WineWindow*) ancestorWineWindow;

    - (void) updateForCursorClipping;

    - (void) setRetinaMode:(BOOL)mode;

    /* WINESKIN: an OpenGL context drawing into the window counts as drawn content, as a Metal view
       does, so a window drawn only with OpenGL becomes opaque and casts its full shadow. Any thread. */
    - (void) wine_openGLContentDrawn;

    /* WINESKIN: a top-level window that covers a screen goes full screen in a Space of its own. */
    - (void) wine_updateFullScreenSpace;
    /* WINESKIN: the display of a window entering or leaving full screen (its Space animation runs), taken
       on the main thread as the transition starts; 0 when no transition runs. Any thread. */
    - (CGDirectDisplayID) wine_fullScreenTransitionDisplay;
    - (void) wine_applicationDidBecomeActive;
    /* WINESKIN: the display the window is on, noted on the main thread when it is shown and when its screen
       or frame changes; 0 before it is first noted. Any thread. */
    @property (readonly) CGDirectDisplayID wine_display;
    @property (readonly) BOOL wine_coversScreen; /* WINESKIN */

    - (void) wineskin_updateShadow; /* WINESKIN */

@end
