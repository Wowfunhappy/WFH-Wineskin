/*
 * MACDRV Cocoa initialization code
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

#import "config.h"
#import "macdrv.h"

#import <AppKit/AppKit.h>
#include <mach/mach.h>
#include <mach/mach_time.h>

#import "cocoa_app.h"

#pragma GCC diagnostic ignored "-Wdeclaration-after-statement"


/* Condition values for an NSConditionLock. Used to signal between run_cocoa_app
   and macdrv_start_cocoa_app so the latter knows when the former is running
   the application event loop. */
enum {
    COCOA_APP_NOT_RUNNING,
    COCOA_APP_RUNNING,
};


struct cocoa_app_startup_info {
    NSConditionLock*    lock;
    unsigned long long  tickcount;
    uint64_t            uptime_ns;
    BOOL                success;
};


/***********************************************************************
 *              run_cocoa_app
 *
 * Transforms the main thread from merely idling in its run loop to
 * being a Cocoa application running its event loop.
 *
 * This will be the perform callback of a custom run loop source that
 * will be scheduled in the main thread's run loop from a secondary
 * thread by macdrv_start_cocoa_app.  This function communicates that
 * it has successfully started the application by changing the condition
 * of a shared NSConditionLock, passed in via the info parameter.
 *
 * This function never returns.  It's the new permanent home of the
 * main thread.
 */
static void run_cocoa_app(void* info)
{
    struct cocoa_app_startup_info* startup_info = info;
    NSConditionLock* lock = startup_info->lock;
    BOOL created_app = FALSE;

    @autoreleasepool
    {
        if (!NSApp)
        {
            /* WINESKIN: Every Wine process of a wrapper takes the wrapper's bundle as its own
               (CFProcessPath). The process the wrapper launched is the bundle's application; the
               others start as agents, as an unbundled process does, until they show a window. */
            const char *app_pid = getenv("WINESKIN_APP_PID");
            if (app_pid && atoi(app_pid) != getpid())
                CFDictionarySetValue((CFMutableDictionaryRef)CFBundleGetInfoDictionary(CFBundleGetMainBundle()),
                                     CFSTR("LSUIElement"), kCFBooleanTrue);
            [WineApplication sharedApplication];
            created_app = TRUE;
        }

        if ([NSApp respondsToSelector:@selector(setWineController:)])
        {
            WineApplicationController* controller = [WineApplicationController sharedController];
            [NSApp setWineController:controller];
            [controller computeEventTimeAdjustmentFromTicks:startup_info->tickcount uptime:startup_info->uptime_ns];
            startup_info->success = TRUE;
        }

        /* Retain the lock while we're using it, so macdrv_start_cocoa_app()
           doesn't deallocate it in the middle of us unlocking it. */
        [lock retain];
        [lock lock];
        [lock unlockWithCondition:COCOA_APP_RUNNING];
        [lock release];
    }

    if (created_app && startup_info->success)
    {
        @autoreleasepool
        {
            /* Never returns */
            [NSApp run];
        }
    }
}


/***********************************************************************
 *              macdrv_start_cocoa_app
 *
 * Tells the main thread to transform itself into a Cocoa application.
 *
 * Returns 0 on success, non-zero on failure.
 */
int macdrv_start_cocoa_app(unsigned long long tickcount)
{
@autoreleasepool
{
    int ret = -1;
    CFRunLoopSourceRef source;
    /* WINESKIN: the record lives on the heap: run_cocoa_app() can still be starting on the main thread when
       the limit passes, and it uses the record and its lock after that (see the end). */
    /* struct cocoa_app_startup_info startup_info; */
    struct cocoa_app_startup_info* startup_info = calloc(1, sizeof(*startup_info));
    BOOL started = FALSE;
    uint64_t uptime_mach = mach_absolute_time();
    mach_timebase_info_data_t mach_timebase;
    NSDate* timeLimit;
    CFRunLoopSourceContext source_context = { 0 };

    /* Make sure Cocoa is in multi-threading mode by detaching a
       do-nothing thread. */
    [NSThread detachNewThreadSelector:@selector(self)
                             toTarget:[NSThread class]
                           withObject:nil];

    if (!startup_info) return -1; /* WINESKIN */
    startup_info->lock = [[NSConditionLock alloc] initWithCondition:COCOA_APP_NOT_RUNNING];
    startup_info->tickcount = tickcount;
    startup_info->success = FALSE;

    mach_timebase_info(&mach_timebase);
    startup_info->uptime_ns = uptime_mach * mach_timebase.numer / mach_timebase.denom;

    /* WINESKIN: a process whose Cocoa application hasn't started by the limit has no display driver and can
       never create a window. NSApplication's start (the window server connection, the check-in with Launch
       Services) takes several seconds while the window server reconfigures displays after a mode change or
       while the system is loaded, so the limit only bounds a start that can't happen at all. */
    // timeLimit = [NSDate dateWithTimeIntervalSinceNow:5];
    timeLimit = [NSDate dateWithTimeIntervalSinceNow:30];

    source_context.info = startup_info;
    source_context.perform = run_cocoa_app;
    source = CFRunLoopSourceCreate(NULL, 0, &source_context);

    if (source && startup_info->lock && timeLimit)
    {
        CFRunLoopAddSource(CFRunLoopGetMain(), source, kCFRunLoopCommonModes);
        CFRunLoopSourceSignal(source);
        CFRunLoopWakeUp(CFRunLoopGetMain());

        if ([startup_info->lock lockWhenCondition:COCOA_APP_RUNNING beforeDate:timeLimit])
        {
            [startup_info->lock unlock];
            ret = !startup_info->success;
            started = TRUE;
            /* WINESKIN: see timeLimit */
            if ([timeLimit timeIntervalSinceNow] < 25)
                fprintf(stderr, "winemac: the Cocoa application took %.1f s to start\n",
                        30 - [timeLimit timeIntervalSinceNow]);
        }
    }

    /* WINESKIN: past the limit, an invalidated source no longer runs run_cocoa_app(); one already running
       keeps the record and its lock, which stay allocated. */
    if (source && !started)
        CFRunLoopSourceInvalidate(source);
    if (source)
        CFRelease(source);
    if (started)
    {
        [startup_info->lock release];
        free(startup_info);
    }
    return ret;
}
}
