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
#include <sys/attr.h>
#include <sys/event.h>
#include <sys/mount.h>
#include <sys/vnode.h>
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
    struct list   *folded;           /* the same, by their names folded to one case (as many buckets) */
    unsigned int   known_size;       /* number of buckets */
    unsigned int   known_count;      /* number of items */
    unsigned int   entry_count;      /* number of them that are the directory's own entries */
    int            counts_entries;   /* the volume tells the directory's number of entries */
    unsigned int   absent_count;     /* number of items known not to exist */
    struct list    absent;           /* those items, oldest first */
    int            deleted;          /* a vnode event says the directory was removed */
    unsigned int   path_asked;       /* the change (flush_serial) its path was last asked of its fd for */
    int            reports_below;    /* counted among the subtree watches */
    int            changed;          /* a vnode event says its entries changed */
    dev_t          dev;              /* the directory's device and inode numbers */
    ino_t          ino;
    int            vnode_unix_fd;    /* the directory's fd its kqueue vnode event is registered on, or -1 */
    struct above_dir **above;        /* the directories above it, below its volume's root */
    unsigned int   nb_above;
#endif
};

#if defined(__APPLE__) && !defined(HAVE_SYS_INOTIFY_H)  /* WINESKIN */
static void free_known( struct dir *dir );
static void unwatch_vnode( struct dir *dir );
static void watch_above( struct dir *dir );
static void unwatch_above( struct dir *dir );
static void fsevents_follow_path( struct dir *dir );
static int is_watching( struct dir *dir );
static unsigned int subtree_watches;   /* watches that report what the server changes below their own entries */
static unsigned int flush_serial;      /* number of the change being reported */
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
    unwatch_above( dir );
    if (dir->fsevents_stream) mac_fsevents_unwatch( dir->fsevents_stream );
    free( dir->fsevents_path );
    if (dir->reports_below) subtree_watches--;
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

int dir_subtree_watched(void)
{
    return 0;
}

void dir_name_going( const char *name )
{
}

void dir_flush_changes( const char *name, const char *new_name, unsigned int change )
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
 * of the same inode as a rename. FSEvents still reports modifications, and what other programs
 * change below the directory's own entries for a subtree watch.
 *
 * The server names the paths its change touched, and only those are looked at (entries_changed())
 * where that accounts for the whole event: the vnode event says no more than that the directory
 * changed, and a change by someone else can share it, so the names must show a change that brings
 * the number of known entries to the number the volume gives for the directory (HFS+ keeps one).
 * Anything else compares all the entries.
 *
 * Below the directory's own entries no vnode event tells of a change, but the server knows what its
 * own change did there (names_changed()), so a subtree watch reports that at once as well, and in the
 * order the changes were made. An item whose removal was reported there stays known as not existing
 * (set_absent()), so the FSEvents event that comes later for it reports nothing twice. That event
 * names a removed item as the call that removed it did, and an item that exists by a name it was
 * once asked for: what is known goes by the names the directories store, and a removal by both. What
 * other programs change there comes with its FSEvents event; one that removes or renames an item by a
 * name in another case than stored, where the volume doesn't tell case apart, is about the item known
 * by the stored name (find_gone_folded()).
 *
 * A directory moved into the tree brings items that existed before it came: for a subtree watch they
 * are read from it and known (learn_dir()), so that a later event for one of them is a change to it,
 * whatever flags its path's history gives the event. The server knows its own moves; that another
 * program moved a directory in is told by the directory's FSEvents event (renamed, not created).
 *
 * The directory is found by its path for the comparison and for FSEvents (a stream watches a path, so
 * a new one replaces it when the path is another). Its own rename comes as a vnode event, and so does
 * a rename of a directory above it, up to its volume's root (see struct above_dir): at any such event
 * every watched directory's path is asked of its fd again. It is also asked again whenever the server
 * renamed a directory, a vnode event came for the directory, or a path the server changed isn't below
 * it though it may be. A directory whose vnode event says it was removed reports nothing more: its
 * path can be another directory's. */

#define FSEVENTS_MIN_HASH_SIZE 64

struct known_item
{
    struct list        entry;         /* in its hash bucket */
    struct list        fold_entry;    /* in its bucket by its name folded to one case */
    unsigned int       fold;          /* the hash of that */
    struct known_item *parent;        /* the item of the directory it is in, NULL for one of the directory's own entries */
    struct list        children;      /* the items in it */
    struct list        child_entry;   /* in the parent's children */
    struct list        absent_entry;  /* in the directory's absent items */
    ino_t              ino;
    unsigned int       scan;          /* the rescan that last saw the entry */
    int                is_dir;
    int                holder;        /* nothing is known of it: it is there for the items below it */
    int                absent;        /* known not to exist (only below the directory's own entries) */
    int                learned;       /* LEARNED_*: what was in it when it came is known */
    int                walked;        /* known from learn_dir() reading what a directory brought */
    timeout_t          when;          /* since when */
    size_t             len;
    char               name[1];
};

/* how an item came where it is (insert_known()) */
enum came
{
    CAME_RENAMED,   /* by a rename that moved what was known below its old name (move_below()) */
    CAME_NEW,       /* made, or nothing tells: what is in it isn't known */
    CAME_MOVED_IN,  /* into the tree from elsewhere by the server, or by another program as its FSEvents event tells */
    CAME_FOUND,     /* among the directory's own entries, by a comparison: moved in, or made and filled since */
};

#define LEARNED_NO     0
#define LEARNED_SURE   1
#define LEARNED_UNSURE 2  /* found by a comparison: its FSEvents event can still tell it was made, not moved in */
#define LEARNED_UNTOLD 3  /* not learned: an FSEvents event can still tell it was moved in */

#define ABSENT_MIN_LIMIT 1024   /* so many absent items are kept whatever their age */
#define ABSENT_KEEP_TIME (10 * TICKS_PER_SEC)

static struct fd *fsevents_fd;
static int vnode_kqueue = -1;      /* the vnode events of the watched directories and of those above them */
static struct fd *vnode_fd;
static unsigned int vnode_watches;
static unsigned int above_watches;  /* vnode events of directories above watched ones, on fds of their own */
static int fsevents_next_id;
static unsigned int fsevents_next_cookie;
static unsigned int fsevents_scan;
static char fsevents_buffer[PIPE_BUF];
static size_t fsevents_buffered;

static int fsevents_get_poll_events( struct fd *fd )
{
    return POLLIN;
}

static unsigned int name_hash( const char *name, size_t len )
{
    unsigned int hash = 0;
    size_t i;

    for (i = 0; i < len; i++) hash = hash * 31 + (unsigned char)name[i];
    return hash;
}

static struct list *known_bucket( struct dir *dir, const char *name, size_t len )
{
    return &dir->known[name_hash( name, len ) % dir->known_size];
}

struct dir_info
{
    dev_t        dev;
    ino_t        ino;
    unsigned int count;  /* number of entries, ~0 if the volume doesn't tell */
};

/* a directory by its path or, without one, by its fd */
static int get_dir_info( const char *path, int unix_fd, struct dir_info *info )
{
    struct stat st;
    struct
    {
        u_int32_t size;
        dev_t     dev;
        u_int64_t id;
        u_int32_t count;
    } __attribute__((packed)) attrs;
    struct attrlist list;

    memset( &list, 0, sizeof(list) );
    list.bitmapcount = ATTR_BIT_MAP_COUNT;
    list.commonattr = ATTR_CMN_DEVID | ATTR_CMN_FILEID;
    list.dirattr = ATTR_DIR_ENTRYCOUNT;
    if (!(path ? getattrlist( path, &list, &attrs, sizeof(attrs), 0 ) : fgetattrlist( unix_fd, &list, &attrs, sizeof(attrs), 0 )) &&
        attrs.size == sizeof(attrs))
    {
        info->dev = attrs.dev;
        info->ino = attrs.id;
        info->count = attrs.count;
        return 1;
    }
    if (path ? stat( path, &st ) : fstat( unix_fd, &st )) return 0;
    info->dev = st.st_dev;
    info->ino = st.st_ino;
    info->count = ~0u;
    return S_ISDIR(st.st_mode);
}

static int is_own_entry( const struct known_item *item )
{
    return !memchr( item->name, '/', item->len );
}

/* the buckets by name, then those by folded name */
static int alloc_known( struct dir *dir, unsigned int size )
{
    struct list *buckets;
    unsigned int i;

    if (!(buckets = malloc( 2 * size * sizeof(*buckets) ))) return 0;
    for (i = 0; i < 2 * size; i++) list_init( &buckets[i] );
    dir->known = buckets;
    dir->folded = buckets + size;
    dir->known_size = size;
    return 1;
}

/* A hash of a name folded to one case, the same for names the volume takes for one where it doesn't tell case
 * apart (as mac_fsevents_same_name() compares them): ASCII lowered here, others folded by CoreFoundation. */
static unsigned int fold_hash( const char *name, size_t len )
{
    unsigned int hash = 0;
    size_t i;

    for (i = 0; i < len; i++)
    {
        if (name[i] & 0x80) return mac_fsevents_fold_hash( name, len );
        hash = hash * 31 + (unsigned char)(name[i] >= 'A' && name[i] <= 'Z' ? name[i] + 'a' - 'A' : name[i]);
    }
    return hash;
}

