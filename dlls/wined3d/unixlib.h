/*
 * Copyright 2024 Elizabeth Figura for CodeWeavers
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

#ifndef __WINE_WINED3D_UNIXLIB_H
#define __WINE_WINED3D_UNIXLIB_H

/* We cannot put these definitions in wined3d_private.h, because
 * wined3d_private.h uses vkd3d-shader definitions, and we cannot access
 * vkd3d_shader.h from the Unix side. */

#define COBJMACROS
#include <stdint.h>
#include "objbase.h"
#include "wine/wined3d.h"
#include "wine/unixlib.h"

#define VA_DECODER_SURFACE_COUNT 17

struct va_get_profiles_vk_params
{
    UINT64 physical_device; /* VkPhysicalDevice */
    UINT64 count; /* unsigned int * */
    UINT64 profiles; /* GUID * */
};

struct va_decoder_create_vk_params
{
    struct wined3d_decoder_desc desc;
    UINT64 physical_device; /* VkPhysicalDevice */
    UINT64 device; /* VkDevice */
    UINT64 decoder;
    unsigned int width;
    unsigned int height;
    struct
    {
        UINT64 image; /* VkImage */
    } surfaces[VA_DECODER_SURFACE_COUNT];
};

struct va_decoder_destroy_vk_params
{
    UINT64 device; /* VkDevice */
    UINT64 decoder;
};

struct va_decoder_decode_params
{
    UINT64 decoder;
    UINT64 bitstream, parameters, matrix, slice_control;
    UINT32 bitstream_size, slice_control_size;
    UINT32 output_idx;
};

/* WINESKIN: compute shaders on OpenCL with OpenGL sharing (cl.c, cl_compute.c).
 * Every call runs on the thread whose OpenGL context is current; the OpenCL
 * context shares the host OpenGL share group of that context. */
#define WINED3D_CL_MAX_ARG_DATA 32

#define WINED3D_CL_MAX_FORMATS 64

/* An OpenGL texture format, as glTexImage2D() takes it. */
struct wined3d_cl_format
{
    UINT32 internal, format, type;
    UINT32 depth; /* a depth or depth/stencil format */
};

struct wined3d_cl_init_params
{
    UINT32 max_work_group_size;
    UINT32 local_mem_size;
    UINT32 max_write_images;
    UINT32 caps; /* WINED3D_CL_CAP_* */
    /* In: the formats wined3d would share. Out: bit i of "shareable" is set
     * if OpenCL makes a 2D image of an OpenGL texture of formats[i]. */
    UINT32 format_count;
    struct wined3d_cl_format formats[WINED3D_CL_MAX_FORMATS];
    UINT64 shareable;
    /* Out: a hash of the device's name and version, its driver's version and the options kernels are built
     * with, which a record of kernel sources (cl_precompile.h) is bound to. */
    UINT64 device_key;
};

#define WINED3D_CL_CAP_DEPTH_IMAGES 0x1u
#define WINED3D_CL_CAP_MSAA_IMAGES  0x2u
#define WINED3D_CL_CAP_3D_WRITES    0x4u

struct wined3d_cl_build_params
{
    UINT64 group;  /* see struct wined3d_cl_register_params */
    UINT64 source; /* const char * */
    UINT32 group_size[3];
    UINT32 work_group_size; /* out: the kernel's maximum */
    UINT64 kernel; /* out */
    UINT32 ahead;  /* out: enum wined3d_cl_ahead, what unix_cl_prebuild did with the source */
    /* out, for the hitch log (hitch_log.c), in microseconds: the time unix_cl_prebuild's thread took over the source
     * (WINED3D_CL_AHEAD_BUILT, _WAITED and _FAILED); and, as this build began, the sources that thread had gone
     * through of those it has (0 of 0 without one) and how long it had been building another */
    UINT32 ahead_us;
    UINT32 thread_done, thread_count;
    UINT32 thread_busy_us;
    /* in: const unsigned char *, or 0, and its size: the binary of an earlier build of the source
     * (CL_PROGRAM_BINARIES, kept by the kernel record, cl_precompile.h), which the program is made of; the source is
     * built if that fails */
    UINT32 binary_size;
    UINT64 binary;
};

/* WINESKIN: unix_cl_prebuild builds kernel sources ahead of their first use, one after another on a thread of
 * its own, for the OpenCL device of the current OpenGL context's share group; unix_cl_build makes the program of
 * a source the thread built from the thread's binary of it. unix_cl_prebuild_stop ends it. */
