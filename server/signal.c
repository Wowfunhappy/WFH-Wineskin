/*
 * Server signal handling
 *
 * Copyright (C) 2003 Alexandre Julliard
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

#include "config.h"

#include <signal.h>
#include <stdio.h>
#include <sys/time.h>
#include <poll.h>
#ifdef HAVE_SYS_RESOURCE_H
#include <sys/resource.h>
#endif
#include <unistd.h>
#ifdef __APPLE__  /* WINESKIN: the fault report */
#include <dlfcn.h>
#include <execinfo.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/ucontext.h>
#endif

#include "file.h"
#include "object.h"
#include "process.h"
#include "thread.h"
#include "request.h"

#if defined(linux) && defined(__SIGRTMIN)
/* the signal used by linuxthreads as exit signal for clone() threads */
# define SIG_PTHREAD_CANCEL (__SIGRTMIN+1)
#endif

typedef void (*signal_callback)(void);

struct handler
{
    struct object    obj;         /* object header */
    struct fd       *fd;          /* file descriptor for the pipe side */
    int              pipe_write;  /* unix fd for the pipe write side */
    volatile int     pending;     /* is signal pending? */
    signal_callback  callback;    /* callback function */
};

static void handler_dump( struct object *obj, int verbose );
static void handler_destroy( struct object *obj );

static const struct object_ops handler_ops =
{
    .size    = sizeof(struct handler),
    .type    = &no_type,
    .dump    = handler_dump,
    .destroy = handler_destroy,
};

static void handler_poll_event( struct fd *fd, int event );

static const struct fd_ops handler_fd_ops =
{
    .poll_event = handler_poll_event,
};

static struct handler *handler_sighup;
static struct handler *handler_sigterm;
static struct handler *handler_sigint;
static struct handler *handler_sigchld;
static struct handler *handler_sigio;
#ifdef __APPLE__
static struct handler *handler_sigurg; /* WINESKIN: SIGURG and SIGIO of sockets (sock_urgent_signal) */
#endif

static int watchdog;

/* create a signal handler */
static struct handler *create_handler( signal_callback callback )
{
    struct handler *handler;
    int fd[2];

    if (pipe( fd ) == -1) return NULL;
    if (!(handler = alloc_object( &handler_ops )))
    {
        close( fd[0] );
        close( fd[1] );
        return NULL;
    }
    handler->pipe_write = fd[1];
    handler->pending    = 0;
    handler->callback   = callback;

    if (!(handler->fd = create_anonymous_fd( &handler_fd_ops, fd[0], &handler->obj, 0 )))
    {
        release_object( handler );
        return NULL;
    }
    set_fd_events( handler->fd, POLLIN );
    make_object_permanent( &handler->obj );
    return handler;
}

/* handle a signal received for a given handler */
static void do_signal( struct handler *handler )
{
    if (!handler->pending)
    {
        char dummy = 0;
        handler->pending = 1;
        write( handler->pipe_write, &dummy, 1 );
    }
}

static void handler_dump( struct object *obj, int verbose )
{
    struct handler *handler = (struct handler *)obj;
    fprintf( stderr, "Signal handler fd=%p\n", handler->fd );
}

static void handler_destroy( struct object *obj )
{
    struct handler *handler = (struct handler *)obj;
    if (handler->fd) release_object( handler->fd );
    close( handler->pipe_write );
}

static void handler_poll_event( struct fd *fd, int event )
{
    struct handler *handler = get_fd_user( fd );

    if (event & (POLLERR | POLLHUP))
    {
        /* this is not supposed to happen */
        fprintf( stderr, "wineserver: Error on signal handler pipe\n" );
        release_object( handler );
    }
    else if (event & POLLIN)
    {
        char dummy;

        handler->pending = 0;
        read( get_unix_fd( handler->fd ), &dummy, 1 );
        handler->callback();
    }
}

/* SIGHUP callback */
static void sighup_callback(void)
{
#ifdef DEBUG_OBJECTS
    dump_objects();
#endif
}

/* SIGTERM callback */
static void sigterm_callback(void)
{
    flush_registry();
    exit(1);
}

/* SIGINT callback */
static void sigint_callback(void)
{
    shutdown_master_socket();
}

/* SIGHUP handler */
static void do_sighup( int signum )
{
    do_signal( handler_sighup );
}

/* SIGTERM handler */
static void do_sigterm( int signum )
{
    do_signal( handler_sigterm );
}

/* SIGINT handler */
static void do_sigint( int signum )
{
    do_signal( handler_sigint );
}

