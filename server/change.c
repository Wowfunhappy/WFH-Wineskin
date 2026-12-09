/*
 * Server-side change notification management
 *
 * Copyright (C) 1998 Alexandre Julliard
 * Copyright (C) 2006 Mike McCormack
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

#include <assert.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <limits.h>
#include <dirent.h>
#include <errno.h>
#include <unistd.h>
#include <poll.h>
#ifdef HAVE_SYS_INOTIFY_H
#include <sys/inotify.h>
#endif
#if defined(__APPLE__) && !defined(HAVE_SYS_INOTIFY_H)  /* WINESKIN */
#include <string.h>
#include <strings.h>
#include <stdint.h>
#include <sys/event.h>
#include "fsevents_mac.h"
#endif

#include "ntstatus.h"
#include "windef.h"

#include "file.h"
#include "handle.h"
#include "thread.h"
#include "request.h"
#include "process.h"
#include "security.h"
#include "winternl.h"

/* dnotify support */

#ifdef linux
#ifndef F_NOTIFY
#define F_NOTIFY 1026
#define DN_ACCESS       0x00000001      /* File accessed */
#define DN_MODIFY       0x00000002      /* File modified */
#define DN_CREATE       0x00000004      /* File created */
#define DN_DELETE       0x00000008      /* File removed */
#define DN_RENAME       0x00000010      /* File renamed */
#define DN_ATTRIB       0x00000020      /* File changed attributes */
#define DN_MULTISHOT    0x80000000      /* Don't remove notifier */
#endif
#endif

/* inotify support */

struct inode;

static void free_inode( struct inode *inode );

static struct fd *inotify_fd;

struct change_record {
    struct list entry;
    unsigned int cookie;
    struct filesystem_event event;
};

struct dir
{
    struct object  obj;      /* object header */
    struct fd     *fd;       /* file descriptor to the directory */
    mode_t         mode;     /* file stat.st_mode */
    uid_t          uid;      /* file stat.st_uid */
    struct list    entry;    /* entry in global change notifications list */
    unsigned int   filter;   /* notification filter */
    volatile int   notified; /* SIGIO counter */
    int            want_data; /* return change data */
    int            subtree;  /* do we want to watch subdirectories? */
    struct list    change_records;   /* data for the change */
    struct list    in_entry; /* entry in the inode dirs list */
    struct inode  *inode;    /* inode of the associated directory */
    struct process *client_process;  /* client process that has a cache for this directory */
    int             client_entry;    /* entry in client process cache */
    struct list    kernel_object;    /* list of kernel object pointers */
#if defined(__APPLE__) && !defined(HAVE_SYS_INOTIFY_H)  /* WINESKIN: see fsevents_poll_event */
    void          *fsevents_stream;  /* FSEvents stream watching the directory */
    int            fsevents_id;      /* the stream's id in the events */
    char          *fsevents_path;    /* the directory's path, as the events give it */
    unsigned int   rename_cookie;    /* cookie of a FILE_ACTION_RENAMED_OLD_NAME awaiting its new name */
    struct list   *known;            /* the items known to exist, by name (hash buckets) */
    int            vnode_unix_fd;    /* the directory's fd its kqueue vnode event is registered on, or -1 */
#endif
};

#if defined(__APPLE__) && !defined(HAVE_SYS_INOTIFY_H)  /* WINESKIN */
static void free_known( struct dir *dir );
static void unwatch_vnode( struct dir *dir );
static void release_watch_fds(void);
#endif
static struct fd *dir_get_fd( struct object *obj );
static struct security_descriptor *dir_get_sd( struct object *obj );
static int dir_set_sd( struct object *obj, const struct security_descriptor *sd,
                       unsigned int set_info );
static void dir_dump( struct object *obj, int verbose );
static int dir_close_handle( struct object *obj, struct process *process, obj_handle_t handle );
static void dir_destroy( struct object *obj );
static struct list *dir_get_kernel_obj_list( struct object *obj );

static const struct object_ops dir_ops =
{
    .size                = sizeof(struct dir),
    .type                = &file_type,
    .dump                = dir_dump,
    .get_fd              = dir_get_fd,
    .get_sync            = default_fd_get_sync,
    .get_sd              = dir_get_sd,
    .set_sd              = dir_set_sd,
    .get_full_name       = default_fd_get_full_name,
    .get_kernel_obj_list = dir_get_kernel_obj_list,
    .close_handle        = dir_close_handle,
    .destroy             = dir_destroy,
};

static int dir_get_poll_events( struct fd *fd );
static enum server_fd_type dir_get_fd_type( struct fd *fd );

static const struct fd_ops dir_fd_ops =
{
    .get_poll_events = dir_get_poll_events,
    .get_fd_type     = dir_get_fd_type,
    .get_file_info   = default_fd_get_file_info,
    .ioctl           = default_fd_ioctl,
    .queue_async     = default_fd_queue_async,
};

static struct list change_list = LIST_INIT(change_list);

/* per-process structure to keep track of cache entries on the client size */
struct dir_cache
{
    unsigned int  size;
    unsigned int  count;
    unsigned char state[1];
};

enum dir_cache_state
{
    DIR_CACHE_STATE_FREE,
    DIR_CACHE_STATE_INUSE,
    DIR_CACHE_STATE_RELEASED
};

/* return an array of cache entries that can be freed on the client side */
static int *get_free_dir_cache_entries( struct process *process, data_size_t *size )
{
    int *ret;
    struct dir_cache *cache = process->dir_cache;
    unsigned int i, j, count;

    if (!cache) return NULL;
    for (i = count = 0; i < cache->count && count < *size / sizeof(*ret); i++)
        if (cache->state[i] == DIR_CACHE_STATE_RELEASED) count++;
    if (!count) return NULL;

    if ((ret = malloc( count * sizeof(*ret) )))
    {
        for (i = j = 0; j < count; i++)
        {
            if (cache->state[i] != DIR_CACHE_STATE_RELEASED) continue;
            cache->state[i] = DIR_CACHE_STATE_FREE;
            ret[j++] = i;
        }
        *size = count * sizeof(*ret);
    }
    return ret;
}

/* allocate a new client-side directory cache entry */
static int alloc_dir_cache_entry( struct dir *dir, struct process *process )
{
    unsigned int i = 0;
    struct dir_cache *cache = process->dir_cache;

    if (cache)
        for (i = 0; i < cache->count; i++)
            if (cache->state[i] == DIR_CACHE_STATE_FREE) goto found;

    if (!cache || cache->count == cache->size)
    {
        unsigned int size = cache ? cache->size * 2 : 256;
        if (!(cache = realloc( cache, offsetof( struct dir_cache, state[size] ))))
        {
            set_error( STATUS_NO_MEMORY );
            return -1;
        }
        process->dir_cache = cache;
        cache->size = size;
    }
    cache->count = i + 1;

found:
    cache->state[i] = DIR_CACHE_STATE_INUSE;
    return i;
}

/* release a directory cache entry; it will be freed on the client side on the next cache request */
static void release_dir_cache_entry( struct dir *dir )
{
    struct dir_cache *cache;

    if (!dir->client_process) return;
    cache = dir->client_process->dir_cache;
    cache->state[dir->client_entry] = DIR_CACHE_STATE_RELEASED;
    release_object( dir->client_process );
    dir->client_process = NULL;
}

