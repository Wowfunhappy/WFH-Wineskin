/*
 * WINESKIN: the GLSL compiler's memory blocks are kept and handed out again.
 *
 * macOS's GLSL compiler (libGLProgrammability) takes its memory from pools
 * whose nodes it maps and unmaps itself: some 280 mmap() and munmap() calls
 * for a program of a few hundred lines, most of them for 32 KiB. Each takes
 * the process's memory map exclusively, and each new page faults. While a
 * game's own threads load (map memory, touch fresh pages) those calls wait
 * for the map: compiling one program took 37 ms alone, 54 ms beside three
 * such threads and 92 ms beside eight, and 74% of Bit.Trip Rerunner's shader
 * compile time while it loads was inside mmap()
 * (~/WineskinTests/perf/tools/compilefault, mmaphook).
 *
 * The compiler calls mmap() from inside the dyld shared cache, where dyld's
 * interposing does not reach, so the entries of libsystem's mmap() and
 * munmap() are replaced with jumps to the functions here when ntdll.so is
 * loaded, which is before the process has a second thread. Calls from
 * anywhere else go on to the system calls as libsystem's own wrappers pass
 * them. An anonymous mapping the compiler made and unmaps whole is kept (up to 32 MiB of
 * them, each at most 4 MiB) and given to its next request of that size,
 * zeroed as a new mapping is.
 *
 * In a 32-bit process the compiler calls the functions that C code gets under
 * the names mmap() and munmap() there too (mmap$UNIX2003, munmap$UNIX2003).
 *
 * WINESKIN_NO_GLSL_POOL=1 leaves libsystem as it is.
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

#if 0
#pragma makedep unix
#endif

#include "config.h"

#if defined(__APPLE__) && (defined(__x86_64__) || defined(__i386__))

#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <dlfcn.h>
#include <libkern/OSAtomic.h>
#include <mach/mach.h>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>

extern void *__mmap( void *addr, size_t len, int prot, int flags, int fd, off_t offset );
extern int __munmap( void *addr, size_t len );

#define POOL_SLOTS 512
#define POOL_MAX_BLOCK (4u << 20)
#define POOL_MAX_BYTES (32u << 20)

static struct
{
    void *addr;
    size_t size;
} pool[POOL_SLOTS];
static size_t pool_bytes;
static OSSpinLock pool_lock;

/* The anonymous mappings the compiler holds: only these are kept when it unmaps them. */
#define LIVE_SLOTS 4096
static struct
{
    void *addr;
    size_t size;
} live[LIVE_SLOTS];

static inline unsigned int live_hash( void *addr )
{
    return (unsigned int)(((uintptr_t)addr >> 12) * 2654435761u) % LIVE_SLOTS;
}

/* Called with pool_lock held. */
static void live_add( void *addr, size_t size )
{
    unsigned int i, idx = live_hash( addr );

    for (i = 0; i < 16; ++i, idx = (idx + 1) % LIVE_SLOTS)
    {
        if (live[idx].addr && live[idx].addr != addr) continue;
        live[idx].addr = addr;
        live[idx].size = size;
        return;
    }
}

/* Called with pool_lock held. Entries stay where they are: a removed one leaves its slot free
 * for any address, and a lookup tries every slot an address may have taken. */
static int live_remove( void *addr, size_t size )
{
    unsigned int i, idx = live_hash( addr );

    for (i = 0; i < 16; ++i, idx = (idx + 1) % LIVE_SLOTS)
    {
        if (live[idx].addr != addr) continue;
        live[idx].addr = NULL;
        return live[idx].size == size;
    }
    return 0;
}

/* The compiler's code, once the library is loaded. */
static volatile uintptr_t compiler_start, compiler_end;

static inline int from_compiler( void *ret )
{
    uintptr_t addr = (uintptr_t)ret;
    return addr >= compiler_start && addr < compiler_end;
}

static void *pool_mmap( void *addr, size_t len, int prot, int flags, int fd, off_t offset )
{
    unsigned int i;

    /* As libsystem's mmap(). */
    if ((offset & 0xfff) || !(flags & (MAP_SHARED | MAP_PRIVATE)) || !len)
    {
        errno = EINVAL;
        return MAP_FAILED;
    }
    if (len <= POOL_MAX_BLOCK && !addr && (flags & (MAP_ANON | MAP_FIXED | MAP_SHARED)) == MAP_ANON
            && prot == (PROT_READ | PROT_WRITE) && from_compiler( __builtin_return_address(0) ))
    {
        void *block = NULL;

        OSSpinLockLock( &pool_lock );
        for (i = 0; i < POOL_SLOTS; ++i)
        {
            if (pool[i].addr && pool[i].size == len)
            {
                block = pool[i].addr;
                pool[i].addr = NULL;
                pool_bytes -= len;
                break;
            }
        }
        if (block)
        {
            live_add( block, len );
            OSSpinLockUnlock( &pool_lock );
            memset( block, 0, len );
            return block;
        }
        OSSpinLockUnlock( &pool_lock );
        if ((block = __mmap( addr, len, prot, flags, fd, offset )) != MAP_FAILED)
        {
            OSSpinLockLock( &pool_lock );
            live_add( block, len );
            OSSpinLockUnlock( &pool_lock );
        }
        return block;
    }
    return __mmap( addr, len, prot, flags, fd, offset );
}