/* SIGALRM handler */
static void do_sigalrm( int signum )
{
    watchdog = 1;
}

/* SIGCHLD handler */
static void do_sigchld( int signum )
{
    do_signal( handler_sigchld );
}

#ifdef __APPLE__  /* WINESKIN */
/* Where a fault report goes besides stderr: a file that a later run doesn't replace, as the wrapper's
 * log of the last run is. */
static char fault_log_path[1024];

static void fault_report_line( int fd, const char *format, ... ) __attribute__((format(printf, 2, 3)));
static void fault_report_line( int fd, const char *format, ... )
{
    char buffer[512];
    va_list args;
    int len;

    va_start( args, format );
    len = vsnprintf( buffer, sizeof(buffer), format, args );
    va_end( args );
    if (len > 0) write( fd, buffer, len < sizeof(buffer) ? len : sizeof(buffer) - 1 );
}

/* The signal, the address, the thread, the faulting instruction and the stack, with the image and
 * its load address for each frame, so that atos can name the functions afterwards. */
static void fault_report( int fd, int signum, siginfo_t *info, void *context, void **frames, int count )
{
    ucontext_t *uc = context;
    time_t now = time( NULL );
    char date[64];
    Dl_info dl;
    int i;

    strftime( date, sizeof(date), "%Y-%m-%d %H:%M:%S", localtime( &now ) );
    fault_report_line( fd, "%s wineserver %d: signal %d (code %d) at address %p, %s thread\n", date, getpid(), signum,
                       info ? info->si_code : 0, info ? info->si_addr : NULL, pthread_main_np() ? "main" : "another" );
#ifdef __x86_64__
    if (uc && uc->uc_mcontext)
        fault_report_line( fd, "rip %#llx rsp %#llx rbp %#llx rax %#llx rbx %#llx rcx %#llx rdx %#llx rdi %#llx rsi %#llx\n",
                           uc->uc_mcontext->__ss.__rip, uc->uc_mcontext->__ss.__rsp, uc->uc_mcontext->__ss.__rbp,
                           uc->uc_mcontext->__ss.__rax, uc->uc_mcontext->__ss.__rbx, uc->uc_mcontext->__ss.__rcx,
                           uc->uc_mcontext->__ss.__rdx, uc->uc_mcontext->__ss.__rdi, uc->uc_mcontext->__ss.__rsi );
    if (uc && uc->uc_mcontext && dladdr( (void *)uc->uc_mcontext->__ss.__rip, &dl ))
        fault_report_line( fd, "faulting instruction in %s (loaded at %p), near %s\n", dl.dli_fname, dl.dli_fbase,
                           dl.dli_sname ? dl.dli_sname : "?" );
#endif
    for (i = 0; i < count; i++)
    {
        if (dladdr( frames[i], &dl ))
            fault_report_line( fd, "%2d %p %s (loaded at %p) %s + %ld\n", i, frames[i], dl.dli_fname, dl.dli_fbase,
                               dl.dli_sname ? dl.dli_sname : "?",
                               dl.dli_saddr ? (long)((char *)frames[i] - (char *)dl.dli_saddr) : 0L );
        else
            fault_report_line( fd, "%2d %p\n", i, frames[i] );
    }
}

/* SIGSEGV, SIGBUS, SIGILL and SIGFPE handler */
static void do_sigsegv( int signum, siginfo_t *info, void *context )
{
    void *frames[64];
    int count = backtrace( frames, 64 ), fd;

    fprintf( stderr, "wineserver crashed, please enable coredumps (ulimit -c unlimited) and restart.\n");
    fault_report( 2, signum, info, context, frames, count );
    if (fault_log_path[0] && (fd = open( fault_log_path, O_WRONLY | O_CREAT | O_APPEND, 0644 )) != -1)
    {
        fault_report( fd, signum, info, context, frames, count );
        write( fd, "\n", 1 );
        close( fd );
    }
    signal( SIGABRT, SIG_DFL );
    abort();
}
#else
/* SIGSEGV handler */
static void do_sigsegv( int signum )
{
    fprintf( stderr, "wineserver crashed, please enable coredumps (ulimit -c unlimited) and restart.\n");
    abort();
}
#endif

#ifdef __APPLE__
/* WINESKIN: SIGURG / SIGIO handler for sockets */
static void do_sigurg( int signum )
{
    do_signal( handler_sigurg );
}
#endif