static void dnotify_adjust_changes( struct dir *dir )
{
#if defined(F_SETSIG) && defined(F_NOTIFY)
    int fd = get_unix_fd( dir->fd );
    unsigned int filter = dir->filter;
    unsigned int val;
    if ( 0 > fcntl( fd, F_SETSIG, SIGIO) )
        return;

    val = DN_MULTISHOT;
    if (filter & FILE_NOTIFY_CHANGE_FILE_NAME)
        val |= DN_RENAME | DN_DELETE | DN_CREATE;
    if (filter & FILE_NOTIFY_CHANGE_DIR_NAME)
        val |= DN_RENAME | DN_DELETE | DN_CREATE;
    if (filter & FILE_NOTIFY_CHANGE_ATTRIBUTES)
        val |= DN_ATTRIB;
    if (filter & FILE_NOTIFY_CHANGE_SIZE)
        val |= DN_MODIFY;
    if (filter & FILE_NOTIFY_CHANGE_LAST_WRITE)
        val |= DN_MODIFY;
    if (filter & FILE_NOTIFY_CHANGE_LAST_ACCESS)
        val |= DN_ACCESS;
    if (filter & FILE_NOTIFY_CHANGE_CREATION)
        val |= DN_CREATE;
    if (filter & FILE_NOTIFY_CHANGE_SECURITY)
        val |= DN_ATTRIB;
    fcntl( fd, F_NOTIFY, val );
#endif
}

/* insert change in the global list */
static inline void insert_change( struct dir *dir )
{
    sigset_t sigset;

    sigemptyset( &sigset );
    sigaddset( &sigset, SIGIO );
    sigprocmask( SIG_BLOCK, &sigset, NULL );
    list_add_head( &change_list, &dir->entry );
    sigprocmask( SIG_UNBLOCK, &sigset, NULL );
}

/* remove change from the global list */
static inline void remove_change( struct dir *dir )
{
    sigset_t sigset;

    sigemptyset( &sigset );
    sigaddset( &sigset, SIGIO );
    sigprocmask( SIG_BLOCK, &sigset, NULL );
    list_remove( &dir->entry );
    sigprocmask( SIG_UNBLOCK, &sigset, NULL );
}

static void dir_dump( struct object *obj, int verbose )
{
    struct dir *dir = (struct dir *)obj;
    assert( obj->ops == &dir_ops );
    fprintf( stderr, "Dirfile fd=%p filter=%08x\n", dir->fd, dir->filter );
}

/* enter here directly from SIGIO signal handler */
void do_change_notify( int unix_fd )
{
    struct dir *dir;

    /* FIXME: this is O(n) ... probably can be improved */
    LIST_FOR_EACH_ENTRY( dir, &change_list, struct dir, entry )
    {
        if (get_unix_fd( dir->fd ) != unix_fd) continue;
        dir->notified = 1;
        break;
    }
}

/* SIGIO callback, called synchronously with the poll loop */
void sigio_callback(void)
{
    struct dir *dir;

    LIST_FOR_EACH_ENTRY( dir, &change_list, struct dir, entry )
    {
        if (!dir->notified) continue;
        dir->notified = 0;
        fd_async_wake_up( dir->fd, ASYNC_TYPE_WAIT, STATUS_ALERTED );
    }
}

static struct fd *dir_get_fd( struct object *obj )
{
    struct dir *dir = (struct dir *)obj;
    assert( obj->ops == &dir_ops );
    return (struct fd *)grab_object( dir->fd );
}

static int get_dir_unix_fd( struct dir *dir )
{
    return get_unix_fd( dir->fd );
}

static struct security_descriptor *dir_get_sd( struct object *obj )
{
    struct dir *dir = (struct dir *)obj;
    int unix_fd;
    struct stat st;
    struct security_descriptor *sd;
    assert( obj->ops == &dir_ops );

    unix_fd = get_dir_unix_fd( dir );

    if (unix_fd == -1 || fstat( unix_fd, &st ) == -1)
        return obj->sd;

    /* mode and uid the same? if so, no need to re-generate security descriptor */
    if (obj->sd &&
        (st.st_mode & (S_IRWXU|S_IRWXO)) == (dir->mode & (S_IRWXU|S_IRWXO)) &&
        (st.st_uid == dir->uid))
        return obj->sd;

    sd = mode_to_sd( st.st_mode,
                     security_unix_uid_to_sid( st.st_uid ),
                     token_get_primary_group( current->process->token ));
    if (!sd) return obj->sd;

    dir->mode = st.st_mode;
    dir->uid = st.st_uid;
    free( obj->sd );
    obj->sd = sd;
    return sd;
}

static int dir_set_sd( struct object *obj, const struct security_descriptor *sd,
                       unsigned int set_info )
{
    struct dir *dir = (struct dir *)obj;
    const struct sid *owner;
    struct stat st;
    mode_t mode;
    int unix_fd;

    assert( obj->ops == &dir_ops );

    unix_fd = get_dir_unix_fd( dir );

    if (unix_fd == -1 || fstat( unix_fd, &st ) == -1) return 1;

    if (set_info & OWNER_SECURITY_INFORMATION)
    {
        owner = sd_get_owner( sd );
        if (!owner)
        {
            set_error( STATUS_INVALID_SECURITY_DESCR );
            return 0;
        }
        if (!obj->sd || !equal_sid( owner, sd_get_owner( obj->sd ) ))
        {
            /* FIXME: get Unix uid and call fchown */
        }
    }
    else if (obj->sd)
        owner = sd_get_owner( obj->sd );
    else
        owner = token_get_owner( current->process->token );

    if (set_info & DACL_SECURITY_INFORMATION)
    {
        /* keep the bits that we don't map to access rights in the ACL */
        mode = st.st_mode & (S_ISUID|S_ISGID|S_ISVTX);
        mode |= sd_to_mode( sd, owner );

        if (((st.st_mode ^ mode) & (S_IRWXU|S_IRWXG|S_IRWXO)) && fchmod( unix_fd, mode ) == -1)
        {
            file_set_error();
            return 0;
        }
    }
    return 1;
}

static struct change_record *get_first_change_record( struct dir *dir )
{
    struct list *ptr = list_head( &dir->change_records );
    if (!ptr) return NULL;
    list_remove( ptr );
    return LIST_ENTRY( ptr, struct change_record, entry );
}

static int dir_close_handle( struct object *obj, struct process *process, obj_handle_t handle )
{
    struct dir *dir = (struct dir *)obj;

    if (obj->handle_count == 1) release_dir_cache_entry( dir ); /* closing last handle, release cache */
    return 1;  /* ok to close */
}

static void dir_destroy( struct object *obj )
{
    struct change_record *record;
    struct dir *dir = (struct dir *)obj;
    assert (obj->ops == &dir_ops);

    if (dir->filter)
        remove_change( dir );

    if (dir->inode)
    {
        list_remove( &dir->in_entry );
        free_inode( dir->inode );
    }
#if defined(__APPLE__) && !defined(HAVE_SYS_INOTIFY_H)  /* WINESKIN */
    unwatch_vnode( dir );
    if (dir->fsevents_stream) mac_fsevents_unwatch( dir->fsevents_stream );
    free( dir->fsevents_path );
    free_known( dir );
#endif

    while ((record = get_first_change_record( dir ))) free( record );

    release_dir_cache_entry( dir );
    release_object( dir->fd );

    if (inotify_fd && list_empty( &change_list ))
    {
        release_object( inotify_fd );
        inotify_fd = NULL;
    }
#if defined(__APPLE__) && !defined(HAVE_SYS_INOTIFY_H)  /* WINESKIN */
    if (list_empty( &change_list )) release_watch_fds();
#endif
}

