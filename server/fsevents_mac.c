/*
 * Directory change notifications on macOS: FSEvents streams (WINESKIN)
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

/* Kept apart from change.c: the CoreServices headers and Wine's windef.h don't mix. A stream's
 * callback runs on a dispatch queue thread; it writes each event to a pipe that the server's poll
 * loop reads (see the __APPLE__ part of change.c), so nothing of the server is touched off its
 * thread. Events carry the watch's id, not a pointer: a callback in flight when its watch goes away
 * names an id nobody has any more. */

#ifdef __APPLE__

#include <CoreServices/CoreServices.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>

#include "fsevents_mac.h"

static int pipe_fds[2] = { -1, -1 };
static dispatch_queue_t queue;
static volatile int overflowed;

/* CoreServices is loaded with the first watch: linked, it costs every server start ~10 ms */
#define DO_FUNCS \
    DO_FUNC(CFArrayCreate) \
    DO_FUNC(CFRelease) \
    DO_FUNC(CFStringCompare) \
    DO_FUNC(CFStringCreateMutableCopy) \
    DO_FUNC(CFStringCreateWithBytes) \
    DO_FUNC(CFStringCreateWithFileSystemRepresentation) \
    DO_FUNC(CFStringFold) \
    DO_FUNC(CFStringGetCharacters) \
    DO_FUNC(CFStringGetFileSystemRepresentation) \
    DO_FUNC(CFStringGetLength) \
    DO_FUNC(FSEventStreamCreate) \
    DO_FUNC(FSEventStreamInvalidate) \
    DO_FUNC(FSEventStreamRelease) \
    DO_FUNC(FSEventStreamSetDispatchQueue) \
    DO_FUNC(FSEventStreamStart) \
    DO_FUNC(FSEventStreamStop)
#define DO_FUNC(f) static typeof(f) *p##f;
DO_FUNCS
#undef DO_FUNC
static const CFArrayCallBacks *pkCFTypeArrayCallBacks;

static int load_coreservices( void )
{
    void *handle = dlopen( "/System/Library/Frameworks/CoreServices.framework/CoreServices", RTLD_LAZY | RTLD_LOCAL );

    if (!handle) return 0;
#define DO_FUNC(f) if (!(p##f = dlsym( handle, #f ))) return 0;
    DO_FUNCS
#undef DO_FUNC
    return !!(pkCFTypeArrayCallBacks = dlsym( handle, "kCFTypeArrayCallBacks" ));
}

struct watch
{
    int id;
};

static void release_watch( const void *info )
{
    free( (void *)info );
}

static void stream_callback( ConstFSEventStreamRef stream, void *info, size_t count, void *paths,
                             const FSEventStreamEventFlags flags[], const FSEventStreamEventId ids[] )
{
    const struct watch *watch = info;
    const char **names = paths;
    char buffer[PIPE_BUF];
    struct mac_fsevent *event = (struct mac_fsevent *)buffer;
    size_t i, len;

    /* The pipe doesn't block and each record is one write of at most PIPE_BUF bytes, so a record
       is written whole or not at all, and the server never waits on this thread. A record that
       doesn't fit, or a full pipe, makes the server compare the watched directories afresh. */
    for (i = 0; i < count; i++)
    {
        len = strlen( names[i] );
        event->id = watch->id;
        event->flags = flags[i];
        event->len = len;
        if (sizeof(*event) + len > sizeof(buffer))
        {
            event->id = MAC_FSEVENT_RESCAN_ID;
            event->len = len = 0;
        }
        else memcpy( event + 1, names[i], len );
        if (write( pipe_fds[1], buffer, sizeof(*event) + len ) != sizeof(*event) + len)
        {
            overflowed = 1;
            return;
        }
    }
}

int mac_fsevents_init( void )
{
    if (pipe_fds[0] != -1) return pipe_fds[0];
    if (!load_coreservices()) return -1;
    if (pipe( pipe_fds ) == -1) return -1;
    fcntl( pipe_fds[0], F_SETFD, FD_CLOEXEC );
    fcntl( pipe_fds[1], F_SETFD, FD_CLOEXEC );
    fcntl( pipe_fds[0], F_SETFL, O_NONBLOCK );
    fcntl( pipe_fds[1], F_SETFL, O_NONBLOCK );
    queue = dispatch_queue_create( "org.winehq.wineserver.fsevents", DISPATCH_QUEUE_SERIAL );
    return pipe_fds[0];
}

