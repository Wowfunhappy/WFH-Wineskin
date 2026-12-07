/*
 * WINESKIN: NVIDIA fast path for pixel-shader unordered-access-view stores and
 * atomics on macOS 10.9 (OpenGL 4.1, no ARB_shader_image_load_store).
 *
 * The NVIDIA GL driver compiles every shader through its own Cg compiler into
 * NV_gpu_program5 assembly text ("!!NVfp5.0 ..."), then hands that text to an
 * internal assembler. That assembler accepts LOAD/STORE/ATOM on a global GPU
 * address even though nothing in front of it (the GL API, Apple's GLSL front
 * end) can express those operations. This file installs an in-process hook on
 * the assembler and, for pixel shaders that wined3d marked, rewrites the
 * generated text to perform the real memory operations. 64-bit and 32-bit
 * processes alike: the driver bundle is universal, and a 32-bit process loads
 * its i386 slice, which has the same assembler in i386 code (the locators and
 * the hook have a form for each architecture). GPU addresses are 64-bit in
 * both.
 *
 * wined3d (glsl_shader.c) emits, for each marked unordered-access-view store or
 * atomic, a fragment output whose four components carry the operation: x and y
 * the low and high 32 bits of the target GPU address, z the data, and w a
 * constant NVFP_MAGIC | kind. The hook recognises those outputs in the
 * generated text by the magic constant, redirects the component writes to
 * temporaries (which captures the address and data whatever instructions the
 * compiler emits for them; they start zeroed), and appends a STORE or ATOM on
 * that address. The operation is thus self-describing: the splice needs no
 * shared table.
 *
 * A translated body (nvfp_shader.c) replaces a whole fragment program, or a
 * whole vertex, geometry or tessellation evaluation program, whose carrier
 * GLSL wined3d marked (nvfp_find_fullbody(), nvfp_substitute_stage()).
 *
 * The target GPU address is the unordered access view's buffer base (a uniform
 * wined3d sets per draw, nv_fastpath_buffer_va()) plus a byte offset the shader
 * computes. The shader gives the operation no marker, which
 * skips it, unless the offset lies inside the view, so an operation never
 * addresses memory outside a buffer wined3d owns.
 *
 * Everything is gated. At initialisation the GeForce GL driver image must be
 * loaded, independent locators (the assembler's body, the call site that hands
 * it the generated text, and its program-header check; no fixed address) must
 * agree on the assembler entry (nvfp_find_assembler()), and the assembler must
 * be hooked; otherwise, for a non-NVIDIA or pre-Fermi (Tesla driver) GPU, or
 * with WINESKIN_NO_NV_FASTPATH in the environment, the hook is not installed
 * and wined3d uses its storeless GLSL path. Per shader, the driver's assembler
 * must accept the spliced text, or that shader keeps the driver's program. Per
 * draw, a view's address is used only when the resource the OpenGL-buffer chain
 * reaches is one the driver created (nvfp_res_table), and the shader skips a
 * store whose address is zero.
 *
 * This library is free software; you can redistribute it and/or modify it under
 * the terms of the GNU Lesser General Public License as published by the Free
 * Software Foundation; either version 2.1 of the License, or (at your option)
 * any later version.
 *
 * This library is distributed in the hope that it will be useful, but WITHOUT
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS
 * FOR A PARTICULAR PURPOSE.  See the GNU Lesser General Public License for more
 * details.
 *
 * You should have received a copy of the GNU Lesser General Public License
 * along with this library; if not, write to the Free Software Foundation, Inc.,
 * 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

#if 0
#pragma makedep unix
#endif

#include "config.h"

#ifdef __APPLE__

#include <dlfcn.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <pthread.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <mach-o/nlist.h>
#include <sys/mman.h>
#include <OpenGL/OpenGL.h>
#include <OpenGL/gl3.h>
#undef APIENTRY

#include "ntstatus.h"
#define WIN32_NO_STATUS
#include "unixlib.h"
#include "wine/debug.h"

WINE_DEFAULT_DEBUG_CHANNEL(d3d_nvfp);

#ifndef GL_COPY_READ_BUFFER_BINDING
#define GL_COPY_READ_BUFFER_BINDING 0x8f36
#endif

/* GPU-address helpers from the private frameworks the NVIDIA stack is built on,
 * looked up at installation (nvfp_install_once()) so that wined3d.so does not
 * depend on them being present. */
static void *(*p_gfxFindGFXBufferForName)(void *shared, unsigned int name);
static const uint64_t *(*p_IOAccelResourceGetClientSharedPrivate)(void *resource, void **rw);

/* The marker in a sentinel output's .w component: the high 16 bits identify the
 * fast path; bits 0-3 are the operation kind, bits 4-7 a partner output's
 * location (for an operation with two data values), bit 7 (no location needs
 * it) says that the shader tests depth and stencil before it runs, bits 8-11 the output
 * location that carries the operation, and bits 12-15 a salt the hook ignores
 * (it only changes the driver-generated text so a development build can miss
 * the driver's program cache). The location is in the marker because the
 * driver's compiler may build the output in a temporary and write it whole. */
#define NVFP_MAGIC         0x4e560000u
#define NVFP_MAGIC_MASK    0xffff0000u
#define NVFP_KIND_MASK     0x0000000fu
#define NVFP_PARTNER_SHIFT 4
#define NVFP_PARTNER_MASK  0x7u
#define NVFP_EARLY_TESTS   0x80u
#define NVFP_LOC_SHIFT     8
#define NVFP_LOC_MASK      0xfu

enum nvfp_kind
{
    NVFP_STORE = 0,
    NVFP_ATOM_ADD = 1,
    NVFP_ATOM_AND = 2,
    NVFP_ATOM_OR = 3,
    NVFP_ATOM_XOR = 4,
    NVFP_ATOM_UMIN = 5,
    NVFP_ATOM_UMAX = 6,
    NVFP_ATOM_IMIN = 7,
    NVFP_ATOM_IMAX = 8,
    NVFP_ATOM_EXCH = 9,
    /* Compare-and-store: this output carries the address and the compare
     * value; its partner (NVFP_CSWAP_VALUE) carries the value stored. */
    NVFP_ATOM_CSWAP = 10,
    NVFP_CSWAP_VALUE = 11,
    NVFP_KIND_COUNT
};

/* A marker kind (outside the splice kinds) that asks the hook to replace the
 * whole program with a translated body (nvfp_shader.c), not to splice stores
 * into the driver's. The marked output's .z carries the registered body's id. */
#define NVFP_FULLBODY 0xfu

/* The profile argument the driver passes its assembler for each stage. */
#define NV_PROFILE_FRAGMENT 0x8804u
#define NV_PROFILE_VERTEX 0x8620u
#define NV_PROFILE_TESS_CONTROL 0x891eu
#define NV_PROFILE_TESS_EVALUATION 0x891fu
#define NV_PROFILE_GEOMETRY 0x8c26u

static const char *const nvfp_atom_op[NVFP_KIND_COUNT] =
{
    NULL,           /* NVFP_STORE handled separately */
    "ATOM.ADD.U32",
    "ATOM.AND.U32",
    "ATOM.OR.U32",
    "ATOM.XOR.U32",
    "ATOM.MIN.U32",
    "ATOM.MAX.U32",
    "ATOM.MIN.S32",
    "ATOM.MAX.S32",
    "ATOM.EXCH.U32",
    "ATOM.CSWAP.U32",
    NULL,           /* NVFP_CSWAP_VALUE: data only */
};

#define NVFP_MAX_OPS 16

/* ------------------------------------------------------------------ */
/* Loaded-image inspection and in-process hooking (Mach-O, x86_64 and */
/* i386).                                                             */
/* ------------------------------------------------------------------ */

/* The Mach-O structures of the process's own architecture: the GeForce GL
 * driver is a universal bundle, and a 32-bit process loads its i386 slice. */
#ifdef __LP64__
typedef struct mach_header_64 nvfp_mach_header;
typedef struct segment_command_64 nvfp_segment_command;
typedef struct section_64 nvfp_section;
typedef struct nlist_64 nvfp_nlist;
#define NVFP_MH_MAGIC MH_MAGIC_64
#define NVFP_LC_SEGMENT LC_SEGMENT_64
#else
typedef struct mach_header nvfp_mach_header;
typedef struct segment_command nvfp_segment_command;
typedef struct section nvfp_section;
typedef struct nlist nvfp_nlist;
#define NVFP_MH_MAGIC MH_MAGIC
#define NVFP_LC_SEGMENT LC_SEGMENT
#endif

struct nvfp_image
{
    const nvfp_mach_header *mh;
    intptr_t slide;
    uintptr_t text_start, text_size;
};

static int nvfp_find_image(const char *substr, struct nvfp_image *out)
{
    uint32_t i, n = _dyld_image_count();

    for (i = 0; i < n; ++i)
    {
        const nvfp_mach_header *mh = (const void *)_dyld_get_image_header(i);
        const struct load_command *lc;
        uint32_t c;

        if (!strstr(_dyld_get_image_name(i), substr) || !mh || mh->magic != NVFP_MH_MAGIC)
            continue;
        out->mh = mh;
        out->slide = _dyld_get_image_vmaddr_slide(i);
        out->text_start = out->text_size = 0;
        lc = (const void *)(mh + 1);
        for (c = 0; c < mh->ncmds; ++c, lc = (const void *)((const char *)lc + lc->cmdsize))
        {
            const nvfp_segment_command *seg = (const void *)lc;

            if (lc->cmd == NVFP_LC_SEGMENT && !strcmp(seg->segname, "__TEXT"))
            {
                out->text_start = seg->vmaddr + out->slide;
                out->text_size = seg->vmsize;
            }
        }
        return out->text_start != 0;
    }
    return 0;
}

/* Rebinds every lazy/non-lazy import of `symbol` (with leading underscore) in
 * the image to `replacement` (fishhook-style). Returns the number rebound. */
static int nvfp_rebind_import(const nvfp_mach_header *mh, intptr_t slide,
        const char *symbol, void *replacement)
{
    const struct load_command *lc;
    const struct symtab_command *symtab = NULL;
    const struct dysymtab_command *dysymtab = NULL;
    const nvfp_segment_command *linkedit = NULL;
    uint32_t c;
    int done = 0;

    lc = (const void *)(mh + 1);
    for (c = 0; c < mh->ncmds; ++c, lc = (const void *)((const char *)lc + lc->cmdsize))
    {
        if (lc->cmd == LC_SYMTAB) symtab = (const void *)lc;
        else if (lc->cmd == LC_DYSYMTAB) dysymtab = (const void *)lc;
        else if (lc->cmd == NVFP_LC_SEGMENT && !strcmp(((const nvfp_segment_command *)lc)->segname, "__LINKEDIT"))
            linkedit = (const void *)lc;
    }
    if (!symtab || !dysymtab || !linkedit)
        return 0;
    {
        uintptr_t base = slide + linkedit->vmaddr - linkedit->fileoff;
        const nvfp_nlist *syms = (const void *)(base + symtab->symoff);
        const char *strs = (const char *)(base + symtab->stroff);
        const uint32_t *indirect = (const void *)(base + dysymtab->indirectsymoff);

        lc = (const void *)(mh + 1);
        for (c = 0; c < mh->ncmds; ++c, lc = (const void *)((const char *)lc + lc->cmdsize))
        {
            const nvfp_segment_command *seg = (const void *)lc;
            const nvfp_section *sect;
            uint32_t s;

            if (lc->cmd != NVFP_LC_SEGMENT || strcmp(seg->segname, "__DATA"))
                continue;
            sect = (const void *)(seg + 1);
            for (s = 0; s < seg->nsects; ++s, ++sect)
            {
                uint32_t type = sect->flags & SECTION_TYPE, k;
                void **ptrs = (void **)(slide + sect->addr);

                if (type != S_LAZY_SYMBOL_POINTERS && type != S_NON_LAZY_SYMBOL_POINTERS)
                    continue;
                for (k = 0; k < sect->size / sizeof(void *); ++k)
                {
                    uint32_t idx = indirect[sect->reserved1 + k];

                    if (idx & (INDIRECT_SYMBOL_ABS | INDIRECT_SYMBOL_LOCAL) || idx >= symtab->nsyms)
                        continue;
                    if (strcmp(strs + syms[idx].n_un.n_strx, symbol))
                        continue;
                    ptrs[k] = replacement;
                    ++done;
                }
            }
        }
    }
    return done;
}

/* Writes a jump to hook over the first prologue_len bytes of target (which
 * must be whole, position-independent instructions): "movabs rax, hook; jmp
 * rax" in a 64-bit process, "jmp rel32" in a 32-bit one, where every address is
 * in reach of one. Before the jump is written, a trampoline that runs the
 * saved prologue then jumps past it is built and stored in *original, so a
 * call that reaches the hook at once finds it. The pages stay executable while
 * they are written. Returns false, with target unchanged, on failure. */