static struct list *dir_get_kernel_obj_list( struct object *obj )
{
    struct dir *dir = (struct dir *)obj;
    return &dir->kernel_object;
}

struct dir *get_dir_obj( struct process *process, obj_handle_t handle, unsigned int access )
{
    return (struct dir *)get_handle_obj( process, handle, access, &dir_ops );
}

static int dir_get_poll_events( struct fd *fd )
{
    return 0;
}

static enum server_fd_type dir_get_fd_type( struct fd *fd )
{
    return FD_TYPE_DIR;
}

#ifdef HAVE_SYS_INOTIFY_H

#define HASH_SIZE 31

struct inode {
    struct list ch_entry;    /* entry in the children list */
    struct list children;    /* children of this inode */
    struct inode *parent;    /* parent of this inode */
    struct list dirs;        /* directory handles watching this inode */
    struct list ino_entry;   /* entry in the inode hash */
    struct list wd_entry;    /* entry in the watch descriptor hash */
    dev_t dev;               /* device number */
    ino_t ino;               /* device's inode number */
    int wd;                  /* inotify's watch descriptor */
    char *name;              /* basename name of the inode */
};

static struct list inode_hash[ HASH_SIZE ];
static struct list wd_hash[ HASH_SIZE ];

static int inotify_add_dir( char *path, unsigned int filter );

static struct inode *inode_from_wd( int wd )
{
    struct list *bucket = &wd_hash[ wd % HASH_SIZE ];
    struct inode *inode;

    LIST_FOR_EACH_ENTRY( inode, bucket, struct inode, wd_entry )
        if (inode->wd == wd)
            return inode;

    return NULL;
}

static inline struct list *get_hash_list( dev_t dev, ino_t ino )
{
    return &inode_hash[ (ino ^ dev) % HASH_SIZE ];
}

static struct inode *find_inode( dev_t dev, ino_t ino )
{
    struct list *bucket = get_hash_list( dev, ino );
    struct inode *inode;

    LIST_FOR_EACH_ENTRY( inode, bucket, struct inode, ino_entry )
        if (inode->ino == ino && inode->dev == dev)
             return inode;

    return NULL;
}

static struct inode *create_inode( dev_t dev, ino_t ino )
{
    struct inode *inode;

    inode = malloc( sizeof *inode );
    if (inode)
    {
        list_init( &inode->children );
        list_init( &inode->dirs );
        inode->ino = ino;
        inode->dev = dev;
        inode->wd = -1;
        inode->parent = NULL;
        inode->name = NULL;
        list_add_tail( get_hash_list( dev, ino ), &inode->ino_entry );
    }
    return inode;
}

static struct inode *get_inode( dev_t dev, ino_t ino )
{
    struct inode *inode;

    inode = find_inode( dev, ino );
    if (inode)
        return inode;
    return create_inode( dev, ino );
}

static void inode_set_wd( struct inode *inode, int wd )
{
    if (inode->wd != -1)
        list_remove( &inode->wd_entry );
    inode->wd = wd;
    list_add_tail( &wd_hash[ wd % HASH_SIZE ], &inode->wd_entry );
}

static void inode_set_name( struct inode *inode, const char *name )
{
    free (inode->name);
    inode->name = name ? strdup( name ) : NULL;
}

static void free_inode( struct inode *inode )
{
    int subtree = 0, watches = 0;
    struct inode *tmp, *next;
    struct dir *dir;

    LIST_FOR_EACH_ENTRY( dir, &inode->dirs, struct dir, in_entry )
    {
        subtree |= dir->subtree;
        watches++;
    }

    if (!subtree && !inode->parent)
    {
        LIST_FOR_EACH_ENTRY_SAFE( tmp, next, &inode->children,
                                  struct inode, ch_entry )
        {
            assert( tmp != inode );
            assert( tmp->parent == inode );
            free_inode( tmp );
        }
    }

    if (watches)
        return;

    if (inode->parent)
        list_remove( &inode->ch_entry );

    /* disconnect remaining children from the parent */
    LIST_FOR_EACH_ENTRY_SAFE( tmp, next, &inode->children, struct inode, ch_entry )
    {
        list_remove( &tmp->ch_entry );
        tmp->parent = NULL;
    }

    if (inode->wd != -1)
    {
        inotify_rm_watch( get_unix_fd( inotify_fd ), inode->wd );
        list_remove( &inode->wd_entry );
    }
    list_remove( &inode->ino_entry );

    free( inode->name );
    free( inode );
}

static struct inode *inode_add( struct inode *parent,
                                dev_t dev, ino_t ino, const char *name )
{
    struct inode *inode;
 
    inode = get_inode( dev, ino );
    if (!inode)
        return NULL;
 
    if (!inode->parent)
    {
        list_add_tail( &parent->children, &inode->ch_entry );
        inode->parent = parent;
        assert( inode != parent );
    }
    inode_set_name( inode, name );

    return inode;
}

static struct inode *inode_from_name( struct inode *inode, const char *name )
{
    struct inode *i;

    LIST_FOR_EACH_ENTRY( i, &inode->children, struct inode, ch_entry )
        if (i->name && !strcmp( i->name, name ))
            return i;
    return NULL;
}

static int inotify_get_poll_events( struct fd *fd );
static void inotify_poll_event( struct fd *fd, int event );

static const struct fd_ops inotify_fd_ops =
{
    .get_poll_events = inotify_get_poll_events,
    .poll_event      = inotify_poll_event,
};

static int inotify_get_poll_events( struct fd *fd )
{
    return POLLIN;
}

static void inotify_do_change_notify( struct dir *dir, unsigned int action,
                                      unsigned int cookie, const char *relpath )
{
    struct change_record *record;

    assert( dir->obj.ops == &dir_ops );

    if (dir->want_data)
    {
        size_t len = strlen(relpath);
        record = malloc( offsetof(struct change_record, event.name[len]) );
        if (!record)
            return;

        record->cookie = cookie;
        record->event.action = action;
        memcpy( record->event.name, relpath, len );
        record->event.len = len;

        list_add_tail( &dir->change_records, &record->entry );
    }

    fd_async_wake_up( dir->fd, ASYNC_TYPE_WAIT, STATUS_ALERTED );
}

static unsigned int filter_from_event( struct inotify_event *ie )
{
    unsigned int filter = 0;

    if (ie->mask & (IN_MOVED_FROM | IN_MOVED_TO | IN_DELETE | IN_CREATE))
        filter |= FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME;
    if (ie->mask & IN_MODIFY)
        filter |= FILE_NOTIFY_CHANGE_SIZE | FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_LAST_ACCESS;
    if (ie->mask & IN_ATTRIB)
        filter |= FILE_NOTIFY_CHANGE_ATTRIBUTES | FILE_NOTIFY_CHANGE_SECURITY;
    if (ie->mask & IN_CREATE)
        filter |= FILE_NOTIFY_CHANGE_CREATION;

    if (ie->mask & IN_ISDIR)
        filter &= ~FILE_NOTIFY_CHANGE_FILE_NAME;
    else
        filter &= ~FILE_NOTIFY_CHANGE_DIR_NAME;

    return filter;
}

