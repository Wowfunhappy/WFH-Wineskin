/*
 * MACDRV Cocoa OpenGL declarations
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

#import <AppKit/AppKit.h>


@interface WineOpenGLContext : NSOpenGLContext
{
    NSView* latentView;
    BOOL needsUpdate;
    BOOL needsReattach;

    GLint backing_size[2];
    /* WINESKIN: whether kCGLCESurfaceBackingSize is enabled, kept for contexts with the multithreaded
     * OpenGL engine: asking such a context (CGLIsEnabled) at every buffer swap waits for the engine to
     * finish what it was given. */
    BOOL backingSizeEnabled;
    BOOL mpEngine, mpEngineKnown; /* WINESKIN: kCGLCEMPEngine is enabled; whether that was asked */
    uint64_t lastFlushTime; /* WINESKIN */
    int swapInterval; /* WINESKIN */
    BOOL pacesSwaps; /* WINESKIN */
    int hostSwapInterval; /* WINESKIN: the CGL context's own swap interval */
}

@property BOOL needsUpdate;
@property (retain, nonatomic) NSView* latentView;
@property BOOL needsReattach;
@property BOOL backingSizeEnabled; /* WINESKIN */
/* WINESKIN: mach_absolute_time() of the context's last buffer swap (see wine_paceToDisplay:) */
@property uint64_t lastFlushTime;
/* WINESKIN: the swap interval Windows asked for (see wine_paceToDisplay:) */
@property int swapInterval;
/* WINESKIN: whether the context paces its swaps with its swap interval, its own being 0 (see
 * wine_paceToDisplay:) */
@property BOOL pacesSwaps;
@property int hostSwapInterval;

/* WINESKIN: see cocoa_opengl.m */
- (void) wine_paceToDisplay:(CGDirectDisplayID)display;

@end