enum wined3d_cl_ahead
{
    WINED3D_CL_AHEAD_NONE,      /* not among the sources being built ahead */
    WINED3D_CL_AHEAD_BUILT,     /* built ahead */
    WINED3D_CL_AHEAD_WAITED,    /* being built ahead when it was asked for: the build waited for it */
    WINED3D_CL_AHEAD_FAILED,    /* built ahead, and the build failed */
    WINED3D_CL_AHEAD_FIRST,     /* asked for before it was built ahead */
    WINED3D_CL_AHEAD_RECORDED,  /* made from wined3d_cl_build_params.binary */
};

/* WINESKIN: unix_cl_kernel_binary gives the binary of a kernel's program (CL_PROGRAM_BINARIES), for the kernel
 * record; none while its build goes on. */
struct wined3d_cl_kernel_binary_params
{
    UINT64 kernel;
    UINT64 buffer;  /* unsigned char *, or 0 to ask for the size */
    UINT32 size;    /* in: of the buffer; out: of the binary, 0 for none */
    UINT32 padding;
};

struct wined3d_cl_prebuild_params
{
    UINT64 group;   /* the device that starts it and ends it */
    UINT64 sources; /* const UINT64 *: the sources (const char *), in the order to build them; copied */
    UINT32 count;
    /* out, of unix_cl_prebuild_stop: the sources built ahead, those whose build failed, and those asked for
     * while being built or before */
    UINT32 built, failed, waited, first;
    UINT32 padding;
};

struct wined3d_cl_release_kernel_params
{
    UINT64 kernel;
};

enum wined3d_cl_arg_type
{
    WINED3D_CL_ARG_VALUE,       /* data[size] */
    WINED3D_CL_ARG_GL_BUFFER,   /* the whole buffer gl_name */
    WINED3D_CL_ARG_GL_TEXTURE,  /* level of texture gl_name, image target gl_target */
    WINED3D_CL_ARG_NULL_BUFFER, /* a small zeroed buffer */
    WINED3D_CL_ARG_NULL_IMAGE,  /* a zeroed 1x1 image of image_type and channel */
    WINED3D_CL_ARG_SAMPLER,     /* data: struct wined3d_cl_sampler_desc */
    /* size bytes of system memory at data's UINT64 pointer, copied for the
     * dispatch into a buffer OpenCL owns; the argument after it is a value
     * whose first UINT32 is a byte offset in that buffer, to which the copy's
     * position is added. */
    WINED3D_CL_ARG_HOST_DATA,
    /* WINESKIN: like WINED3D_CL_ARG_GL_TEXTURE, but the kernel gets a buffer of the image's texels.
     * OpenCL 1.2 has no image atomics, and no image a kernel reads its own writes from: a kernel's
     * atomics on a texture view are atomics on that buffer, and so are the loads and stores of a view
     * it loads from after storing to it (glsl_cl.h). data: struct wined3d_cl_texture_words. The
     * argument after it is the view's information, whose s6 gets the texels' format
     * (WINED3D_CL_FORMAT_*) and s7 the byte offset of the buffer's tile map (WINED3D_CL_TILE_*). The
     * image is copied into the buffer before the kernel runs unless the buffer holds its contents, and
     * back before a kernel uses the image itself, or when unix_cl_flush is asked to store words
     * (wined3d_cl_flush_params). Until then the texture counts as used by the batch
     * (wined3d_cl_batch_uses_resource()). */
    WINED3D_CL_ARG_GL_TEXTURE_WORDS,
};

/* WINESKIN: the texture's content serial before the dispatch (the buffer holds the image's contents when
 * that is what the last dispatch that had the buffer left) and after it, whether the kernel needs
 * 4-byte texels, for atomics, whether it only loads them, and the kernel that copies the buffer's
 * written tiles back to the image (WINED3D_CL_TILE_*; 0: none yet). */
struct wined3d_cl_texture_words
{
    UINT32 serial_before;
    UINT32 serial_after;
    UINT32 atomic;
    UINT32 read_only; /* the kernel only loads from the buffer: its words are no newer than the image after it */
    UINT64 store_kernel;
};