/* scan up the parent directories for watches */
static unsigned int filter_from_inode( struct inode *inode, int is_parent )
{
    unsigned int filter = 0;
    struct dir *dir;

    /* combine filters from parents watching subtrees */
    while (inode)
    {
        LIST_FOR_EACH_ENTRY( dir, &inode->dirs, struct dir, in_entry )
            if (dir->subtree || !is_parent)
                filter |= dir->filter;
        is_parent = 1;
        inode = inode->parent;
    }

    return filter;
}

static char *get_path_from_fd( int fd, int sz )
{
#ifdef linux
    char *ret = malloc( 32 + sz );

    if (ret) snprintf( ret, 32 + sz, "/proc/self/fd/%u", fd );
    return ret;
#elif defined(F_GETPATH)
    char *ret = malloc( PATH_MAX + sz );

    if (!ret) return NULL;
    if (!fcntl( fd, F_GETPATH, ret )) return ret;
    free( ret );
    return NULL;
#else
    return NULL;
#endif
}

static char *inode_get_path( struct inode *inode, int sz )
{
    struct list *head;
    char *path;
    int len;

    if (!inode)
        return NULL;

    head = list_head( &inode->dirs );
    if (head)
    {
        int unix_fd = get_unix_fd( LIST_ENTRY( head, struct dir, in_entry )->fd );
        if (!(path = get_path_from_fd( unix_fd, sz + 1 ))) return NULL;
        strcat( path, "/" );
        return path;
    }

    if (!inode->name)
        return NULL;

    len = strlen( inode->name );
    path = inode_get_path( inode->parent, sz + len + 1 );
    if (!path)
        return NULL;

    strcat( path, inode->name );
    strcat( path, "/" );

    return path;
}

static void inode_check_dir( struct inode *parent, const char *name )
{
    char *path;
    unsigned int filter;
    struct inode *inode;
    struct stat st;
    int wd = -1;

    path = inode_get_path( parent, strlen(name) );
    if (!path)
        return;

    strcat( path, name );

    if (stat( path, &st ) < 0)
        goto end;

    filter = filter_from_inode( parent, 1 );
    if (!filter)
        goto end;

    inode = inode_add( parent, st.st_dev, st.st_ino, name );
    if (!inode || inode->wd != -1)
        goto end;

    wd = inotify_add_dir( path, filter );
    if (wd != -1)
        inode_set_wd( inode, wd );
    else
        free_inode( inode );

end:
    free( path );
}

static int prepend( char **path, const char *segment )
{
    int extra;
    char *p;

    extra = strlen( segment ) + 1;
    if (*path)
    {
        int len = strlen( *path ) + 1;
        p = realloc( *path, len + extra );
        if (!p) return 0;
        memmove( &p[ extra ], p, len );
        p[ extra - 1 ] = '/';
        memcpy( p, segment, extra - 1 );
    }
    else
    {
        p = malloc( extra );
        if (!p) return 0;
        memcpy( p, segment, extra );
    }

    *path = p;

    return 1;
}

static void inotify_notify_all( struct inotify_event *ie )
{
    unsigned int filter, action;
    struct inode *inode, *i;
    char *path = NULL;
    struct dir *dir;

    inode = inode_from_wd( ie->wd );
    if (!inode)
    {
        fprintf( stderr, "no inode matches %d\n", ie->wd);
        return;
    }

    filter = filter_from_event( ie );
    
    if (ie->mask & IN_CREATE)
    {
        if (ie->mask & IN_ISDIR)
            inode_check_dir( inode, ie->name );

        action = FILE_ACTION_ADDED;
    }
    else if (ie->mask & IN_DELETE)
        action = FILE_ACTION_REMOVED;
    else if (ie->mask & IN_MOVED_FROM)
        action = FILE_ACTION_RENAMED_OLD_NAME;
    else if (ie->mask & IN_MOVED_TO)
        action = FILE_ACTION_RENAMED_NEW_NAME;
    else
        action = FILE_ACTION_MODIFIED;

    /*
     * Work our way up the inode hierarchy
     *  extending the relative path as we go
     *  and notifying all recursive watches.
     */
    if (!prepend( &path, ie->name ))
        return;

    for (i = inode; i; i = i->parent)
    {
        LIST_FOR_EACH_ENTRY( dir, &i->dirs, struct dir, in_entry )
            if ((filter & dir->filter) && (i==inode || dir->subtree))
                inotify_do_change_notify( dir, action, ie->cookie, path );

        if (!i->name || !prepend( &path, i->name ))
            break;
    }

    free( path );

    if (ie->mask & IN_DELETE)
    {
        i = inode_from_name( inode, ie->name );
        if (i)
            free_inode( i );
    }
}

static void inotify_poll_event( struct fd *fd, int event )
{
    int r, ofs, unix_fd;
    char buffer[0x1000];
    struct inotify_event *ie;

    unix_fd = get_unix_fd( fd );
    r = read( unix_fd, buffer, sizeof buffer );
    if (r < 0)
    {
        fprintf(stderr,"inotify_poll_event(): inotify read failed!\n");
        return;
    }

    for( ofs = 0; ofs < r - offsetof(struct inotify_event, name); )
    {
        ie = (struct inotify_event*) &buffer[ofs];
        ofs += offsetof( struct inotify_event, name[ie->len] );
        if (ofs > r) break;
        if (ie->len) inotify_notify_all( ie );
    }
}

static inline struct fd *create_inotify_fd( void )
{
    int unix_fd;

    unix_fd = inotify_init();
    if (unix_fd<0)
        return NULL;
    return create_anonymous_fd( &inotify_fd_ops, unix_fd, NULL, 0 );
}

static int map_flags( unsigned int filter )
{
    unsigned int mask;

    /* always watch these so we can track subdirectories in recursive watches */
    mask = (IN_MOVED_FROM | IN_MOVED_TO | IN_DELETE | IN_CREATE | IN_DELETE_SELF);

    if (filter & FILE_NOTIFY_CHANGE_ATTRIBUTES)
        mask |= IN_ATTRIB;
    if (filter & FILE_NOTIFY_CHANGE_SIZE)
        mask |= IN_MODIFY;
    if (filter & FILE_NOTIFY_CHANGE_LAST_WRITE)
        mask |= IN_MODIFY;
    if (filter & FILE_NOTIFY_CHANGE_LAST_ACCESS)
        mask |= IN_MODIFY;
    if (filter & FILE_NOTIFY_CHANGE_SECURITY)
        mask |= IN_ATTRIB;

    return mask;
}

static int inotify_add_dir( char *path, unsigned int filter )
{
    int wd = inotify_add_watch( get_unix_fd( inotify_fd ),
                                path, map_flags( filter ) );
    if (wd != -1)
        set_fd_events( inotify_fd, POLLIN );
    return wd;
}

static int init_inotify( void )
{
    int i;

    if (inotify_fd)
        return 1;

    inotify_fd = create_inotify_fd();
    if (!inotify_fd)
        return 0;

    for (i=0; i<HASH_SIZE; i++)
    {
        list_init( &inode_hash[i] );
        list_init( &wd_hash[i] );
    }

    return 1;
}

