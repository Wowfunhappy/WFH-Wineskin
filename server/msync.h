/*
 * mach semaphore-based synchronization objects
 *
 * Copyright (C) 2018 Zebediah Figura
 * Copyright (C) 2023 Marc-Aurel Zent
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

/*
 * WINESKIN: this file is CrossOver 26.3.0's server/msync.h (CodeWeavers' wine sources, LGPL 2.1+; the
 * successor of https://github.com/marzent/wine-msync), which is written for the ulock system calls of
 * macOS 10.12 and later. Where the running system has none (OS X 10.9), a thread that has to sleep
 * waits on a Mach semaphore of its own, which it hands to the server's message port once, and the
 * server's message thread signals that semaphore where it would wake the thread's ulock: the scheme
 * of wine-msync's Mach semaphore path. The differences from CrossOver's file are marked WINESKIN.
 */

extern int do_msync(void);
extern void msync_init_shm(void);
extern void msync_init(void);

#ifdef __APPLE__

enum msync_type
{
    MSYNC_SEMAPHORE = 1,
    MSYNC_AUTO_EVENT,
    MSYNC_MANUAL_EVENT,
    MSYNC_MUTEX,
    MSYNC_AUTO_SERVER,
    MSYNC_MANUAL_SERVER,
};

/* WINESKIN: without ulock, the state of a thread's wait in its entry of the shared thread map. The
 * thread sets "registering" and sends its wait; the server's message thread moves the entry to
 * "registered" once every object of the wait has the thread on its list, or ends the wait at once.
 * A wait ends "woken" (the thread tries its objects again) or "granted" with the position of the
 * semaphore whose count the server took for the thread. The thread itself ends a registered wait by
 * moving the entry to "woken", which fails if the server has ended it. */
#define MSYNC_WAIT_WOKEN        0
#define MSYNC_WAIT_REGISTERED   1
#define MSYNC_WAIT_REGISTERING  2
#define MSYNC_WAIT_GRANTED      0x100  /* with the object's position in the low bits */

struct msync
{
    unsigned int    shm_idx;
    struct list     mutex_entry;
    int             orphan;       /* WINESKIN: a destroyed mutex that clients still hold (msync_destroy) */
};

extern struct msync *create_msync( int low, int high, enum msync_type type );
extern void msync_grab_object( struct msync *msync );
extern void msync_destroy( struct msync *msync );
extern void msync_set_event( struct msync *msync );
extern void msync_reset_event( struct msync *msync );
extern void msync_abandon_mutexes( thread_id_t tid );

#endif /* __APPLE__ */