/* WINESKIN: a buffer of an image's texels (WINED3D_CL_ARG_GL_TEXTURE_WORDS) ends in a map of the image's tiles, a
 * byte each, at the byte offset its view information's s7 gives: kernels set a tile's byte when they write a texel
 * of it. A tile is 16x16x16 texels of a 3D image, 64x64 of a layer of a 2D image or array, and 4096 of a layer of a
 * 1D image or array (the shifts below, of x, y and z or the layer); the map is in the order of the texels. The store
 * kernel copies the tiles whose bytes are set back to the image, a work group of WINED3D_CL_TILE_GROUP_* threads a
 * tile, and clears their bytes: its arguments are the buffer, the image (write-only), and a uint8 of the image's
 * width, height (1 for 1D images), depth or layer count, 1, 0, 0, the texels' format and the map's offset. */
#define WINED3D_CL_TILE_SHIFT_3D 4
#define WINED3D_CL_TILE_SHIFT_2D 6
#define WINED3D_CL_TILE_SHIFT_1D 12
#define WINED3D_CL_TILE_GROUP_2D 16  /* 16x16 threads a tile of a 2D or 3D image */
#define WINED3D_CL_TILE_GROUP_1D 256 /* 256 threads a tile of a 1D image */

enum wined3d_cl_image_dim
{
    WINED3D_CL_IMAGE_NONE,
    WINED3D_CL_IMAGE_1D,
    WINED3D_CL_IMAGE_1D_ARRAY,
    WINED3D_CL_IMAGE_2D,
    WINED3D_CL_IMAGE_2D_ARRAY,
    WINED3D_CL_IMAGE_3D,
    WINED3D_CL_IMAGE_2D_MSAA,
    WINED3D_CL_IMAGE_2D_ARRAY_MSAA,
};

enum wined3d_cl_channel
{
    WINED3D_CL_CHANNEL_FLOAT,
    WINED3D_CL_CHANNEL_INT,
    WINED3D_CL_CHANNEL_UINT,
    WINED3D_CL_CHANNEL_DEPTH,
    /* WINESKIN: a float image of a format without alpha stored with it (wined3d_texture_gl_alpha_one()): kernels
     * read its alpha as 1. The Unix side treats it as WINED3D_CL_CHANNEL_FLOAT. */
    WINED3D_CL_CHANNEL_FLOAT_RGB,
};

/* The element format of a typed buffer view, or of the texels of a WINED3D_CL_ARG_GL_TEXTURE_WORDS
 * buffer, as kernels decode it: the component count less one, with these. */
#define WINED3D_CL_FORMAT_8      (0u << 2)
#define WINED3D_CL_FORMAT_16     (1u << 2)
#define WINED3D_CL_FORMAT_32     (2u << 2)
#define WINED3D_CL_FORMAT_PACKED (3u << 2) /* component count 1: 10-10-10-2, 2: 11-11-10 float */
#define WINED3D_CL_FORMAT_UNORM  (0u << 4)
#define WINED3D_CL_FORMAT_SNORM  (1u << 4)
#define WINED3D_CL_FORMAT_UINT   (2u << 4)
#define WINED3D_CL_FORMAT_SINT   (3u << 4)
#define WINED3D_CL_FORMAT_FLOAT  (4u << 4)
#define WINED3D_CL_FORMAT_BGRA   (1u << 7)

struct wined3d_cl_sampler_desc
{
    UINT32 address_mode; /* enum wined3d_texture_address */
    UINT32 linear;
};

struct wined3d_cl_arg
{
    UINT32 type;
    UINT32 gl_name;
    UINT32 gl_target;
    UINT32 level;
    UINT32 size;
    UINT32 image_type; /* enum wined3d_cl_image_dim */
    UINT32 channel;    /* enum wined3d_cl_channel */
    UINT32 status;     /* out: the OpenCL error for this argument, or WINED3D_CL_UNREGISTERED */
    BYTE data[WINED3D_CL_MAX_ARG_DATA];
};

/* The status of an OpenGL object argument unix_cl_register has not been told
 * of; the dispatch then fails with STATUS_OBJECT_NAME_NOT_FOUND. */
#define WINED3D_CL_UNREGISTERED 0x7fffffffu

struct wined3d_cl_dispatch_params
{
    UINT64 group;  /* whose OpenGL names the arguments are; see struct wined3d_cl_register_params */
    UINT64 kernel;
    UINT64 args; /* struct wined3d_cl_arg * */
    UINT32 arg_count;
    UINT32 group_count[3];
    UINT32 group_size[3];
    UINT32 sync;  /* finish before returning */
    /* Add the dispatch to the open batch: its kernel is enqueued at the next
     * unix_cl_flush, with the batch's other kernels. Until then OpenGL must
     * not touch the objects the batch uses. */
    UINT32 batch;
};