static int inotify_adjust_changes( struct dir *dir )
{
    unsigned int filter;
    struct inode *inode;
    struct stat st;
    char *path;
    int wd, unix_fd;

    if (!inotify_fd)
        return 0;

    unix_fd = get_unix_fd( dir->fd );

    inode = dir->inode;
    if (!inode)
    {
        /* check if this fd is already being watched */
        if (-1 == fstat( unix_fd, &st ))
            return 0;

        inode = get_inode( st.st_dev, st.st_ino );
        if (!inode)
            inode = create_inode( st.st_dev, st.st_ino );
        if (!inode)
            return 0;
        list_add_tail( &inode->dirs, &dir->in_entry );
        dir->inode = inode;
    }

    filter = filter_from_inode( inode, 0 );

    if (!(path = get_path_from_fd( unix_fd, 0 ))) return 0;
    wd = inotify_add_dir( path, filter );
    free( path );
    if (wd == -1) return 0;

    inode_set_wd( inode, wd );

    return 1;
}

static char *get_basename( const char *link )
{
    char *buffer, *name = NULL;
    int r, n = 0x100;

    while (1)
    {
        buffer = malloc( n );
        if (!buffer) return NULL;

        r = readlink( link, buffer, n );
        if (r < 0)
            break;

        if (r < n)
        {
            name = buffer;
            break;
        }
        free( buffer );
        n *= 2;
    }

    if (name)
    {
        while (r > 0 && name[ r - 1 ] == '/' )
            r--;
        name[ r ] = 0;

        name = strrchr( name, '/' );
        if (name)
            name = strdup( &name[1] );
    }

    free( buffer );
    return name;
}

static void dir_add_to_existing_notify( struct dir *dir )
{
    struct inode *inode, *parent;
    unsigned int filter = 0;
    struct stat st, st_new;
    char *link, *name;
    int res, wd, unix_fd;

    if (!inotify_fd)
        return;

    unix_fd = get_unix_fd( dir->fd );

    /* check if it's in the list of inodes we want to watch */
    if (fstat( unix_fd, &st_new )) return;
    if (find_inode( st_new.st_dev, st_new.st_ino )) return;

    /* lookup the parent */
    if (!(link = get_path_from_fd( unix_fd, 3 ))) return;
    strcat( link, "/.." );
    res = stat( link, &st );
    free( link );
    if (res == -1) return;

    /*
     * If there's no parent, stop.  We could keep going adding
     *  ../ to the path until we hit the root of the tree or
     *  find a recursively watched ancestor.
     * Assume it's too expensive to search up the tree for now.
     */
    if (!(parent = find_inode( st.st_dev, st.st_ino ))) return;
    if (parent->wd == -1) return;

    if (!(filter = filter_from_inode( parent, 1 ))) return;
    if (!(link = get_path_from_fd( unix_fd, 0 ))) return;
    if (!(name = get_basename( link )))
    {
        free( link );
        return;
    }
    inode = inode_add( parent, st_new.st_dev, st_new.st_ino, name );
    if (inode)
    {
        /* Couldn't find this inode at the start of the function, must be new */
        assert( inode->wd == -1 );

        wd = inotify_add_dir( link, filter );
        if (wd != -1)
            inode_set_wd( inode, wd );
    }
    free( name );
    free( link );
}

void dir_flush_changes(void)
{
}

#elif defined(__APPLE__)

/* WINESKIN: macOS has no inotify; FSEvents (fsevents_mac.c) reports the changes. Each watched
 * directory has a stream of its own, covering the directory and everything below it; changes below
 * the directory's own entries count only for a subtree watch. An FSEvents event names an item whose
 * state changed, with flags that tell its history rather than one change (created and removed, over
 * and over, for a name reused), and events from just before the stream started can still arrive. So
 * the directory keeps what it knows of its items (its entries when the watch starts, then every item
 * an event showed), and an event is judged by the item's state now against that: an item that
 * appears is added, one that disappears is removed, one whose inode changed is replaced, one that
 * stays is modified if the flags say so. FSEvents gives a rename as its old name and then its new
 * one; the pair shares a cookie. When FSEvents dropped events, the directory's entries are compared
 * afresh.
 *
 * FSEvents delivers an event about 12 ms after the change, and its flags are the history of the
 * path (a file created where one of its name was renamed and removed shows all three), so neither
 * tells the directory's own entries apart in time or kind. A kqueue vnode event on the directory
 * (NOTE_WRITE) comes in the syscall that adds, removes or renames one of them, and the server makes
 * most such changes itself (creating, renaming, deleting at the last close): the entries are then
 * compared with what is known before the server replies (dir_flush_changes()), as Windows reports a
 * change by the time the call that made it returns. The comparison pairs a name gone with one come
 * of the same inode as a rename. FSEvents still reports modifications, and everything below the
 * directory's own entries for a subtree watch. */

#define FSEVENTS_HASH_SIZE 64

struct known_item
{
    struct list  entry;
    ino_t        ino;
    unsigned int scan;   /* the rescan that last saw the entry */
    int          is_dir;
    size_t       len;
    char         name[1];
};

static struct fd *fsevents_fd;
static int vnode_kqueue = -1;      /* the watched directories' vnode events */
static struct fd *vnode_fd;
static unsigned int vnode_watches;
static int fsevents_next_id;
static unsigned int fsevents_next_cookie;
static unsigned int fsevents_scan;
static char fsevents_buffer[PIPE_BUF];
static size_t fsevents_buffered;

static int fsevents_get_poll_events( struct fd *fd )
{
    return POLLIN;
}

static struct list *known_bucket( struct dir *dir, const char *name, size_t len )
{
    unsigned int hash = 0;
    size_t i;

    for (i = 0; i < len; i++) hash = hash * 31 + (unsigned char)name[i];
    return &dir->known[hash % FSEVENTS_HASH_SIZE];
}

static struct known_item *find_known( struct dir *dir, const char *name, size_t len )
{
    struct list *bucket = known_bucket( dir, name, len );
    struct known_item *item;

    LIST_FOR_EACH_ENTRY( item, bucket, struct known_item, entry )
        if (item->len == len && !memcmp( item->name, name, len )) return item;
    return NULL;
}

static struct known_item *new_known( const char *name, size_t len, ino_t ino, int is_dir )
{
    struct known_item *item;

    if (!(item = malloc( offsetof(struct known_item, name[len]) ))) return NULL;
    item->ino = ino;
    item->scan = fsevents_scan;
    item->is_dir = is_dir;
    item->len = len;
    memcpy( item->name, name, len );
    return item;
}

static struct known_item *add_known( struct dir *dir, const char *name, size_t len, ino_t ino, int is_dir )
{
    struct known_item *item;

    if (!(item = new_known( name, len, ino, is_dir ))) return NULL;
    list_add_tail( known_bucket( dir, name, len ), &item->entry );
    return item;
}

/* forget an item and, for a directory gone, everything known below it */
static void remove_known( struct dir *dir, struct known_item *gone )
{
    struct known_item *item, *next;
    size_t len = gone->len;
    char prefix[PATH_MAX];
    unsigned int i;

    memcpy( prefix, gone->name, len );
    list_remove( &gone->entry );
    free( gone );
    if (!dir->subtree) return;
    for (i = 0; i < FSEVENTS_HASH_SIZE; i++)
        LIST_FOR_EACH_ENTRY_SAFE( item, next, &dir->known[i], struct known_item, entry )
            if (item->len > len && item->name[len] == '/' && !memcmp( item->name, prefix, len ))
            {
                list_remove( &item->entry );
                free( item );
            }
}