void *mac_fsevents_watch( const char *path, int id )
{
    FSEventStreamContext context = { 0, NULL, NULL, release_watch, NULL };
    struct watch *watch;
    CFStringRef string;
    CFArrayRef paths;
    FSEventStreamRef stream;

    if (!queue) return NULL;
    if (!(watch = malloc( sizeof(*watch) ))) return NULL;
    watch->id = id;
    context.info = watch;
    if (!(string = pCFStringCreateWithFileSystemRepresentation( NULL, path )))
    {
        free( watch );
        return NULL;
    }
    paths = pCFArrayCreate( NULL, (const void **)&string, 1, pkCFTypeArrayCallBacks );
    pCFRelease( string );
    if (!paths)
    {
        free( watch );
        return NULL;
    }

    stream = pFSEventStreamCreate( NULL, stream_callback, &context, paths, kFSEventStreamEventIdSinceNow, 0.0,
                                  kFSEventStreamCreateFlagFileEvents | kFSEventStreamCreateFlagNoDefer );
    pCFRelease( paths );
    if (!stream)
    {
        free( watch );
        return NULL;
    }

    pFSEventStreamSetDispatchQueue( stream, queue );
    if (!pFSEventStreamStart( stream ))
    {
        pFSEventStreamInvalidate( stream );
        pFSEventStreamRelease( stream );
        return NULL;
    }
    return stream;
}

/* The stream ends on the queue its callbacks run on, so none of them runs while it and its watch are freed. They
 * never block (the pipe doesn't), so neither does the server here. */
void mac_fsevents_unwatch( void *stream )
{
    dispatch_sync( queue, ^{
        pFSEventStreamStop( stream );
        pFSEventStreamInvalidate( stream );
        pFSEventStreamRelease( stream );
    } );
}

size_t mac_fsevents_stored_form( const char *path, size_t len, char *buffer, size_t size )
{
    CFStringRef string;
    size_t ret = 0;

    if (!queue) return 0;
    if (!(string = pCFStringCreateWithBytes( NULL, (const UInt8 *)path, len, kCFStringEncodingUTF8, false ))) return 0;
    if (pCFStringGetFileSystemRepresentation( string, buffer, size )) ret = strlen( buffer );
    pCFRelease( string );
    return ret;
}

int mac_fsevents_same_name( const char *a, size_t a_len, const char *b, size_t b_len )
{
    CFStringRef string_a, string_b;
    int ret = 0;

    if (!queue) return 0;
    string_a = pCFStringCreateWithBytes( NULL, (const UInt8 *)a, a_len, kCFStringEncodingUTF8, false );
    string_b = pCFStringCreateWithBytes( NULL, (const UInt8 *)b, b_len, kCFStringEncodingUTF8, false );
    if (string_a && string_b)
        ret = pCFStringCompare( string_a, string_b, kCFCompareCaseInsensitive ) == kCFCompareEqualTo;
    if (string_a) pCFRelease( string_a );
    if (string_b) pCFRelease( string_b );
    return ret;
}

unsigned int mac_fsevents_fold_hash( const char *name, size_t len )
{
    CFStringRef string;
    CFMutableStringRef folded;
    UniChar chars[256];
    CFIndex i, count, pos, size = sizeof(chars) / sizeof(chars[0]);
    unsigned int hash = 0;

    if (!queue) return 0;
    if (!(string = pCFStringCreateWithBytes( NULL, (const UInt8 *)name, len, kCFStringEncodingUTF8, false ))) return 0;
    folded = pCFStringCreateMutableCopy( NULL, 0, string );
    pCFRelease( string );
    if (!folded) return 0;
    pCFStringFold( folded, kCFCompareCaseInsensitive, NULL );
    count = pCFStringGetLength( folded );
    for (pos = 0; pos < count; pos += size)
    {
        CFIndex part = count - pos < size ? count - pos : size;

        pCFStringGetCharacters( folded, CFRangeMake( pos, part ), chars );
        for (i = 0; i < part; i++) hash = hash * 31 + chars[i];
    }
    pCFRelease( folded );
    return hash;
}

int mac_fsevents_overflowed( void )
{
    return __sync_lock_test_and_set( &overflowed, 0 );
}

#endif /* __APPLE__ */