/* What is known goes by names in the form the volume stores (a directory's entries come so). A path
 * from FSEvents or one the server was given has the form its name was last asked for in. Returns the
 * name in the stored form, in the buffer when that is another one, and sets its length. */
static const char *stored_form( const char *name, size_t *len, char buffer[PATH_MAX] )
{
    size_t i, ret;

    for (i = 0; i < *len; i++) if (name[i] & 0x80) break;
    if (i == *len || !(ret = mac_fsevents_stored_form( name, *len, buffer, PATH_MAX ))) return name;
    *len = ret;
    return buffer;
}

/* The items are found by name through the hash table, and each one below the directory's own entries
 * is also among the children of the item of the directory it is in, so that what is known below a
 * directory is reached from it. Where nothing is known of that directory, a holder stands for it. */
static struct known_item *find_item( struct dir *dir, const char *name, size_t len )
{
    struct list *bucket = known_bucket( dir, name, len );
    struct known_item *item;

    LIST_FOR_EACH_ENTRY( item, bucket, struct known_item, entry )
        if (item->len == len && !memcmp( item->name, name, len )) return item;
    return NULL;
}

/* an item something is known of */
static struct known_item *find_known( struct dir *dir, const char *name, size_t len )
{
    struct known_item *item = find_item( dir, name, len );

    return item && !item->holder ? item : NULL;
}

/* the directory's fd, or -1 when an unmount closed it; this may run inside any request, whose status stays */
static int peek_unix_fd( struct dir *dir )
{
    unsigned int error = get_error();
    int unix_fd = get_unix_fd( dir->fd );

    set_error( error );
    return unix_fd;
}

static struct known_item *new_known( const char *name, size_t len, ino_t ino, int is_dir )
{
    struct known_item *item;

    if (!(item = malloc( offsetof(struct known_item, name[len]) ))) return NULL;
    item->parent = NULL;
    list_init( &item->children );
    list_init( &item->child_entry );
    item->ino = ino;
    item->scan = fsevents_scan;
    item->is_dir = is_dir;
    item->holder = 0;
    item->absent = 0;
    item->learned = LEARNED_NO;
    item->walked = 0;
    item->when = 0;
    item->len = len;
    memcpy( item->name, name, len );
    return item;
}

/* puts a new item into the table and among the children of its directory's item; 0 without memory for that */
static int link_item( struct dir *dir, struct known_item *item )
{
    struct list *old = dir->known, *ptr;
    unsigned int i, old_size = dir->known_size;
    struct known_item *parent;
    size_t len;

    /* chains stay short however many items there are */
    if (dir->known_count >= 4 * old_size && alloc_known( dir, old_size * 4 ))
    {
        for (i = 0; i < old_size; i++)
        {
            while ((ptr = list_head( &old[i] )))
            {
                struct known_item *moved = LIST_ENTRY( ptr, struct known_item, entry );
                list_remove( ptr );
                list_add_tail( known_bucket( dir, moved->name, moved->len ), ptr );
            }
            while ((ptr = list_head( &old[old_size + i] )))
            {
                struct known_item *moved = LIST_ENTRY( ptr, struct known_item, fold_entry );
                list_remove( ptr );
                list_add_tail( &dir->folded[moved->fold % dir->known_size], ptr );
            }
        }
        free( old );
    }
    for (len = item->len; len && item->name[len - 1] != '/'; len--) /* nothing */;
    if (len && !(parent = find_item( dir, item->name, len - 1 )))
    {
        if (!(parent = new_known( item->name, len - 1, 0, 1 ))) return 0;
        parent->holder = 1;
        if (!link_item( dir, parent ))
        {
            free( parent );
            return 0;
        }
    }
    list_add_tail( known_bucket( dir, item->name, item->len ), &item->entry );
    item->fold = fold_hash( item->name, item->len );
    list_add_tail( &dir->folded[item->fold % dir->known_size], &item->fold_entry );
    dir->known_count++;
    if (len)
    {
        item->parent = parent;
        list_add_tail( &parent->children, &item->child_entry );
    }
    return 1;
}

static void clear_absent( struct dir *dir, struct known_item *item )
{
    item->absent = 0;
    list_remove( &item->absent_entry );
    dir->absent_count--;
}

/* frees an item that has nothing below it */
static void free_item( struct dir *dir, struct known_item *item )
{
    if (item->absent) clear_absent( dir, item );
    if (!item->holder && is_own_entry( item )) dir->entry_count--;
    list_remove( &item->entry );
    list_remove( &item->fold_entry );
    list_remove( &item->child_entry );
    dir->known_count--;
    free( item );
}

static void make_holder( struct dir *dir, struct known_item *item )
{
    if (item->absent) clear_absent( dir, item );
    if (!item->holder && is_own_entry( item )) dir->entry_count--;
    item->holder = 1;
    item->learned = LEARNED_NO;
    item->walked = 0;
}

/* forgets an item: it stays as a holder while items are below it, and holders with nothing below them go */
static void drop_item( struct dir *dir, struct known_item *item )
{
    struct known_item *parent;

    if (!list_empty( &item->children ))
    {
        make_holder( dir, item );
        return;
    }
    do
    {
        parent = item->parent;
        free_item( dir, item );
    } while ((item = parent) && item->holder && list_empty( &item->children ));
}

/* forgets the items below one: those known to exist, and with absent_too those known not to */
static void forget_below( struct dir *dir, struct known_item *item, int absent_too )
{
    struct known_item *child, *next;

    LIST_FOR_EACH_ENTRY_SAFE( child, next, &item->children, struct known_item, child_entry )
    {
        forget_below( dir, child, absent_too );
        if (child->absent && !absent_too) continue;
        if (list_empty( &child->children )) free_item( dir, child );
        else make_holder( dir, child );
    }
}

/* forgets the items below one that learn_dir() brought, and nothing else */
static void forget_walked( struct dir *dir, struct known_item *item )
{
    struct known_item *child, *next;

    LIST_FOR_EACH_ENTRY_SAFE( child, next, &item->children, struct known_item, child_entry )
    {
        forget_walked( dir, child );
        if (!child->walked) continue;
        if (list_empty( &child->children )) free_item( dir, child );
        else make_holder( dir, child );
    }
}

static struct known_item *set_present( struct dir *dir, const char *name, size_t len, ino_t ino, int is_dir, enum came came );

/* Learns what is in a directory that came into the tree with it (moved in): the directory (inode ino, on the
 * watched directory's volume: another one mounted there is left alone) has its path in path, of length len, its
 * name from the watched directory starts at rel. Those items existed before, so a later FSEvents event for one of
 * them is a change to it, whatever its path's history gives the event for flags. */
static void learn_dir( struct dir *dir, char *path, size_t len, size_t rel, ino_t ino )
{
    struct known_item *item;
    struct dirent *de;
    struct stat st;
    size_t name_len;
    int is_dir;
    DIR *d;

    if (!(d = opendir( path ))) return;
    if (fstat( dirfd( d ), &st ) || st.st_dev != dir->dev || st.st_ino != ino)
    {
        closedir( d );
        return;
    }
    while ((de = readdir( d )))
    {
        if (!strcmp( de->d_name, "." ) || !strcmp( de->d_name, ".." )) continue;
        if (len + 1 + (name_len = strlen( de->d_name )) >= PATH_MAX) continue;
        path[len] = '/';
        memcpy( path + len + 1, de->d_name, name_len + 1 );
        if (de->d_type == DT_UNKNOWN) is_dir = !lstat( path, &st ) && S_ISDIR(st.st_mode);
        else is_dir = de->d_type == DT_DIR;
        item = find_item( dir, path + rel, len + 1 + name_len - rel );
        /* what was known of it stays so; what wasn't is the walk's */
        if (!item || item->holder || item->absent || item->ino != de->d_ino)
        {
            if ((item = set_present( dir, path + rel, len + 1 + name_len - rel, de->d_ino, is_dir, CAME_RENAMED )))
                item->walked = 1;
        }
        if (is_dir) learn_dir( dir, path, len + 1 + name_len, rel, de->d_ino );
    }
    closedir( d );
    path[len] = 0;
}

/* An item appears (came: how) where items may be known below its name. A directory brings along what is in it:
 * unless it is empty, what was known below its name is no more. For a subtree watch, what a directory moved in
 * brings is learned; what is known not to exist there stays so unless it is among that. */
static void item_appeared( struct dir *dir, struct known_item *item, enum came came )
{
    int learn = (came == CAME_MOVED_IN || came == CAME_FOUND) && item->is_dir && dir->subtree;
    struct dir_info info;
    char path[PATH_MAX];
    size_t rel;

    item->learned = LEARNED_NO;
    if (!learn && list_empty( &item->children )) return;
    if (item->is_dir &&
        (rel = (size_t)snprintf( path, sizeof(path), "%s/", dir->fsevents_path )) < sizeof(path) &&
        rel + item->len < sizeof(path))
    {
        memcpy( path + rel, item->name, item->len );
        path[rel + item->len] = 0;
        if (get_dir_info( path, -1, &info ) && !info.count) return;
        if (learn)
        {
            forget_below( dir, item, 0 );
            item->learned = came == CAME_FOUND ? LEARNED_UNSURE : LEARNED_SURE;
            learn_dir( dir, path, rel + item->len, rel, item->ino );
            return;
        }
    }
    forget_below( dir, item, 1 );
}