static void free_known( struct dir *dir )
{
    struct known_item *item, *next;
    unsigned int i;

    if (!dir->known) return;
    for (i = 0; i < FSEVENTS_HASH_SIZE; i++)
        LIST_FOR_EACH_ENTRY_SAFE( item, next, &dir->known[i], struct known_item, entry ) free( item );
    free( dir->known );
    dir->known = NULL;
}

static void fsevents_change_notify( struct dir *dir, unsigned int action, unsigned int cookie,
                                    const char *relpath, size_t len )
{
    struct change_record *record;

    if (dir->want_data)
    {
        if (!(record = malloc( offsetof(struct change_record, event.name[len]) ))) return;
        record->cookie = cookie;
        record->event.action = action;
        memcpy( record->event.name, relpath, len );
        record->event.len = len;
        list_add_tail( &dir->change_records, &record->entry );
    }
    fd_async_wake_up( dir->fd, ASYNC_TYPE_WAIT, STATUS_ALERTED );
}

static unsigned int name_filter( int is_dir )
{
    return is_dir ? FILE_NOTIFY_CHANGE_DIR_NAME : FILE_NOTIFY_CHANGE_FILE_NAME;
}

static unsigned int new_cookie(void)
{
    if (!++fsevents_next_cookie) ++fsevents_next_cookie;
    return fsevents_next_cookie;
}

/* compares the directory's entries with what is known of them, and reports the difference: a name
 * gone and one come of the same inode are a rename, other names gone are removed (first, as a
 * rename over an existing name removes it first on Windows), other names come are added */
static void fsevents_rescan( struct dir *dir, int notify )
{
    struct list appeared = LIST_INIT( appeared );
    struct known_item *item, *found, *next;
    struct dirent *de;
    struct stat st;
    char path[PATH_MAX];
    unsigned int i, pass, cookie;
    int is_dir;
    size_t len;
    DIR *d;

    if (!(d = opendir( dir->fsevents_path ))) return;
    fsevents_scan++;
    while ((de = readdir( d )))
    {
        if (!strcmp( de->d_name, "." ) || !strcmp( de->d_name, ".." )) continue;
        len = strlen( de->d_name );
        if ((item = find_known( dir, de->d_name, len )) && item->ino == de->d_ino)
        {
            item->scan = fsevents_scan;
            continue;
        }
        /* a known name of another inode is a removal and an addition (or the new name of a rename) */
        if (de->d_type == DT_UNKNOWN)
        {
            snprintf( path, sizeof(path), "%s/%s", dir->fsevents_path, de->d_name );
            is_dir = !lstat( path, &st ) && S_ISDIR(st.st_mode);
        }
        else is_dir = de->d_type == DT_DIR;
        if ((item = new_known( de->d_name, len, de->d_ino, is_dir ))) list_add_tail( &appeared, &item->entry );
    }
    closedir( d );

    for (pass = 0; pass < 2; pass++)
    {
        for (i = 0; i < FSEVENTS_HASH_SIZE; i++)
        {
            /* remove_known() frees what is known below the item too, in this bucket as well: start the bucket over */
        restart:
            LIST_FOR_EACH_ENTRY( item, &dir->known[i], struct known_item, entry )
            {
                if (item->scan == fsevents_scan || memchr( item->name, '/', item->len )) continue;
                found = NULL;
                LIST_FOR_EACH_ENTRY( next, &appeared, struct known_item, entry )
                    if (next->ino == item->ino && next->scan == fsevents_scan) { found = next; break; }
                if (!pass && found) continue;
                if (notify && found)
                {
                    found->scan = 0;  /* its addition is the rename's new name */
                    if (dir->filter & name_filter( found->is_dir ))
                    {
                        cookie = new_cookie();
                        fsevents_change_notify( dir, FILE_ACTION_RENAMED_OLD_NAME, cookie, item->name, item->len );
                        fsevents_change_notify( dir, FILE_ACTION_RENAMED_NEW_NAME, cookie, found->name, found->len );
                    }
                }
                else if (notify && (dir->filter & name_filter( item->is_dir )))
                    fsevents_change_notify( dir, FILE_ACTION_REMOVED, 0, item->name, item->len );
                remove_known( dir, item );
                goto restart;
            }
        }
    }

    LIST_FOR_EACH_ENTRY_SAFE( item, next, &appeared, struct known_item, entry )
    {
        list_remove( &item->entry );
        if (notify && item->scan && (dir->filter & (name_filter( item->is_dir ) | FILE_NOTIFY_CHANGE_CREATION)))
            fsevents_change_notify( dir, FILE_ACTION_ADDED, 0, item->name, item->len );
        item->scan = fsevents_scan;
        list_add_tail( known_bucket( dir, item->name, item->len ), &item->entry );
    }
}