static int pool_munmap( void *addr, size_t len )
{
    unsigned int i;

    if (len && len <= POOL_MAX_BLOCK && from_compiler( __builtin_return_address(0) ))
    {
        int kept = 0;

        OSSpinLockLock( &pool_lock );
        if (live_remove( addr, len ) && pool_bytes + len <= POOL_MAX_BYTES)
        {
            for (i = 0; i < POOL_SLOTS; ++i)
            {
                if (pool[i].addr) continue;
                pool[i].addr = addr;
                pool[i].size = len;
                pool_bytes += len;
                kept = 1;
                break;
            }
        }
        OSSpinLockUnlock( &pool_lock );
        if (kept) return 0;
    }
    return __munmap( addr, len );
}

#ifdef __x86_64__
typedef struct mach_header_64 native_mach_header;
typedef struct segment_command_64 native_segment_command;
#define NATIVE_MH_MAGIC MH_MAGIC_64
#define NATIVE_LC_SEGMENT LC_SEGMENT_64
#else
typedef struct mach_header native_mach_header;
typedef struct segment_command native_segment_command;
#define NATIVE_MH_MAGIC MH_MAGIC
#define NATIVE_LC_SEGMENT LC_SEGMENT
#endif

static void image_added( const struct mach_header *header, intptr_t slide )
{
    const native_mach_header *mh = (const native_mach_header *)header;
    const struct load_command *cmd;
    Dl_info info;
    unsigned int i;

    if (compiler_start || mh->magic != NATIVE_MH_MAGIC) return;
    if (!dladdr( header, &info ) || !info.dli_fname || !strstr( info.dli_fname, "libGLProgrammability" )) return;
    cmd = (const struct load_command *)(mh + 1);
    for (i = 0; i < mh->ncmds; ++i, cmd = (const struct load_command *)((const char *)cmd + cmd->cmdsize))
    {
        const native_segment_command *segment = (const native_segment_command *)cmd;

        if (cmd->cmd != NATIVE_LC_SEGMENT || strcmp( segment->segname, "__TEXT" )) continue;
        compiler_end = (uintptr_t)header + segment->vmsize;
        compiler_start = (uintptr_t)header;
        return;
    }
}

/* Makes "function" jump to "target". */
static int redirect( void *function, void *target )
{
#ifdef __x86_64__
    /* movabs $target, %rax; jmp *%rax */
    unsigned char code[12] = {0x48, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xe0};
    const unsigned int address_offset = 2;
#else
    /* mov $target, %eax; jmp *%eax */
    unsigned char code[7] = {0xb8, 0, 0, 0, 0, 0xff, 0xe0};
    const unsigned int address_offset = 1;
#endif
    vm_address_t start = (vm_address_t)function & ~(vm_address_t)0xfff;
    vm_size_t size = (((vm_address_t)function + sizeof(code) + 0xfff) & ~(vm_address_t)0xfff) - start;

    memcpy( code + address_offset, &target, sizeof(target) );
    /* The pages stay executable: this function's own callees may be on them. */
    if (vm_protect( mach_task_self(), start, size, FALSE,
                    VM_PROT_READ | VM_PROT_WRITE | VM_PROT_EXECUTE | VM_PROT_COPY ))
        return 0;
    memcpy( function, code, sizeof(code) );
    vm_protect( mach_task_self(), start, size, FALSE, VM_PROT_READ | VM_PROT_EXECUTE );
    return 1;
}

__attribute__((constructor)) static void glsl_pool_init(void)
{
    const char *env = getenv( "WINESKIN_NO_GLSL_POOL" );

    if (env && *env && *env != '0') return;
    /* munmap() first: with only mmap() redirected nothing is kept, so nothing is handed out. */
    if (!redirect( munmap, pool_munmap )) return;
    if (!redirect( mmap, pool_mmap )) return;
    _dyld_register_func_for_add_image( image_added );
}

#endif /* __APPLE__ && (__x86_64__ || __i386__) */