/* How a directory came where it is, as the flags of an FSEvents event for it tell: renamed and not made there
 * is moved in (from elsewhere, or by a rename in the tree that brought along nothing known); made there, or
 * a history of its path that says so, is not (what is in it then comes with events of its own); without
 * either the event doesn't tell. */
static enum came told_came( unsigned int flags )
{
    if (flags & MAC_FSEVENT_ITEM_CREATED) return CAME_NEW;
    if (flags & MAC_FSEVENT_ITEM_RENAMED) return CAME_MOVED_IN;
    return CAME_FOUND;
}

/* what an FSEvents event tells of a directory whose contents were learned or not before it could tell */
static void event_tells( struct dir *dir, struct known_item *item, unsigned int flags )
{
    switch (told_came( flags ))
    {
    case CAME_MOVED_IN:
        if (item->learned == LEARNED_UNSURE) item->learned = LEARNED_SURE;
        else if (item->learned == LEARNED_UNTOLD) item_appeared( dir, item, CAME_MOVED_IN );
        break;
    case CAME_NEW:
        /* made and filled before the comparison: what is in it is to come as made */
        if (item->learned == LEARNED_UNSURE) forget_walked( dir, item );
        item->learned = LEARNED_NO;
        break;
    default:
        break;
    }
}

/* makes a new item one that is known to exist; the item of that name, which is another one where a holder
 * had its place, or NULL without memory for it (the new item is freed then) */
static struct known_item *insert_known( struct dir *dir, struct known_item *item, enum came came )
{
    struct known_item *known = find_item( dir, item->name, item->len );

    if (known)
    {
        if (known->absent) clear_absent( dir, known );
        if (!known->holder && is_own_entry( known )) dir->entry_count--;
        known->holder = 0;
        known->ino = item->ino;
        known->scan = item->scan;
        known->is_dir = item->is_dir;
        known->learned = LEARNED_NO;
        known->walked = 0;
        free( item );
        item = known;
    }
    else if (!link_item( dir, item ))
    {
        free( item );
        return NULL;
    }
    if (is_own_entry( item )) dir->entry_count++;
    if (came != CAME_RENAMED) item_appeared( dir, item, came );
    return item;
}

static struct known_item *add_known( struct dir *dir, const char *name, size_t len, ino_t ino, int is_dir, enum came came )
{
    struct known_item *item;

    if (!(item = new_known( name, len, ino, is_dir ))) return NULL;
    return insert_known( dir, item, came );
}

/* the new name of a renamed item */
static struct known_item *add_renamed( struct dir *dir, const char *name, size_t len, ino_t ino, int is_dir )
{
    return add_known( dir, name, len, ino, is_dir, CAME_RENAMED );
}

/* A directory is renamed: the items known to exist below its old name are known below the new one. What is
 * known not to exist stays where it is. */
static void move_below( struct dir *dir, struct known_item *from, const char *to, size_t to_len )
{
    struct known_item *child, *next, *moved;
    char name[PATH_MAX];
    size_t len;

    LIST_FOR_EACH_ENTRY_SAFE( child, next, &from->children, struct known_item, child_entry )
    {
        if (child->absent || (len = to_len + child->len - from->len) >= sizeof(name)) continue;
        memcpy( name, to, to_len );
        memcpy( name + to_len, child->name + from->len, child->len - from->len );
        if (!child->holder)
        {
            if ((moved = find_item( dir, name, len )))
            {
                if (moved->absent) clear_absent( dir, moved );
                moved->holder = 0;
                moved->ino = child->ino;
                moved->is_dir = child->is_dir;
            }
            else if ((moved = new_known( name, len, child->ino, child->is_dir )) && !link_item( dir, moved ))
            {
                free( moved );
                moved = NULL;
            }
            if (moved)
            {
                moved->learned = child->learned;
                moved->walked = child->walked;
            }
        }
        move_below( dir, child, name, len );
        if (list_empty( &child->children )) free_item( dir, child );
        else make_holder( dir, child );
    }
}

/* forget an item and, for a directory gone, the items below it; what is known not to exist there stays so */
static void remove_known( struct dir *dir, struct known_item *gone )
{
    forget_below( dir, gone, 0 );
    drop_item( dir, gone );
}

/* An item below the directory's own entries whose removal was reported is known not to exist: the
 * FSEvents event of that removal, and events from before it, come later and find it gone, which then
 * tells nothing new. Once there are many such items, those older than any event still to come are
 * forgotten. */
static void set_absent( struct dir *dir, const char *name, size_t len )
{
    struct known_item *item = find_item( dir, name, len );

    if (item) forget_below( dir, item, 0 );
    else
    {
        if (!(item = new_known( name, len, 0, 0 ))) return;
        if (!link_item( dir, item ))
        {
            free( item );
            return;
        }
    }
    if (item->absent) list_remove( &item->absent_entry );
    else dir->absent_count++;
    item->absent = 1;
    item->holder = 0;
    item->ino = 0;
    item->is_dir = 0;
    item->learned = LEARNED_NO;
    item->walked = 0;
    item->when = monotonic_time;
    list_add_tail( &dir->absent, &item->absent_entry );

    while (dir->absent_count > ABSENT_MIN_LIMIT)
    {
        item = LIST_ENTRY( list_head( &dir->absent ), struct known_item, absent_entry );
        if (monotonic_time - item->when <= ABSENT_KEEP_TIME) break;
        drop_item( dir, item );
    }
}

/* an item below the directory's own entries that exists; the item, or NULL without memory for it */
static struct known_item *set_present( struct dir *dir, const char *name, size_t len, ino_t ino, int is_dir, enum came came )
{
    struct known_item *item = find_item( dir, name, len );

    if (!item) return add_known( dir, name, len, ino, is_dir, came );
    if (item->absent) clear_absent( dir, item );
    else if (!item->holder && item->ino == ino) return item;
    item->holder = 0;
    item->ino = ino;
    item->is_dir = is_dir;
    item->learned = LEARNED_NO;
    item->walked = 0;
    if (came != CAME_RENAMED) item_appeared( dir, item, came );
    return item;
}

/* whether a directory above the item, below the watched directory's own entries, is known not to exist */
static int is_below_absent( struct dir *dir, const char *name, size_t len )
{
    struct known_item *item;
    const char *p = memchr( name, '/', len );

    while (p && (p = memchr( p + 1, '/', name + len - p - 1 )))
        if ((item = find_known( dir, name, p - name )) && item->absent) return 1;
    return 0;
}