static void fsevents_dispatch( const struct mac_fsevent *event, const char *path )
{
    unsigned int flags = event->flags, modify_filter = 0, cookie;
    struct known_item *known;
    const char *relpath;
    char item[PATH_MAX + 1];
    struct stat st;
    struct dir *dir;
    size_t dir_len, len;
    int exists, is_dir;

    LIST_FOR_EACH_ENTRY( dir, &change_list, struct dir, entry )
        if (dir->fsevents_stream && dir->fsevents_id == event->id) break;
    if (&dir->entry == &change_list || !dir->fsevents_path || !dir->known) return;

    dir_len = strlen( dir->fsevents_path );
    if (event->len < dir_len || (memcmp( path, dir->fsevents_path, dir_len ) &&
                                 strncasecmp( path, dir->fsevents_path, dir_len )))
        return;  /* outside the directory */
    if (event->len == dir_len || (event->len == dir_len + 1 && path[dir_len] == '/'))
    {
        if (flags & MAC_FSEVENT_MUST_SCAN_SUBDIRS) fsevents_rescan( dir, 1 );
        return;  /* the directory itself */
    }
    if (path[dir_len] != '/') return;
    relpath = path + dir_len + 1;
    len = event->len - dir_len - 1;
    if (!dir->subtree && memchr( relpath, '/', len )) return;

    memcpy( item, path, event->len );
    item[event->len] = 0;
    exists = !lstat( item, &st );
    known = find_known( dir, relpath, len );
    is_dir = exists ? S_ISDIR(st.st_mode) : !!(flags & MAC_FSEVENT_ITEM_IS_DIR);

    if (flags & MAC_FSEVENT_ITEM_MODIFIED)
        modify_filter |= FILE_NOTIFY_CHANGE_SIZE | FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_LAST_ACCESS;
    if (flags & (MAC_FSEVENT_ITEM_INODE_META | MAC_FSEVENT_ITEM_FINDER_INFO | MAC_FSEVENT_ITEM_CHANGE_OWNER |
                 MAC_FSEVENT_ITEM_XATTR))
        modify_filter |= FILE_NOTIFY_CHANGE_ATTRIBUTES | FILE_NOTIFY_CHANGE_SECURITY;
    if (is_dir) modify_filter &= ~(FILE_NOTIFY_CHANGE_SIZE | FILE_NOTIFY_CHANGE_LAST_WRITE);

    if (!memchr( relpath, '/', len ))
    {
        /* one of the directory's own entries: their names come from the comparison (see above); an
           event that disagrees with what is known is about a change it hasn't seen */
        if (exists != !!known || (known && known->ino != st.st_ino)) fsevents_rescan( dir, 1 );
        else if (known && (modify_filter & dir->filter))
            fsevents_change_notify( dir, FILE_ACTION_MODIFIED, 0, relpath, len );
        return;
    }

    if (!exists)
    {
        /* an item below the directory's own entries that no event showed may still have existed */
        if (!known && !(flags & (MAC_FSEVENT_ITEM_CREATED | MAC_FSEVENT_ITEM_REMOVED | MAC_FSEVENT_ITEM_RENAMED)))
            return;
        if (known) remove_known( dir, known );
        if (!(dir->filter & name_filter( is_dir ))) return;
        if (flags & MAC_FSEVENT_ITEM_RENAMED)
        {
            if (!++fsevents_next_cookie) ++fsevents_next_cookie;
            dir->rename_cookie = fsevents_next_cookie;
            fsevents_change_notify( dir, FILE_ACTION_RENAMED_OLD_NAME, dir->rename_cookie, relpath, len );
        }
        else fsevents_change_notify( dir, FILE_ACTION_REMOVED, 0, relpath, len );
        return;
    }

    if (known && known->ino == st.st_ino)
    {
        if (modify_filter & dir->filter) fsevents_change_notify( dir, FILE_ACTION_MODIFIED, 0, relpath, len );
        return;
    }

    if (known)  /* replaced by another item of the same name */
    {
        known->ino = st.st_ino;
        if (dir->filter & name_filter( is_dir ))
        {
            fsevents_change_notify( dir, FILE_ACTION_REMOVED, 0, relpath, len );
            fsevents_change_notify( dir, FILE_ACTION_ADDED, 0, relpath, len );
        }
        return;
    }

    add_known( dir, relpath, len, st.st_ino, is_dir );
    if (!(flags & (MAC_FSEVENT_ITEM_CREATED | MAC_FSEVENT_ITEM_RENAMED)))
    {
        /* first seen below the directory's own entries, but not new */
        if (modify_filter & dir->filter) fsevents_change_notify( dir, FILE_ACTION_MODIFIED, 0, relpath, len );
        return;
    }
    if (flags & MAC_FSEVENT_ITEM_RENAMED)
    {
        if (dir->filter & name_filter( is_dir ))
        {
            /* a new name without its old one (moved in from elsewhere) keeps a cookie of its own and
               reads as added */
            if (!(cookie = dir->rename_cookie) && !(cookie = ++fsevents_next_cookie)) cookie = ++fsevents_next_cookie;
            fsevents_change_notify( dir, FILE_ACTION_RENAMED_NEW_NAME, cookie, relpath, len );
        }
        dir->rename_cookie = 0;
        return;
    }
    dir->rename_cookie = 0;
    if (dir->filter & (name_filter( is_dir ) | FILE_NOTIFY_CHANGE_CREATION))
        fsevents_change_notify( dir, FILE_ACTION_ADDED, 0, relpath, len );
    if (modify_filter & dir->filter & ~(FILE_NOTIFY_CHANGE_ATTRIBUTES | FILE_NOTIFY_CHANGE_SECURITY))
        fsevents_change_notify( dir, FILE_ACTION_MODIFIED, 0, relpath, len );
}

static void fsevents_rescan_all( void )
{
    struct dir *dir;

    LIST_FOR_EACH_ENTRY( dir, &change_list, struct dir, entry )
        if (dir->fsevents_stream && dir->known) fsevents_rescan( dir, 1 );
}

static void fsevents_poll_event( struct fd *fd, int event )
{
    struct mac_fsevent header;
    ssize_t ret;
    size_t size;

    for (;;)
    {
        if (mac_fsevents_overflowed()) fsevents_rescan_all();
        ret = read( get_unix_fd( fd ), fsevents_buffer + fsevents_buffered,
                    sizeof(fsevents_buffer) - fsevents_buffered );
        if (ret <= 0) return;
        fsevents_buffered += ret;

        while (fsevents_buffered >= sizeof(header))
        {
            memcpy( &header, fsevents_buffer, sizeof(header) );
            size = sizeof(header) + header.len;
            if (fsevents_buffered < size) break;
            if (header.id == MAC_FSEVENT_RESCAN_ID) fsevents_rescan_all();
            else fsevents_dispatch( &header, fsevents_buffer + sizeof(header) );
            memmove( fsevents_buffer, fsevents_buffer + size, fsevents_buffered - size );
            fsevents_buffered -= size;
        }
    }
}

static const struct fd_ops fsevents_fd_ops =
{
    .get_poll_events = fsevents_get_poll_events,
    .poll_event      = fsevents_poll_event,
};

/* compares the entries of each watched directory a vnode event came for with what is known */
void dir_flush_changes(void)
{
    static const struct timespec zero;
    struct kevent events[16];
    struct dir *dir;
    int i, count;

    if (!vnode_watches) return;
    do
    {
        if ((count = kevent( vnode_kqueue, NULL, 0, events, ARRAY_SIZE(events), &zero )) <= 0) return;
        for (i = 0; i < count; i++)
        {
            LIST_FOR_EACH_ENTRY( dir, &change_list, struct dir, entry )
            {
                if (dir->vnode_unix_fd == -1 || dir->fsevents_id != (intptr_t)events[i].udata) continue;
                if (dir->known) fsevents_rescan( dir, 1 );
                break;
            }
        }
    } while (count == ARRAY_SIZE(events));
}

static void vnode_poll_event( struct fd *fd, int event )
{
    dir_flush_changes();
}

static const struct fd_ops vnode_fd_ops =
{
    .get_poll_events = fsevents_get_poll_events,
    .poll_event      = vnode_poll_event,
};

static void watch_vnode( struct dir *dir )
{
    struct kevent ev;
    int unix_fd;

    if (!vnode_fd || (unix_fd = get_unix_fd( dir->fd )) == -1) return;
    EV_SET( &ev, unix_fd, EVFILT_VNODE, EV_ADD | EV_CLEAR, NOTE_WRITE, 0, (void *)(intptr_t)dir->fsevents_id );
    if (kevent( vnode_kqueue, &ev, 1, NULL, 0, NULL ) == -1) return;
    dir->vnode_unix_fd = unix_fd;
    vnode_watches++;
}

static void unwatch_vnode( struct dir *dir )
{
    unsigned int error = get_error();
    struct kevent ev;

    if (dir->vnode_unix_fd == -1) return;
    /* an unmount closed the fd, and its event with it: the number may be another fd's by now */
    if (get_unix_fd( dir->fd ) == dir->vnode_unix_fd)
    {
        EV_SET( &ev, dir->vnode_unix_fd, EVFILT_VNODE, EV_DELETE, 0, 0, NULL );
        kevent( vnode_kqueue, &ev, 1, NULL, 0, NULL );
    }
    set_error( error );  /* get_unix_fd() of a closed fd sets one; this may run inside another request */
    dir->vnode_unix_fd = -1;
    vnode_watches--;
}

/* with no directory watched, the fds that report changes go, as the inotify fd does */
static void release_watch_fds(void)
{
    if (vnode_fd)
    {
        release_object( vnode_fd );  /* closes the queue */
        vnode_fd = NULL;
        vnode_kqueue = -1;
    }
    if (fsevents_fd)
    {
        release_object( fsevents_fd );  /* the pipe's read end stays open in fsevents_mac.c */
        fsevents_fd = NULL;
    }
}