enum wined3d_cl_object_type
{
    WINED3D_CL_OBJECT_BUFFER,
    WINED3D_CL_OBJECT_TEXTURE,
};

struct wined3d_cl_forget_params
{
    UINT64 group; /* 0: the name in every group */
    UINT32 type; /* enum wined3d_cl_object_type */
    UINT32 name;
    /* WINESKIN: out: not 0 when OpenCL work that may use the object is still running. The object
     * must then live until unix_cl_collect returns this number. */
    UINT32 deferred;
};

/* WINESKIN: the objects of unix_cl_forget that may be deleted now. */
struct wined3d_cl_collect_params
{
    UINT32 wait; /* until every one may be */
    UINT32 count; /* out */
    UINT32 ids[64]; /* out */
};

/* The names wined3d has for OpenGL objects are opengl32's, which gives each
 * group of contexts that share objects (a wined3d device, "group") names of
 * its own and keeps every context in one share group of the host's OpenGL.
 * OpenCL takes the host's names. unix_cl_register is called with the object
 * bound (a buffer to GL_COPY_READ_BUFFER, a texture to the active unit) and
 * asks the host's OpenGL for the name bound there. */
struct wined3d_cl_register_params
{
    UINT64 group;
    UINT32 type;   /* enum wined3d_cl_object_type */
    UINT32 name;
    UINT32 target; /* textures: the image target */
    UINT32 level;
};

struct wined3d_cl_release_context_params
{
    UINT64 group;
};

/* WINESKIN: unix_cl_flush and unix_cl_finish: the group (wined3d device) whose batch is enqueued, and for
 * unix_cl_flush whether the words that dispatches left newer than their images go back to them too
 * (WINED3D_CL_ARG_GL_TEXTURE_WORDS). */
struct wined3d_cl_flush_params
{
    UINT64 group;
    UINT32 store_words;
};

/* WINESKIN: the NVIDIA pixel-shader unordered-access-view fast path
 * (nv_fastpath.c). unix_nv_fastpath_init installs the assembler hook once and
 * reports whether it works; unix_nv_fastpath_buffer_va returns the GPU address
 * and size of the OpenGL buffer bound to GL_COPY_READ_BUFFER. */
struct wined3d_nv_fastpath_init_params
{
    UINT32 enabled; /* out */
};

struct wined3d_nv_fastpath_va_params
{
    UINT64 va;   /* out */
    UINT64 size; /* out */
    UINT32 ok;   /* out */
};

/* WINESKIN: registers a translated NV_gpu_program5 body (nvfp_shader.c) that
 * the assembler hook substitutes for the driver's program of the same id, or
 * with body 0 removes it; ok is 0 when a body could not be registered. The
 * 64-bit field is first so the layout matches between a 32-bit PE side and the
 * unix side. */
struct wined3d_nv_fastpath_register_params
{
    UINT64 body;  /* in: pointer to the NUL-terminated body text */
    UINT32 id;    /* in */
    UINT32 ok;    /* out */
};

/* WINESKIN: whether the assembler hook used the body registered for id the
 * last time the driver assembled that program: 1 it did, -1 it did not (the
 * driver's own program runs), 0 not assembled yet. */
struct wined3d_nv_fastpath_state_params
{
    UINT32 id;    /* in */
    INT32 state;  /* out */
};

enum unix_funcs
{
    unix_va_get_profiles_vk,
    unix_va_decoder_create_vk,
    unix_va_decoder_destroy_vk,
    unix_va_decoder_decode,
    unix_cl_init, /* WINESKIN */
    unix_cl_build, /* WINESKIN */
    unix_cl_release_kernel, /* WINESKIN */
    unix_cl_dispatch, /* WINESKIN */
    unix_cl_forget, /* WINESKIN */
    unix_cl_finish, /* WINESKIN */
    unix_cl_release_context, /* WINESKIN */
    unix_cl_register, /* WINESKIN */
    unix_cl_flush, /* WINESKIN */
    unix_cl_collect, /* WINESKIN */
    unix_nv_fastpath_init, /* WINESKIN */
    unix_nv_fastpath_buffer_va, /* WINESKIN */
    unix_nv_fastpath_register_program, /* WINESKIN */
    unix_nv_fastpath_program_state, /* WINESKIN */
    unix_cl_prebuild, /* WINESKIN */
    unix_cl_prebuild_stop, /* WINESKIN */
    unix_cl_kernel_binary, /* WINESKIN */
};

#endif