static void free_known( struct dir *dir )
{
    struct known_item *item, *next;
    unsigned int i;

    if (!dir->known) return;
    for (i = 0; i < dir->known_size; i++)
        LIST_FOR_EACH_ENTRY_SAFE( item, next, &dir->known[i], struct known_item, entry ) free( item );
    free( dir->known );
    dir->known = dir->folded = NULL;
    dir->known_count = dir->entry_count = dir->absent_count = 0;
    list_init( &dir->absent );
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

/* an item as the volume has it */
struct item_info
{
    ino_t  ino;
    int    is_dir;
    int    one_name;    /* the name is the item's only one, as its directory stores it */
    size_t len;
    char   name[1024];
};

/* 1 for an item that exists, 0 for none, -1 when the volume doesn't tell */
static int get_item_info( const char *path, struct item_info *info )
{
    struct
    {
        u_int32_t       size;
        attrreference_t name;
        fsobj_type_t    type;
        u_int64_t       id;
        u_int32_t       links;  /* not for a directory: the name's bytes then start here */
        char            data[1024];
    } __attribute__((packed)) attrs;
    struct attrlist list;
    const char *name;

    memset( &list, 0, sizeof(list) );
    list.bitmapcount = ATTR_BIT_MAP_COUNT;
    list.commonattr = ATTR_CMN_NAME | ATTR_CMN_OBJTYPE | ATTR_CMN_FILEID;
    list.fileattr = ATTR_FILE_LINKCOUNT;
    if (getattrlist( path, &list, &attrs, sizeof(attrs), FSOPT_NOFOLLOW )) return errno == ENOENT ? 0 : -1;
    name = (const char *)&attrs.name + attrs.name.attr_dataoffset;
    if (name < (const char *)&attrs.links || name >= (const char *)&attrs + sizeof(attrs) ||
        !(info->len = strnlen( name, (const char *)&attrs + sizeof(attrs) - name )) || info->len >= sizeof(info->name))
        return -1;
    memcpy( info->name, name, info->len );
    info->ino = attrs.id;
    info->is_dir = attrs.type == VDIR;
    /* a file with several links is one item with one name at a time, whichever was looked up last: the
       name got here can be another link's */
    info->one_name = info->is_dir || (name >= attrs.data && attrs.links <= 1);
    return 1;
}

/* Whether a name got for a path is that of the path's last part, spelled as stored. Just after a rename
 * by another program the volume can still give the item's name of before. */
static int is_name_of( const struct item_info *info, const char *path )
{
    const char *base = strrchr( path, '/' );
    char buffer[PATH_MAX];
    size_t len;

    base = base ? base + 1 : path;
    len = strlen( base );
    base = stored_form( base, &len, buffer );
    return len == info->len && !strncasecmp( base, info->name, len );
}

/* The names the server is about to remove or rename, as their directories store them: a name that is gone
 * can't be asked for. */
static struct
{
    char            *path;
    int              known;  /* whether the item's name is to be had */
    struct item_info info;
} going[2];
static unsigned int nb_going;

void dir_name_going( const char *name )
{
    if (!subtree_watches || nb_going == ARRAY_SIZE(going)) return;
    if (!(going[nb_going].path = strdup( name ))) return;
    going[nb_going].known = get_item_info( name, &going[nb_going].info ) > 0 && going[nb_going].info.one_name &&
                            is_name_of( &going[nb_going].info, name );
    nb_going++;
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
    struct list names[1024], *seen;
    struct dir_info info;
    int is_dir, unix_fd, renamed;
    size_t len;
    DIR *d;

    if (dir->deleted) return;
    for (i = 0; i < ARRAY_SIZE(names); i++) list_init( &names[i] );
    fsevents_follow_path( dir );
    if (!(d = opendir( dir->fsevents_path ))) return;
    /* the path can be another directory's by now (the watched one removed, or on a volume that was unmounted) */
    if (fstat( dirfd( d ), &st ) || st.st_dev != dir->dev || st.st_ino != dir->ino)
    {
        closedir( d );
        return;
    }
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
        /* a directory read while it changes can give a name twice */
        seen = &names[name_hash( de->d_name, len ) % ARRAY_SIZE(names)];
        LIST_FOR_EACH_ENTRY( item, seen, struct known_item, child_entry )
            if (item->len == len && !memcmp( item->name, de->d_name, len )) break;
        if (&item->child_entry != seen || !(item = new_known( de->d_name, len, de->d_ino, is_dir ))) continue;
        list_add_tail( &appeared, &item->entry );
        list_add_tail( seen, &item->child_entry );
    }
    closedir( d );

    for (pass = 0; pass < 2; pass++)
    {
        for (i = 0; i < dir->known_size; i++)
        {
            /* remove_known() frees what is known below the item too, in this bucket as well: start the bucket over */
        restart:
            LIST_FOR_EACH_ENTRY( item, &dir->known[i], struct known_item, entry )
            {
                if (item->holder || item->scan == fsevents_scan || !is_own_entry( item )) continue;
                found = NULL;
                LIST_FOR_EACH_ENTRY( next, &appeared, struct known_item, entry )
                    if (next->ino == item->ino && next->scan == fsevents_scan) { found = next; break; }
                if (!pass && found) continue;
                if (notify && found)
                {
                    move_below( dir, item, found->name, found->len );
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
        renamed = !item->scan;
        if (notify && !renamed && (dir->filter & (name_filter( item->is_dir ) | FILE_NOTIFY_CHANGE_CREATION)))
            fsevents_change_notify( dir, FILE_ACTION_ADDED, 0, item->name, item->len );
        item->scan = fsevents_scan;
        list_init( &item->child_entry );
        insert_known( dir, item, renamed ? CAME_RENAMED : notify ? CAME_FOUND : CAME_NEW );
    }
    dir->counts_entries = (unix_fd = peek_unix_fd( dir )) != -1 && get_dir_info( NULL, unix_fd, &info ) &&
                          info.count == dir->entry_count;
}

/* an entry of a directory, as a path the server changed names it */
struct entry_state
{
    int         valid;      /* whether the rest could be found out */
    struct dir_info dir;    /* the directory the path is an entry of */
    int         exists;
    ino_t       ino;
    int         is_dir;
    size_t      len;        /* its name: as the directory stores it if it exists, as the path has it otherwise */
    char        name[1024];
    size_t      was_len;    /* its name before the change: as the directory stored it if that is known
                               (dir_name_going()), as the path has it otherwise */
    char        was[1024];
    int         was_sure;   /* whether that is the name the directory stored */
    char        parent[PATH_MAX];    /* the directory, as the path has it */
    int         has_dir_path;        /* 0 not asked for yet, 1 found, -1 not to be had */
    char        dir_path[PATH_MAX];  /* the directory's path as its fd gives it */
};

static void get_entry_state( const char *path, struct entry_state *state )
{
    const char *asked, *base = strrchr( path, '/' );
    char *parent = state->parent, buffer[PATH_MAX];
    struct item_info info;
    unsigned int i;
    size_t len;

    state->valid = 0;
    state->has_dir_path = 0;
    if (!base)
    {
        strcpy( parent, "." );
        base = path;
    }
    else
    {
        if (!(len = base - path)) len = 1;
        if (len >= sizeof(state->parent)) return;
        memcpy( parent, path, len );
        parent[len] = 0;
        base++;
    }
    if (!*base || !get_dir_info( parent, -1, &state->dir )) return;
    len = strlen( base );
    asked = stored_form( base, &len, buffer );
    if (len >= sizeof(state->name)) return;

    switch (get_item_info( path, &info ))
    {
    case 1:
        if (!info.one_name || !is_name_of( &info, path )) return;
        state->exists = 1;
        state->ino = info.ino;
        state->is_dir = info.is_dir;
        memcpy( state->name, info.name, info.len );
        state->len = info.len;
        break;
    case 0:
        state->exists = 0;
        state->ino = 0;
        state->is_dir = 0;
        memcpy( state->name, asked, len );
        state->len = len;
        break;
    default:
        return;
    }

    memcpy( state->was, asked, len );
    state->was_len = len;
    state->was_sure = 0;
    for (i = 0; i < nb_going; i++)
    {
        if (strcmp( going[i].path, path )) continue;
        if (!going[i].known) return;
        memcpy( state->was, going[i].info.name, going[i].info.len );
        state->was_len = going[i].info.len;
        state->was_sure = 1;
        break;
    }
    /* a name can only be spelled as it is stored where the volume tells case apart */
    if (!state->was_sure && !state->exists) state->was_sure = pathconf( parent, _PC_CASE_SENSITIVE ) == 1;
    state->valid = 1;
}

static int is_entry_of( const struct dir *dir, const struct entry_state *state )
{
    return state->dir.dev == dir->dev && state->dir.ino == dir->ino;
}

/* reports what the paths of a change by the server (two for a rename: the old name, then the new one)
 * show of the directory's entries; 0 when that isn't all that changed in the directory */
static int entries_changed( struct dir *dir, const struct entry_state *states, unsigned int count )
{
    const struct entry_state *state, *old, *new, *come[2];
    struct known_item *known, *replaced, *gone[2];
    unsigned int i, cookie, total = 0, nb_states = 0, nb_come = 0, nb_gone = 0;

    if (!dir->counts_entries) return 0;
    for (i = 0; i < count; i++)
    {
        if (!states[i].valid) return 0;
        if (!is_entry_of( dir, &states[i] )) continue;
        total = states[i].dir.count;
        nb_states++;
    }
    if (!nb_states) return 0;

    if (nb_states == 2)
    {
        /* a rename: the old name is gone, or leads to the new one where it differs from it only in what the
           volume takes for equal, and the new name is the old one's item */
        old = &states[0];
        new = &states[1];
        known = find_known( dir, old->was, old->was_len );
        if (known && new->exists && new->ino == known->ino &&
            (known->len != new->len || memcmp( known->name, new->name, new->len )) &&
            (!old->exists || (old->ino == new->ino && old->len == new->len && !memcmp( old->name, new->name, new->len ))))
        {
            replaced = find_known( dir, new->name, new->len );
            if (dir->entry_count - (replaced ? 1 : 0) != total) return 0;
            if (replaced)
            {
                if (dir->filter & name_filter( replaced->is_dir ))
                    fsevents_change_notify( dir, FILE_ACTION_REMOVED, 0, replaced->name, replaced->len );
                remove_known( dir, replaced );
            }
            if (dir->filter & name_filter( new->is_dir ))
            {
                cookie = new_cookie();
                fsevents_change_notify( dir, FILE_ACTION_RENAMED_OLD_NAME, cookie, known->name, known->len );
                fsevents_change_notify( dir, FILE_ACTION_RENAMED_NEW_NAME, cookie, new->name, new->len );
            }
            move_below( dir, known, new->name, new->len );
            remove_known( dir, known );
            add_renamed( dir, new->name, new->len, new->ino, new->is_dir );
            return 1;
        }
    }

    for (i = 0; i < count; i++)
    {
        state = &states[i];
        if (!is_entry_of( dir, state )) continue;
        known = state->exists ? find_known( dir, state->name, state->len ) : find_known( dir, state->was, state->was_len );
        if (state->exists)
        {
            if (known && known->ino != state->ino) return 0;
            if (known || (nb_come && come[0]->len == state->len && !memcmp( come[0]->name, state->name, state->len )))
                continue;
            come[nb_come++] = state;
        }
        else if (known && !(nb_gone && gone[0] == known)) gone[nb_gone++] = known;
    }
    if (!nb_come && !nb_gone) return 0;
    if (dir->entry_count - nb_gone + nb_come != total) return 0;

    for (i = 0; i < nb_gone; i++)
    {
        if (dir->filter & name_filter( gone[i]->is_dir ))
            fsevents_change_notify( dir, FILE_ACTION_REMOVED, 0, gone[i]->name, gone[i]->len );
        remove_known( dir, gone[i] );
    }
    for (i = 0; i < nb_come; i++)
    {
        if (dir->filter & (name_filter( come[i]->is_dir ) | FILE_NOTIFY_CHANGE_CREATION))
            fsevents_change_notify( dir, FILE_ACTION_ADDED, 0, come[i]->name, come[i]->len );
        /* the new name of a rename from another directory: moved in */
        add_known( dir, come[i]->name, come[i]->len, come[i]->ino, come[i]->is_dir,
                   come[i] == &states[1] ? CAME_MOVED_IN : CAME_NEW );
    }
    return 1;
}

/* An event's path has a directory by the name it was first asked for, which a rename to another spelling
 * leaves in the paths of events from before it: the path of the item (relpath, its name from name_pos) with its
 * directory as that is called by now, which is how the server's own changes there are known. The length, or 0
 * if that is no other path. Its directory becomes known. */
static size_t get_event_dir( struct dir *dir, const char *item, const char *relpath, size_t len, size_t name_pos,
                             char buffer[PATH_MAX] )
{
    char parent[PATH_MAX], path[PATH_MAX], form[PATH_MAX];
    const char *slash = strrchr( item, '/' ), *stored;
    size_t dir_len, ret = 0, rel_len;
    struct stat st;
    int unix_fd;

    if (!slash || slash == item || (size_t)(slash - item) >= sizeof(parent)) return 0;
    memcpy( parent, item, slash - item );
    parent[slash - item] = 0;
    if ((unix_fd = open( parent, O_EVTONLY )) == -1) return 0;
    if (fcntl( unix_fd, F_GETPATH, path ) != -1 && !fstat( unix_fd, &st ))
    {
        if ((dir_len = strlen( dir->fsevents_path )) == 1) dir_len = 0;
        if (!strncmp( path, dir->fsevents_path, dir_len ) && path[dir_len] == '/')
        {
            rel_len = strlen( path + dir_len + 1 );
            stored = stored_form( path + dir_len + 1, &rel_len, form );
            if (rel_len + 1 + len - name_pos < PATH_MAX)
            {
                if (rel_len != name_pos - 1 || memcmp( stored, relpath, rel_len ))
                {
                    memcpy( buffer, stored, rel_len );
                    buffer[rel_len] = '/';
                    memcpy( buffer + rel_len + 1, relpath + name_pos, len - name_pos );
                    ret = rel_len + 1 + len - name_pos;
                }
                if (memchr( stored, '/', rel_len )) set_present( dir, stored, rel_len, st.st_ino, 1, CAME_RENAMED );
            }
        }
    }
    close( unix_fd );
    return ret;
}

/* an item below the directory's own entries that an FSEvents event (its flags) shows to exist, where it wasn't
 * known to */
static void set_present_told( struct dir *dir, const char *name, size_t len, ino_t ino, int is_dir, unsigned int flags )
{
    enum came came = told_came( flags );
    struct known_item *item;

    set_present( dir, name, len, ino, is_dir, came == CAME_MOVED_IN ? CAME_MOVED_IN : CAME_NEW );
    if (came == CAME_FOUND && is_dir && dir->subtree && (item = find_known( dir, name, len )))
        item->learned = LEARNED_UNTOLD;
}

static int is_ascii( const char *name, size_t len )
{
    while (len--) if (*name++ & 0x80) return 0;
    return 1;
}

/* whether two names in the form the volume stores are the same but for case */
static int same_name( const char *a, size_t a_len, const char *b, size_t b_len )
{
    if (is_ascii( a, a_len ) && is_ascii( b, b_len )) return a_len == b_len && !strncasecmp( a, b, a_len );
    return mac_fsevents_same_name( a, a_len, b, b_len );
}

/* an item, not a holder, known by a name that is the same as name but for case: one known to exist before one known
 * not to */
static struct known_item *find_folded( struct dir *dir, const char *name, size_t len )
{
    unsigned int fold = fold_hash( name, len );
    struct known_item *item, *absent = NULL;

    LIST_FOR_EACH_ENTRY( item, &dir->folded[fold % dir->known_size], struct known_item, fold_entry )
    {
        if (item->fold != fold || item->holder || !same_name( item->name, item->len, name, len )) continue;
        if (!item->absent) return item;
        if (!absent) absent = item;
    }
    return absent;
}

/* An item gone, named by the event's path (item, the full one; relpath from the watched directory) in another
 * spelling than it is known by: the call that removed or renamed it named it so, and the volume doesn't tell case
 * apart. The item known by the name the same but for case, which is gone too, or NULL. */
static struct known_item *find_gone_folded( struct dir *dir, const char *item, const char *relpath, size_t len )
{
    char parent[PATH_MAX], path[PATH_MAX];
    const char *slash = strrchr( item, '/' );
    struct known_item *known;
    struct item_info info;
    long sensitive = -1;

    if (!(known = find_folded( dir, relpath, len ))) return NULL;
    if (slash && slash > item && (size_t)(slash - item) < sizeof(parent))
    {
        memcpy( parent, item, slash - item );
        parent[slash - item] = 0;
        sensitive = pathconf( parent, _PC_CASE_SENSITIVE );
    }
    if (sensitive == -1) sensitive = pathconf( dir->fsevents_path, _PC_CASE_SENSITIVE );
    if (sensitive != 0) return NULL;
    if (known->absent) return known;
    if ((size_t)snprintf( path, sizeof(path), "%s/%.*s", dir->fsevents_path, (int)known->len, known->name ) >= sizeof(path) ||
        get_item_info( path, &info ))
        return NULL;
    return known;
}

static void fsevents_dispatch( const struct mac_fsevent *event, const char *path )
{
    unsigned int flags = event->flags, modify_filter = 0, cookie;
    struct known_item *known;
    const char *relpath, *base;
    char item[PATH_MAX + 1], stored[PATH_MAX], named[PATH_MAX], renamed[PATH_MAX];
    struct item_info info;
    struct stat st;
    struct dir *dir;
    size_t dir_len, len, full_len;
    int exists, is_dir, is_stored;

    LIST_FOR_EACH_ENTRY( dir, &change_list, struct dir, entry )
        if (dir->fsevents_stream && dir->fsevents_id == event->id) break;
    if (&dir->entry == &change_list || !dir->fsevents_path || !dir->known || !is_watching( dir )) return;
    if ((dir_len = strlen( dir->fsevents_path )) == 1) dir_len = 0;  /* the root directory */
    if (event->len < dir_len || (memcmp( path, dir->fsevents_path, dir_len ) &&
                                 strncasecmp( path, dir->fsevents_path, dir_len )))
        return;  /* outside the directory */
    if (event->len == dir_len || (event->len == dir_len + 1 && path[dir_len] == '/'))
    {
        if (flags & MAC_FSEVENT_MUST_SCAN_SUBDIRS) fsevents_rescan( dir, 1 );
        return;  /* the directory itself */
    }
    if (path[dir_len] != '/') return;
    len = event->len - dir_len - 1;
    relpath = stored_form( path + dir_len + 1, &len, stored );
    for (base = relpath; base < relpath + len && !(*base & 0x80); base++) /* nothing */;
    is_stored = relpath == stored || base == relpath + len;
    if (!dir->subtree && memchr( relpath, '/', len )) return;

    memcpy( item, path, event->len );
    item[event->len] = 0;
    full_len = len;
    switch (get_item_info( item, &info ))
    {
    case 1:
        exists = 1;
        st.st_ino = info.ino;
        is_dir = info.is_dir;
        for (base = relpath + len; base > relpath && base[-1] != '/'; base--) /* nothing */;
        /* the path can have the item's directory by a spelling that isn't the one it is known by */
        if (base > relpath && !((known = find_known( dir, relpath, base - relpath - 1 )) && !known->absent) &&
            (len = get_event_dir( dir, item, relpath, len, base - relpath, renamed )))
        {
            relpath = renamed;
            for (base = relpath + len; base > relpath && base[-1] != '/'; base--) /* nothing */;
        }
        else len = full_len;
        /* the path has the item's name as it was once asked for; what is known has it as its directory stores it */
        if (is_stored && info.one_name && is_name_of( &info, item ) && (base - relpath) + info.len < sizeof(named) &&
            (len - (base - relpath) != info.len || memcmp( base, info.name, info.len )))
        {
            memcpy( named, relpath, base - relpath );
            memcpy( named + (base - relpath), info.name, info.len );
            len = (base - relpath) + info.len;
            relpath = named;
        }
        break;
    case 0:
        exists = 0;
        is_dir = !!(flags & MAC_FSEVENT_ITEM_IS_DIR);
        break;
    default:
        exists = !lstat( item, &st );
        is_dir = exists ? S_ISDIR(st.st_mode) : !!(flags & MAC_FSEVENT_ITEM_IS_DIR);
        break;
    }
    known = find_known( dir, relpath, len );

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
        if (exists != !!known || (known && known->ino != st.st_ino))
        {
            fsevents_rescan( dir, 1 );
            known = find_known( dir, relpath, len );
        }
        else if (known && (modify_filter & dir->filter))
            fsevents_change_notify( dir, FILE_ACTION_MODIFIED, 0, relpath, len );
        if (known && known->learned >= LEARNED_UNSURE) event_tells( dir, known, flags );
        return;
    }

    if (!exists)
    {
        /* named otherwise than stored: the item known by its stored name is the one gone */
        if (!known && (known = find_gone_folded( dir, item, relpath, len )) && known->len < sizeof(named))
        {
            memcpy( named, known->name, known->len );
            relpath = named;
            len = known->len;
        }
        if (known && known->absent) return;
        if (is_below_absent( dir, relpath, len ))
        {
            if (known) remove_known( dir, known );
            return;
        }
        /* an item below the directory's own entries that no event showed may still have existed */
        if (!known && !(flags & (MAC_FSEVENT_ITEM_CREATED | MAC_FSEVENT_ITEM_REMOVED | MAC_FSEVENT_ITEM_RENAMED)))
            return;
        if (known) is_dir = known->is_dir;
        set_absent( dir, relpath, len );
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

    if (known && !known->absent && known->ino == st.st_ino)
    {
        if (modify_filter & dir->filter) fsevents_change_notify( dir, FILE_ACTION_MODIFIED, 0, relpath, len );
        if (known->learned >= LEARNED_UNSURE) event_tells( dir, known, flags );
        return;
    }

    if (known && !known->absent)  /* replaced by another item of the same name */
    {
        set_present_told( dir, relpath, len, st.st_ino, is_dir, flags );
        if (dir->filter & name_filter( is_dir ))
        {
            fsevents_change_notify( dir, FILE_ACTION_REMOVED, 0, relpath, len );
            fsevents_change_notify( dir, FILE_ACTION_ADDED, 0, relpath, len );
        }
        return;
    }

    set_present_told( dir, relpath, len, st.st_ino, is_dir, flags );
    if (!known && !(flags & (MAC_FSEVENT_ITEM_CREATED | MAC_FSEVENT_ITEM_RENAMED)))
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

    /* a vnode event may tell that a directory these events are about was removed or renamed */
    dir_flush_changes( NULL, NULL, 0 );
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

/* the path of the directory an entry is in, as a watched directory's path is; NULL if it can't be had */
static const char *get_dir_path( struct entry_state *state )
{
    int unix_fd;

    if (!state->has_dir_path)
    {
        state->has_dir_path = -1;
        if ((unix_fd = open( state->parent, O_EVTONLY )) != -1)
        {
            if (fcntl( unix_fd, F_GETPATH, state->dir_path ) != -1) state->has_dir_path = 1;
            close( unix_fd );
        }
    }
    return state->has_dir_path > 0 ? state->dir_path : NULL;
}

/* the path of an entry, by one of its names, from the watched directory, when that reports its subtree and the
 * entry is below its own entries; the length, or 0 */
static size_t get_below_path( struct dir *dir, struct entry_state *state, const char *name, size_t name_len, char path[PATH_MAX] )
{
    const char *dir_path, *stored, *watched, *base, *part;
    char buffer[PATH_MAX];
    size_t ret, dir_len;
    int len;

    if (!dir->subtree || is_entry_of( dir, state ) || !is_watching( dir ) || !(dir_path = get_dir_path( state ))) return 0;
    if ((dir_len = strlen( dir->fsevents_path )) == 1) dir_len = 0;  /* the root directory */
    if (strncmp( dir_path, dir->fsevents_path, dir_len ) || dir_path[dir_len] != '/')
    {
        /* The watched directory may have another path since a moment ago (a directory above it renamed by
           another program). It keeps its volume and its name, which must then be in the entry's path; its
           fd is asked once for each change. */
        watched = dir->fsevents_path;
        if (state->dir.dev != dir->dev || dir->path_asked == flush_serial) return 0;
        for (base = watched + strlen( watched ); base > watched && base[-1] != '/'; base--) /* nothing */;
        if ((ret = strlen( base )))
        {
            for (part = dir_path; (part = strstr( part, base )); part++)
                if (part > dir_path && part[-1] == '/' && (!part[ret] || part[ret] == '/')) break;
            if (!part) return 0;
        }
        dir->path_asked = flush_serial;
        fsevents_follow_path( dir );
        if (dir->fsevents_path == watched) return 0;
        if ((dir_len = strlen( dir->fsevents_path )) == 1) dir_len = 0;
        if (strncmp( dir_path, dir->fsevents_path, dir_len ) || dir_path[dir_len] != '/') return 0;
    }
    len = snprintf( path, PATH_MAX, "%s/%.*s", dir_path + dir_len + 1, (int)name_len, name );
    if (len >= PATH_MAX) return 0;
    ret = len;
    if ((stored = stored_form( path, &ret, buffer )) != path) memcpy( path, stored, ret );
    return ret;
}

/* An item below the directory's own entries is gone: path names it as the change did, which is how the FSEvents
 * event of the removal will name it, and was as its directory stored it, which is how it is known and reported.
 * Returns whether that is news. */
static int below_gone( struct dir *dir, const char *path, size_t len, const char *was, size_t was_len, int *is_dir )
{
    int same = len == was_len && !memcmp( path, was, len );
    struct known_item *known = find_known( dir, was, was_len ), *asked = same ? known : find_known( dir, path, len );

    if (asked && asked->absent && (!known || known->absent)) return 0;
    if (known && !known->absent) *is_dir = known->is_dir;
    if (!same) set_absent( dir, was, was_len );
    set_absent( dir, path, len );
    return 1;
}

static void below_removed( struct dir *dir, const char *path, size_t len, const char *was, size_t was_len, int is_dir )
{
    if (below_gone( dir, path, len, was, was_len, &is_dir ) && (dir->filter & name_filter( is_dir )))
        fsevents_change_notify( dir, FILE_ACTION_REMOVED, 0, was, was_len );
}

static void below_added( struct dir *dir, const char *path, size_t len, const struct entry_state *state, enum came came )
{
    struct known_item *known = find_known( dir, path, len );

    if (known && !known->absent)
    {
        if (known->ino == state->ino) return;
        below_removed( dir, path, len, path, len, known->is_dir );  /* another item was there */
    }
    set_present( dir, path, len, state->ino, state->is_dir, came );
    if (dir->filter & (name_filter( state->is_dir ) | FILE_NOTIFY_CHANGE_CREATION))
        fsevents_change_notify( dir, FILE_ACTION_ADDED, 0, path, len );
}

static void notify_renamed( struct dir *dir, int is_dir, const char *old, size_t old_len, const char *new, size_t new_len )
{
    unsigned int cookie;

    if (!(dir->filter & name_filter( is_dir ))) return;
    cookie = new_cookie();
    fsevents_change_notify( dir, FILE_ACTION_RENAMED_OLD_NAME, cookie, old, old_len );
    fsevents_change_notify( dir, FILE_ACTION_RENAMED_NEW_NAME, cookie, new, new_len );
}

/* Reports what a change by the server shows of the directory: of its own entries when a vnode event came
 * for it (see entries_changed()), and, for a subtree watch, of what lies below them. The server knows
 * what it did there (change: DIR_CHANGE_*), so those reports wait for no FSEvents event; the event finds
 * the item as it is known by then. A rename between the directory's own entries and below them is one
 * rename. Returns 0 when the names don't account for the vnode event: the entries are then compared. */
static int names_changed( struct dir *dir, struct entry_state *states, unsigned int count, unsigned int change, int event )
{
    struct entry_state *old = &states[0], *new = &states[1];
    struct known_item *known;
    char below[2][PATH_MAX], was[2][PATH_MAX];
    size_t below_len[2] = { 0, 0 }, was_len[2] = { 0, 0 };
    int own[2] = { 0, 0 }, is_dir;
    unsigned int i;

    for (i = 0; i < count; i++)
    {
        struct entry_state *state = &states[i];

        if (!state->valid) return 0;
        if ((own[i] = is_entry_of( dir, state ))) continue;
        if (!(below_len[i] = get_below_path( dir, state, state->name, state->len, below[i] ))) continue;
        was_len[i] = get_below_path( dir, state, state->was, state->was_len, was[i] );
    }
    /* a rename to another spelling of the same name: the old name leads to the item as the new one does */
    if (count == 2 && old->exists && new->exists && old->ino == new->ino && old->len == new->len &&
        !memcmp( old->name, new->name, new->len ) && below_len[0] && was_len[0])
    {
        if (!old->was_sure || (was_len[0] == below_len[1] && !memcmp( was[0], below[1], was_len[0] ))) return 0;
        if ((known = find_known( dir, was[0], was_len[0] )))
        {
            move_below( dir, known, below[1], below_len[1] );
            remove_known( dir, known );
        }
        notify_renamed( dir, new->is_dir, was[0], was_len[0], below[1], below_len[1] );
        set_present( dir, below[1], below_len[1], new->ino, new->is_dir, CAME_RENAMED );
        return 0;
    }
    /* a name gone that may have been stored in another spelling is left to its FSEvents event */
    for (i = 0; i < count; i++)
        if (below_len[i] && !states[i].exists && (!states[i].was_sure || !was_len[i])) below_len[0] = below_len[1] = 0;

    if (count == 2 && below_len[0] && below_len[1])
    {
        if (!old->exists && new->exists)
        {
            if (change & DIR_CHANGE_NEW_REPLACED) below_removed( dir, below[1], below_len[1], below[1], below_len[1], 0 );
            is_dir = new->is_dir;
            if ((known = find_known( dir, was[0], was_len[0] ))) move_below( dir, known, below[1], below_len[1] );
            below_gone( dir, below[0], below_len[0], was[0], was_len[0], &is_dir );
            notify_renamed( dir, new->is_dir, was[0], was_len[0], below[1], below_len[1] );
            set_present( dir, below[1], below_len[1], new->ino, new->is_dir, CAME_RENAMED );
        }
        return 0;
    }
    if (count == 2 && below_len[0] && own[1] && !old->exists && new->exists)
    {
        known = find_known( dir, new->name, new->len );
        if (!event || (known && known->ino == new->ino))
        {
            below_removed( dir, below[0], below_len[0], was[0], was_len[0], new->is_dir );
            return 0;
        }
        if (known)
        {
            if (dir->filter & name_filter( known->is_dir ))
                fsevents_change_notify( dir, FILE_ACTION_REMOVED, 0, known->name, known->len );
            remove_known( dir, known );
        }
        is_dir = new->is_dir;
        if ((known = find_known( dir, was[0], was_len[0] ))) move_below( dir, known, new->name, new->len );
        below_gone( dir, below[0], below_len[0], was[0], was_len[0], &is_dir );
        notify_renamed( dir, new->is_dir, was[0], was_len[0], new->name, new->len );
        add_renamed( dir, new->name, new->len, new->ino, new->is_dir );
        return dir->counts_entries && dir->entry_count == new->dir.count;
    }
    if (count == 2 && own[0] && below_len[1] && !old->exists && new->exists)
    {
        if (change & DIR_CHANGE_NEW_REPLACED) below_removed( dir, below[1], below_len[1], below[1], below_len[1], 0 );
        if (!event || !(known = find_known( dir, old->was, old->was_len )))
        {
            below_added( dir, below[1], below_len[1], new, CAME_MOVED_IN );
            return 0;
        }
        notify_renamed( dir, new->is_dir, known->name, known->len, below[1], below_len[1] );
        move_below( dir, known, below[1], below_len[1] );
        remove_known( dir, known );
        set_present( dir, below[1], below_len[1], new->ino, new->is_dir, CAME_RENAMED );
        return dir->counts_entries && dir->entry_count == old->dir.count;
    }

    if (count == 2)
    {
        /* moved out of the directory's tree, or into it */
        if (below_len[0] && !old->exists) below_removed( dir, below[0], below_len[0], was[0], was_len[0], new->is_dir );
        if (below_len[1] && new->exists)
        {
            if (change & DIR_CHANGE_NEW_REPLACED) below_removed( dir, below[1], below_len[1], below[1], below_len[1], 0 );
            below_added( dir, below[1], below_len[1], new, CAME_MOVED_IN );
        }
    }
    else if (below_len[0])
    {
        if ((change & DIR_CHANGE_REPLACED) && old->exists)
        {
            below_removed( dir, below[0], below_len[0], below[0], below_len[0], 0 );
            below_added( dir, below[0], below_len[0], old, CAME_NEW );
        }
        else if ((change & DIR_CHANGE_MADE) && old->exists) below_added( dir, below[0], below_len[0], old, CAME_NEW );
        else if ((change & DIR_CHANGE_WAS_THERE) && !old->exists)
            below_removed( dir, below[0], below_len[0], was[0], was_len[0], !!(change & DIR_CHANGE_DIRECTORY) );
    }
    return event && entries_changed( dir, states, count );
}

/* whether the directory is still to be found by a path */
static int is_watching( struct dir *dir )
{
    return !dir->deleted && peek_unix_fd( dir ) != -1;
}

/* a stream on the directory's path of now replaces the one on another path; the path stays the stream's. The
 * directories above it can be others then; the path is asked again after they are found, in case a rename came
 * in between. */
static void fsevents_follow_path( struct dir *dir )
{
    int unix_fd = peek_unix_fd( dir );
    unsigned int tries;
    void *stream;
    char *path;

    for (tries = 0; tries < 4; tries++)
    {
        if (dir->deleted || unix_fd == -1 || !(path = malloc( PATH_MAX ))) return;
        if (fcntl( unix_fd, F_GETPATH, path ) == -1 || !strcmp( path, dir->fsevents_path ) ||
            !(stream = mac_fsevents_watch( path, dir->fsevents_id )))
        {
            free( path );
            return;
        }
        mac_fsevents_unwatch( dir->fsevents_stream );
        dir->fsevents_stream = stream;
        free( dir->fsevents_path );
        dir->fsevents_path = path;
        watch_above( dir );
    }
}

/* every watched directory's path asked again: one above them was renamed, or may have been */
static void follow_all_paths(void)
{
    struct dir *dir;

    LIST_FOR_EACH_ENTRY( dir, &change_list, struct dir, entry )
        if (dir->known) fsevents_follow_path( dir );
}

/* whether a watched directory reports what the server changes below its own entries */
int dir_subtree_watched(void)
{
    return subtree_watches != 0;
}

/* reports the changes of each watched directory a vnode event came for, and those of a change the server
 * just made: name, and new_name for the new name of a rename, are its paths (relative to the current
 * directory, as the change was made), or NULL; change (DIR_CHANGE_*) is what the server knows of it. */
static void flush_changes( const char *name, const char *new_name, unsigned int change )
{
    static const struct timespec zero;
    static struct entry_state states[2];
    unsigned int nb_states = 0;
    struct kevent events[16];
    const char *above;
    struct dir *dir;
    int i, count, changed = 0, moved = 0;
    size_t len;

    flush_serial++;
    do
    {
        if ((!vnode_watches && !above_watches) ||
            (count = kevent( vnode_kqueue, NULL, 0, events, ARRAY_SIZE(events), &zero )) <= 0) break;
        for (i = 0; i < count; i++)
        {
            /* a directory renamed or removed: the watched directories below it have other paths */
            if (events[i].fflags & (NOTE_RENAME | NOTE_DELETE)) moved = 1;
            if (!events[i].udata) continue;  /* a directory above watched ones */
            LIST_FOR_EACH_ENTRY( dir, &change_list, struct dir, entry )
            {
                if (dir->vnode_unix_fd == -1 || dir->fsevents_id != (intptr_t)events[i].udata) continue;
                if (events[i].fflags & NOTE_DELETE)
                {
                    dir->deleted = 1;
                    if (dir->reports_below) subtree_watches--;
                    dir->reports_below = 0;
                    unwatch_above( dir );
                }
                if (dir->known) fsevents_follow_path( dir );
                if ((events[i].fflags & NOTE_WRITE) && dir->known) changed = dir->changed = 1;
                break;
            }
        }
    } while (count == ARRAY_SIZE(events));
    if (moved) follow_all_paths();

    /* without a vnode event, a name tells something only below a subtree watch, when the server changed it */
    if (!changed && (!name || !subtree_watches || (!change && !new_name))) return;
    if (name)
    {
        get_entry_state( name, &states[nb_states++] );
        if (new_name) get_entry_state( new_name, &states[nb_states++] );
        /* a directory renamed: the watched directories below it have another path, which an entry's is
           compared with; they are among those below the directory it was in */
        if (new_name && states[1].valid && states[1].exists && states[1].is_dir)
        {
            above = states[0].valid ? get_dir_path( &states[0] ) : NULL;
            if ((len = above ? strlen( above ) : 0) == 1) len = 0;  /* the root directory */
            LIST_FOR_EACH_ENTRY( dir, &change_list, struct dir, entry )
                if (dir->known && (!above || (!strncmp( dir->fsevents_path, above, len ) && dir->fsevents_path[len] == '/')))
                    fsevents_follow_path( dir );
        }
    }
    LIST_FOR_EACH_ENTRY( dir, &change_list, struct dir, entry )
    {
        int event = dir->changed;

        dir->changed = 0;
        if (!dir->known || (!event && !(nb_states && dir->subtree))) continue;
        if ((!nb_states || !names_changed( dir, states, nb_states, change, event )) && event) fsevents_rescan( dir, 1 );
    }
}

void dir_flush_changes( const char *name, const char *new_name, unsigned int change )
{
    if (vnode_watches || above_watches || subtree_watches) flush_changes( name, new_name, change );
    while (nb_going) free( going[--nb_going].path );
}

static void vnode_poll_event( struct fd *fd, int event )
{
    dir_flush_changes( NULL, NULL, 0 );
}

static const struct fd_ops vnode_fd_ops =
{
    .get_poll_events = fsevents_get_poll_events,
    .poll_event      = vnode_poll_event,
};

/* A directory above watched ones, up to their volume's root (which can't be renamed while mounted): when
 * another program renames it, the watched directories below have other paths, which their FSEvents streams
 * don't follow. Its vnode event (NOTE_RENAME, NOTE_DELETE) tells of that. There is one for all the watches
 * below it, found by its device and inode, on an fd of its own (O_EVTONLY, which keeps no volume from being
 * unmounted), or the event of a watched directory that is the same one serves for it while there is one.
 * Its events have no udata: any rename makes every watch ask its fd for its path (flush_changes()). */
struct above_dir
{
    struct list  entry;    /* in above_dirs */
    dev_t        dev;
    ino_t        ino;
    int          unix_fd;  /* the fd its event is registered on, -1 when a watched directory's serves or there is none */
    unsigned int refs;     /* the number of watched directories below it */
};

static struct list above_dirs = LIST_INIT( above_dirs );

static struct above_dir *find_above( dev_t dev, ino_t ino )
{
    struct above_dir *above;

    LIST_FOR_EACH_ENTRY( above, &above_dirs, struct above_dir, entry )
        if (above->dev == dev && above->ino == ino) return above;
    return NULL;
}

/* whether a watched directory other than except is the directory and has a vnode event */
static int is_served( dev_t dev, ino_t ino, struct dir *except )
{
    struct dir *dir;

    LIST_FOR_EACH_ENTRY( dir, &change_list, struct dir, entry )
        if (dir != except && dir->vnode_unix_fd != -1 && !dir->deleted && dir->dev == dev && dir->ino == ino &&
            peek_unix_fd( dir ) == dir->vnode_unix_fd)
            return 1;
    return 0;
}

/* registers the directory's own event, on an fd opened by its path; whether the path led to the directory */
static int register_above( struct above_dir *above, const char *path )
{
    struct kevent ev;
    struct stat st;
    int unix_fd;

    if (!vnode_fd || (unix_fd = open( path, O_EVTONLY )) == -1) return 0;
    fcntl( unix_fd, F_SETFD, FD_CLOEXEC );
    EV_SET( &ev, unix_fd, EVFILT_VNODE, EV_ADD | EV_CLEAR, NOTE_RENAME | NOTE_DELETE, 0, NULL );
    if (fstat( unix_fd, &st ) || st.st_dev != above->dev || st.st_ino != above->ino ||
        kevent( vnode_kqueue, &ev, 1, NULL, 0, NULL ) == -1)
    {
        close( unix_fd );  /* takes its event along */
        return 0;
    }
    above->unix_fd = unix_fd;
    above_watches++;
    return 1;
}

static void unregister_above( struct above_dir *above )
{
    if (above->unix_fd == -1) return;
    close( above->unix_fd );
    above->unix_fd = -1;
    above_watches--;
}

static struct above_dir *grab_above( dev_t dev, ino_t ino, const char *path )
{
    struct above_dir *above;

    if ((above = find_above( dev, ino )))
    {
        /* its fd couldn't be had before, or the watch that served for it went with its fd closed */
        if (above->unix_fd == -1 && !is_served( dev, ino, NULL )) register_above( above, path );
        above->refs++;
        return above;
    }
    if (!(above = malloc( sizeof(*above) ))) return NULL;
    above->dev = dev;
    above->ino = ino;
    above->unix_fd = -1;
    above->refs = 1;
    if (!is_served( dev, ino, NULL )) register_above( above, path );
    list_add_tail( &above_dirs, &above->entry );
    return above;
}

static void release_above( struct above_dir *above )
{
    if (--above->refs) return;
    unregister_above( above );
    list_remove( &above->entry );
    free( above );
}

static void release_above_list( struct above_dir **above, unsigned int count )
{
    while (count) release_above( above[--count] );
    free( above );
}

/* finds the directories above the watched one and holds them, in place of those it held; the path is asked
 * again afterwards, and they are found again if a rename came in between */
static void watch_above( struct dir *dir )
{
    struct above_dir **above = NULL, *item;
    unsigned int count = 0, tries, parts;
    char path[PATH_MAX], again[PATH_MAX], *p;
    struct statfs fs;
    struct stat st;
    size_t root;
    int unix_fd = peek_unix_fd( dir );

    for (tries = 0; tries < 4; tries++)
    {
        release_above_list( above, count );
        above = NULL;
        count = 0;
        if (dir->deleted || unix_fd == -1 || fcntl( unix_fd, F_GETPATH, path ) == -1 || fstatfs( unix_fd, &fs ) == -1) break;
        if ((root = strlen( fs.f_mntonname )) == 1) root = 0;  /* the root directory */
        if (strncmp( path, fs.f_mntonname, root ) || path[root] != '/') break;  /* the volume's root itself */
        for (p = path + root + 1, parts = 0; (p = strchr( p, '/' )); p++) parts++;
        if (parts && !(above = malloc( parts * sizeof(*above) ))) break;
        for (p = path + root + 1; (p = strchr( p, '/' )); p++)
        {
            *p = 0;
            if (!stat( path, &st ) && st.st_dev == dir->dev && (item = grab_above( st.st_dev, st.st_ino, path )))
                above[count++] = item;
            *p = '/';
        }
        if (fcntl( unix_fd, F_GETPATH, again ) != -1 && !strcmp( path, again )) break;
    }
    release_above_list( dir->above, dir->nb_above );
    dir->above = above;
    dir->nb_above = count;
}

static void unwatch_above( struct dir *dir )
{
    release_above_list( dir->above, dir->nb_above );
    dir->above = NULL;
    dir->nb_above = 0;
}

static void watch_vnode( struct dir *dir )
{
    struct above_dir *above;
    struct kevent ev;
    int unix_fd;

    if (!vnode_fd || (unix_fd = get_unix_fd( dir->fd )) == -1) return;
    EV_SET( &ev, unix_fd, EVFILT_VNODE, EV_ADD | EV_CLEAR, NOTE_WRITE | NOTE_RENAME | NOTE_DELETE, 0, (void *)(intptr_t)dir->fsevents_id );
    if (kevent( vnode_kqueue, &ev, 1, NULL, 0, NULL ) == -1) return;
    dir->vnode_unix_fd = unix_fd;
    vnode_watches++;
    /* its event serves for it where it is above other watches; a rename waiting on the event closed with
       the other fd is found by asking the paths again */
    if ((above = find_above( dir->dev, dir->ino )) && above->unix_fd != -1)
    {
        unregister_above( above );
        follow_all_paths();
    }
}

static void unwatch_vnode( struct dir *dir )
{
    unsigned int error = get_error();
    struct above_dir *above;
    struct kevent ev;
    char path[PATH_MAX];
    int unix_fd;

    if (dir->vnode_unix_fd == -1) return;
    /* an unmount closed the fd, and its event with it: the number may be another fd's by now */
    if ((unix_fd = get_unix_fd( dir->fd )) == dir->vnode_unix_fd)
    {
        EV_SET( &ev, dir->vnode_unix_fd, EVFILT_VNODE, EV_DELETE, 0, 0, NULL );
        kevent( vnode_kqueue, &ev, 1, NULL, 0, NULL );
    }
    set_error( error );  /* get_unix_fd() of a closed fd sets one; this may run inside another request */
    dir->vnode_unix_fd = -1;
    vnode_watches--;
    /* where its event served for a directory above other watches, that one needs its own */
    if (dir->deleted || !(above = find_above( dir->dev, dir->ino )) || above->unix_fd != -1 ||
        is_served( dir->dev, dir->ino, dir ))
        return;
    if (unix_fd != -1 && fcntl( unix_fd, F_GETPATH, path ) != -1) register_above( above, path );
    else if (dir->fsevents_path) register_above( above, dir->fsevents_path );
    follow_all_paths();  /* a rename waiting on the event removed with its own */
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
    struct stat st;
    char *path;

    if (!fsevents_fd) return 0;
    if (dir->fsevents_stream) return 1;
    if (!(path = malloc( PATH_MAX ))) return 0;
    if (fcntl( get_unix_fd( dir->fd ), F_GETPATH, path ) == -1 || fstat( get_unix_fd( dir->fd ), &st ) == -1 ||
        !alloc_known( dir, FSEVENTS_MIN_HASH_SIZE ))
    {
        free( path );
        return 0;
    }
    dir->fsevents_id = ++fsevents_next_id;
    dir->dev = st.st_dev;
    dir->ino = st.st_ino;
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
    watch_above( dir );
    if (dir->subtree)
    {
        dir->reports_below = 1;
        subtree_watches++;
    }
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
    dir->known = dir->folded = NULL;
    dir->known_size = dir->known_count = dir->entry_count = 0;
    dir->counts_entries = 0;
    dir->absent_count = 0;
    list_init( &dir->absent );
    dir->deleted = 0;
    dir->path_asked = 0;
    dir->reports_below = 0;
    dir->changed = 0;
    dir->vnode_unix_fd = -1;
    dir->above = NULL;
    dir->nb_above = 0;
}

#else

int dir_subtree_watched(void)
{
    return 0;
}

void dir_name_going( const char *name )
{
}

void dir_flush_changes( const char *name, const char *new_name, unsigned int change )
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
    /* WINESKIN: a request async, for async_handoff() below */
    if (!(async = create_request_async( dir->fd, &req->async, 0 ))) goto end;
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

    /* WINESKIN: a request on a handle without overlapped I/O gets a handle to wait on, as reads do, and the client waits
     * for the result there: a waiter of its own (ReadDirectoryChangesW() without an OVERLAPPED) would not see an error
     * such as a cancellation, which the client doesn't write into its I/O status block for such a handle
     * (async_terminate()). */
    set_error( STATUS_PENDING );
    reply->wait = async_handoff( async, NULL, 0 );
    reply->options = get_fd_options( dir->fd );

    /* if there's already a change in the queue, send it */
    if (!list_empty( &dir->change_records ))
        fd_async_wake_up( dir->fd, ASYNC_TYPE_WAIT, STATUS_ALERTED );

    /* setup the real notification */
    if (!inotify_adjust_changes( dir ))
        dnotify_adjust_changes( dir );

    set_error( STATUS_PENDING );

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