static int init_inotify( void )
{
    int unix_fd;

    if (fsevents_fd) return 1;
    if ((unix_fd = mac_fsevents_init()) == -1) return 0;
    if (!(fsevents_fd = create_anonymous_fd( &fsevents_fd_ops, dup( unix_fd ), NULL, 0 ))) return 0;
    set_fd_events( fsevents_fd, POLLIN );
    if (!vnode_fd && (unix_fd = kqueue()) != -1)
    {
        fcntl( unix_fd, F_SETFD, FD_CLOEXEC );
        vnode_kqueue = unix_fd;
        if ((vnode_fd = create_anonymous_fd( &vnode_fd_ops, unix_fd, NULL, 0 ))) set_fd_events( vnode_fd, POLLIN );
        else vnode_kqueue = -1;
    }
    return 1;
}

static int inotify_adjust_changes( struct dir *dir )
{
    unsigned int i;
    char *path;

    if (!fsevents_fd) return 0;
    if (dir->fsevents_stream) return 1;
    if (!(path = malloc( PATH_MAX ))) return 0;
    if (fcntl( get_unix_fd( dir->fd ), F_GETPATH, path ) == -1)
    {
        free( path );
        return 0;
    }
    dir->fsevents_id = ++fsevents_next_id;
    if (!(dir->known = malloc( FSEVENTS_HASH_SIZE * sizeof(*dir->known) )))
    {
        free( path );
        return 0;
    }
    for (i = 0; i < FSEVENTS_HASH_SIZE; i++) list_init( &dir->known[i] );
    dir->fsevents_path = path;
    /* the stream and the vnode event first: an item made between them and the comparison is then both
       known and reported */
    if (!(dir->fsevents_stream = mac_fsevents_watch( path, dir->fsevents_id )))
    {
        free_known( dir );
        free( path );
        dir->fsevents_path = NULL;
        return 0;
    }
    watch_vnode( dir );
    fsevents_rescan( dir, 0 );
    return 1;
}

static void free_inode( struct inode *inode )
{
    assert( 0 );
}

static void dir_add_to_existing_notify( struct dir *dir )
{
    dir->fsevents_stream = NULL;
    dir->fsevents_path = NULL;
    dir->fsevents_id = 0;
    dir->rename_cookie = 0;
    dir->known = NULL;
    dir->vnode_unix_fd = -1;
}

#else

void dir_flush_changes(void)
{
}

static int init_inotify( void )
{
    return 0;
}

static int inotify_adjust_changes( struct dir *dir )
{
    return 0;
}

static void free_inode( struct inode *inode )
{
    assert( 0 );
}

static void dir_add_to_existing_notify( struct dir *dir )
{
}

#endif  /* HAVE_SYS_INOTIFY_H */

struct object *create_dir_obj( struct fd *fd, unsigned int access, mode_t mode )
{
    struct dir *dir;

    dir = alloc_object( &dir_ops );
    if (!dir)
        return NULL;

    list_init( &dir->change_records );
    list_init( &dir->kernel_object );
    dir->filter = 0;
    dir->notified = 0;
    dir->want_data = 0;
    dir->inode = NULL;
    grab_object( fd );
    dir->fd = fd;
    dir->mode = mode;
    dir->uid  = ~(uid_t)0;
    dir->client_process = NULL;
    set_fd_user( fd, &dir_fd_ops, &dir->obj );

    dir_add_to_existing_notify( dir );

    return &dir->obj;
}

/* retrieve (or allocate) the client-side directory cache entry */
DECL_HANDLER(get_directory_cache_entry)
{
    struct dir *dir;
    int *free_entries;
    data_size_t free_size;

    if (!(dir = get_dir_obj( current->process, req->handle, 0 ))) return;

    if (!dir->client_process)
    {
        if ((dir->client_entry = alloc_dir_cache_entry( dir, current->process )) == -1) goto done;
        dir->client_process = (struct process *)grab_object( current->process );
    }

    if (dir->client_process == current->process) reply->entry = dir->client_entry;
    else set_error( STATUS_SHARING_VIOLATION );

done:  /* allow freeing entries even on failure */
    free_size = get_reply_max_size();
    free_entries = get_free_dir_cache_entries( current->process, &free_size );
    if (free_entries) set_reply_data_ptr( free_entries, free_size );

    release_object( dir );
}

/* enable change notifications for a directory */
DECL_HANDLER(read_directory_changes)
{
    struct dir *dir;
    struct async *async;

    if (!req->filter)
    {
        set_error(STATUS_INVALID_PARAMETER);
        return;
    }

    dir = get_dir_obj( current->process, req->async.handle, 0 );
    if (!dir)
        return;

    /* requests don't timeout */
    if (!(async = create_async( dir->fd, current, &req->async, NULL ))) goto end;
    fd_queue_async( dir->fd, async, ASYNC_TYPE_WAIT );

    /* assign it once */
    if (!dir->filter)
    {
        init_inotify();
        insert_change( dir );
        dir->filter = req->filter;
        dir->subtree = req->subtree;
        dir->want_data = req->want_data;
    }

    /* if there's already a change in the queue, send it */
    if (!list_empty( &dir->change_records ))
        fd_async_wake_up( dir->fd, ASYNC_TYPE_WAIT, STATUS_ALERTED );

    /* setup the real notification */
    if (!inotify_adjust_changes( dir ))
        dnotify_adjust_changes( dir );

    set_error(STATUS_PENDING);

    release_object( async );
end:
    release_object( dir );
}

DECL_HANDLER(read_change)
{
    struct change_record *record, *next;
    struct dir *dir;
    struct list events;
    char *data, *event;
    int size = 0;

    dir = get_dir_obj( current->process, req->handle, 0 );
    if (!dir)
        return;

    list_init( &events );
    list_move_tail( &events, &dir->change_records );
    release_object( dir );

    if (list_empty( &events ))
    {
        set_error( STATUS_NO_DATA_DETECTED );
        return;
    }

    LIST_FOR_EACH_ENTRY( record, &events, struct change_record, entry )
    {
        size += (offsetof(struct filesystem_event, name[record->event.len])
                + sizeof(int)-1) / sizeof(int) * sizeof(int);
    }

    if (size > get_reply_max_size())
        set_error( STATUS_BUFFER_TOO_SMALL );
    else if ((data = mem_alloc( size )) != NULL)
    {
        event = data;
        LIST_FOR_EACH_ENTRY( record, &events, struct change_record, entry )
        {
            data_size_t len = offsetof( struct filesystem_event, name[record->event.len] );

            /* FIXME: rename events are sometimes reported as delete/create */
            if (record->event.action == FILE_ACTION_RENAMED_OLD_NAME)
            {
                struct list *elem = list_next( &events, &record->entry );
                if (elem)
                    next = LIST_ENTRY(elem, struct change_record, entry);

                if (elem && next->cookie == record->cookie)
                    next->cookie = 0;
                else
                    record->event.action = FILE_ACTION_REMOVED;
            }
            else if (record->event.action == FILE_ACTION_RENAMED_NEW_NAME && record->cookie)
                record->event.action = FILE_ACTION_ADDED;

            memcpy( event, &record->event, len );
            event += len;
            if (len % sizeof(int))
            {
                memset( event, 0, sizeof(int) - len % sizeof(int) );
                event += sizeof(int) - len % sizeof(int);
            }
        }
        set_reply_data_ptr( data, size );
    }

    LIST_FOR_EACH_ENTRY_SAFE( record, next, &events, struct change_record, entry )
    {
        list_remove( &record->entry );
        free( record );
    }
}
