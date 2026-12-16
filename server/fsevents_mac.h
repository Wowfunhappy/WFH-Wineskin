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

/* An event as the pipe carries it: this header, then len bytes of the item's path (no NUL) */
struct mac_fsevent
{
    int          id;     /* the id given to mac_fsevents_watch */
    unsigned int flags;  /* kFSEventStreamEventFlag* */
    unsigned int len;
};

/* the id of a record that stands for events too long for the pipe: every watched directory is to be
   compared afresh */
#define MAC_FSEVENT_RESCAN_ID  -1

/* the FSEvents item flags (FSEvents.h) */
#define MAC_FSEVENT_MUST_SCAN_SUBDIRS  0x00000001
#define MAC_FSEVENT_ITEM_CREATED       0x00000100
#define MAC_FSEVENT_ITEM_REMOVED       0x00000200
#define MAC_FSEVENT_ITEM_INODE_META    0x00000400
#define MAC_FSEVENT_ITEM_RENAMED       0x00000800
#define MAC_FSEVENT_ITEM_MODIFIED      0x00001000
#define MAC_FSEVENT_ITEM_FINDER_INFO   0x00002000
#define MAC_FSEVENT_ITEM_CHANGE_OWNER  0x00004000
#define MAC_FSEVENT_ITEM_XATTR         0x00008000
#define MAC_FSEVENT_ITEM_IS_DIR        0x00020000

/* the pipe's read end (non-blocking), created on the first call; -1 on failure */
extern int mac_fsevents_init( void );
/* starts reporting the items in and below path with the id; the stream, or NULL */
extern void *mac_fsevents_watch( const char *path, int id );
extern void mac_fsevents_unwatch( void *stream );
/* a path (len bytes of UTF-8) with its names in the form a volume stores them in (decomposed, as HFS+ does), which
   FSEvents paths and paths given to system calls need not be; the length written to buffer (NUL-terminated), or 0 */
extern size_t mac_fsevents_stored_form( const char *path, size_t len, char *buffer, size_t size );
/* whether two names (UTF-8, in the form the volume stores) are the same but for case */
extern int mac_fsevents_same_name( const char *a, size_t a_len, const char *b, size_t b_len );
/* a hash of a name (UTF-8) folded to one case, the same for names mac_fsevents_same_name() takes for one: the
   hash of its UTF-16 units, each times 31 plus the next, as an ASCII name lowered gives it */
extern unsigned int mac_fsevents_fold_hash( const char *name, size_t len );
/* whether events were lost since the last call (the pipe was full): every watched directory is to be
   compared afresh */
extern int mac_fsevents_overflowed( void );