static bool nvfp_inline_hook(void *target, size_t prologue_len, void *hook, void **original)
{
    unsigned char *t = target, *tramp;
    mach_vm_address_t page = (mach_vm_address_t)(uintptr_t)t & ~(mach_vm_address_t)4095;
#ifdef __x86_64__
    const size_t jump_len = 12;
#else
    const size_t jump_len = 5;
    uint32_t rel;
#endif
    size_t k;

    if (prologue_len < jump_len || prologue_len > 32 || ((uintptr_t)t & 63) == 63)
        return false;
    tramp = mmap(NULL, 4096, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (tramp == MAP_FAILED)
        return false;
    memcpy(tramp, t, prologue_len);
#ifdef __x86_64__
    tramp[prologue_len] = 0x48;
    tramp[prologue_len + 1] = 0xb8;
    *(uint64_t *)(tramp + prologue_len + 2) = (uint64_t)(t + prologue_len);
    tramp[prologue_len + 10] = 0xff;
    tramp[prologue_len + 11] = 0xe0;
#else
    tramp[prologue_len] = 0xe9;
    rel = (uint32_t)(uintptr_t)(t + prologue_len) - (uint32_t)(uintptr_t)(tramp + prologue_len + 5);
    memcpy(tramp + prologue_len + 1, &rel, sizeof(rel));
#endif
    if (mach_vm_protect(mach_task_self(), page, 8192, FALSE,
            VM_PROT_READ | VM_PROT_WRITE | VM_PROT_EXECUTE | VM_PROT_COPY))
    {
        munmap(tramp, 4096);
        return false;
    }
    *original = tramp;
    __sync_synchronize();
    /* A thread that enters while the rest is written spins on a two-byte
     * "jmp $" (one store within a cache line), until the final two bytes
     * replace it. */
    *(volatile uint16_t *)t = 0xfeeb;
    __sync_synchronize();
    for (k = jump_len; k < prologue_len; ++k)
        t[k] = 0x90;
#ifdef __x86_64__
    *(uint64_t *)(t + 2) = (uint64_t)hook;
    t[10] = 0xff;
    t[11] = 0xe0;
    __sync_synchronize();
    *(volatile uint16_t *)t = 0xb848;
#else
    rel = (uint32_t)(uintptr_t)hook - (uint32_t)(uintptr_t)(t + 5);
    t[2] = rel >> 8;
    t[3] = rel >> 16;
    t[4] = rel >> 24;
    __sync_synchronize();
    *(volatile uint16_t *)t = 0xe9 | (rel & 0xff) << 8;
#endif
    if (mach_vm_protect(mach_task_self(), page, 8192, FALSE, VM_PROT_READ | VM_PROT_EXECUTE))
        WARN("Could not restore the protection of the patched pages.\n");
    return true;
}

/* ------------------------------------------------------------------ */
/* Locating the NVIDIA assembler (three independent locators).        */
/* ------------------------------------------------------------------ */

/* The assembler entry point is found with no fixed address. Three locators
 * look at different traits of the image's __TEXT segment; each returns the
 * function it finds, NULL for none, or NVFP_AMBIGUOUS when its candidates name
 * more than one function. The entry is used only when the locators that find a
 * function agree. */
#define NVFP_AMBIGUOUS ((void *)~(uintptr_t)0)

static void *nvfp_add_candidate(void *found, void *candidate)
{
    if (found == NVFP_AMBIGUOUS || (found && found != candidate))
        return NVFP_AMBIGUOUS;
    return candidate;
}

/* The address of the symbol stub through which the image calls `symbol` (with
 * leading underscore), or 0. */
static uintptr_t nvfp_stub_address(const nvfp_mach_header *mh, intptr_t slide, const char *symbol)
{
    const struct load_command *lc;
    const struct symtab_command *symtab = NULL;
    const struct dysymtab_command *dysymtab = NULL;
    const nvfp_segment_command *linkedit = NULL;
    const nvfp_nlist *syms;
    const uint32_t *indirect;
    const char *strs;
    uintptr_t base;
    uint32_t c;

    lc = (const void *)(mh + 1);
    for (c = 0; c < mh->ncmds; ++c, lc = (const void *)((const char *)lc + lc->cmdsize))
    {
        if (lc->cmd == LC_SYMTAB) symtab = (const void *)lc;
        else if (lc->cmd == LC_DYSYMTAB) dysymtab = (const void *)lc;
        else if (lc->cmd == NVFP_LC_SEGMENT && !strcmp(((const nvfp_segment_command *)lc)->segname, "__LINKEDIT"))
            linkedit = (const void *)lc;
    }
    if (!symtab || !dysymtab || !linkedit)
        return 0;
    base = slide + linkedit->vmaddr - linkedit->fileoff;
    syms = (const void *)(base + symtab->symoff);
    strs = (const char *)(base + symtab->stroff);
    indirect = (const void *)(base + dysymtab->indirectsymoff);

    lc = (const void *)(mh + 1);
    for (c = 0; c < mh->ncmds; ++c, lc = (const void *)((const char *)lc + lc->cmdsize))
    {
        const nvfp_segment_command *seg = (const void *)lc;
        const nvfp_section *sect;
        uint32_t s, k;

        if (lc->cmd != NVFP_LC_SEGMENT || strcmp(seg->segname, "__TEXT"))
            continue;
        sect = (const void *)(seg + 1);
        for (s = 0; s < seg->nsects; ++s, ++sect)
        {
            if ((sect->flags & SECTION_TYPE) != S_SYMBOL_STUBS || !sect->reserved2)
                continue;
            for (k = 0; k < sect->size / sect->reserved2; ++k)
            {
                uint32_t idx = indirect[sect->reserved1 + k];

                if (idx & (INDIRECT_SYMBOL_ABS | INDIRECT_SYMBOL_LOCAL) || idx >= symtab->nsyms)
                    continue;
                if (!strcmp(strs + syms[idx].n_un.n_strx, symbol))
                    return slide + sect->addr + (uintptr_t)k * sect->reserved2;
            }
        }
    }
    return 0;
}

/* The target of a "call rel32" at text[at], or 0 if there is none. */
static uintptr_t nvfp_call_target(const unsigned char *text, size_t size, size_t at)
{
    int32_t rel;

    if (at + 5 > size || text[at] != 0xe8)
        return 0;
    memcpy(&rel, text + at + 1, sizeof(rel));
    return (uintptr_t)(text + at + 5) + (intptr_t)rel;
}

#ifdef __x86_64__

/* The assembler's prologue, which the inline hook relocates. */
static const unsigned char nvfp_prologue[13] =
    {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53};
#define NVFP_PROLOGUE_LEN 13

/* The function whose 13-byte prologue is nearest at or before text[at], at
 * most `window` bytes back, as an offset into text; (size_t)-1 if none. */
static size_t nvfp_prologue_before(const unsigned char *text, size_t size, size_t at, size_t window)
{
    size_t back;

    for (back = at; back + sizeof(nvfp_prologue) <= size && at - back <= window; --back)
    {
        if (!memcmp(text + back, nvfp_prologue, sizeof(nvfp_prologue)))
            return back;
        if (!back)
            break;
    }
    return (size_t)-1;
}

/* Locator 1, the function body. The assembler builds its symbol table in a
 * 0x2000-byte malloc ("mov edi, 0x2000" within its first 160 bytes) and hashes
 * its input tokens with the golden-ratio constant 0x9E3779B97F4A7C13 ("movabs
 * r64, imm64" within 400 bytes of the prologue), and has a stack frame of its
 * own ("sub rsp, imm32" of at least 0x100 right after the prologue). */
static void *nvfp_find_assembler_by_body(const struct nvfp_image *img)
{
    static const unsigned char golden[8] = {0x13, 0x7c, 0x4a, 0x7f, 0xb9, 0x79, 0x37, 0x9e};
    static const unsigned char malloc2000[5] = {0xbf, 0x00, 0x20, 0x00, 0x00};
    const unsigned char *text = (const unsigned char *)img->text_start;
    size_t size = img->text_size, i, start;
    void *found = NULL;
    uint32_t subimm;

    for (i = 2; i + sizeof(golden) <= size; ++i)
    {
        if (memcmp(text + i, golden, sizeof(golden)))
            continue;
        if ((text[i - 2] != 0x48 && text[i - 2] != 0x49) || text[i - 1] < 0xb8 || text[i - 1] > 0xbf)
            continue;
        if ((start = nvfp_prologue_before(text, size, i - 2, 400)) == (size_t)-1 || start + 160 > size)
            continue;
        if (text[start + 13] != 0x48 || text[start + 14] != 0x81 || text[start + 15] != 0xec)
            continue;
        memcpy(&subimm, text + start + 16, sizeof(subimm));
        if (subimm < 0x100)
            continue;
        if (!memmem(text + start, 160, malloc2000, sizeof(malloc2000)))
            continue;
        found = nvfp_add_candidate(found, (void *)(text + start));
    }
    return found;
}

/* Locator 2, the call site. The driver compiles a program as
 *     linearized = glpPPShaderLinearize(...);  text = <to NV assembly>(...);
 *     len = strlen(text);  prog = assembler(..., profile, text, len, ...);
 * so the assembler is the first direct call within 0x80 bytes after a call to
 * strlen() that comes within 0x100 bytes after a call to
 * glpPPShaderLinearize(), with "mov r9d, eax" (the length as the sixth
 * argument) right before it. */
static void *nvfp_find_assembler_by_call(const struct nvfp_image *img)
{
    static const unsigned char mov_r9d_eax[3] = {0x41, 0x89, 0xc1};
    const unsigned char *text = (const unsigned char *)img->text_start;
    size_t size = img->text_size, i, s, c;
    uintptr_t linearize, strlen_stub;
    void *found = NULL;

    if (!(linearize = nvfp_stub_address(img->mh, img->slide, "_glpPPShaderLinearize"))
            || !(strlen_stub = nvfp_stub_address(img->mh, img->slide, "_strlen")))
        return NULL;
    for (i = 0; i + 5 <= size; ++i)
    {
        if (nvfp_call_target(text, size, i) != linearize)
            continue;
        for (s = i + 5; s < i + 0x100; ++s)
            if (nvfp_call_target(text, size, s) == strlen_stub)
                break;
        if (s >= i + 0x100)
            continue;
        for (c = s + 5; c < s + 0x80 && c + 5 <= size; ++c)
        {
            uintptr_t target;

            if (memcmp(text + c - sizeof(mov_r9d_eax), mov_r9d_eax, sizeof(mov_r9d_eax)))
                continue;
            if (!(target = nvfp_call_target(text, size, c)))
                continue;
            if (target < img->text_start || target + sizeof(nvfp_prologue) > img->text_start + size)
                continue;
            found = nvfp_add_candidate(found, (void *)target);
            break;
        }
    }
    return found;
}

/* Locator 3, the program header. The assembler checks the header of its input
 * with strncmp(text, "!!NVfp5.0", 9) (among the other profiles' headers): a
 * call to strncmp() with "lea rsi|rdi, [rip + "!!NVfp5.0"]" and "mov edx, 9"
 * in the 24 bytes before it, inside the function whose prologue is nearest
 * before it (at most 0x4000 bytes back). */
static void *nvfp_find_assembler_by_header(const struct nvfp_image *img)
{
    static const unsigned char header[] = "\0!!NVfp5.0";
    static const unsigned char mov_edx_9[5] = {0xba, 0x09, 0x00, 0x00, 0x00};
    const unsigned char *text = (const unsigned char *)img->text_start, *h;
    size_t size = img->text_size, c, j, start;
    uintptr_t strncmp_stub, strings[4];
    unsigned int string_count = 0, k;
    void *found = NULL;

    if (!(strncmp_stub = nvfp_stub_address(img->mh, img->slide, "_strncmp")))
        return NULL;
    /* The NUL-terminated string, preceded by the end of another one. */
    for (h = text; (h = memmem(h, size - (h - text), header, sizeof(header))); ++h)
    {
        if (string_count == ARRAY_SIZE(strings))
            return NVFP_AMBIGUOUS;
        strings[string_count++] = (uintptr_t)h + 1;
    }
    if (!string_count)
        return NULL;
    for (c = 24; c + 5 <= size; ++c)
    {
        bool lea = false;

        if (nvfp_call_target(text, size, c) != strncmp_stub)
            continue;
        if (!memmem(text + c - 24, 24, mov_edx_9, sizeof(mov_edx_9)))
            continue;
        for (j = c - 24; j + 7 <= c; ++j)
        {
            int32_t rel;

            if (text[j] != 0x48 || text[j + 1] != 0x8d || (text[j + 2] != 0x35 && text[j + 2] != 0x3d))
                continue;
            memcpy(&rel, text + j + 3, sizeof(rel));
            for (k = 0; k < string_count; ++k)
                if ((uintptr_t)(text + j + 7) + (intptr_t)rel == strings[k])
                    lea = true;
        }
        if (!lea)
            continue;
        if ((start = nvfp_prologue_before(text, size, c, 0x4000)) == (size_t)-1)
            continue;
        found = nvfp_add_candidate(found, (void *)(text + start));
    }
    return found;
}

/* Whether fn starts with the prologue the inline hook relocates. */
static bool nvfp_hookable(const struct nvfp_image *img, const unsigned char *fn)
{
    return !memcmp(fn, nvfp_prologue, sizeof(nvfp_prologue));
}

#else /* __i386__ */

/* In a 32-bit process the assembler takes every argument on the stack and
 * starts with "push ebp; mov ebp, esp; push ebx; push edi; push esi; sub esp,
 * imm32" (the 12 bytes the inline hook relocates), then takes its PIC base
 * with "call $+5; pop r32". Its traits are those of the 64-bit build, in i386
 * code. */
static const unsigned char nvfp_prologue[8] = {0x55, 0x89, 0xe5, 0x53, 0x57, 0x56, 0x81, 0xec};
#define NVFP_PROLOGUE_LEN 12

/* Whether text[at] starts the prologue with a frame of at least 0x100 bytes
 * and the PIC base right after it. */
static bool nvfp_is_prologue(const unsigned char *text, size_t size, size_t at)
{
    static const unsigned char call_next[5] = {0xe8, 0x00, 0x00, 0x00, 0x00};
    uint32_t frame;

    if (at + NVFP_PROLOGUE_LEN + 6 > size || memcmp(text + at, nvfp_prologue, sizeof(nvfp_prologue)))
        return false;
    memcpy(&frame, text + at + sizeof(nvfp_prologue), sizeof(frame));
    return frame >= 0x100 && !memcmp(text + at + NVFP_PROLOGUE_LEN, call_next, sizeof(call_next))
            && text[at + NVFP_PROLOGUE_LEN + 5] >= 0x58 && text[at + NVFP_PROLOGUE_LEN + 5] <= 0x5f
            && text[at + NVFP_PROLOGUE_LEN + 5] != 0x5c;
}

/* The function whose prologue is nearest at or before text[at], at most
 * `window` bytes back, as an offset into text; (size_t)-1 if none. */
static size_t nvfp_prologue_before(const unsigned char *text, size_t size, size_t at, size_t window)
{
    size_t back;

    for (back = at; back < size && at - back <= window; --back)
    {
        if (nvfp_is_prologue(text, size, back))
            return back;
        if (!back)
            break;
    }
    return (size_t)-1;
}

/* Whether text[i] is the immediate of "mov dword [ebp + disp8], imm32" (c7 45
 * disp8) or "mov dword [ebp + disp32], imm32" (c7 85 disp32). */
static bool nvfp_is_frame_store(const unsigned char *text, size_t i)
{
    return (i >= 3 && text[i - 3] == 0xc7 && text[i - 2] == 0x45)
            || (i >= 6 && text[i - 6] == 0xc7 && text[i - 5] == 0x85);
}

/* Locator 1, the function body: the 0x2000-byte malloc ("mov dword [esp],
 * 0x2000" within its first 160 bytes) and the golden-ratio constant, whose
 * halves 0x9E3779B9 and 0x7F4A7C13 are stored to the frame as 32-bit
 * immediates within 400 bytes of the prologue. */
static void *nvfp_find_assembler_by_body(const struct nvfp_image *img)
{
    static const unsigned char golden_hi[4] = {0xb9, 0x79, 0x37, 0x9e}, golden_lo[4] = {0x13, 0x7c, 0x4a, 0x7f};
    static const unsigned char malloc2000[7] = {0xc7, 0x04, 0x24, 0x00, 0x20, 0x00, 0x00};
    const unsigned char *text = (const unsigned char *)img->text_start, *lo;
    size_t size = img->text_size, i, start;
    void *found = NULL;

    for (i = 3; i + sizeof(golden_hi) <= size; ++i)
    {
        if (memcmp(text + i, golden_hi, sizeof(golden_hi)) || !nvfp_is_frame_store(text, i))
            continue;
        if ((start = nvfp_prologue_before(text, size, i - 3, 400)) == (size_t)-1 || start + 400 > size)
            continue;
        if (!memmem(text + start, 160, malloc2000, sizeof(malloc2000)))
            continue;
        for (lo = text + start; (lo = memmem(lo, text + start + 400 - lo, golden_lo, sizeof(golden_lo))); ++lo)
            if (nvfp_is_frame_store(text, lo - text))
                break;
        if (!lo)
            continue;
        found = nvfp_add_candidate(found, (void *)(text + start));
    }
    return found;
}

/* Locator 2, the call site: after a call to glpPPShaderLinearize(), a call to
 * strlen() within 0x100 bytes, "mov [esp + 0x14], eax" (the length as the
 * sixth argument) within 0x40 bytes after that, and then the first direct
 * call, within 0x80 bytes of strlen()'s, to a function with the prologue. */
static void *nvfp_find_assembler_by_call(const struct nvfp_image *img)
{
    static const unsigned char mov_len[4] = {0x89, 0x44, 0x24, 0x14};
    const unsigned char *text = (const unsigned char *)img->text_start, *m;
    size_t size = img->text_size, i, s, c;
    uintptr_t linearize, strlen_stub;
    void *found = NULL;

    if (!(linearize = nvfp_stub_address(img->mh, img->slide, "_glpPPShaderLinearize"))
            || !(strlen_stub = nvfp_stub_address(img->mh, img->slide, "_strlen")))
        return NULL;
    for (i = 0; i + 5 <= size; ++i)
    {
        if (nvfp_call_target(text, size, i) != linearize)
            continue;
        for (s = i + 5; s < i + 0x100; ++s)
            if (nvfp_call_target(text, size, s) == strlen_stub)
                break;
        if (s >= i + 0x100 || s + 0x40 > size || !(m = memmem(text + s + 5, 0x40 - 5, mov_len, sizeof(mov_len))))
            continue;
        for (c = m + sizeof(mov_len) - text; c < s + 0x80 && c + 5 <= size; ++c)
        {
            uintptr_t target = nvfp_call_target(text, size, c);

            if (!target || target < img->text_start || target - img->text_start >= size
                    || !nvfp_is_prologue(text, size, target - img->text_start))
                continue;
            found = nvfp_add_candidate(found, (void *)target);
            break;
        }
    }
    return found;
}

/* Locator 3, the program header: a call to strncmp() with "mov dword [esp +
 * 8], 9" in the 32 bytes before it and, among them, "lea r32, [r32 + disp32]"
 * whose displacement from the PIC base of the function holding the call (the
 * nearest prologue before it, at most 0x4000 bytes back) reaches "!!NVfp5.0". */
static void *nvfp_find_assembler_by_header(const struct nvfp_image *img)
{
    static const unsigned char header[] = "\0!!NVfp5.0";
    static const unsigned char mov_9[8] = {0xc7, 0x44, 0x24, 0x08, 0x09, 0x00, 0x00, 0x00};
    const unsigned char *text = (const unsigned char *)img->text_start, *h;
    size_t size = img->text_size, c, j, start;
    uintptr_t strncmp_stub, strings[4], pic;
    unsigned int string_count = 0, k;
    void *found = NULL;

    if (!(strncmp_stub = nvfp_stub_address(img->mh, img->slide, "_strncmp")))
        return NULL;
    /* The NUL-terminated string, preceded by the end of another one. */
    for (h = text; (h = memmem(h, size - (h - text), header, sizeof(header))); ++h)
    {
        if (string_count == ARRAY_SIZE(strings))
            return NVFP_AMBIGUOUS;
        strings[string_count++] = (uintptr_t)h + 1;
    }
    if (!string_count)
        return NULL;
    for (c = 32; c + 5 <= size; ++c)
    {
        bool lea = false;

        if (nvfp_call_target(text, size, c) != strncmp_stub)
            continue;
        if (!memmem(text + c - 32, 32, mov_9, sizeof(mov_9)))
            continue;
        if ((start = nvfp_prologue_before(text, size, c, 0x4000)) == (size_t)-1)
            continue;
        /* The address the prologue's "pop r32" takes. */
        pic = (uintptr_t)(text + start + NVFP_PROLOGUE_LEN + 5);
        for (j = c - 32; j + 6 <= c; ++j)
        {
            int32_t disp;

            if (text[j] != 0x8d || (text[j + 1] & 0xc0) != 0x80 || (text[j + 1] & 7) == 4)
                continue;
            memcpy(&disp, text + j + 2, sizeof(disp));
            for (k = 0; k < string_count; ++k)
                if (pic + (uintptr_t)(intptr_t)disp == strings[k])
                    lea = true;
        }
        if (!lea)
            continue;
        found = nvfp_add_candidate(found, (void *)(text + start));
    }
    return found;
}

/* Whether fn starts with the prologue the inline hook relocates. */
static bool nvfp_hookable(const struct nvfp_image *img, const unsigned char *fn)
{
    const unsigned char *text = (const unsigned char *)img->text_start;

    return nvfp_is_prologue(text, img->text_size, fn - text);
}

#endif

/* The assembler entry: no locator ambiguous, at least two finding a function,
 * all that find one naming the same function, and that function starting with
 * the prologue the inline hook relocates. Otherwise NULL. */
static void *nvfp_find_assembler(const struct nvfp_image *img)
{
    void *found[3], *agreed = NULL;
    unsigned int i, count = 0;

    found[0] = nvfp_find_assembler_by_body(img);
    found[1] = nvfp_find_assembler_by_call(img);
    found[2] = nvfp_find_assembler_by_header(img);
    TRACE("Assembler by body %p, by call site %p, by header %p.\n", found[0], found[1], found[2]);
    for (i = 0; i < ARRAY_SIZE(found); ++i)
    {
        if (!found[i])
            continue;
        if (found[i] == NVFP_AMBIGUOUS || (agreed && agreed != found[i]))
            return NULL;
        agreed = found[i];
        ++count;
    }
    if (count < 2 || !nvfp_hookable(img, agreed))
        return NULL;
    return agreed;
}

/* ------------------------------------------------------------------ */
/* The splice: cgc text -> text with real STORE/ATOM.                 */
/* ------------------------------------------------------------------ */

struct nvfp_op
{
    int loc;
    int kind;
    int partner; /* NVFP_ATOM_CSWAP: the location of its NVFP_CSWAP_VALUE output */
    unsigned int marker;
    int have; /* the components (x, y, z, w bits) the program writes */
};

/* The output location of "result_color<n>" at p, with *adv its length; -1 if p
 * does not name one. */
static int nvfp_output_loc(const char *p, int *adv)
{
    int n = 0;
    const char *s;

    if (strncmp(p, "result_color", 12))
        return -1;
    p += 12;
    if (!isdigit((unsigned char)*p))
        return -1;
    s = p;
    while (isdigit((unsigned char)*p))
        n = n * 10 + (*p++ - '0');
    *adv = 12 + (int)(p - s);
    return n;
}

/* The text after the interpolation modifiers that start an attribute's
 * declaration ("FLAT ATTRIB ...", "CENTROID NOPERSPECTIVE ATTRIB ..."). */
static const char *nvfp_skip_modifiers(const char *q)
{
    static const char *const modifiers[] = {"FLAT ", "CENTROID ", "NOPERSPECTIVE ", "SAMPLE "};
    unsigned int i;

    for (i = 0; i < ARRAY_SIZE(modifiers); ++i)
    {
        if (!strncmp(q, modifiers[i], strlen(modifiers[i])))
        {
            q += strlen(modifiers[i]);
            i = ~0u;
        }
    }
    return q;
}

/* Whether a line of the driver's text belongs to its declaration block: the
 * header, OPTION and comment lines, the declarations (an attribute's with its
 * interpolation modifiers), and the continuation lines of a declaration whose
 * braces are still open (*depth). */
static int nvfp_is_declaration(const char *line, int *depth)
{
    static const char *const keywords[] =
    {
        "!!", "#", "OPTION", "PARAM", "ATTRIB", "TEMP", "LONG ", "SHORT ", "ADDRESS ",
        "OUTPUT", "TEXTURE", "ALIAS", "IMAGE", "STORAGE", "BUFFER", "CBUFFER", "SHARED", "SUBROUTINE",
    };
    const char *c;
    int decl = *depth > 0;
    unsigned int i;

    if (!decl)
    {
        const char *q = line;

        while (*q == ' ' || *q == '\t')
            ++q;
        if (*q == '\n' || !*q)
            return 1;
        q = nvfp_skip_modifiers(q);
        for (i = 0; i < sizeof(keywords) / sizeof(keywords[0]); ++i)
            if (!strncmp(q, keywords[i], strlen(keywords[i])))
                decl = 1;
    }
    if (decl)
        for (c = line; *c; ++c)
        {
            if (*c == '{') ++*depth;
            else if (*c == '}' && *depth > 0) --*depth;
        }
    return decl;
}

/* Finds the operations marked in the program: every number in a "{...}"
 * immediate is checked for NVFP_MAGIC. Returns the count, or -1 for a marker
 * that names an unknown kind or location, or too many operations. */
static int nvfp_find_ops(const char *text, struct nvfp_op *ops)
{
    const char *p = text;
    int count = 0, i;

    while ((p = strchr(p, '{')) != NULL)
    {
        const char *end = strchr(p, '}');
        const char *q = p + 1;

        if (!end)
            break;
        while (q < end)
        {
            char *next;
            unsigned long v = strtoul(q, &next, 0);
            int kind, loc;

            if (next == q)
            {
                ++q;
                continue;
            }
            q = next;
            if ((v & NVFP_MAGIC_MASK) != NVFP_MAGIC)
                continue;
            kind = v & NVFP_KIND_MASK;
            loc = (v >> NVFP_LOC_SHIFT) & NVFP_LOC_MASK;
            /* A whole-program marker is no operation of the splice's. */
            if (kind == NVFP_FULLBODY)
                continue;
            if (kind >= NVFP_KIND_COUNT || loc >= 8)
                return -1;
            for (i = 0; i < count; ++i)
                if (ops[i].loc == loc)
                    break;
            if (i < count)
            {
                if (ops[i].marker != (unsigned int)v)
                    return -1;
                continue;
            }
            if (count >= NVFP_MAX_OPS)
                return -1;
            ops[count].loc = loc;
            ops[count].kind = kind;
            ops[count].partner = (v >> NVFP_PARTNER_SHIFT) & NVFP_PARTNER_MASK;
            ops[count].marker = (unsigned int)v;
            ops[count].have = 0;
            ++count;
        }
        p = end + 1;
    }
    /* A compare-and-store needs its value output. */
    for (i = 0; i < count; ++i)
    {
        int j;

        if (ops[i].kind != NVFP_ATOM_CSWAP)
            continue;
        for (j = 0; j < count; ++j)
            if (ops[j].loc == ops[i].partner && ops[j].kind == NVFP_CSWAP_VALUE)
                break;
        if (j == count)
            return -1;
    }
    return count;
}

/* Returns a newly malloc'd spliced program, or NULL to leave the driver's text
 * unchanged (which, for a marked shader, performs no store, as wined3d's GLSL
 * does without image load/store).
 *
 * Every write to a marked output, whatever its mask, goes to a capture
 * temporary NVO<n> instead, so the address (x, y), data (z) and marker (w)
 * are captured however the compiler builds the output. The temporaries start
 * zeroed. At the end, an operation runs only if its captured marker is exactly
 * its own: an operation the program does
 * not reach (an untaken branch) keeps a zero marker and is skipped, and the
 * shader gives an operation outside its view a zero marker. */
static char *nvfp_splice(const char *text)
{
    struct nvfp_op ops[NVFP_MAX_OPS];
    int op_count, i, injected = 0, zeroed = 0, depth = 0;
    unsigned int early = 0;
    const char *p;
    char *out;
    size_t cap, len = 0;

    if (strncmp(text, "!!NVfp5.0", 9))
        return NULL;
    if ((op_count = nvfp_find_ops(text, ops)) <= 0)
        return NULL;
    /* wined3d gives a shader's operations ascending locations in their order. */
    for (i = 1; i < op_count; ++i)
    {
        struct nvfp_op op = ops[i];
        int j;

        for (j = i; j && ops[j - 1].loc > op.loc; --j)
            ops[j] = ops[j - 1];
        ops[j] = op;
    }
    for (i = 0; i < op_count; ++i)
        early |= ops[i].marker & NVFP_EARLY_TESTS;
    if (strstr(text, "NV_early_fragment_tests"))
        early = 0;

    cap = strlen(text) + 4096 + (size_t)op_count * 640;
    if (!(out = malloc(cap)))
        return NULL;
    out[0] = 0;

    p = text;
    while (*p)
    {
        const char *nl = strchr(p, '\n');
        size_t linelen = nl ? (size_t)(nl - p + 1) : strlen(p);
        char line[1024];

        if (linelen >= sizeof(line) - 64)
        {
            free(out);
            return NULL;
        }
        memcpy(line, p, linelen);
        line[linelen] = 0;

        if (early && p == text)
        {
            len += snprintf(out + len, cap - len, "%s%sOPTION NV_early_fragment_tests;\n", line, nl ? "" : "\n");
            p += linelen;
            if (!nl)
                break;
            continue;
        }

        /* Before the first instruction, declare and zero what captures each
         * operation. */
        if (!zeroed && !nvfp_is_declaration(line, &depth))
        {
            if (!injected)
            {
                for (i = 0; i < op_count; ++i)
                    len += snprintf(out + len, cap - len, "TEMP NVO%d, NVC%d;\nLONG TEMP NVU%d;\n",
                            ops[i].loc, ops[i].loc, ops[i].loc);
                injected = 1;
            }
            for (i = 0; i < op_count; ++i)
                len += snprintf(out + len, cap - len, "MOV.U NVO%d, {0, 0, 0, 0};\n", ops[i].loc);
            zeroed = 1;
        }

        if (!strncmp(line, "END", 3) && !isalpha((unsigned char)line[3]))
        {
            for (i = 0; i < op_count; ++i)
            {
                int l = ops[i].loc;

                if ((ops[i].have & 0xf) != 0xf)
                {
                    free(out);
                    return NULL;
                }
                if (ops[i].kind == NVFP_CSWAP_VALUE)
                    continue; /* data for its compare-and-store */
                len += snprintf(out + len, cap - len, "PK64.U NVU%d.x, NVO%d;\n", l, l);
                len += snprintf(out + len, cap - len, "SEQ.U NVC%d.x, NVO%d.w, {%u, 0, 0, 0}.x;\n",
                        l, l, ops[i].marker);
                if (ops[i].kind == NVFP_ATOM_CSWAP)
                {
                    int k, pl = ops[i].partner;

                    for (k = 0; k < op_count; ++k)
                        if (ops[k].loc == pl)
                            break;
                    /* The value output must hold its own marker too. */
                    len += snprintf(out + len, cap - len, "SEQ.U NVC%d.y, NVO%d.w, {%u, 0, 0, 0}.x;\n",
                            l, pl, ops[k].marker);
                    len += snprintf(out + len, cap - len, "AND.U NVC%d.x, NVC%d.x, NVC%d.y;\n", l, l, l);
                }
                len += snprintf(out + len, cap - len, "MOV.U.CC NVC%d.x, NVC%d.x;\nIF NE.x;\n", l, l);
                if (ops[i].kind == NVFP_STORE)
                    len += snprintf(out + len, cap - len, "STORE.U32 NVO%d.z, NVU%d.x;\n", l, l);
                else if (ops[i].kind == NVFP_ATOM_CSWAP)
                    /* x: the value compared with memory, y: the value stored. */
                    len += snprintf(out + len, cap - len,
                            "MOV.U NVC%d.z, NVO%d.z;\nMOV.U NVC%d.w, NVO%d.x;\n%s NVC%d.y, NVC%d.zwzw, NVU%d.x;\n",
                            l, l, l, ops[i].partner, nvfp_atom_op[ops[i].kind], l, l, l);
                else
                    len += snprintf(out + len, cap - len, "%s NVC%d.y, NVO%d.z, NVU%d.x;\n",
                            nvfp_atom_op[ops[i].kind], l, l, l);
                len += snprintf(out + len, cap - len, "ENDIF;\n");
            }
            len += snprintf(out + len, cap - len, "%s", line);
            p += linelen;
            if (!nl)
                break;
            continue;
        }

        if (!injected && !strncmp(line, "TEMP ", 5))
        {
            len += snprintf(out + len, cap - len, "%s", line);
            for (i = 0; i < op_count; ++i)
                len += snprintf(out + len, cap - len, "TEMP NVO%d, NVC%d;\nLONG TEMP NVU%d;\n",
                        ops[i].loc, ops[i].loc, ops[i].loc);
            injected = 1;
            p += linelen;
            continue;
        }

        if (zeroed)
        {
            /* A write to a marked output: its destination (before the first
             * comma) names result_color<n>. */
            char *rc = strstr(line, "result_color");
            const char *comma = strchr(line, ',');
            int adv = 0, loc = rc ? nvfp_output_loc(rc, &adv) : -1;

            for (i = 0; loc >= 0 && i < op_count; ++i)
                if (ops[i].loc == loc)
                    break;
            if (loc >= 0 && i < op_count && (!comma || rc < comma))
            {
                char rep[16], tail[1024];
                const char *m = rc + adv;
                int mask = 0;

                if (*m == '.')
                {
                    for (++m; *m == 'x' || *m == 'y' || *m == 'z' || *m == 'w'; ++m)
                        mask |= 1 << (*m == 'x' ? 0 : *m == 'y' ? 1 : *m == 'z' ? 2 : 3);
                }
                else
                {
                    mask = 0xf;
                }
                ops[i].have |= mask;
                strcpy(tail, rc + adv);
                snprintf(rep, sizeof(rep), "NVO%d", loc);
                snprintf(rc, sizeof(line) - (rc - line), "%s%s", rep, tail);
            }
        }
        len += snprintf(out + len, cap - len, "%s", line);
        p += linelen;
        if (!nl)
            break;
    }

    if (len >= cap - 1)
    {
        free(out);
        return NULL;
    }
    return out;
}

/* ------------------------------------------------------------------ */
/* Whole-program substitution: resolving a translated body's texture  */
/* tokens against the driver's generated declaration header.          */
/* ------------------------------------------------------------------ */

/* A translated body (nvfp_shader.c) arrives with its bindings as tokens the
 * PE side resolved to uniform locations when the program linked
 * (glsl_shader.c, shader_glsl_nvfp_resolve()). The driver's generated header
 * names each uniform it declares by location ("#var uint4 uniform11 : C11 :
 * c[11]"), as c[location], and each sampler's texture unit ("#var <type>
 * uniform<location> : TEXUNIT<n>"). So "@NVFPC<location>@" becomes
 * "c[location]" only where the header declares that location as an unsigned
 * vector, and "@NVFPTEXLOC<location>@" becomes "texture[n]" for the unit the
 * header gives that sampler; a token the header doesn't back leaves the
 * driver's program in place. */

#define NVFP_MAX_SAMPLERS 64

struct nvfp_bindings
{
    unsigned int count;
    struct
    {
        unsigned int location, unit;
    } samplers[NVFP_MAX_SAMPLERS];
};

static void nvfp_parse_bindings(const char *header, struct nvfp_bindings *b)
{
    const char *p = header;

    b->count = 0;
    while ((p = strstr(p, "#var ")) != NULL && b->count < NVFP_MAX_SAMPLERS)
    {
        const char *eol = strchr(p, '\n');
        const char *u = strstr(p, " uniform");
        const char *t = strstr(p, ": TEXUNIT");
        unsigned int location, unit;

        if (u && t && (!eol || t < eol) && u < t
                && sscanf(u, " uniform%u", &location) == 1 && sscanf(t, ": TEXUNIT%u", &unit) == 1)
        {
            b->samplers[b->count].location = location;
            b->samplers[b->count].unit = unit;
            ++b->count;
        }
        p = eol ? eol + 1 : p + 5;
    }
}

/* A varying the translated body reads is tagged by the carrier GLSL
 * (glsl_shader.c, shader_glsl_nvfp_inputs()): it multiplies the varying by
 * NVFP_VAR_TAG(packed index), and the driver's program names the varying in
 * that instruction, e.g. "MUL.U R1, fragment.texcoord[2], {2053112577, 0, 0,
 * 0}.x;". The linker places varyings (fragment.texcoord[n]) by what both
 * stages use, so the program is the only record of where one went. The line
 * must name exactly one input of the program's stage, whose names start with
 * "prefix" ("fragment"; "vertex" for a vertex program's attributes, which
 * the carrier tags by input register, shader_glsl_nvfp_translate_vs();
 * "primitive" for a tessellation evaluation program's patch constants, which
 * the carrier tags with NVFP_PATCH_TAG(user patch constant),
 * shader_glsl_nvfp_translate_ds()). */
#define NVFP_VAR_TAG(k) (0x7a5e0001u | ((unsigned int)(k) << 8))
#define NVFP_PATCH_TAG(k) (0x7a5e2001u | ((unsigned int)(k) << 8))
/* A fragment program's inputs at a forced sample count, @NVFPTIR<0-2>@, and
 * its depth bias, @NVFPTIR3@, which the carrier tags with NVFP_TIR_TAG(k)
 * (glsl_shader.c, shader_glsl_nvfp_tir_coverage(), shader_glsl_nvfp_translate()). */
#define NVFP_TIR_TAG(k) (0x7a5ec001u | ((unsigned int)(k) << 8))

static int nvfp_resolve_varying(const char *text, unsigned int tag_value, char *out, size_t out_size,
        const char *prefix, bool component)
{
    size_t tag_len, prefix_len = strlen(prefix);
    const char *p = text;
    char tag[16];

    snprintf(tag, sizeof(tag), "%u", tag_value);
    tag_len = strlen(tag);
    while ((p = strstr(p, tag)))
    {
        const char *bol = p, *eol = strchr(p, '\n'), *q;
        char found[64] = "";
        int names = 0;

        if (!eol)
            eol = p + strlen(p);
        if ((p[-1] != '{' && p[-1] != ' ') || (p[tag_len] != ',' && p[tag_len] != '}'))
        {
            p += tag_len;
            continue;
        }
        while (bol > text && bol[-1] != '\n')
            --bol;
        for (q = bol; q < eol && (q = strstr(q, prefix)) && q < eol; )
        {
            size_t len = 0;
            const char *e = q;

            if ((q[prefix_len] != '.' && q[prefix_len] != '_') || (q > bol && (isalnum((unsigned char)q[-1])
                    || q[-1] == '_' || q[-1] == '.')))
            {
                q += prefix_len;
                continue;
            }
            /* The name up to its closing bracket, without the swizzle; with "component" with it (a float
             * varying the driver may place in one component of a register, @NVFPVARC<k>@), which is .x
             * where the driver names none. */
            while (e < eol && *e != ']' && *e != ',' && *e != ';' && *e != ' ')
                ++e;
            if (e < eol && *e == ']')
                ++e;
            if (component && e < eol && *e == '.')
                for (++e; e < eol && (*e == 'x' || *e == 'y' || *e == 'z' || *e == 'w'); ++e)
                    ;
            len = e - q;
            if (len >= sizeof(found))
                return 0;
            if (!names || strncmp(found, q, len) || found[len])
            {
                memcpy(found, q, len);
                found[len] = 0;
                ++names;
            }
            q = e;
        }
        if (names != 1 || !strchr(found, '['))
            return 0;
        /* A float varying the driver names without a component is its x. */
        snprintf(out, out_size, "%s%s", found, component && !strchr(strchr(found, ']'), '.') ? ".x" : "");
        return 1;
    }
    return 0;
}

/* A typed load reads its view's buffer texture. The carrier GLSL reads each
 * view at the coordinate NVFP_VIEW_TAG(view) (glsl_shader.c,
 * shader_glsl_nvfp_translate()), so the driver's program names the view's
 * texture in that fetch, e.g. "TXF.F R0, {2053013504, 0, 0, 0}, texture1,
 * BUFFER;". */
#define NVFP_VIEW_TAG(i) (0x7a5e8000u + (unsigned int)(i))
/* A buffer shader resource view's texture, which a translated body fetches from (nvfp_shader.c, nvfp_srv_load()),
 * is named the same way by the carrier's read at NVFP_SRV_TAG(register). */
#define NVFP_SRV_TAG(i) (0x7a5e9000u + (unsigned int)(i))

static int nvfp_resolve_view_texture(const char *text, unsigned int tag_value, char *out, size_t out_size)
{
    char tag[16];
    const char *p = text;
    size_t tag_len;

    snprintf(tag, sizeof(tag), "%u", tag_value);
    tag_len = strlen(tag);
    while ((p = strstr(p, tag)))
    {
        const char *eol = strchr(p, '\n'), *b, *e;

        if (!eol)
            eol = p + strlen(p);
        if (p[-1] != '{' || (p[tag_len] != ',' && p[tag_len] != '}'))
        {
            p += tag_len;
            continue;
        }
        /* "..., texture<n>, BUFFER;" on the same line. */
        if (!(e = strstr(p, ", BUFFER;")) || e > eol)
            return 0;
        for (b = e; b > p && b[-1] != ' ' && b[-1] != ','; --b)
            ;
        if (strncmp(b, "texture", 7) || (size_t)(e - b) >= out_size)
            return 0;
        memcpy(out, b, e - b);
        out[e - b] = 0;
        return 1;
    }
    return 0;
}

/* A texture a translated body samples (nvfp_shader.c, nvfp_texture()), @NVFPTEX<bind index>@: the carrier queries
 * the sampler's size at the level of detail NVFP_TEX_TAG(bind index), or for a multisample texture fetches at that
 * coordinate (glsl_shader.c, shader_glsl_nvfp_keep_resources()), so the driver's program names the texture in
 * that instruction, as "TXQ R0.x, {2053025795, 0, 0, 0}, texture2, SHADOWARRAY2D;" or "TXFMS.F R0, {2053025796,
 * 0, 0, 0}.xyzy, texture3, 2DMS;". */
#define NVFP_TEX_TAG(i) (0x7a5eb000u + (unsigned int)(i))

static int nvfp_resolve_sampler_texture(const char *text, unsigned int tag_value, char *out, size_t out_size)
{
    const char *p = text;
    size_t tag_len;
    char tag[16];

    snprintf(tag, sizeof(tag), "%u", tag_value);
    tag_len = strlen(tag);
    while ((p = strstr(p, tag)))
    {
        const char *eol = strchr(p, '\n'), *b, *e;

        if (!eol)
            eol = p + strlen(p);
        if (p[-1] != '{' || (p[tag_len] != ',' && p[tag_len] != '}'))
        {
            p += tag_len;
            continue;
        }
        /* The operand after the coordinate: "texture<n>", then the target. */
        for (b = p; b < eol && strncmp(b, " texture", 8); ++b)
            ;
        if (b == eol)
            return 0;
        ++b;
        for (e = b + 7; e < eol && *e >= '0' && *e <= '9'; ++e)
            ;
        if (e == b + 7 || e + 2 >= eol || e[0] != ',' || e[1] != ' ' || (size_t)(e - b) >= out_size)
            return 0;
        memcpy(out, b, e - b);
        out[e - b] = 0;
        return 1;
    }
    return 0;
}

/* A geometry program's input, register r of vertex v, which the translated
 * body reads as @NVFPGSIN<v>_<r>@: the carrier GLSL multiplies register r of
 * the first vertex by NVFP_VAR_TAG(r) (glsl_shader.c,
 * shader_glsl_nvfp_translate_gs()), and the driver's program names the input
 * in that instruction, as "vertex[0].texcoord[2]", or through an array of the
 * vertices' attributes, "vertex_texcoord[0][2]"; vertex v's is the same name
 * with v for the first index. The line must name exactly one such input. A
 * tessellation program's input control points are named the same way, and a
 * tessellation control program's output control points, which the translated
 * body reads as @NVFPOCP<v>_<r>@, by their tag NVFP_OCP_TAG(r)
 * (shader_glsl_nvfp_translate_hs()), as "vertex.out[0].attrib[1]". "tag_value"
 * is the tag of the register. */
#define NVFP_OCP_TAG(k) (0x7a5ea001u | ((unsigned int)(k) << 8))

static int nvfp_resolve_gs_input(const char *text, unsigned int vertex, unsigned int tag_value, char *out,
        size_t out_size)
{
    const char *p = text;
    size_t tag_len;
    char tag[16];

    snprintf(tag, sizeof(tag), "%u", tag_value);
    tag_len = strlen(tag);
    while ((p = strstr(p, tag)))
    {
        const char *bol = p, *eol = strchr(p, '\n'), *q, *found = NULL, *found_end = NULL;
        int names = 0;

        if (!eol)
            eol = p + strlen(p);
        if ((p[-1] != '{' && p[-1] != ' ') || (p[tag_len] != ',' && p[tag_len] != '}'))
        {
            p += tag_len;
            continue;
        }
        while (bol > text && bol[-1] != '\n')
            --bol;
        for (q = bol; (q = strstr(q, "vertex")) && q < eol; q += 6)
        {
            const char *e = q + 6, *last = NULL;

            if (q > bol && (isalnum((unsigned char)q[-1]) || q[-1] == '_' || q[-1] == '.'))
                continue;
            /* The name up to the closing bracket of its last index. */
            while (e < eol && *e != ',' && *e != ';' && *e != ' ')
            {
                if (*e == ']')
                    last = e;
                ++e;
            }
            if (!last)
                continue;
            if (names && (found_end - found != last + 1 - q || strncmp(found, q, last + 1 - q)))
                return 0;
            found = q;
            found_end = last + 1;
            names = 1;
        }
        if (!names)
            return 0;
        /* The first index, of the vertex, must be 0: "vertex[0]..." or "vertex_<name>[0]...". */
        for (q = found + 6; q < found_end && *q != '['; ++q)
            ;
        if (q + 3 > found_end || strncmp(q, "[0]", 3)
                || (size_t)snprintf(out, out_size, "%.*s[%u]%.*s", (int)(q - found), found, vertex,
                (int)(found_end - (q + 3)), q + 3) >= out_size)
            return 0;
        return 1;
    }
    return 0;
}

/* A vertex program's varying, which the translated body writes as
 * @NVFPOUT<varying>@, is tagged by the carrier GLSL (glsl_shader.c,
 * shader_glsl_nvfp_translate_vs()) in a branch no draw takes: it writes the
 * varying as a value multiplied by NVFP_OUT_TAG(varying), e.g.
 * "MUL.U result.texcoord[1], R0, {2053128449, 0, 0, 0}.x;", so the program
 * names the varying's output as that instruction's destination. A
 * tessellation control program's user patch constant, which the translated
 * body writes as @NVFPPOUT<constant>@, is tagged the same way with
 * NVFP_POUT_TAG(constant) (shader_glsl_nvfp_translate_hs()). "tag_value" is
 * the output's tag. Returns 1 with the name in "out", -1 if no instruction
 * carries the tag (the varying is not an output of the program: the next
 * stage doesn't read it), 0 if one does but doesn't write a result array
 * element or two give different names. With "component" the name keeps the
 * destination's component ("result.texcoord[5].x", for a float varying the
 * driver may place in one component: @NVFPOUTC<varying>@). */
#define NVFP_OUT_TAG(k) (0x7a5e4001u | ((unsigned int)(k) << 8))
#define NVFP_POUT_TAG(k) (0x7a5e6001u | ((unsigned int)(k) << 8))

static int nvfp_resolve_output(const char *text, unsigned int tag_value, char *out, size_t out_size, bool component)
{
    const char *p = text;
    size_t tag_len;
    char tag[16];
    int found = -1;

    snprintf(tag, sizeof(tag), "%u", tag_value);
    tag_len = strlen(tag);
    while ((p = strstr(p, tag)))
    {
        const char *bol = p, *q, *e;

        if ((p[-1] != '{' && p[-1] != ' ') || (p[tag_len] != ',' && p[tag_len] != '}'))
        {
            p += tag_len;
            continue;
        }
        p += tag_len;
        while (bol > text && bol[-1] != '\n')
            --bol;
        /* The destination: the operand after the opcode. */
        for (q = bol; *q == ' ' || *q == '\t'; ++q)
            ;
        while (*q && *q != ' ' && *q != '\t' && *q != '\n')
            ++q;
        while (*q == ' ' || *q == '\t')
            ++q;
        if (strncmp(q, "result.", 7))
            return 0;
        for (e = q; *e && *e != ']' && *e != ',' && *e != ' ' && *e != '\n'; ++e)
            ;
        if (*e != ']')
            return 0;
        if (component && e[1] == '.')
            for (e += 2; *e == 'x' || *e == 'y' || *e == 'z' || *e == 'w'; ++e)
                ;
        else
            ++e;
        if ((size_t)(e - q) >= out_size)
            return 0;
        if (found == 1 && (strncmp(out, q, e - q) || out[e - q]))
            return 0;
        memcpy(out, q, e - q);
        out[e - q] = 0;
        found = 1;
    }
    return found;
}

/* The body's "@NVFPRESIDENCY@" line becomes a fetch from each buffer texture
 * the driver's program reads (the carrier reads every view's texture) and a
 * load from each uniform block it declares (a pixel shader's view without a
 * texture unit is read in one, glsl_shader.c, wined3d_nvfp_anchor_slot()), each
 * masked by NVK.w, which the body sets to zero at run time, into NVK.x. A
 * program that reads neither gets NULL: its views would not be known to be
 * resident. Returns a newly malloc'd string. */
static char *nvfp_residency_fetches(const char *text)
{
    char names[32][32], *out;
    unsigned int count = 0, textures, i;
    const char *p = text;
    size_t size;

    while ((p = strstr(p, ", BUFFER;")) && count < 16)
    {
        const char *e = p, *b = p;

        while (b > text && b[-1] != ' ' && b[-1] != ',' && b[-1] != '\n')
            --b;
        p += 9;
        if ((size_t)(e - b) >= sizeof(names[0]) || strncmp(b, "texture", 7))
            continue;
        for (i = 0; i < count; ++i)
            if (!strncmp(names[i], b, e - b) && !names[i][e - b])
                break;
        if (i < count)
            continue;
        memcpy(names[count], b, e - b);
        names[count++][e - b] = 0;
    }
    textures = count;
    /* "CBUFFER buf<k>[] = { program.buffer[<k>] };" */
    for (p = text; (p = strstr(p, "\nCBUFFER buf")) && count < ARRAY_SIZE(names); p += 12)
    {
        char *end;
        unsigned long k = strtoul(p + 12, &end, 10);

        if (end != p + 12 && !strncmp(end, "[] = { program.buffer[", 22))
            snprintf(names[count++], sizeof(names[0]), "buf%lu", k);
    }
    if (!count)
        return NULL;
    size = count * 160 + 1;
    if (!(out = malloc(size)))
        return NULL;
    out[0] = 0;
    for (i = 0; i < count; ++i)
        snprintf(out + strlen(out), size - strlen(out), i < textures
                ? "TXF.U NVK.y, {0, 0, 0, 0}, %s, BUFFER;\nAND.U NVK.y, NVK.y, NVK.w;\nOR.U NVK.x, NVK.x, NVK.y;\n"
                : "LDC.U32 NVK.y, %s[0];\nAND.U NVK.y, NVK.y, NVK.w;\nOR.U NVK.x, NVK.x, NVK.y;\n", names[i]);
    return out;
}

/* Writes the replacement for one "@NVFP...@" token (without the @@) into out.
 * Returns 0 for a token that cannot be resolved. */
static int nvfp_resolve_token(const char *tok, size_t toklen, const char *header,
        const struct nvfp_bindings *b, char *out, size_t out_size, const char *input_prefix)
{
    char buf[64], needle[96];
    unsigned int location, i;
    int n = 0, any_type = 0;

    if (toklen >= sizeof(buf))
        return 0;
    memcpy(buf, tok, toklen);
    buf[toklen] = 0;

    /* @NVFPC<k>@ is an unsigned vector uniform at location k, @NVFPCA<k>@ a
     * uniform of any type there (glsl_shader.c, shader_glsl_nvfp_resolve()). */
    if ((sscanf(buf, "NVFPC%u%n", &location, &n) == 1 && (size_t)n == toklen)
            || (any_type = (sscanf(buf, "NVFPCA%u%n", &location, &n) == 1 && (size_t)n == toklen)))
    {
        if (strstr(header, "\n#var "))
        {
            const char *at, *bol;

            snprintf(needle, sizeof(needle), any_type ? " uniform%u : C%u : c[%u] "
                    : "\n#var uint4 uniform%u : C%u : c[%u] ", location, location, location);
            if (!(at = strstr(header, needle)))
                return 0;
            for (bol = at; bol > header && bol[-1] != '\n'; --bol)
                ;
            if (any_type && strncmp(bol, "#var ", 5))
                return 0;
        }
        else
        {
            /* The driver's cached copy of a program it generated before has
             * no comments; the location must lie in its constant range. */
            const char *param = strstr(header, "\nPARAM c[");
            unsigned int count;

            if (!param || sscanf(param, "\nPARAM c[%u]", &count) != 1 || location >= count)
                return 0;
        }
        snprintf(out, out_size, "c[%u]", location);
        return 1;
    }
    if (sscanf(buf, "NVFPVAR%u%n", &location, &n) == 1 && (size_t)n == toklen)
        return nvfp_resolve_varying(header, NVFP_VAR_TAG(location), out, out_size, input_prefix, false);
    if (sscanf(buf, "NVFPVARC%u%n", &location, &n) == 1 && (size_t)n == toklen)
        return nvfp_resolve_varying(header, NVFP_VAR_TAG(location), out, out_size, input_prefix, true);
    if (sscanf(buf, "NVFPPATCH%u%n", &location, &n) == 1 && (size_t)n == toklen)
        return nvfp_resolve_varying(header, NVFP_PATCH_TAG(location), out, out_size, "primitive", false);
    if (sscanf(buf, "NVFPTIR%u%n", &location, &n) == 1 && (size_t)n == toklen && location < 4)
        return nvfp_resolve_varying(header, NVFP_TIR_TAG(location), out, out_size, "fragment", false);
    if (sscanf(buf, "NVFPGSIN%u_%u%n", &i, &location, &n) == 2 && (size_t)n == toklen)
        return nvfp_resolve_gs_input(header, i, NVFP_VAR_TAG(location), out, out_size);
    if (sscanf(buf, "NVFPOCP%u_%u%n", &i, &location, &n) == 2 && (size_t)n == toklen)
        return nvfp_resolve_gs_input(header, i, NVFP_OCP_TAG(location), out, out_size);
    if (sscanf(buf, "NVFPVIEWTEX%u%n", &location, &n) == 1 && (size_t)n == toklen)
        return nvfp_resolve_view_texture(header, NVFP_VIEW_TAG(location), out, out_size);
    if (sscanf(buf, "NVFPSRVTEX%u%n", &location, &n) == 1 && (size_t)n == toklen && location < 128)
        return nvfp_resolve_view_texture(header, NVFP_SRV_TAG(location), out, out_size);
    if (sscanf(buf, "NVFPTEX%u%n", &location, &n) == 1 && (size_t)n == toklen && location < 0x1000)
        return nvfp_resolve_sampler_texture(header, NVFP_TEX_TAG(location), out, out_size);
    if (sscanf(buf, "NVFPTEXLOC%u", &location) == 1)
    {
        for (i = 0; i < b->count; ++i)
        {
            if (b->samplers[i].location == location)
            {
                snprintf(out, out_size, "texture[%u]", b->samplers[i].unit);
                return 1;
            }
        }
    }
    return 0;
}

/* Appends n bytes to *out, growing it. Returns 0 (with *out freed) when memory
 * runs out. */
static int nvfp_append(char **out, size_t *len, size_t *cap, const char *src, size_t n)
{
    char *grown;

    if (*len + n + 1 > *cap)
    {
        size_t want = *cap * 2 > *len + n + 1 ? *cap * 2 : *len + n + 1;

        if (!(grown = realloc(*out, want)))
        {
            free(*out);
            *out = NULL;
            return 0;
        }
        *out = grown;
        *cap = want;
    }
    memcpy(*out + *len, src, n);
    *len += n;
    (*out)[*len] = 0;
    return 1;
}

/* Replaces every "@NVFP...@" token in body. A line that writes a vertex
 * program's varying or a tessellation control program's patch constant the
 * program doesn't output (@NVFPOUT<k>@, @NVFPPOUT<k>@, nvfp_resolve_output())
 * is left out; two of them may not name one output.
 * Returns a newly malloc'd string, or NULL if a token cannot be resolved (the
 * program is then not substituted). */
static char *nvfp_resolve_body(const char *header, const char *body, unsigned int profile)
{
    const char *input_prefix = profile == NV_PROFILE_VERTEX ? "vertex" : "fragment";
    struct
    {
        unsigned int index;
        char name[48];
    } outputs[64];
    unsigned int output_count = 0;
    struct nvfp_bindings b;
    size_t cap = strlen(body) + 256, len = 0;
    const char *p = body;
    char *out;

    nvfp_parse_bindings(header, &b);
    if (!(out = malloc(cap)))
        return NULL;
    out[0] = 0;

    while (*p)
    {
        const char *at = strchr(p, '@'), *end;
        unsigned int index;
        char reg[64];

        if (!at)
            return nvfp_append(&out, &len, &cap, p, strlen(p)) ? out : NULL;
        if (!nvfp_append(&out, &len, &cap, p, at - p))
            return NULL;
        if ((end = strchr(at + 1, '@')) && end - at - 1 == 13 && !strncmp(at + 1, "NVFPRESIDENCY", 13))
        {
            char *fetches = nvfp_residency_fetches(header);

            if (!fetches || !nvfp_append(&out, &len, &cap, fetches, strlen(fetches)))
            {
                free(fetches);
                free(out);
                return NULL;
            }
            free(fetches);
            p = end + 1;
            continue;
        }
        if (end && (sscanf(at + 1, "NVFPOUT%u@", &index) == 1 || sscanf(at + 1, "NVFPPOUT%u@", &index) == 1
                || sscanf(at + 1, "NVFPOUTC%u@", &index) == 1))
        {
            bool patch = at[5] == 'P', component = at[8] == 'C';
            unsigned int i;
            int found = nvfp_resolve_output(header, patch ? NVFP_POUT_TAG(index) : NVFP_OUT_TAG(index),
                    reg, sizeof(reg), component);

            /* The outputs' indices: a patch constant's after the varyings'. */
            if (patch)
                index += 32;
            if (found < 0)
            {
                /* Drop the line: back to its start, on past its end. */
                while (len && out[len - 1] != '\n')
                    out[--len] = 0;
                if (!(p = strchr(end + 1, '\n')))
                    return out;
                ++p;
                continue;
            }
            for (i = 0; found > 0 && i < output_count; ++i)
            {
                if (outputs[i].index != index && !strcmp(outputs[i].name, reg))
                    found = 0;
            }
            if (!found || output_count == ARRAY_SIZE(outputs) || strlen(reg) >= sizeof(outputs[0].name))
            {
                free(out);
                return NULL;
            }
            outputs[output_count].index = index;
            strcpy(outputs[output_count++].name, reg);
        }
        else if (!end || !nvfp_resolve_token(at + 1, end - at - 1, header, &b, reg, sizeof(reg), input_prefix))
        {
            free(out);
            return NULL;
        }
        if (!nvfp_append(&out, &len, &cap, reg, strlen(reg)))
            return NULL;
        p = end + 1;
    }
    return out;
}

/* Appends to out the lines of body that are OPTION lines (options set) or the
 * other lines (options clear); an appended OPTION line always ends in a
 * newline. */
static void nvfp_append_body_lines(char *out, size_t *len, const char *body, int options)
{
    const char *p = body;

    while (*p)
    {
        const char *nl = strchr(p, '\n');
        size_t linelen = nl ? (size_t)(nl - p + 1) : strlen(p);

        if (!strncmp(p, "OPTION ", 7) == !!options)
        {
            memcpy(out + *len, p, linelen);
            *len += linelen;
            if (options && !nl)
                out[(*len)++] = '\n';
        }
        p += linelen;
    }
}

/* Builds the program to assemble from the driver's generated text and a
 * translated, already-resolved body: the driver's binding declarations are
 * kept (so the program binds as the driver's did), its temporaries and its
 * body are dropped, and the translated body (which declares its own
 * temporaries) and a closing END are appended. The body's OPTION lines, which
 * follow its input prologue, go right after the program header, where the
 * assembly grammar requires them. Returns a newly malloc'd string, or NULL. */
static char *nvfp_substitute_body(const char *driver_text, const char *body)
{
    size_t cap = strlen(driver_text) + strlen(body) + 64, len = 0;
    const char *p = driver_text;
    int header_done = 0;
    char *out;

    if (!(out = malloc(cap)))
        return NULL;

    /* Keep the binding declarations and comments; drop TEMP lines, the body
     * and END. An attribute's declaration keeps its interpolation modifiers
     * (FLAT ATTRIB, ...), which the body's reads of the attribute take. */
    while (*p)
    {
        const char *nl = strchr(p, '\n'), *q = nvfp_skip_modifiers(p);
        size_t linelen = nl ? (size_t)(nl - p + 1) : strlen(p);
        int keep;

        keep = p[0] == '#' || p[0] == '!'
                || !strncmp(p, "OPTION", 6) || !strncmp(p, "PARAM", 5)
                || !strncmp(q, "ATTRIB", 6) || !strncmp(p, "OUTPUT", 6)
                || !strncmp(p, "TEXTURE", 7) || !strncmp(p, "CBUFFER", 7);

        if (keep)
        {
            memcpy(out + len, p, linelen);
            len += linelen;
            if (p[0] == '!' && !header_done)
            {
                if (!nl)
                    out[len++] = '\n';
                nvfp_append_body_lines(out, &len, body, 1);
                header_done = 1;
            }
        }
        p += linelen;
        if (!nl)
            break;
    }
    if (!header_done)
    {
        free(out);
        return NULL;
    }
    nvfp_append_body_lines(out, &len, body, 0);
    len += snprintf(out + len, cap - len, "\nEND\n");
    if (len >= cap - 1)
    {
        free(out);
        return NULL;
    }
    return out;
}

/* ------------------------------------------------------------------ */
/* Registry: the translated program bodies the PE side registers, keyed */
/* by the marker the driver's generated text carries.                  */
/* ------------------------------------------------------------------ */

#define NVFP_PROG_SLOTS 4096
static struct nvfp_program
{
    uint32_t id;
    int state; /* 0 not assembled yet, 1 the assembler took it, -1 the driver's own program runs */
    char *body; /* resolved against this program's own driver header on use */
} nvfp_programs[NVFP_PROG_SLOTS];
static unsigned int nvfp_program_count;
static pthread_mutex_t nvfp_prog_mutex = PTHREAD_MUTEX_INITIALIZER;

/* Linear probing; an empty slot ends a probe and a removal shifts the run
 * after it back (as nvfp_res_forget() does), so ids reused over a long run
 * never leave tombstones. */
static void nvfp_program_remove_slot(unsigned int j)
{
    unsigned int i = j, k;

    free(nvfp_programs[j].body);
    for (;;)
    {
        nvfp_programs[j].body = NULL;
        nvfp_programs[j].id = 0;
        nvfp_programs[j].state = 0;
        for (;;)
        {
            i = (i + 1) % NVFP_PROG_SLOTS;
            if (!nvfp_programs[i].body)
                return;
            k = nvfp_programs[i].id % NVFP_PROG_SLOTS;
            if (j <= i ? (j < k && k <= i) : (j < k || k <= i))
                continue;
            break;
        }
        nvfp_programs[j] = nvfp_programs[i];
        j = i;
    }
}

/* Registers body for id, or with body NULL removes id's body. Returns 0 when
 * a body could not be registered: the registry is full or out of memory. */
static int nvfp_program_register(uint32_t id, const char *body)
{
    static int warned;
    unsigned int j, n;
    char *copy = body ? strdup(body) : NULL;
    int ret = !body;

    if (body && !copy)
        return 0;
    pthread_mutex_lock(&nvfp_prog_mutex);
    for (j = id % NVFP_PROG_SLOTS, n = 0; n < NVFP_PROG_SLOTS; ++n, j = (j + 1) % NVFP_PROG_SLOTS)
    {
        if (!nvfp_programs[j].body)
        {
            /* One slot stays empty so every probe ends. */
            if (copy && nvfp_program_count < NVFP_PROG_SLOTS - 1)
            {
                nvfp_programs[j].id = id;
                nvfp_programs[j].state = 0;
                nvfp_programs[j].body = copy;
                copy = NULL;
                ++nvfp_program_count;
                ret = 1;
            }
            break;
        }
        if (nvfp_programs[j].id == id)
        {
            if (copy)
            {
                free(nvfp_programs[j].body);
                nvfp_programs[j].body = copy;
                nvfp_programs[j].state = 0;
                copy = NULL;
                ret = 1;
            }
            else
            {
                nvfp_program_remove_slot(j);
                --nvfp_program_count;
            }
            break;
        }
    }
    pthread_mutex_unlock(&nvfp_prog_mutex);
    if (copy && !warned++)
        WARN("The translation registry is full; further programs keep the driver's code.\n");
    free(copy);
    return ret;
}

/* Returns a newly malloc'd copy of the body registered for id, or NULL. */
static char *nvfp_program_lookup(uint32_t id)
{
    unsigned int j, n;
    char *body = NULL;

    pthread_mutex_lock(&nvfp_prog_mutex);
    for (j = id % NVFP_PROG_SLOTS, n = 0; n < NVFP_PROG_SLOTS; ++n, j = (j + 1) % NVFP_PROG_SLOTS)
    {
        if (!nvfp_programs[j].body)
            break;
        if (nvfp_programs[j].id == id)
        {
            body = strdup(nvfp_programs[j].body);
            break;
        }
    }
    pthread_mutex_unlock(&nvfp_prog_mutex);
    return body;
}

/* Records (state set) or reads (state NULL) whether the assembler took id's
 * body the last time the driver assembled its program: 1 accepted, -1 not
 * used (a token did not resolve or the assembler rejected it), 0 not
 * assembled yet or not registered. */
static int nvfp_program_state(uint32_t id, const int *state)
{
    unsigned int j, n;
    int ret = 0;

    pthread_mutex_lock(&nvfp_prog_mutex);
    for (j = id % NVFP_PROG_SLOTS, n = 0; n < NVFP_PROG_SLOTS; ++n, j = (j + 1) % NVFP_PROG_SLOTS)
    {
        if (!nvfp_programs[j].body)
            break;
        if (nvfp_programs[j].id == id)
        {
            if (state)
                nvfp_programs[j].state = *state;
            ret = nvfp_programs[j].state;
            break;
        }
    }
    pthread_mutex_unlock(&nvfp_prog_mutex);
    return ret;
}

/* ------------------------------------------------------------------ */
/* The assembler hook.                                                */
/* ------------------------------------------------------------------ */

/* The assembler takes (a, b, c, profile, text, length) and, after them, two to
 * five arguments on the stack, by driver version and architecture (0 at every
 * call site). The hook passes six stack slots through unchanged: the
 * assembler reads the ones it takes and its caller removes them, so slots past
 * the caller's arguments are only read from the caller's frame and passed on. */
#define NVFP_ASM_STACK_PARAMS uintptr_t s0, uintptr_t s1, uintptr_t s2, uintptr_t s3, uintptr_t s4, uintptr_t s5
#define NVFP_ASM_STACK_ARGS s0, s1, s2, s3, s4, s5

typedef void *(*nvfp_assemble_fn)(void *, void *, void *, unsigned int, const char *, unsigned int,
        NVFP_ASM_STACK_PARAMS);
static nvfp_assemble_fn nvfp_orig_assemble;

/* Parses one instruction line that writes a result_color<loc> output.
 * Returns the written mask (bit c for component c) and sets *loc, or 0 for a
 * line that writes no output. For "MOV<.type> result_color<loc>[.mask],
 * {v0, ...}[.swizzle];" *is_const is set and value[c] holds the constant each
 * written component gets: the immediate's component the swizzle picks at that
 * position, or the only one of a one-component swizzle; cgc writes a marker as,
 * e.g., "MOV.U result_color3.yzw, {0, 4660, 1314258959, 0}.xxyz;". */
static unsigned int nvfp_parse_output_write(const char *line, int *loc, int *is_const, unsigned long value[4])
{
    static const char comps[] = "xyzw";
    unsigned long imm[4] = {0};
    const char *p = line, *c;
    unsigned int mask = 0, i, count = 0, swizzle_count = 0;
    int is_mov, adv;
    char swizzle[4];

    *is_const = 0;
    while (*p == ' ' || *p == '\t')
        ++p;
    is_mov = !strncmp(p, "MOV", 3);
    while (*p && *p != ' ' && *p != '\t' && *p != '\n')
        ++p;
    while (*p == ' ' || *p == '\t')
        ++p;
    if ((*loc = nvfp_output_loc(p, &adv)) < 0)
        return 0;
    p += adv;
    if (*p == '.')
    {
        for (++p; *p && (c = strchr(comps, *p)); ++p)
            mask |= 1u << (c - comps);
    }
    else
    {
        mask = 0xf;
    }
    if (!mask || !is_mov)
        return mask;
    while (*p == ' ')
        ++p;
    if (*p++ != ',')
        return mask;
    while (*p == ' ')
        ++p;
    if (*p++ != '{')
        return mask;
    while (count < 4)
    {
        char *end;
        unsigned long v = strtoul(p, &end, 0);

        if (end == p)
            break;
        imm[count++] = v;
        p = end;
        while (*p == ' ')
            ++p;
        if (*p == ',')
            ++p;
        while (*p == ' ')
            ++p;
    }
    if (*p++ != '}' || !count)
        return mask;
    if (*p == '.')
    {
        for (++p; swizzle_count < 4 && *p && (c = strchr(comps, *p)); ++p)
            swizzle[swizzle_count++] = (char)(c - comps);
    }
    if (*p != ';' || (swizzle_count != 0 && swizzle_count != 1 && swizzle_count != 4))
        return mask;
    for (i = 0; i < 4; ++i)
    {
        unsigned int src = swizzle_count == 1 ? swizzle[0] : swizzle_count == 4 ? swizzle[i] : i;

        if (src >= count)
            return mask;
        value[i] = imm[src];
    }
    *is_const = 1;
    return mask;
}

/* Whether only blanks follow p on its line. */
static int nvfp_line_ends(const char *p)
{
    while (*p == ' ' || *p == '\t' || *p == '\r')
        ++p;
    return *p == '\n' || !*p;
}

/* The temporary an instruction line writes and whether it writes any of the
 * marker components y, z and w ("MOV.U R12.x, ..." writes only x). Returns
 * the register number, or -1 for a line whose destination is no R register. */
static int nvfp_temp_write(const char *line, int *writes_yzw)
{
    const char *dst = strchr(line, ' ');
    unsigned int temp;
    int n = 0;

    *writes_yzw = 0;
    if (!dst || sscanf(dst + 1, "R%u%n", &temp, &n) != 1 || n <= 0)
        return -1;
    dst += 1 + n;
    if (*dst == ',' || *dst == ' ')
    {
        *writes_yzw = 1;
        return (int)temp;
    }
    if (*dst != '.')
        return -1;
    for (++dst; *dst == 'x' || *dst == 'y' || *dst == 'z' || *dst == 'w'; ++dst)
        if (*dst != 'x')
            *writes_yzw = 1;
    return (int)temp;
}

/* Finds a whole-program-substitution marker: an output whose final .w is the
 * constant NVFP_MAGIC | NVFP_FULLBODY; its final .z, also a constant, is the
 * registered body's id. A later non-constant write to a component cancels it.
 * Cg may build the marker's yzw in a temporary of any number and move the
 * whole temporary to the output; a write to that temporary's y, z or w in
 * between cancels it too. Each pattern is matched up to the end of its line. */
#define NVFP_MARKER_TEMPS 16
static int nvfp_find_fullbody(const char *text, uint32_t *id)
{
    struct
    {
        unsigned int temp;
        uint32_t id;
    } temps[NVFP_MARKER_TEMPS];
    unsigned long values[8][4] = {{0}};
    unsigned int have[8] = {0}, loc_count = 8, temp_count = 0, i;
    const char *line = text;
    int depth = 0, l;

    for (; *line; line = strchr(line, '\n') ? strchr(line, '\n') + 1 : line + strlen(line))
    {
        unsigned long v[4];
        unsigned int mask, c, temp, loc;
        /* 64 bits in every process: an id with its high bit set, written
         * unsigned, does not fit a 32-bit long. */
        long long marker_id, marker;
        int is_const, writes_yzw, written, n = 0;

        if (nvfp_is_declaration(line, &depth))
            continue;
        /* Cg writes the temporary's yzw from a swizzled immediate, or from a
         * whole one ("MOV.U R0.yzw, {0, 0, <id>, <marker>};"). */
        if (sscanf(line, "MOV.U R%u.yzw, {0, %lli, %lli, 0}.xxyz;%n", &temp, &marker_id, &marker, &n) != 3 || n <= 0)
        {
            long long x, y;

            n = 0;
            if (sscanf(line, "MOV.U R%u.yzw, {%lli, %lli, %lli, %lli};%n", &temp, &x, &y, &marker_id, &marker,
                    &n) != 5 || y)
                n = 0;
        }
        if (n > 0 && nvfp_line_ends(line + n) && ((uint32_t)marker & NVFP_MAGIC_MASK) == NVFP_MAGIC
                && ((uint32_t)marker & NVFP_KIND_MASK) == NVFP_FULLBODY)
        {
            for (i = 0; i < temp_count; ++i)
                if (temps[i].temp == temp)
                    break;
            if (i == temp_count && temp_count < ARRAY_SIZE(temps))
                ++temp_count;
            if (i < temp_count)
            {
                temps[i].temp = temp;
                temps[i].id = (uint32_t)marker_id;
            }
            continue;
        }
        n = 0;
        if (sscanf(line, "MOV.U result_color%u, R%u;%n", &loc, &temp, &n) == 2 && n > 0 && nvfp_line_ends(line + n))
        {
            for (i = 0; i < temp_count; ++i)
            {
                if (temps[i].temp == temp)
                {
                    *id = temps[i].id;
                    return 1;
                }
            }
        }
        if ((written = nvfp_temp_write(line, &writes_yzw)) >= 0 && writes_yzw)
        {
            for (i = 0; i < temp_count; ++i)
            {
                if (temps[i].temp == (unsigned int)written)
                {
                    temps[i] = temps[--temp_count];
                    break;
                }
            }
        }
        if (!(mask = nvfp_parse_output_write(line, &l, &is_const, v)) || l < 0 || l >= (int)loc_count)
            continue;
        for (c = 0; c < 4; ++c)
        {
            if (!(mask & (1u << c)))
                continue;
            if (is_const)
            {
                values[l][c] = v[c];
                have[l] |= 1u << c;
            }
            else
            {
                have[l] &= ~(1u << c);
            }
        }
    }
    for (i = 0; i < loc_count; ++i)
    {
        unsigned long w = values[i][3];

        if ((have[i] & 0xc) == 0xc && (w & NVFP_MAGIC_MASK) == NVFP_MAGIC
                && (w & NVFP_KIND_MASK) == NVFP_FULLBODY)
        {
            *id = (uint32_t)values[i][2];
            return 1;
        }
    }
    return 0;
}

/* WINESKIN_NV_DUMP=<directory>: writes each spliced program, with the driver's
 * text it was made from, for inspection, in a file named for the stage and
 * "status": "ok" or "rejected" (by the assembler), or "nomarker" for a stage
 * program with no marker, which is assembled as the driver made it. */
static void nvfp_dump(const char *original, const char *spliced, const char *status, const char *stage)
{
    static unsigned int counter;
    const char *dir = getenv("WINESKIN_NV_DUMP");
    char path[1024];
    FILE *f;

    if (!dir)
        return;
    snprintf(path, sizeof(path), "%s/%s%03u_%s.txt", dir, stage, __sync_fetch_and_add(&counter, 1), status);
    if (!(f = fopen(path, "w")))
        return;
    fprintf(f, "#### driver text\n%s\n#### spliced\n%s\n", original, spliced);
    fclose(f);
}

/* The marker a vertex, tessellation or geometry program's carrier carries
 * (glsl_shader.c, shader_glsl_nvfp_translate_vs()): an immediate operand
 * that reads {marker, id, ...}, marker being NVFP_MAGIC | NVFP_FULLBODY, as
 * written or through the swizzle that follows it. Every such immediate in the
 * program must give the same id. */
static int nvfp_find_stage_marker(const char *text, uint32_t *id)
{
    static const char comps[] = "xyzw";
    const char *p = text;
    int found = 0;

    while ((p = strchr(p, '{')))
    {
        unsigned long imm[4], v[2];
        unsigned int count = 0, swizzle[4] = {0, 1, 2, 3}, swizzle_count = 0, i;
        const char *q = p + 1, *c;

        while (count < 4)
        {
            char *end;
            unsigned long value = strtoul(q, &end, 0);

            if (end == q)
                break;
            imm[count++] = value;
            q = end;
            while (*q == ' ')
                ++q;
            if (*q == ',')
                ++q;
            while (*q == ' ')
                ++q;
        }
        p = q;
        if (*q != '}' || count < 2)
            continue;
        if (*++q == '.')
        {
            for (++q; swizzle_count < 4 && *q && (c = strchr(comps, *q)); ++q)
                swizzle[swizzle_count++] = c - comps;
            if (swizzle_count == 1)
                swizzle[1] = swizzle[0];
        }
        for (i = 0; i < 2; ++i)
        {
            if (swizzle[i] >= count)
                break;
            v[i] = imm[swizzle[i]];
        }
        if (i < 2 || v[0] != (NVFP_MAGIC | NVFP_FULLBODY) || v[1] == v[0])
            continue;
        if (found && *id != (uint32_t)v[1])
            return 0;
        *id = (uint32_t)v[1];
        found = 1;
    }
    return found;
}

/* Whether a line of a vertex, tessellation or geometry program is one of the
 * declarations or directives the substitution keeps (*depth counts the open
 * braces of a declaration spread over lines): the header, comments, OPTION,
 * the program's own directives (PRIMITIVE_IN, VERTICES_OUT, TESS_MODE, ...)
 * and the binding declarations, with any modifiers (FLAT ATTRIB, ...); not
 * temporaries or instructions. */
static int nvfp_stage_keeps(const char *line, int *depth)
{
    static const char *const keywords[] =
    {
        "OPTION", "PARAM", "ATTRIB", "OUTPUT", "TEXTURE", "PRIMITIVE_IN", "PRIMITIVE_OUT", "VERTICES_OUT",
        "INVOCATIONS", "TESS_MODE", "TESS_SPACING", "TESS_VERTEX_ORDER", "TESS_POINT_MODE",
    };
    static const char *const modifiers[] =
    {
        "FLAT ", "CENTROID ", "NOPERSPECTIVE ", "SAMPLE ", "PATCH ", "INT ", "UINT ",
    };
    const char *q = line, *c;
    unsigned int i;
    int keep = *depth > 0;

    if (!keep)
    {
        if (line[0] == '#' || line[0] == '!')
            return 1;
        for (i = 0; i < ARRAY_SIZE(modifiers); ++i)
        {
            if (!strncmp(q, modifiers[i], strlen(modifiers[i])))
            {
                q += strlen(modifiers[i]);
                i = ~0u;
            }
        }
        for (i = 0; i < ARRAY_SIZE(keywords); ++i)
        {
            size_t n = strlen(keywords[i]);

            if (!strncmp(q, keywords[i], n) && (q[n] == ' ' || q[n] == ';'))
                keep = 1;
        }
    }
    if (keep)
    {
        for (c = line; *c && *c != '\n'; ++c)
        {
            if (*c == '{') ++*depth;
            else if (*c == '}' && *depth > 0) --*depth;
        }
    }
    return keep;
}

/* The program to assemble in place of a vertex, tessellation or geometry
 * program: the driver's declarations and directives, then the translated,
 * resolved body (which declares its own temporaries), then END. The body
 * follows the directives, where the assembler takes declarations in these
 * programs. Returns a newly malloc'd string, or NULL. */
static char *nvfp_substitute_stage_body(const char *driver_text, const char *body)
{
    size_t cap = strlen(driver_text) + strlen(body) + 64, len = 0;
    const char *p = driver_text;
    int depth = 0;
    char *out;

    if (!(out = malloc(cap)))
        return NULL;
    while (*p)
    {
        const char *nl = strchr(p, '\n');
        size_t linelen = nl ? (size_t)(nl - p + 1) : strlen(p);

        if (nvfp_stage_keeps(p, &depth))
        {
            memcpy(out + len, p, linelen);
            len += linelen;
            if (!nl)
                out[len++] = '\n';
        }
        p += linelen;
    }
    len += snprintf(out + len, cap - len, "%s\nEND\n", body);
    if (len >= cap - 1)
    {
        free(out);
        return NULL;
    }
    return out;
}

/* Substitutes the registered translation of a vertex, tessellation or
 * geometry program carrying a marker (nvfp_find_stage_marker()), as the
 * fragment stage's whole-program substitution does. The driver passes these
 * programs with a byte after their "len" characters that its assembler
 * doesn't take, so the text is cut at "len", and the substituted text goes to
 * the assembler with its own length. Returns the assembler's result, or NULL
 * when the driver's own program is to be assembled. */
static void *nvfp_substitute_stage(void *a, void *b, void *c, unsigned int profile,
        const char *text, unsigned int len, NVFP_ASM_STACK_PARAMS)
{
    static const char *const names[] = {"vp", "tcp", "tep", "gp"};
    const char *name = profile == NV_PROFILE_VERTEX ? names[0] : profile == NV_PROFILE_TESS_CONTROL ? names[1]
            : profile == NV_PROFILE_TESS_EVALUATION ? names[2] : names[3];
    char *copy, *body, *resolved, *full;
    void *r = NULL;
    int state = -1;
    uint32_t id;

    if (!(copy = malloc((size_t)len + 1)))
        return NULL;
    memcpy(copy, text, len);
    copy[len] = 0;
    if (!nvfp_find_stage_marker(copy, &id))
    {
        nvfp_dump(copy, "(no marker)", "nomarker", name);
        free(copy);
        return NULL;
    }
    if (!(body = nvfp_program_lookup(id)))
    {
        TRACE("%s translation %u: no body registered.\n", name, id);
        free(copy);
        return NULL;
    }
    resolved = nvfp_resolve_body(copy, body, profile);
    free(body);
    if (!resolved)
        TRACE("%s translation %u: a token the driver's program doesn't declare.\n", name, id);
    if (resolved && (full = nvfp_substitute_stage_body(copy, resolved)))
    {
        r = nvfp_orig_assemble(a, b, c, profile, full, (unsigned int)strlen(full), NVFP_ASM_STACK_ARGS);
        TRACE("%s translation %u %s (%u bytes).\n", name, id, r ? "accepted" : "rejected",
                (unsigned int)strlen(full));
        nvfp_dump(copy, full, r ? "ok" : "rejected", name);
        free(full);
        if (r)
            state = 1;
        else
            WARN("Assembler rejected translated program; using the driver's.\n");
    }
    free(resolved);
    nvfp_program_state(id, &state);
    free(copy);
    return r;
}

static void *nvfp_hook_assemble(void *a, void *b, void *c, unsigned int profile,
        const char *text, unsigned int len, NVFP_ASM_STACK_PARAMS)
{
    /* A vertex, tessellation or geometry program (nvfp_substitute_stage());
     * only a program with a registered body is scanned for its marker. */
    if (text && len >= 10 && nvfp_program_count && ((profile == NV_PROFILE_VERTEX && !strncmp(text, "!!NVvp5.0", 9))
            || (profile == NV_PROFILE_GEOMETRY && !strncmp(text, "!!NVgp5.0", 9))
            || (profile == NV_PROFILE_TESS_CONTROL && !strncmp(text, "!!NVtcp5.0", 10))
            || (profile == NV_PROFILE_TESS_EVALUATION && !strncmp(text, "!!NVtep5.0", 10))))
    {
        void *r = nvfp_substitute_stage(a, b, c, profile, text, len, NVFP_ASM_STACK_ARGS);

        if (r)
            return r;
    }

    if (profile == NV_PROFILE_FRAGMENT && text && !strncmp(text, "!!NVfp5.0", 9))
    {
        uint32_t id;
        char *spliced;

        /* Whole-program substitution: a translated body registered by the PE
         * side, resolved against this program's declarations and assembled in
         * place of the driver's program. Only a program with a registered body
         * is scanned for its marker. */
        if (nvfp_program_count && nvfp_find_fullbody(text, &id))
        {
            char *body = nvfp_program_lookup(id);

            if (body)
            {
                char *resolved = nvfp_resolve_body(text, body, profile);
                int state = -1;

                free(body);
                if (!resolved)
                    TRACE("translation %u: a token the driver's program doesn't declare.\n", id);
                if (resolved)
                {
                    char *full = nvfp_substitute_body(text, resolved);

                    free(resolved);
                    if (full)
                    {
                        void *r = nvfp_orig_assemble(a, b, c, profile, full,
                                (unsigned int)strlen(full), NVFP_ASM_STACK_ARGS);

                        TRACE("translation %u %s (%u bytes).\n", id, r ? "accepted" : "rejected",
                                (unsigned int)strlen(full));
                        nvfp_dump(text, full, r ? "ok" : "rejected", "fp");
                        free(full);
                        if (r)
                        {
                            state = 1;
                            nvfp_program_state(id, &state);
                            return r;
                        }
                        WARN("Assembler rejected translated program; using the driver's.\n");
                    }
                }
                nvfp_program_state(id, &state);
            }
            else
            {
                TRACE("translation %u: no body registered.\n", id);
            }
        }

        spliced = nvfp_splice(text);

        if (spliced)
        {
            void *r = nvfp_orig_assemble(a, b, c, profile, spliced, (unsigned int)strlen(spliced),
                    NVFP_ASM_STACK_ARGS);

            TRACE("spliced program %s (%u bytes).\n", r ? "accepted" : "rejected", (unsigned int)strlen(spliced));
            nvfp_dump(text, spliced, r ? "ok" : "rejected", "fp");
            free(spliced);
            if (r)
                return r;
            WARN("Assembler rejected spliced program; using the driver's.\n");
        }
        else if (nvfp_program_count)
        {
            nvfp_dump(text, "(no marker)", "nomarker", "fp");
        }
    }
    return nvfp_orig_assemble(a, b, c, profile, text, len, NVFP_ASM_STACK_ARGS);
}

/* ------------------------------------------------------------------ */
/* GL buffer -> GPU virtual address.                                  */
/* ------------------------------------------------------------------ */

#define NVFP_PTR_OK(x) ((uint64_t)(uintptr_t)(x) > 0x10000 && (uint64_t)(uintptr_t)(x) < 0x7fffffffffffULL)

/* Every IOAccelResource the driver creates is recorded here with the GPU
 * address and size its kernel-provided client-shared private data gives. The
 * per-draw address lookup is only trusted when the resource it reaches through
 * the OpenGL-buffer chain is one of these, which validates the chain's field
 * offsets at runtime (a different driver build that laid them out otherwise
 * would read a pointer that is not a known resource, and the fast path would
 * leave that draw's store out rather than aim at the wrong memory). */
#define NVFP_RES_SLOTS 65536
static struct nvfp_res_entry
{
    void *res;
    uint64_t va, size;
} nvfp_res_table[NVFP_RES_SLOTS];
static unsigned int nvfp_res_count;
static pthread_mutex_t nvfp_res_mutex = PTHREAD_MUTEX_INITIALIZER;

/* Open addressing with linear probing; an empty slot ends every probe, and
 * removal shifts the following run back (nvfp_res_forget), so the table holds
 * no tombstones and a long-running process reuses every slot it frees. */
static unsigned int nvfp_res_hash(const void *res)
{
    uint64_t h = (uint64_t)(uintptr_t)res * 0x9e3779b97f4a7c15ULL;

    return (unsigned int)(h >> 48) % NVFP_RES_SLOTS;
}

static void nvfp_res_record(void *res)
{
    void *rw = NULL;
    const uint64_t *ro;
    uint64_t va, size;
    unsigned int j, n;

    if (!NVFP_PTR_OK(res))
        return;
    ro = p_IOAccelResourceGetClientSharedPrivate(res, &rw);
    if (!NVFP_PTR_OK(ro) || !NVFP_PTR_OK(rw))
        return;
    va = ro[2];
    size = ((const uint64_t *)rw)[2];
    if (!va)
        return;
    pthread_mutex_lock(&nvfp_res_mutex);
    /* One slot always stays empty so every probe ends; when the table is that
     * full, the resource is not recorded and the fast path leaves out the
     * operations that reach it rather than aim at the wrong memory. */
    for (j = nvfp_res_hash(res), n = 0; n < NVFP_RES_SLOTS - 1; ++n, j = (j + 1) % NVFP_RES_SLOTS)
    {
        if (!nvfp_res_table[j].res || nvfp_res_table[j].res == res)
        {
            if (!nvfp_res_table[j].res && nvfp_res_count == NVFP_RES_SLOTS - 1)
                break;
            if (!nvfp_res_table[j].res)
                ++nvfp_res_count;
            nvfp_res_table[j].res = res;
            nvfp_res_table[j].va = va;
            nvfp_res_table[j].size = size;
            break;
        }
    }
    pthread_mutex_unlock(&nvfp_res_mutex);
}

static int nvfp_res_lookup(void *res, uint64_t *va, uint64_t *size)
{
    unsigned int j, n;
    int found = 0;

    pthread_mutex_lock(&nvfp_res_mutex);
    for (j = nvfp_res_hash(res), n = 0; n < NVFP_RES_SLOTS; ++n, j = (j + 1) % NVFP_RES_SLOTS)
    {
        if (!nvfp_res_table[j].res)
            break;
        if (nvfp_res_table[j].res == res)
        {
            *va = nvfp_res_table[j].va;
            *size = nvfp_res_table[j].size;
            found = 1;
            break;
        }
    }
    pthread_mutex_unlock(&nvfp_res_mutex);
    return found;
}

/* Drops a released resource from the table, so its slot is reused and a later
 * resource at the same address is not taken for it. Each entry after the freed
 * slot, up to the next empty one, moves back into the hole unless its own hash
 * slot lies cyclically between the hole and its current slot (backward-shift
 * deletion), which keeps every remaining entry reachable from its hash slot. */
static void nvfp_res_forget(void *res)
{
    unsigned int i, j, k, n;

    if (!NVFP_PTR_OK(res))
        return;
    pthread_mutex_lock(&nvfp_res_mutex);
    for (j = nvfp_res_hash(res), n = 0; n < NVFP_RES_SLOTS; ++n, j = (j + 1) % NVFP_RES_SLOTS)
    {
        if (!nvfp_res_table[j].res)
            goto done;
        if (nvfp_res_table[j].res == res)
            break;
    }
    if (n == NVFP_RES_SLOTS)
        goto done;
    --nvfp_res_count;
    for (i = j;;)
    {
        nvfp_res_table[j].res = NULL;
        nvfp_res_table[j].va = nvfp_res_table[j].size = 0;
        for (;;)
        {
            i = (i + 1) % NVFP_RES_SLOTS;
            if (!nvfp_res_table[i].res)
                goto done;
            k = nvfp_res_hash(nvfp_res_table[i].res);
            if (j <= i ? (j < k && k <= i) : (j < k || k <= i))
                continue;
            break;
        }
        nvfp_res_table[j] = nvfp_res_table[i];
        j = i;
    }
done:
    pthread_mutex_unlock(&nvfp_res_mutex);
}

typedef void *(*nvfp_rescreate_fn)(void *, void *, void *, void *, void *, void *);
static nvfp_rescreate_fn nvfp_orig_rescreate;

static void *nvfp_hook_rescreate(void *a, void *b, void *c, void *d, void *e, void *f)
{
    void *r = nvfp_orig_rescreate(a, b, c, d, e, f);

    nvfp_res_record(r);
    return r;
}

typedef void (*nvfp_resrelease_fn)(void *);
static nvfp_resrelease_fn nvfp_orig_resrelease;
static long (*p_CFGetRetainCount)(const void *);

/* IOAccelResourceRelease() drops one reference (it is CFRelease()); the
 * resource is freed only when the last one goes, so it leaves the table then. */
static void nvfp_hook_resrelease(void *res)
{
    if (NVFP_PTR_OK(res) && p_CFGetRetainCount && p_CFGetRetainCount(res) <= 1)
        nvfp_res_forget(res);
    nvfp_orig_resrelease(res);
}

/* The buffer must be bound to GL_COPY_READ_BUFFER (its resource created by an
 * earlier draw). shared = CGLGetShareGroup(current context);
 * gfxFindGFXBufferForName gives the shared buffer entry, whose first pointer is
 * the plugin GLD buffer; its per-buffer kernel data (its third pointer-sized
 * field, which Mercury's gpusGetKernelBufferResource() reads: +0x10 in a 64-bit
 * process, +0x8 in a 32-bit one) holds the IOAccelResource, whose read-only
 * client-shared private word 2 is the GPU address. The resource is validated
 * against the table before its address is used. */
static int nvfp_buffer_va_for_host_name(unsigned int host_name, uint64_t *va, uint64_t *size)
{
    CGLContextObj ctx = CGLGetCurrentContext();
    void *shared, *gfxbuf, *gld, *pbd, *res;

    if (!ctx || !host_name)
        return 0;
    if (!(shared = CGLGetShareGroup(ctx)) || !(gfxbuf = p_gfxFindGFXBufferForName(shared, host_name)))
    {
        TRACE("buffer %u: no entry in the share group.\n", host_name);
        return 0;
    }
    gld = *(void **)gfxbuf;
    if (!NVFP_PTR_OK(gld))
    {
        TRACE("buffer %u: no driver object.\n", host_name);
        return 0;
    }
    pbd = ((void **)gld)[2];
    if (!NVFP_PTR_OK(pbd) || !NVFP_PTR_OK(res = *(void **)pbd))
    {
        TRACE("buffer %u: no GPU resource.\n", host_name);
        return 0;
    }
    if (!nvfp_res_lookup(res, va, size))
    {
        TRACE("buffer %u: resource %p is not a recorded one.\n", host_name, res);
        return 0;
    }
    return 1;
}

/* ------------------------------------------------------------------ */
/* Installation.                                                      */
/* ------------------------------------------------------------------ */

static int nvfp_enabled;
static pthread_once_t nvfp_once = PTHREAD_ONCE_INIT;

/* Rebinds an import of "symbol" in the driver and, if present, Mercury. */
static int nvfp_rebind_both(const struct nvfp_image *drv, const struct nvfp_image *merc,
        int have_merc, const char *symbol, void *replacement)
{
    int n = nvfp_rebind_import(drv->mh, drv->slide, symbol, replacement);

    if (have_merc)
        n += nvfp_rebind_import(merc->mh, merc->slide, symbol, replacement);
    return n;
}

/* Installs the fast path once per process: the private-framework helpers are
 * resolved, the assembler is located (nvfp_find_assembler()) and inline-hooked,
 * and the driver's and Mercury's IOAccelResource create/release imports are
 * rebound so every GPU resource's address is tracked. A failure leaves nothing
 * rebound and the fast path off. No work runs on the GPU here. */
/* The hooks stay in the driver for the rest of the process and call into this
 * library, so the library stays loaded with them. Wine unloads a builtin's Unix
 * library when the DLL is freed; a program that frees wined3d and loads it again
 * (as Chrome's GPU process does while it probes the graphics card) would
 * otherwise leave the driver calling unmapped code. */
static bool nvfp_pin_self(void)
{
    Dl_info info;

    if (!dladdr((void *)nvfp_pin_self, &info) || !info.dli_fname)
        return false;
    return dlopen(info.dli_fname, RTLD_NOW | RTLD_NODELETE) != NULL;
}

static void nvfp_install_once(void)
{
    struct nvfp_image drv, merc;
    void *create, *release, *asm_fn;
    int have_merc;

#if !defined(__x86_64__) && !defined(__i386__)
    /* The locators and the inline hook read and write x86 code. */
    TRACE("Not an x86 process; fast path off.\n");
    return;
#endif
    if (getenv("WINESKIN_NO_NV_FASTPATH"))
    {
        TRACE("Disabled by WINESKIN_NO_NV_FASTPATH.\n");
        return;
    }
    if (!(p_gfxFindGFXBufferForName = dlsym(RTLD_DEFAULT, "gfxFindGFXBufferForName"))
            || !(p_IOAccelResourceGetClientSharedPrivate = dlsym(RTLD_DEFAULT,
            "IOAccelResourceGetClientSharedPrivate"))
            || !(create = dlsym(RTLD_DEFAULT, "IOAccelResourceCreate"))
            || !(release = dlsym(RTLD_DEFAULT, "IOAccelResourceRelease"))
            || !(p_CFGetRetainCount = dlsym(RTLD_DEFAULT, "CFGetRetainCount")))
    {
        TRACE("The private GPU helpers are not available; fast path off.\n");
        return;
    }
    /* The non-Tesla GeForce GL bundle; a Tesla, AMD or Intel GPU has no such
     * image loaded and the fast path stays off. */
    if (!nvfp_find_image("GeForceGLDriver", &drv))
    {
        TRACE("No GeForceGLDriver image; fast path off.\n");
        return;
    }
    if (!(asm_fn = nvfp_find_assembler(&drv)))
    {
        TRACE("Assembler not located; fast path off.\n");
        return;
    }
    if (!nvfp_pin_self())
    {
        WARN("Could not keep the library loaded; fast path off.\n");
        return;
    }
    have_merc = nvfp_find_image("libGPUSupportMercury", &merc);
    nvfp_orig_rescreate = create;
    nvfp_orig_resrelease = release;
    if (!nvfp_rebind_both(&drv, &merc, have_merc, "_IOAccelResourceCreate", (void *)nvfp_hook_rescreate))
    {
        TRACE("IOAccelResourceCreate not imported; fast path off.\n");
        return;
    }
    nvfp_rebind_both(&drv, &merc, have_merc, "_IOAccelResourceRelease", (void *)nvfp_hook_resrelease);
    if (!nvfp_inline_hook(asm_fn, NVFP_PROLOGUE_LEN, (void *)nvfp_hook_assemble, (void **)&nvfp_orig_assemble))
    {
        /* Unwind the rebinding so the create/release imports call the driver's
         * own functions again, not hooks of a path that is not installed. */
        nvfp_rebind_both(&drv, &merc, have_merc, "_IOAccelResourceCreate", create);
        nvfp_rebind_both(&drv, &merc, have_merc, "_IOAccelResourceRelease", release);
        WARN("Could not hook the assembler; fast path off.\n");
        return;
    }
    nvfp_enabled = 1;
    TRACE("NVIDIA pixel-shader UAV fast path enabled.\n");
}

/* ------------------------------------------------------------------ */
/* Unix entry points (called from the PE side through WINE_UNIX_CALL). */
/* ------------------------------------------------------------------ */

NTSTATUS nv_fastpath_init(void *args)
{
    struct wined3d_nv_fastpath_init_params *params = args;

    pthread_once(&nvfp_once, nvfp_install_once);
    params->enabled = nvfp_enabled;
    return STATUS_SUCCESS;
}

NTSTATUS nv_fastpath_buffer_va(void *args)
{
    struct wined3d_nv_fastpath_va_params *params = args;
    GLint host_name = 0;
    uint64_t va = 0, size = 0;

    params->ok = 0;
    if (!nvfp_enabled)
        return STATUS_SUCCESS;
    /* The caller has bound the buffer to GL_COPY_READ_BUFFER; read the host
     * OpenGL's name for it, as the GPU-address chain is keyed by that name. */
    glGetIntegerv(GL_COPY_READ_BUFFER_BINDING, &host_name);
    if (host_name && nvfp_buffer_va_for_host_name((unsigned int)host_name, &va, &size))
    {
        params->va = va;
        params->size = size;
        params->ok = 1;
    }
    return STATUS_SUCCESS;
}

NTSTATUS nv_fastpath_register_program(void *args)
{
    struct wined3d_nv_fastpath_register_params *params = args;
    const char *body = (const char *)(uintptr_t)params->body;

    params->ok = nvfp_enabled && nvfp_program_register(params->id, body);
    return STATUS_SUCCESS;
}

NTSTATUS nv_fastpath_program_state(void *args)
{
    struct wined3d_nv_fastpath_state_params *params = args;

    params->state = nvfp_enabled ? nvfp_program_state(params->id, NULL) : 0;
    return STATUS_SUCCESS;
}

#endif /* __APPLE__ */