/* SIGIO handler */
#ifdef HAVE_SIGINFO_T_SI_FD
static void do_sigio( int signum, siginfo_t *si, void *x )
{
    do_signal( handler_sigio );
    do_change_notify( si->si_fd );
}
#endif

void start_watchdog(void)
{
    alarm( 3 );
    watchdog = 0;
}

void stop_watchdog(void)
{
    alarm( 0 );
    watchdog = 0;
}

int watchdog_triggered(void)
{
    return watchdog != 0;
}

static int core_dump_disabled( void )
{
    int r = 0;
#ifdef RLIMIT_CORE
    struct rlimit lim;

    r = !getrlimit(RLIMIT_CORE, &lim) && (lim.rlim_cur == 0);
#endif
    return r;
}

void init_signals(void)
{
    struct sigaction action;
    sigset_t blocked_sigset;

    if (!(handler_sighup  = create_handler( sighup_callback ))) goto error;
    if (!(handler_sigterm = create_handler( sigterm_callback ))) goto error;
    if (!(handler_sigint  = create_handler( sigint_callback ))) goto error;
    if (!(handler_sigchld = create_handler( sigchld_callback ))) goto error;
    if (!(handler_sigio   = create_handler( sigio_callback ))) goto error;
#ifdef __APPLE__
    if (!(handler_sigurg  = create_handler( sock_urgent_signal ))) goto error; /* WINESKIN */
#endif

    sigemptyset( &blocked_sigset );
    sigaddset( &blocked_sigset, SIGCHLD );
    sigaddset( &blocked_sigset, SIGHUP );
    sigaddset( &blocked_sigset, SIGINT );
    sigaddset( &blocked_sigset, SIGALRM );
    sigaddset( &blocked_sigset, SIGIO );
    sigaddset( &blocked_sigset, SIGQUIT );
    sigaddset( &blocked_sigset, SIGTERM );
#ifdef __APPLE__
    sigaddset( &blocked_sigset, SIGURG ); /* WINESKIN */
#endif
#ifdef SIG_PTHREAD_CANCEL
    sigaddset( &blocked_sigset, SIG_PTHREAD_CANCEL );
#endif

    action.sa_mask = blocked_sigset;
    action.sa_flags = 0;
    action.sa_handler = do_sigchld;
    sigaction( SIGCHLD, &action, NULL );
#ifdef SIG_PTHREAD_CANCEL
    sigaction( SIG_PTHREAD_CANCEL, &action, NULL );
#endif
    action.sa_handler = do_sighup;
    sigaction( SIGHUP, &action, NULL );
    action.sa_handler = do_sigint;
    sigaction( SIGINT, &action, NULL );
    action.sa_handler = do_sigalrm;
    sigaction( SIGALRM, &action, NULL );
    action.sa_handler = do_sigterm;
    sigaction( SIGQUIT, &action, NULL );
    sigaction( SIGTERM, &action, NULL );
#ifdef __APPLE__
    /* WINESKIN: out-of-band data on a socket, and activity on one watched for it (sock_urgent_signal) */
    action.sa_handler = do_sigurg;
    sigaction( SIGURG, &action, NULL );
#ifndef HAVE_SIGINFO_T_SI_FD
    sigaction( SIGIO, &action, NULL );
#endif
#endif
    if (core_dump_disabled())
    {
#ifdef __APPLE__  /* WINESKIN: a report of the fault, also in ~/Library/Logs/wineserver-faults.log */
        const char *home = getenv( "HOME" );

        if (home && strlen( home ) + sizeof("/Library/Logs/wineserver-faults.log") <= sizeof(fault_log_path))
            snprintf( fault_log_path, sizeof(fault_log_path), "%s/Library/Logs/wineserver-faults.log", home );
        action.sa_sigaction = do_sigsegv;
        action.sa_flags = SA_SIGINFO;
        sigaction( SIGSEGV, &action, NULL );
        sigaction( SIGBUS, &action, NULL );
        sigaction( SIGILL, &action, NULL );
        sigaction( SIGFPE, &action, NULL );
        action.sa_flags = 0;
#else
        action.sa_handler = do_sigsegv;
        sigaction( SIGSEGV, &action, NULL );
#endif
    }
    action.sa_handler = SIG_IGN;
    sigaction( SIGXFSZ, &action, NULL );
#ifdef HAVE_SIGINFO_T_SI_FD
    action.sa_sigaction = do_sigio;
    action.sa_flags = SA_SIGINFO;
    sigaction( SIGIO, &action, NULL );
#endif
    return;

error:
    fprintf( stderr, "failed to initialize signal handlers\n" );
    exit(1);
}
