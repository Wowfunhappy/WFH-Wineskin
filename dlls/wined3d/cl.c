/*
 * WINESKIN: compute shaders on OpenCL 1.2 with OpenGL sharing (macOS).
 *
 * The PE side (cl_compute.c) translates a compute shader to an OpenCL C kernel
 * and describes each dispatch's arguments; this file builds the kernels and
 * runs them. The OpenCL context shares the current OpenGL context's share
 * group, so kernels read and write wined3d's buffers and textures in place:
 * an OpenCL memory object is made for each OpenGL object (and texture level)
 * the first time a kernel uses it, and lives until the PE side reports the
 * OpenGL object deleted (unix_cl_forget).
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

#ifdef __APPLE__

#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <sys/time.h>
#include <time.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <mach/mach_time.h>
#include <OpenCL/opencl.h>
#include <OpenGL/OpenGL.h>
#include <OpenGL/CGLDevice.h>
#include <OpenGL/gl.h>

#include "ntstatus.h"
#define WIN32_NO_STATUS
#include "unixlib.h"
#include "wine/debug.h"

WINE_DEFAULT_DEBUG_CHANNEL(d3d_cl);

/* The OpenCL memory object of an OpenGL buffer or texture level. "name" is
 * the name its group (a wined3d device) has for it, "host_name" the host
 * OpenGL's; see struct wined3d_cl_register_params. */
struct cl_mem_entry
{
    struct cl_mem_entry *next;
    UINT64 group;
    UINT32 type, name, target, level, host_name;
    cl_mem mem;
    /* WINESKIN: the buffer of the image's texels (WINED3D_CL_ARG_GL_TEXTURE_WORDS), the region of the
     * image they are, their format (WINED3D_CL_FORMAT_*) and size, and the texture's content serial
     * the buffer is current at while words_current is set. The buffer's tile map (WINED3D_CL_TILE_*):
     * the store kernel's information argument (s7 the map's offset), the tiles in each dimension and
     * the work group a tile, and the store kernel (struct cl_kernel; 0 while none was given). */
    cl_mem words;
    size_t words_region[3], words_element;
    UINT32 words_format, words_serial;
    BOOL words_current;
    UINT32 tile_info[8];
    size_t tiles[3], tile_group[3];
    UINT64 store_kernel;
};

static void release_mem_entry(struct cl_mem_entry *entry)
{
    if (entry->words)
        clReleaseMemObject(entry->words);
    clReleaseMemObject(entry->mem);
    free(entry);
}

#define CL_MEM_HASH_SIZE 1024

#define CL_HOST_RING_SIZE (8u << 20)
#define CL_HOST_RING_SEGMENTS 8
#define CL_HOST_SEGMENT_SIZE (CL_HOST_RING_SIZE / CL_HOST_RING_SEGMENTS)
#define CL_HOST_ALIGN 256

#define CL_BATCH_MAX_DISPATCHES 1024
#define CL_BATCH_MAX_ARGS 32768
#define CL_BATCH_MAX_OBJECTS 1024

/* An argument's value as clSetKernelArg() takes it: the bytes of a value, or
 * a memory object or sampler. */
struct cl_batch_arg
{
    size_t size;
    BYTE data[WINED3D_CL_MAX_ARG_DATA];
};

struct cl_batch_dispatch
{
    struct cl_kernel *kernel;
    unsigned int arg_start, arg_count;
    size_t global[3], local[3];
    unsigned int copy_start, copy_count; /* WINESKIN: its images as words (struct cl_words_copy) */
};

/* WINESKIN: an image a dispatch reaches as words (WINED3D_CL_ARG_GL_TEXTURE_WORDS): copied into the
 * buffer before the kernel when "load" says the buffer isn't current. After the kernel the words are
 * newer than the image (cl_batch_state.dirty_words) until they go back to it: before a kernel uses the
 * image itself (batch_flush()), or when the group asks for it (unix_cl_flush with store_words). */
struct cl_words_copy
{
    struct cl_mem_entry *entry;
    cl_mem image, words;
    size_t region[3];
    BOOL load, write;
};

#define CL_BATCH_MAX_COPIES 256

struct cl_sampler_entry
{
    struct cl_sampler_entry *next;
    struct wined3d_cl_sampler_desc desc;
    cl_sampler sampler;
};

struct cl_null_image
{
    struct cl_null_image *next;
    UINT32 image_type, channel;
    cl_mem mem;
};

struct cl_device_context
{
    struct cl_device_context *next;
    CGLShareGroupObj share_group;
    cl_context context;
    cl_device_id device;
    cl_command_queue queue;
    cl_mem null_buffer;
    struct cl_mem_entry *mems[CL_MEM_HASH_SIZE];
    struct cl_sampler_entry *samplers;
    struct cl_null_image *null_images;
    BOOL pending;
    /* cl_khr_gl_event makes clEnqueueAcquireGLObjects() and
     * clEnqueueReleaseGLObjects() synchronise with the OpenGL context bound
     * on the calling thread: the acquire waits for that context's commands,
     * and its later commands see the kernel's results. That is the
     * extension's guarantee, and what dispatches rest on. An explicit event
     * from an OpenGL fence (clCreateEventFromGLsyncKHR) before the acquire
     * orders the same thing and costs a sixth of Bit.Trip Rerunner's frame
     * rate. Without the extension each dispatch finishes OpenGL first and
     * OpenCL afterwards. */
    BOOL implicit_sync;
    /* WINESKIN: each group's open batch; see struct cl_batch_state */
    struct cl_batch_state *batches;
    LONG refcount; /* the list's, and each kernel's */
    BOOL released; /* out of the list: no group uses it */
    /* The groups that have registered objects or built kernels. */
    UINT64 *groups;
    unsigned int group_count;
};

struct cl_kernel
{
    struct cl_device_context *ctx;
    cl_program program; /* NULL while its build in build_context() goes on in the background */
    cl_kernel kernel; /* NULL until a build in the background has finished */
    struct cl_build_job *job; /* that build */
    unsigned int group_threads;
    unsigned int number; /* in the order of creation */
};

/* WINESKIN: a group's open batch (wined3d_cl_dispatch_params.batch). A group is a wined3d device;
 * the devices of a process share one OpenGL share group, and so one OpenCL context and queue, and
 * each has its own batch: the acquire that starts a batch's kernels and the release that ends them
 * synchronise with the OpenGL context of the thread that enqueues the batch (implicit_sync), which
 * must be the device's own: kernels enqueued from another device's thread could run before that
 * device's own OpenGL commands, and its OpenGL could read their results too early.
 *
 * The copies of WINED3D_CL_ARG_HOST_DATA: system memory is copied to host_staging and written
 * from there to the same place in host_ring, which kernels read. Each of the ring's segments,
 * when the copies move on to the next, gets a marker; copies come back to a segment only once its
 * marker has completed, that is, once the writes from it and the kernels that read it have run.
 * Each batch has a ring of its own: a batch holds its copies in host_staging until it is
 * enqueued, and another group's batch must not move the ring on past them.
 *
 * The batch: dispatches whose kernels are enqueued together by batch_flush(), the values of their
 * arguments, the OpenGL objects they use, and the range of host_staging their copies take. One
 * acquire and one release of the OpenGL objects serve them all; each acquire or release, like each
 * glFlush(), makes the driver walk the objects in flight, which with a frame of Bit.Trip Rerunner's
 * costs about 0.15 ms. */
struct cl_batch_state
{
    struct cl_batch_state *next;
    UINT64 group;
    cl_mem host_ring;
    BYTE *host_staging;
    size_t host_pos;
    unsigned int host_segment;
    cl_event host_markers[CL_HOST_RING_SEGMENTS];
    struct cl_batch_dispatch *batch;
    unsigned int batch_count;
    struct cl_batch_arg *batch_args;
    unsigned int batch_arg_count;
    cl_mem batch_objects[CL_BATCH_MAX_OBJECTS];
    unsigned int batch_object_count;
    struct cl_words_copy batch_copies[CL_BATCH_MAX_COPIES];
    unsigned int batch_copy_count;
    /* WINESKIN: the entries whose words are newer than their images, across batches; see struct cl_words_copy.
     * Nex Machina's indirect dispatches end batches several times a frame, and storing a 512x512x512 image's
     * words at each end took 17.6 ms of the GPU. */
    struct cl_mem_entry *dirty_words[CL_BATCH_MAX_COPIES];
    unsigned int dirty_count;
    size_t batch_host_start, batch_host_end;
};

static void batch_flush(struct cl_device_context *ctx, struct cl_batch_state *b);

/* WINESKIN: the batch of "group"; NULL if it has none and "create" is FALSE. Called with cl_mutex held. */
static struct cl_batch_state *get_batch_state(struct cl_device_context *ctx, UINT64 group, BOOL create)
{
    struct cl_batch_state *b;

    for (b = ctx->batches; b; b = b->next)
    {
        if (b->group == group)
            return b;
    }
    if (!create || !(b = calloc(1, sizeof(*b))))
        return NULL;
    b->group = group;
    b->next = ctx->batches;
    ctx->batches = b;
    return b;
}

static void free_batch_state(struct cl_batch_state *b)
{
    unsigned int i;

    for (i = 0; i < CL_HOST_RING_SEGMENTS; ++i)
    {
        if (b->host_markers[i])
            clReleaseEvent(b->host_markers[i]);
    }
    if (b->host_ring)
        clReleaseMemObject(b->host_ring);
    free(b->host_staging);
    free(b->batch);
    free(b->batch_args);
    free(b);
}

/* WINESKIN: enqueues every batch that uses memory object "mem" (any, for NULL) or kernel "kernel"
 * (any, for NULL). Called with cl_mutex held. */
static void batch_flush_users(struct cl_device_context *ctx, cl_mem mem, const struct cl_kernel *kernel)
{
    struct cl_batch_state *b;
    unsigned int i;

    for (b = ctx->batches; b; b = b->next)
    {
        BOOL uses = !mem && !kernel;

        for (i = 0; mem && !uses && i < b->batch_object_count; ++i)
            uses = b->batch_objects[i] == mem;
        for (i = 0; kernel && !uses && i < b->batch_count; ++i)
            uses = b->batch[i].kernel == kernel;
        if (uses)
            batch_flush(ctx, b);
    }
}

/* WINESKIN_CL_STATS=1 (cl_stats): what dispatches cost, printed every 1000 dispatches
 * (cl_stats_dispatch_done()); with them the waits for OpenCL work (host_reserve(),
 * cl_finish_bounded()) and the bytes of WINED3D_CL_ARG_HOST_DATA copies each batch writes. */
static int cl_stats = -1;
/* WINESKIN_CL_STATS=2 also times the batches' commands on the GPU (cl_prof_add()), and each kernel, numbered as
 * WINESKIN_CL_DUMP's files are, whose source's first line it prints when it is built. */
static int cl_prof = -1;
enum cl_prof_type {CL_PROF_WRITE, CL_PROF_ACQUIRE, CL_PROF_KERNEL, CL_PROF_COPY, CL_PROF_LOAD, CL_PROF_RELEASE, CL_PROF_COUNT};
#define CL_PROF_MAX 8192
static struct {cl_event event; enum cl_prof_type type; unsigned int kernel; size_t global[3];} cl_prof_events[CL_PROF_MAX];
#define CL_PROF_KERNELS 1024
static struct {cl_ulong ns; unsigned int count; size_t global[3];} cl_prof_kernels[CL_PROF_KERNELS];
static unsigned int cl_kernel_count;
static unsigned int cl_prof_count;
static uint64_t cl_stat_wait_time, cl_stat_reserve_time, cl_stat_host_bytes;
static unsigned int cl_stat_waits, cl_stat_reserves;

/* Waits for everything enqueued on the context's queue, as clFinish() does,
 * but looks every so often instead of blocking: after WINESKIN_CL_WAIT_MS
 * (2000 by default) it logs what it waits for, and keeps waiting where
 * "must_finish" (memory objects about to go), or gives up otherwise, so that
 * a GPU that stopped shows in the log instead of as a hung game. */
static void cl_finish_bounded(struct cl_device_context *ctx, const char *why, BOOL must_finish)
{
    static long timeout_ms = -1;
    struct timespec pause = {0, 20000};
    cl_int status = CL_QUEUED, err;
    struct timeval start, now;
    cl_event marker;
    uint64_t stat_start = cl_stats > 0 ? mach_absolute_time() : 0;
    long waited;
    int spins = 0;

    if (timeout_ms < 0)
    {
        const char *env = getenv("WINESKIN_CL_WAIT_MS");
        timeout_ms = env ? atol(env) : 2000;
    }
    if ((err = clEnqueueMarkerWithWaitList(ctx->queue, 0, NULL, &marker)))
    {
        clFinish(ctx->queue);
        return;
    }
    clFlush(ctx->queue);
    gettimeofday(&start, NULL);
    for (;;)
    {
        if ((err = clGetEventInfo(marker, CL_EVENT_COMMAND_EXECUTION_STATUS, sizeof(status), &status, NULL))
                || status <= CL_COMPLETE)
            break;
        if (++spins < 64)
            continue;
        nanosleep(&pause, NULL);
        gettimeofday(&now, NULL);
        waited = (now.tv_sec - start.tv_sec) * 1000 + (now.tv_usec - start.tv_usec) / 1000;
        if (timeout_ms && waited >= timeout_ms)
        {
            ERR("OpenCL work has not finished after %ld ms (%s); %s.\n", waited, why,
                    must_finish ? "still waiting" : "going on without it");
            if (must_finish)
                clWaitForEvents(1, &marker);
            break;
        }
    }
    if (status < 0)
        ERR("OpenCL work failed with status %d (%s).\n", status, why);
    clReleaseEvent(marker);
    if (stat_start)
    {
        ++cl_stat_waits;
        cl_stat_wait_time += mach_absolute_time() - stat_start;
    }
}

static pthread_mutex_t cl_mutex = PTHREAD_MUTEX_INITIALIZER;
static struct cl_device_context *cl_contexts;
/* WINESKIN: set when the process is being terminated (cl_terminate_drain); batches are dropped */
static int cl_draining;

/* Whether the OpenCL device CGL names for the OpenGL context can run
 * wined3d's kernels: a GPU (a Mac whose GPU has no OpenCL, such as one with
 * Intel HD Graphics 3000, can name the CPU, which copies every shared
 * object through system memory), with images, OpenCL C 1.2, and OpenGL
 * sharing. WINESKIN_CL_ANY_DEVICE=1 accepts a device of any type. */
static BOOL device_usable(cl_device_id device, const char *name)
{
    char version[128], extensions[4096];
    cl_device_type type = 0;
    cl_bool images = CL_FALSE;
    const char *why = NULL;
    int major = 0, minor = 0;

    version[0] = extensions[0] = 0;
    clGetDeviceInfo(device, CL_DEVICE_TYPE, sizeof(type), &type, NULL);
    clGetDeviceInfo(device, CL_DEVICE_IMAGE_SUPPORT, sizeof(images), &images, NULL);
    clGetDeviceInfo(device, CL_DEVICE_OPENCL_C_VERSION, sizeof(version), version, NULL);
    version[sizeof(version) - 1] = 0;
    if (clGetDeviceInfo(device, CL_DEVICE_EXTENSIONS, sizeof(extensions), extensions, NULL))
        extensions[0] = 0;
    extensions[sizeof(extensions) - 1] = 0;
    sscanf(version, "OpenCL C %d.%d", &major, &minor);

    if (!(type & CL_DEVICE_TYPE_GPU) && !getenv("WINESKIN_CL_ANY_DEVICE"))
        why = "it is not a GPU";
    else if (!images)
        why = "it has no images";
    else if (major < 1 || (major == 1 && minor < 2))
        why = "its OpenCL C is older than 1.2";
    else if (!strstr(extensions, "cl_APPLE_gl_sharing") && !strstr(extensions, "cl_khr_gl_sharing"))
        why = "it has no OpenGL sharing";
    if (why)
    {
        ERR("The OpenCL device for the OpenGL context, %s (%s), can't run compute shaders: %s.\n",
                debugstr_a(name), debugstr_a(version), why);
        return FALSE;
    }
    return TRUE;
}

/* The OpenCL context for the current OpenGL context's host share group. */
static void cl_terminate_drain(void);  /* WINESKIN */

static struct cl_device_context *get_device_context(void)
{
    struct cl_device_context *ctx;
    cl_context_properties props[3];
    CGLShareGroupObj share_group;
    CGLContextObj gl_context;
    cl_device_id device;
    char name[256];
    cl_int err;
    size_t size;

    if (!(gl_context = CGLGetCurrentContext()))
    {
        ERR("No current OpenGL context.\n");
        return NULL;
    }
    share_group = CGLGetShareGroup(gl_context);

    for (ctx = cl_contexts; ctx; ctx = ctx->next)
    {
        if (ctx->share_group == share_group)
            return ctx;
    }

    props[0] = CL_CONTEXT_PROPERTY_USE_CGL_SHAREGROUP_APPLE;
    props[1] = (cl_context_properties)share_group;
    props[2] = 0;
    if (!(ctx = calloc(1, sizeof(*ctx))))
        return NULL;
    if (!(ctx->context = clCreateContext(props, 0, NULL, NULL, NULL, &err)))
    {
        ERR("Failed to create an OpenCL context, error %d.\n", err);
        free(ctx);
        return NULL;
    }

    /* The device that drives the current virtual screen, which for an
     * accelerated renderer is its GPU. */
    if ((err = clGetGLContextInfoAPPLE(ctx->context, gl_context,
            CL_CGL_DEVICE_FOR_CURRENT_VIRTUAL_SCREEN_APPLE, sizeof(device), &device, &size)) || !size)
    {
        ERR("Failed to find the OpenCL device for the OpenGL context, error %d.\n", err);
        clReleaseContext(ctx->context);
        free(ctx);
        return NULL;
    }
    ctx->device = device;
    clGetDeviceInfo(device, CL_DEVICE_NAME, sizeof(name), name, NULL);
    name[sizeof(name) - 1] = 0;
    TRACE("Using OpenCL device %s.\n", debugstr_a(name));

    if (!device_usable(device, name))
    {
        clReleaseContext(ctx->context);
        free(ctx);
        return NULL;
    }

    if (cl_prof < 0)
    {
        const char *env = getenv("WINESKIN_CL_STATS");

        cl_prof = env && atoi(env) >= 2;
    }
    if (!(ctx->queue = clCreateCommandQueue(ctx->context, device,
            cl_prof ? CL_QUEUE_PROFILING_ENABLE : 0, &err)))
    {
        ERR("Failed to create an OpenCL command queue, error %d.\n", err);
        clReleaseContext(ctx->context);
        free(ctx);
        return NULL;
    }

    {
        static const UINT32 zero[64];

        ctx->null_buffer = clCreateBuffer(ctx->context, CL_MEM_READ_WRITE | CL_MEM_COPY_HOST_PTR,
                sizeof(zero), (void *)zero, &err);
    }

    {
        char extensions[4096];

        if (clGetDeviceInfo(device, CL_DEVICE_EXTENSIONS, sizeof(extensions), extensions, NULL))
            extensions[0] = 0;
        extensions[sizeof(extensions) - 1] = 0;
        ctx->implicit_sync = !!strstr(extensions, "cl_khr_gl_event");
        if (!ctx->implicit_sync)
            WARN("No cl_khr_gl_event; dispatches wait for OpenGL and OpenCL.\n");
    }

    ctx->share_group = share_group;
    ctx->refcount = 1;
    ctx->next = cl_contexts;
    cl_contexts = ctx;
    {
        /* WINESKIN: GPU work to finish before a termination (cl_terminate_drain) */
        static BOOL drain_added;

        if (!drain_added)
        {
            drain_added = TRUE;
            ntdll_add_terminate_drain(cl_terminate_drain);
        }
    }
    return ctx;
}

/* Called with cl_mutex held. */
static void cl_context_add_group(struct cl_device_context *ctx, UINT64 group)
{
    unsigned int i;
    UINT64 *groups;

    for (i = 0; i < ctx->group_count; ++i)
    {
        if (ctx->groups[i] == group)
            return;
    }
    if (!(groups = realloc(ctx->groups, (ctx->group_count + 1) * sizeof(*groups))))
        return;
    ctx->groups = groups;
    ctx->groups[ctx->group_count++] = group;
}

/* Called with cl_mutex held. */
static void cl_context_release(struct cl_device_context *ctx)
{
    struct cl_sampler_entry *sampler;
    struct cl_null_image *image;
    struct cl_batch_state *batch;

    if (--ctx->refcount)
        return;

    while ((sampler = ctx->samplers))
    {
        ctx->samplers = sampler->next;
        clReleaseSampler(sampler->sampler);
        free(sampler);
    }
    while ((image = ctx->null_images))
    {
        ctx->null_images = image->next;
        clReleaseMemObject(image->mem);
        free(image);
    }
    if (ctx->null_buffer)
        clReleaseMemObject(ctx->null_buffer);
    while ((batch = ctx->batches)) /* WINESKIN */
    {
        ctx->batches = batch->next;
        free_batch_state(batch);
    }
    free(ctx->groups);
    clReleaseCommandQueue(ctx->queue);
    clReleaseContext(ctx->context);
    free(ctx);
}

/* WINESKIN: run when another process terminates this one (ntdll_add_terminate_drain()), on a thread of
 * its own: batches stop reaching OpenCL (cl_draining), the work in flight is waited for, and every memory
 * object, queue and context is released, so the process doesn't die with GPU work of its own outstanding.
 * The waits take no lock: the thread that holds cl_mutex may itself be waiting for that work. The objects
 * are released only if cl_mutex comes free within 400 ms, and it then stays held: no thread reaches
 * OpenCL afterwards. */
static void cl_terminate_drain(void)
{
    struct timespec pause = {0, 1000000};
    struct cl_device_context *ctx;
    struct cl_mem_entry *entry;
    unsigned int i, tries;

    __atomic_store_n(&cl_draining, 1, __ATOMIC_SEQ_CST);
    for (ctx = __atomic_load_n(&cl_contexts, __ATOMIC_ACQUIRE); ctx; ctx = ctx->next)
        clFinish(ctx->queue);

    for (tries = 0; pthread_mutex_trylock(&cl_mutex); ++tries)
    {
        if (tries == 400)
            return;
        nanosleep(&pause, NULL);
    }
    while ((ctx = cl_contexts))
    {
        cl_contexts = ctx->next;
        clFinish(ctx->queue);
        for (i = 0; i < CL_MEM_HASH_SIZE; ++i)
        {
            while ((entry = ctx->mems[i]))
            {
                ctx->mems[i] = entry->next;
                release_mem_entry(entry);
            }
        }
        ctx->released = TRUE;
        ctx->refcount = 1;
        cl_context_release(ctx);
    }
}

/* OpenGL 3.0 framebuffer functions, which 10.9's OpenGL/gl.h declares only as EXT ones. */
extern void glGenFramebuffers(GLsizei n, GLuint *framebuffers);
extern void glDeleteFramebuffers(GLsizei n, const GLuint *framebuffers);
extern void glBindFramebuffer(GLenum target, GLuint framebuffer);
extern void glFramebufferTexture2D(GLenum target, GLenum attachment, GLenum textarget, GLuint texture, GLint level);
#define WINED3D_GL_DRAW_FRAMEBUFFER 0x8ca9
#define WINED3D_GL_DRAW_FRAMEBUFFER_BINDING 0x8ca6
#define WINED3D_GL_DEPTH_ATTACHMENT 0x8d00
#define WINED3D_GL_DEPTH_STENCIL_ATTACHMENT 0x821a
#define WINED3D_GL_RASTERIZER_DISCARD 0x8c89

/* Whether a kernel reads the depth OpenGL rendered into a texture, through
 * an image2d_t with normalised coordinates, as wined3d's kernels read it
 * (shader_cl_image_type() and shader_cl_ld() in glsl_cl.h). The quadrants
 * of the texture, DEPTH_CHECK_SIZE texels wide and high, are cleared to four
 * depths, and each is read at a texel centre.
 * A depth texture shares as an image of CL_DEPTH channel order, which OpenCL
 * C reads as an image2d_depth_t (cl_khr_depth_images); NVIDIA's OpenCL on
 * 10.9 reads it as an image2d_t, and its image2d_depth_t reads the wrong
 * texel (~/WineskinTests/d3d11tools/probe/cldepth.c). The image is made
 * after the depth is rendered, as a dispatch makes it (cl_register()):
 * Intel's OpenCL for HD Graphics 5000 reads 0 from such an image of a 64x64
 * texture, and the depth from one of a 4x4 texture
 * (~/WineskinTests/probe-air). */
#define DEPTH_CHECK_SIZE 64
static BOOL test_depth_read(struct cl_device_context *ctx, GLuint texture, BOOL stencil)
{
    static const char source[] =
        "__constant sampler_t s = CLK_NORMALIZED_COORDS_TRUE | CLK_ADDRESS_CLAMP_TO_EDGE | CLK_FILTER_NEAREST;\n"
        "__kernel void k(read_only image2d_t img, __global float *o)\n"
        "{\n"
        "    int i = get_global_id(0);\n"
        "    o[i] = read_imagef(img, s, (float2)(i & 1 ? 0.875f : 0.125f, i & 2 ? 0.875f : 0.125f)).x;\n"
        "}\n";
    static const float depths[4] = {0.125f, 0.375f, 0.625f, 0.875f};
    GLint old_fbo = 0, old_box[4], old_mask = 0;
    GLboolean old_scissor, old_discard;
    const char *src = source;
    GLfloat old_clear = 0.0f;
    float result[4] = {-1.0f, -1.0f, -1.0f, -1.0f};
    size_t four = 4;
    BOOL ok = FALSE;
    cl_program program;
    cl_kernel kernel;
    cl_mem mem, out;
    GLuint fbo;
    cl_int err;
    int i;

    glGetIntegerv(WINED3D_GL_DRAW_FRAMEBUFFER_BINDING, &old_fbo);
    glGetIntegerv(GL_SCISSOR_BOX, old_box);
    glGetIntegerv(GL_DEPTH_WRITEMASK, &old_mask);
    glGetFloatv(GL_DEPTH_CLEAR_VALUE, &old_clear);
    old_scissor = glIsEnabled(GL_SCISSOR_TEST);
    old_discard = glIsEnabled(WINED3D_GL_RASTERIZER_DISCARD);

    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(WINED3D_GL_DRAW_FRAMEBUFFER, fbo);
    glFramebufferTexture2D(WINED3D_GL_DRAW_FRAMEBUFFER,
            stencil ? WINED3D_GL_DEPTH_STENCIL_ATTACHMENT : WINED3D_GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, texture, 0);
    glDepthMask(GL_TRUE);
    glDisable(WINED3D_GL_RASTERIZER_DISCARD);
    glEnable(GL_SCISSOR_TEST);
    for (i = 0; i < 4; ++i)
    {
        glScissor(i & 1 ? DEPTH_CHECK_SIZE / 2 : 0, i & 2 ? DEPTH_CHECK_SIZE / 2 : 0,
                DEPTH_CHECK_SIZE / 2, DEPTH_CHECK_SIZE / 2);
        glClearDepth(depths[i]);
        glClear(GL_DEPTH_BUFFER_BIT);
    }
    glFinish();

    glBindFramebuffer(WINED3D_GL_DRAW_FRAMEBUFFER, old_fbo);
    glDeleteFramebuffers(1, &fbo);
    glScissor(old_box[0], old_box[1], old_box[2], old_box[3]);
    if (!old_scissor)
        glDisable(GL_SCISSOR_TEST);
    if (old_discard)
        glEnable(WINED3D_GL_RASTERIZER_DISCARD);
    glDepthMask(old_mask ? GL_TRUE : GL_FALSE);
    glClearDepth(old_clear);

    if (!(mem = clCreateFromGLTexture(ctx->context, CL_MEM_READ_WRITE, GL_TEXTURE_2D, 0, texture, &err)))
        return FALSE;
    if (!(program = clCreateProgramWithSource(ctx->context, 1, &src, NULL, &err)))
    {
        clReleaseMemObject(mem);
        return FALSE;
    }
    if (!clBuildProgram(program, 1, &ctx->device, NULL, NULL, NULL)
            && (kernel = clCreateKernel(program, "k", &err)))
    {
        if ((out = clCreateBuffer(ctx->context, CL_MEM_READ_WRITE, sizeof(result), NULL, &err)))
        {
            clSetKernelArg(kernel, 0, sizeof(mem), &mem);
            clSetKernelArg(kernel, 1, sizeof(out), &out);
            if (!clEnqueueAcquireGLObjects(ctx->queue, 1, &mem, 0, NULL, NULL))
            {
                clEnqueueNDRangeKernel(ctx->queue, kernel, 1, NULL, &four, NULL, 0, NULL, NULL);
                clEnqueueReleaseGLObjects(ctx->queue, 1, &mem, 0, NULL, NULL);
                if (!clEnqueueReadBuffer(ctx->queue, out, CL_TRUE, 0, sizeof(result), result, 0, NULL, NULL))
                {
                    ok = TRUE;
                    for (i = 0; i < 4; ++i)
                    {
                        if (fabsf(result[i] - depths[i]) > 1.0e-3f)
                            ok = FALSE;
                    }
                }
            }
            clFinish(ctx->queue);
            clReleaseMemObject(out);
        }
        clReleaseKernel(kernel);
    }
    clReleaseProgram(program);
    clReleaseMemObject(mem);
    TRACE("Depth read through OpenCL: %.4f %.4f %.4f %.4f (expected 0.125 0.375 0.625 0.875).\n",
            result[0], result[1], result[2], result[3]);
    return ok;
}

/* Which of the formats OpenCL makes images of: each is tried on a 4x4 OpenGL
 * texture (DEPTH_CHECK_SIZE wide and high for a depth format), made and deleted on the host with the current context's bindings
 * and the state its tests change restored. Drivers differ: the OpenCL
 * specification lists RGBA, BGRA and, with OpenCL 1.2, R and RG formats, and
 * each driver adds some of its own. A depth format counts only if a kernel
 * reads what OpenGL rendered (test_depth_read()); a depth texture of another
 * reaches kernels through an R32F shadow. WINESKIN_CL_NO_DEPTH=1 shares no
 * depth format. */
/* The OpenGL state the checks may touch, compared before and after: the
 * command stream's context must come out as it went in. */
static const GLenum check_state[] =
{
    0x85b5 /* GL_VERTEX_ARRAY_BINDING */, 0x8b8d /* GL_CURRENT_PROGRAM */,
    0x8ca6 /* GL_DRAW_FRAMEBUFFER_BINDING */, 0x8caa /* GL_READ_FRAMEBUFFER_BINDING */,
    0x84e0 /* GL_ACTIVE_TEXTURE */, 0x8069 /* GL_TEXTURE_BINDING_2D */, 0x8919 /* GL_SAMPLER_BINDING */,
    0x8894 /* GL_ARRAY_BUFFER_BINDING */, 0x88ef /* GL_PIXEL_UNPACK_BUFFER_BINDING */,
    0x88ed /* GL_PIXEL_PACK_BUFFER_BINDING */, 0x8ca7 /* GL_RENDERBUFFER_BINDING */, 0x0ba2 /* GL_VIEWPORT */,
    0x0c10 /* GL_SCISSOR_BOX */, 0x0c11 /* GL_SCISSOR_TEST */, 0x0b72 /* GL_DEPTH_WRITEMASK */,
    0x8c89 /* GL_RASTERIZER_DISCARD */, 0x8db9 /* GL_FRAMEBUFFER_SRGB */, 0x0be2 /* GL_BLEND */,
};

static void check_state_get(GLint values[ARRAY_SIZE(check_state)][4])
{
    unsigned int i;

    memset(values, 0, sizeof(GLint) * 4 * ARRAY_SIZE(check_state));
    for (i = 0; i < ARRAY_SIZE(check_state); ++i)
        glGetIntegerv(check_state[i], values[i]);
}

static void check_state_compare(GLint before[ARRAY_SIZE(check_state)][4])
{
    GLint after[ARRAY_SIZE(check_state)][4];
    unsigned int i;

    check_state_get(after);
    for (i = 0; i < ARRAY_SIZE(check_state); ++i)
    {
        if (memcmp(before[i], after[i], sizeof(after[i])))
            ERR("The OpenCL format checks changed OpenGL state %#x (%d %d %d %d -> %d %d %d %d).\n", check_state[i],
                    before[i][0], before[i][1], before[i][2], before[i][3],
                    after[i][0], after[i][1], after[i][2], after[i][3]);
    }
}

static UINT64 test_shareable_formats(struct cl_device_context *ctx, const struct wined3d_cl_init_params *params)
{
    GLint old_texture = 0, old_unpack = 0, state[ARRAY_SIZE(check_state)][4];
    BOOL depth_tested = FALSE, depth_ok = FALSE, no_depth = !!getenv("WINESKIN_CL_NO_DEPTH");
    UINT64 mask = 0;
    unsigned int i;
    GLuint texture;
    cl_int err;
    cl_mem mem;

    /* WINESKIN_NO_DRIVER_CHECKS=1: every format counts as shared. */
    if (getenv("WINESKIN_NO_DRIVER_CHECKS"))
        return ~(UINT64)0;
    check_state_get(state);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &old_texture);
    glGetIntegerv(GL_PIXEL_UNPACK_BUFFER_BINDING, &old_unpack);
    if (old_unpack)
        glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
    for (i = 0; i < params->format_count && i < WINED3D_CL_MAX_FORMATS; ++i)
    {
        const struct wined3d_cl_format *f = &params->formats[i];

        if (f->depth && (no_depth || (depth_tested && !depth_ok)))
            continue;
        glGenTextures(1, &texture);
        glBindTexture(GL_TEXTURE_2D, texture);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        while (glGetError());
        glTexImage2D(GL_TEXTURE_2D, 0, f->internal, f->depth ? DEPTH_CHECK_SIZE : 4, f->depth ? DEPTH_CHECK_SIZE : 4,
                0, f->format, f->type, NULL);
        if (!glGetError() && (mem = clCreateFromGLTexture(ctx->context, CL_MEM_READ_WRITE, GL_TEXTURE_2D, 0, texture, &err)))
        {
            if (!f->depth || test_depth_read(ctx, texture, f->format != GL_DEPTH_COMPONENT))
                mask |= (UINT64)1 << i;
            else
                TRACE("OpenCL reads no depth from internal format %#x.\n", f->internal);
            if (f->depth && !depth_tested)
            {
                depth_tested = TRUE;
                depth_ok = !!(mask & ((UINT64)1 << i));
            }
            clReleaseMemObject(mem);
        }
        else
        {
            TRACE("OpenCL makes no image of internal format %#x.\n", f->internal);
        }
        glBindTexture(GL_TEXTURE_2D, old_texture);
        glDeleteTextures(1, &texture);
    }
    if (old_unpack)
        glBindBuffer(GL_PIXEL_UNPACK_BUFFER, old_unpack);
    while (glGetError());
    check_state_compare(state);
    TRACE("Shareable formats %#llx.\n", (unsigned long long)mask);
    return mask;
}

/* -cl-unsafe-math-optimizations lets the compiler rearrange float arithmetic
 * and contract multiply-adds, as the OpenGL drivers' GLSL compilers do with
 * the shaders of draws (NVIDIA, GeForce GTX TITAN Black: Abzu's fog kernel
 * 1.59 -> 1.44 ms). */
static const char cl_build_options[] = "-cl-single-precision-constant -cl-denorms-are-zero"
        " -cl-unsafe-math-optimizations";

static UINT64 hash_bytes(UINT64 hash, const void *data, size_t size)
{
    const unsigned char *p = data;

    while (size--)
        hash = (hash ^ *p++) * 0x100000001b3ull;    /* FNV-1a */
    return hash;
}

#define HASH_INIT 0xcbf29ce484222325ull

/* WINESKIN: what a build and its binary depend on besides the source: the device, its driver, the system's OpenCL,
 * the build options and the process's pointer size (the same 80 kernels gave 230 KB of binaries in a 64-bit process
 * and 198 KB in a 32-bit one). */
static UINT64 device_key(cl_device_id device)
{
    static const cl_device_info infos[] = {CL_DEVICE_VENDOR, CL_DEVICE_NAME, CL_DEVICE_VERSION, CL_DRIVER_VERSION};
    UINT64 hash = hash_bytes(HASH_INIT, cl_build_options, sizeof(cl_build_options));
    unsigned int pointer_size = sizeof(void *);
    cl_platform_id platform;
    char value[256];
    unsigned int i;

    for (i = 0; i < ARRAY_SIZE(infos); ++i)
    {
        if (clGetDeviceInfo(device, infos[i], sizeof(value), value, NULL))
            value[0] = 0;
        value[sizeof(value) - 1] = 0;
        hash = hash_bytes(hash, value, strlen(value) + 1);
    }
    if (clGetDeviceInfo(device, CL_DEVICE_PLATFORM, sizeof(platform), &platform, NULL)
            || clGetPlatformInfo(platform, CL_PLATFORM_VERSION, sizeof(value), value, NULL))
        value[0] = 0;
    value[sizeof(value) - 1] = 0;
    hash = hash_bytes(hash, value, strlen(value) + 1);
    return hash_bytes(hash, &pointer_size, sizeof(pointer_size));
}

static NTSTATUS cl_init(void *args)
{
    struct wined3d_cl_init_params *params = args;
    struct cl_device_context *ctx;
    char extensions[4096];
    cl_ulong local_mem;
    cl_uint write_images;
    size_t wg_size;

    pthread_mutex_lock(&cl_mutex);
    if (!(ctx = get_device_context()))
    {
        pthread_mutex_unlock(&cl_mutex);
        return STATUS_NOT_SUPPORTED;
    }

    clGetDeviceInfo(ctx->device, CL_DEVICE_MAX_WORK_GROUP_SIZE, sizeof(wg_size), &wg_size, NULL);
    clGetDeviceInfo(ctx->device, CL_DEVICE_LOCAL_MEM_SIZE, sizeof(local_mem), &local_mem, NULL);
    clGetDeviceInfo(ctx->device, CL_DEVICE_MAX_WRITE_IMAGE_ARGS, sizeof(write_images), &write_images, NULL);
    if (clGetDeviceInfo(ctx->device, CL_DEVICE_EXTENSIONS, sizeof(extensions), extensions, NULL))
        extensions[0] = 0;
    extensions[sizeof(extensions) - 1] = 0;
    params->shareable = test_shareable_formats(ctx, params);
    params->device_key = device_key(ctx->device);
    pthread_mutex_unlock(&cl_mutex);

    params->max_work_group_size = wg_size;
    params->local_mem_size = local_mem;
    params->max_write_images = write_images;
    params->caps = 0;
    if (strstr(extensions, "cl_khr_gl_depth_images"))
        params->caps |= WINED3D_CL_CAP_DEPTH_IMAGES;
    if (strstr(extensions, "cl_khr_gl_msaa_sharing"))
        params->caps |= WINED3D_CL_CAP_MSAA_IMAGES;
    /* WINESKIN_CL_NO_3D_WRITES=1: as a device without the extension. */
    if (strstr(extensions, "cl_khr_3d_image_writes") && !getenv("WINESKIN_CL_NO_3D_WRITES"))
        params->caps |= WINED3D_CL_CAP_3D_WRITES;
    TRACE("Work group size %u, local memory %u, caps %#x.\n",
            params->max_work_group_size, params->local_mem_size, params->caps);

    return STATUS_SUCCESS;
}

/* Kernel builds run on a thread of their own. Apple's clBuildProgram()
 * builds before it returns, callback or not, and a driver's compiler can take
 * minutes over a large kernel and then fail: NVIDIA's on 10.9 says "Error
 * getting function data from server" after two, Intel's for HD Graphics 5000
 * gives up after 14 s on a kernel of 256 inlined format decodes
 * (~/WineskinTests/probe-air). A build holds up every other call on its
 * OpenCL context until it ends (~/WineskinTests/clrec/clstall.c: a kernel
 * launch on another thread waited ~35 ms on average), so a kernel's source is
 * built in the device's context for builds (build_context()), and its program
 * is made in the context that shares OpenGL's objects from the binary of that
 * build (program_from_binary()). The command stream waits for a build at most
 * WINESKIN_CL_BUILD_WAIT seconds (10 by default; 0 waits for every build to
 * end). A build still running then goes on in the background, holding up no
 * other dispatch, and the kernel's dispatches do nothing until it has
 * finished. The system's compile service keeps finished builds by source for
 * a while (builds three to thirteen minutes old were found cold again); the
 * kernel record (cl_precompile.h) keeps their binaries for later runs. */
struct cl_build_job
{
    pthread_mutex_t mutex;
    pthread_cond_t cond;
    cl_device_id device;
    /* With "context", a build of "source" in that context; the thread keeps the built program's binary and the
     * build log, and releases the program. */
    cl_context context;
    char *source;
    unsigned char *binary;
    size_t binary_size;
    char *log;
    /* Without "context", a build of "program", in the context that shares OpenGL's objects; a reference of the
     * job's own. */
    cl_program program;
    cl_int err;
    BOOL done;
    BOOL abandoned; /* the kernel was released first; the thread frees the job */
};

/* The seconds a build is waited for, WINESKIN_CL_BUILD_WAIT; 0 for as long as it takes. */
static double build_wait(void)
{
    static double wait = -1.0;

    if (wait < 0.0)
    {
        const char *env = getenv("WINESKIN_CL_BUILD_WAIT");

        wait = env ? strtod(env, NULL) : 10.0;
        if (wait < 0.0)
            wait = 0.0;
    }
    return wait;
}

/* The time "wait" seconds from now. */
static struct timespec deadline_after(double wait)
{
    struct timespec deadline;
    struct timeval now;

    gettimeofday(&now, NULL);
    deadline.tv_sec = now.tv_sec + (time_t)wait;
    deadline.tv_nsec = now.tv_usec * 1000 + (long)((wait - (time_t)wait) * 1e9);
    if (deadline.tv_nsec >= 1000000000)
    {
        ++deadline.tv_sec;
        deadline.tv_nsec -= 1000000000;
    }
    return deadline;
}

/* The OpenCL program of "source". WINESKIN_CL_SALT=<n> gives the kernel a test that no work item passes, another
 * for each n: the system's compile service, which keeps builds by the kernel's code for a while, has none of them,
 * and every build is cold (for measuring). Kernels the record (cl_precompile.h) has binaries of are not built at all:
 * cold builds of those need an empty record folder or KernelPrecompile=n. */
static cl_program create_program(cl_context context, const char *source, cl_int *err)
{
    static long salt = -1;
    const char *kernel, *body;
    cl_program program;
    char *salted;

    if (salt < 0)
    {
        const char *env = getenv("WINESKIN_CL_SALT");

        salt = env ? (long)(strtoul(env, NULL, 0) & 0xffffff) + 1 : 0;
    }
    if (!salt || !(kernel = strstr(source, "__kernel")) || !(body = strchr(kernel, '{'))
            || !(salted = malloc(strlen(source) + 64)))
        return clCreateProgramWithSource(context, 1, &source, NULL, err);
    sprintf(salted, "%.*s\nif (get_global_id(0) == %#lxu) return;\n%s", (int)(body + 1 - source), source,
            0x7e000000ul + salt, body + 1);
    program = clCreateProgramWithSource(context, 1, (const char **)&salted, NULL, err);
    free(salted);
    return program;
}

/* The binary of a built program (CL_PROGRAM_BINARIES, ~3 KB), which the caller frees; FALSE if there is none. */
static BOOL program_binary(cl_program program, unsigned char **binary, size_t *size)
{
    *binary = NULL;
    if (!clGetProgramInfo(program, CL_PROGRAM_BINARY_SIZES, sizeof(*size), size, NULL) && *size
            && (*binary = malloc(*size))
            && clGetProgramInfo(program, CL_PROGRAM_BINARIES, sizeof(*binary), binary, NULL))
    {
        free(*binary);
        *binary = NULL;
    }
    if (!*binary)
        *size = 0;
    return !!*binary;
}

/* The build log of "program", or NULL; the caller frees it. Build threads call it: it makes no debug output, which
 * needs a Windows thread. */
static char *build_log(cl_program program, cl_device_id device)
{
    size_t size;
    char *log;

    if (clGetProgramBuildInfo(program, device, CL_PROGRAM_BUILD_LOG, 0, NULL, &size) || size <= 1
            || !(log = malloc(size + 1)))
        return NULL;
    if (clGetProgramBuildInfo(program, device, CL_PROGRAM_BUILD_LOG, size, log, NULL))
    {
        free(log);
        return NULL;
    }
    log[size] = 0;
    return log;
}

/* WINESKIN: an OpenCL context for kernel builds on each device, made at the first build for it and kept for the
 * process. unix_cl_build and the thread that builds kernels ahead (unix_cl_prebuild) build sources there, and make
 * their programs in the context that shares OpenGL's objects from the binaries, since a build holds up every other
 * call on its context (~/WineskinTests/clrec/clstall.c); builds on several threads take as long as one after another
 * (clrec/clpar2.c), so one context serves them all. A context that can't be made is not tried again. Called with
 * cl_mutex held. */
struct cl_build_context
{
    struct cl_build_context *next;
    cl_device_id device;
    cl_context context; /* NULL if it can't be made */
};

static struct cl_build_context *cl_build_contexts;

static cl_context build_context(cl_device_id device)
{
    struct cl_build_context *bc;
    cl_int err;

    for (bc = cl_build_contexts; bc; bc = bc->next)
    {
        if (bc->device == device)
            return bc->context;
    }
    if (!(bc = calloc(1, sizeof(*bc))))
        return NULL;
    if (!(bc->context = clCreateContext(NULL, 1, &device, NULL, NULL, &err)))
        ERR("Failed to create an OpenCL context for building kernels, error %d.\n", err);
    bc->device = device;
    bc->next = cl_build_contexts;
    cl_build_contexts = bc;
    return bc->context;
}

/* The program of "binary", which a build in build_context() gave, made in "ctx"'s context and built there; NULL if
 * that fails. A build in a context without OpenGL sharing gives byte for byte the binary a build in the shared one
 * gives (~/WineskinTests/clrec/clbincmp.c), and this takes ~0.06 ms with clCreateKernel (clrec/clbin2.c, GeForce
 * GTX TITAN Black). Called with cl_mutex held. */
static cl_program program_from_binary(struct cl_device_context *ctx, const unsigned char *binary, size_t size)
{
    cl_int status = 0, err = 0;
    cl_program program;

    if ((program = clCreateProgramWithBinary(ctx->context, 1, &ctx->device, &size, &binary, &status, &err))
            && !status && !(err = clBuildProgram(program, 1, &ctx->device, cl_build_options, NULL, NULL)))
        return program;
    WARN("Failed to make a program from a binary, error %d, status %d.\n", err, status);
    if (program)
        clReleaseProgram(program);
    return NULL;
}

/* WINESKIN: kernels built ahead of their first use (unix_cl_prebuild): the sources of a program's earlier
 * runs that the kernel record (cl_precompile.h) has no binary of, built one after another on a thread of their
 * own, in the device's context for
 * builds (build_context()), which holds up no dispatch. The thread keeps each program's binary with its
 * source. unix_cl_build, given the same source byte for byte, makes its program from that binary in the
 * context that shares OpenGL's objects (program_from_binary(): 0.06 ms, against 51 ms for a cold build of a
 * 33 KB kernel and 0.52 ms for one the system's compile service still has). Builds on several threads take as
 * long as one after another, in one context or in a context each (~/WineskinTests/clbin/clpar.c,
 * clrec/clpar2.c), so the thread waits while unix_cl_build builds a kernel itself, and unix_cl_build waits
 * while the thread builds the source it is asked for. The thread makes no OpenGL calls. */
enum prebuild_state
{
    PREBUILD_PENDING,
    PREBUILD_BUILDING,
    PREBUILD_BUILT,
    PREBUILD_FAILED,
    PREBUILD_FIRST,         /* asked for before the thread reached it */
};

struct cl_prebuild
{
    struct cl_prebuild *next;
    UINT64 group;
    cl_context context;             /* build_context()'s */
    cl_device_id device;
    char **sources;                 /* NULL once asked for, or built without a binary */
    unsigned char **binaries;       /* of the sources built, until asked for */
    size_t *binary_sizes;
    UINT64 *hashes;
    unsigned char *states;          /* enum prebuild_state */
    UINT32 *build_us;               /* the thread's time for each source it built, in microseconds */
    unsigned int count;
    unsigned int cursor;            /* the sources the thread has gone through */
    unsigned int busy;              /* the source it is building, while busy_since is not 0 */
    UINT64 busy_since;              /* prebuild_now_us() at the start of that build */
    unsigned int waited;            /* sources asked for while the thread built them */
    unsigned int refs;              /* cl_prebuilds', the thread's, and each waiting build's */
    BOOL stop;
};

/* cl_prebuild_mutex guards the list, the sources and states, the references and cl_foreground_builds. A thread
 * that holds cl_mutex as well takes cl_mutex first. */
static pthread_mutex_t cl_prebuild_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cl_prebuild_cond = PTHREAD_COND_INITIALIZER;
static struct cl_prebuild *cl_prebuilds;
static unsigned int cl_foreground_builds;   /* the builds unix_cl_build is making */

static void prebuild_release(struct cl_prebuild *pb)
{
    unsigned int i, refs;

    pthread_mutex_lock(&cl_prebuild_mutex);
    refs = --pb->refs;
    pthread_mutex_unlock(&cl_prebuild_mutex);
    if (refs)
        return;
    for (i = 0; i < pb->count; ++i)
    {
        free(pb->sources[i]);
        free(pb->binaries[i]);
    }
    free(pb->sources);
    free(pb->binaries);
    free(pb->binary_sizes);
    free(pb->hashes);
    free(pb->states);
    free(pb->build_us);
    free(pb);
}

static UINT64 prebuild_now_us(void)
{
    static mach_timebase_info_data_t tb;

    if (!tb.denom)
        mach_timebase_info(&tb);
    return mach_absolute_time() * tb.numer / tb.denom / 1000;
}

static void *prebuild_thread(void *arg)
{
    struct cl_prebuild *pb = arg;
    unsigned int i;

    pthread_mutex_lock(&cl_prebuild_mutex);
    for (i = 0; i < pb->count; pb->cursor = ++i)
    {
        unsigned char *binary = NULL;
        cl_program program;
        const char *source;
        size_t size = 0;
        cl_int err = 0;
        UINT64 start;

        while (!pb->stop && cl_foreground_builds)
            pthread_cond_wait(&cl_prebuild_cond, &cl_prebuild_mutex);
        if (pb->stop || __atomic_load_n(&cl_draining, __ATOMIC_ACQUIRE))
            break;
        if (pb->states[i] != PREBUILD_PENDING)
            continue;
        pb->states[i] = PREBUILD_BUILDING;
        source = pb->sources[i];
        pb->busy = i;
        pb->busy_since = start = prebuild_now_us();
        pthread_mutex_unlock(&cl_prebuild_mutex);

        if ((program = create_program(pb->context, source, &err)))
        {
            if (!(err = clBuildProgram(program, 1, &pb->device, cl_build_options, NULL, NULL)))
                program_binary(program, &binary, &size);
            clReleaseProgram(program);
        }

        pthread_mutex_lock(&cl_prebuild_mutex);
        pb->build_us[i] = min(prebuild_now_us() - start, 0xffffffffu);
        pb->busy_since = 0;
        pb->states[i] = program && !err ? PREBUILD_BUILT : PREBUILD_FAILED;
        if ((pb->binaries[i] = binary))
        {
            pb->binary_sizes[i] = size;
        }
        else
        {
            pb->sources[i] = NULL;
            free((char *)source);
        }
        pthread_cond_broadcast(&cl_prebuild_cond);
    }
    pthread_mutex_unlock(&cl_prebuild_mutex);
    prebuild_release(pb);
    return NULL;
}

/* Takes the binary the thread made of entry "i". Called with cl_prebuild_mutex held. */
static void prebuild_take(struct cl_prebuild *pb, unsigned int i, unsigned char **binary, size_t *size)
{
    if (!pb->binaries[i])
        return;
    *binary = pb->binaries[i];
    *size = pb->binary_sizes[i];
    pb->binaries[i] = NULL;
    free(pb->sources[i]);
    pb->sources[i] = NULL;
}

/* The thread's progress as unix_cl_build begins with source "i" of its sources (~0u: none of them), for the hitch
 * log. Called with cl_prebuild_mutex held. */
static void prebuild_report(const struct cl_prebuild *pb, unsigned int i, struct wined3d_cl_build_params *params)
{
    params->thread_done = pb->cursor;
    params->thread_count = pb->count;
    params->thread_busy_us = pb->busy_since && pb->busy != i
            ? min(prebuild_now_us() - pb->busy_since, 0xffffffffu) : 0;
}

/* Before unix_cl_build builds "source": waits while the thread builds it, at most WINESKIN_CL_BUILD_WAIT
 * seconds, or keeps the thread from building it later; "binary" receives the binary of the program the thread
 * built of it, which the caller frees. Sets params->ahead (enum wined3d_cl_ahead) and the hitch log's values. */
static void prebuild_check(struct wined3d_cl_build_params *params, const char *source, unsigned char **binary,
        size_t *size)
{
    UINT32 ret = WINED3D_CL_AHEAD_NONE;
    struct timespec deadline;
    struct cl_prebuild *pb;
    unsigned int i;
    double wait;
    UINT64 hash;

    *binary = NULL;
    *size = 0;
    params->ahead = WINED3D_CL_AHEAD_NONE;
    params->ahead_us = params->thread_done = params->thread_count = params->thread_busy_us = 0;
    if (!__atomic_load_n(&cl_prebuilds, __ATOMIC_ACQUIRE))
        return;
    hash = hash_bytes(HASH_INIT, source, strlen(source));
    pthread_mutex_lock(&cl_prebuild_mutex);
    if (cl_prebuilds)
        prebuild_report(cl_prebuilds, ~0u, params);
    for (pb = cl_prebuilds; pb; pb = pb->next)
    {
        /* An entry with a binary or still to be built has its source, which must be the same; a source asked
         * for already, or built without a binary, is known by its hash, which only the returned value rests on. */
        for (i = 0; i < pb->count; ++i)
        {
            if (pb->hashes[i] == hash && (!pb->sources[i] || !strcmp(pb->sources[i], source)))
                break;
        }
        if (i == pb->count)
            continue;
        prebuild_report(pb, i, params);
        switch (pb->states[i])
        {
            case PREBUILD_PENDING:
                pb->states[i] = PREBUILD_FIRST;
                free(pb->sources[i]);
                pb->sources[i] = NULL;
                ret = WINED3D_CL_AHEAD_FIRST;
                break;

            case PREBUILD_BUILDING:
                ++pb->refs;
                ++pb->waited;
                wait = build_wait();
                deadline = deadline_after(wait);
                while (pb->states[i] == PREBUILD_BUILDING)
                {
                    if (wait == 0.0)
                        pthread_cond_wait(&cl_prebuild_cond, &cl_prebuild_mutex);
                    else if (pthread_cond_timedwait(&cl_prebuild_cond, &cl_prebuild_mutex, &deadline) == ETIMEDOUT)
                        break;
                }
                if (pb->states[i] == PREBUILD_BUILT)
                    prebuild_take(pb, i, binary, size);
                if (pb->states[i] != PREBUILD_BUILDING)
                    params->ahead_us = pb->build_us[i];
                params->ahead = WINED3D_CL_AHEAD_WAITED;
                pthread_mutex_unlock(&cl_prebuild_mutex);
                prebuild_release(pb);
                return;

            case PREBUILD_BUILT:
                prebuild_take(pb, i, binary, size);
                params->ahead_us = pb->build_us[i];
                ret = WINED3D_CL_AHEAD_BUILT;
                break;

            case PREBUILD_FAILED:
                params->ahead_us = pb->build_us[i];
                ret = WINED3D_CL_AHEAD_FAILED;
                break;

            default:
                ret = WINED3D_CL_AHEAD_FIRST;
                break;
        }
        break;
    }
    pthread_mutex_unlock(&cl_prebuild_mutex);
    params->ahead = ret;
}

/* unix_cl_build's own builds: "delta" 1 before one, -1 after it. */
static void prebuild_foreground(int delta)
{
    pthread_mutex_lock(&cl_prebuild_mutex);
    if (!(cl_foreground_builds += delta))
        pthread_cond_broadcast(&cl_prebuild_cond);
    pthread_mutex_unlock(&cl_prebuild_mutex);
}

/* Takes pb out of the list. Called with cl_prebuild_mutex held. */
static void prebuild_unlink(struct cl_prebuild *pb)
{
    struct cl_prebuild **prev;

    for (prev = &cl_prebuilds; *prev; prev = &(*prev)->next)
    {
        if (*prev != pb)
            continue;
        *prev = pb->next;
        break;
    }
    pb->stop = TRUE;
    pthread_cond_broadcast(&cl_prebuild_cond);
}

static NTSTATUS cl_prebuild(void *args)
{
    const struct wined3d_cl_prebuild_params *params = args;
    const UINT64 *sources = (const UINT64 *)(ULONG_PTR)params->sources;
    struct cl_device_context *ctx;
    struct cl_prebuild *pb;
    pthread_attr_t attr;
    pthread_t thread;
    int ret;

    if (!params->count)
        return STATUS_SUCCESS;
    if (!(pb = calloc(1, sizeof(*pb))))
        return STATUS_NO_MEMORY;
    pb->refs = 1;
    if (!(pb->sources = calloc(params->count, sizeof(*pb->sources)))
            || !(pb->binaries = calloc(params->count, sizeof(*pb->binaries)))
            || !(pb->binary_sizes = calloc(params->count, sizeof(*pb->binary_sizes)))
            || !(pb->hashes = calloc(params->count, sizeof(*pb->hashes)))
            || !(pb->states = calloc(params->count, sizeof(*pb->states)))
            || !(pb->build_us = calloc(params->count, sizeof(*pb->build_us))))
    {
        prebuild_release(pb);
        return STATUS_NO_MEMORY;
    }
    for (pb->count = 0; pb->count < params->count; ++pb->count)
    {
        const char *source = (const char *)(ULONG_PTR)sources[pb->count];

        if (!(pb->sources[pb->count] = strdup(source)))
        {
            prebuild_release(pb);
            return STATUS_NO_MEMORY;
        }
        pb->hashes[pb->count] = hash_bytes(HASH_INIT, source, strlen(source));
    }
    pb->group = params->group;

    pthread_mutex_lock(&cl_mutex);
    if ((ctx = get_device_context()))
    {
        pb->device = ctx->device;
        pb->context = build_context(ctx->device);
    }
    pthread_mutex_unlock(&cl_mutex);
    if (!ctx)
    {
        prebuild_release(pb);
        return STATUS_NOT_SUPPORTED;
    }
    if (!pb->context)
    {
        prebuild_release(pb);
        return STATUS_UNSUCCESSFUL;
    }

    pthread_mutex_lock(&cl_prebuild_mutex);
    pb->refs = 2;
    pb->next = cl_prebuilds;
    __atomic_store_n(&cl_prebuilds, pb, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&cl_prebuild_mutex);

    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    /* The drivers' compilers recurse deeply over large kernels. */
    pthread_attr_setstacksize(&attr, 16 << 20);
    ret = pthread_create(&thread, &attr, prebuild_thread, pb);
    pthread_attr_destroy(&attr);
    if (ret)
    {
        ERR("Failed to start building kernels ahead, error %d.\n", ret);
        pthread_mutex_lock(&cl_prebuild_mutex);
        prebuild_unlink(pb);
        --pb->refs;
        pthread_mutex_unlock(&cl_prebuild_mutex);
        prebuild_release(pb);
        return STATUS_UNSUCCESSFUL;
    }
    TRACE("Building %u kernels ahead.\n", pb->count);
    return STATUS_SUCCESS;
}

static NTSTATUS cl_prebuild_stop(void *args)
{
    struct wined3d_cl_prebuild_params *params = args;
    struct cl_prebuild *pb;
    unsigned int i;

    params->built = params->failed = params->waited = params->first = 0;
    pthread_mutex_lock(&cl_prebuild_mutex);
    for (pb = cl_prebuilds; pb; pb = pb->next)
        if (pb->group == params->group) break;
    if (pb)
    {
        prebuild_unlink(pb);
        for (i = 0; i < pb->count; ++i)
        {
            if (pb->states[i] == PREBUILD_BUILT)
                ++params->built;
            else if (pb->states[i] == PREBUILD_FAILED)
                ++params->failed;
            else if (pb->states[i] == PREBUILD_FIRST)
                ++params->first;
        }
        params->waited = pb->waited;
    }
    pthread_mutex_unlock(&cl_prebuild_mutex);
    if (pb)
        prebuild_release(pb);
    return STATUS_SUCCESS;
}

static void build_job_free(struct cl_build_job *job)
{
    if (job->program)
        clReleaseProgram(job->program);
    free(job->source);
    free(job->binary);
    free(job->log);
    pthread_cond_destroy(&job->cond);
    pthread_mutex_destroy(&job->mutex);
    free(job);
}

static void *build_thread(void *arg)
{
    struct cl_build_job *job = arg;
    cl_program program;
    BOOL abandoned;

    if (!job->context)
    {
        job->err = clBuildProgram(job->program, 1, &job->device, cl_build_options, NULL, NULL);
    }
    else if ((program = create_program(job->context, job->source, &job->err)))
    {
        job->err = clBuildProgram(program, 1, &job->device, cl_build_options, NULL, NULL);
        job->log = build_log(program, job->device);
        if (!job->err)
            program_binary(program, &job->binary, &job->binary_size);
        clReleaseProgram(program);
    }
    pthread_mutex_lock(&job->mutex);
    job->done = TRUE;
    abandoned = job->abandoned;
    pthread_cond_broadcast(&job->cond);
    pthread_mutex_unlock(&job->mutex);
    if (abandoned)
        build_job_free(job);
    return NULL;
}

/* Starts a build on a thread of its own: of "program", or, given "context", of "source" in that context. A build
 * whose thread can't be started runs here. NULL if out of memory. */
static struct cl_build_job *build_job_start(cl_device_id device, cl_program program, cl_context context,
        const char *source)
{
    struct cl_build_job *job;
    pthread_attr_t attr;
    pthread_t thread;
    int ret;

    if (!(job = calloc(1, sizeof(*job))))
        return NULL;
    if (context && !(job->source = strdup(source)))
    {
        free(job);
        return NULL;
    }
    pthread_mutex_init(&job->mutex, NULL);
    pthread_cond_init(&job->cond, NULL);
    job->device = device;
    job->context = context;
    if ((job->program = program))
        clRetainProgram(program);
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    /* The drivers' compilers recurse deeply over large kernels. */
    pthread_attr_setstacksize(&attr, 16 << 20);
    ret = pthread_create(&thread, &attr, build_thread, job);
    pthread_attr_destroy(&attr);
    if (ret)
        build_thread(job);
    return job;
}

static BOOL build_job_done(struct cl_build_job *job)
{
    BOOL done;

    pthread_mutex_lock(&job->mutex);
    done = job->done;
    pthread_mutex_unlock(&job->mutex);
    return done;
}

/* Waits for "job" at most WINESKIN_CL_BUILD_WAIT seconds; whether it has ended. Called with cl_mutex held, which is
 * released while it waits. */
static BOOL build_job_wait(struct cl_build_job *job)
{
    double wait = build_wait();
    struct timespec deadline;
    BOOL done;

    pthread_mutex_unlock(&cl_mutex);
    deadline = deadline_after(wait);
    pthread_mutex_lock(&job->mutex);
    while (!job->done)
    {
        if (wait == 0.0)
            pthread_cond_wait(&job->cond, &job->mutex);
        else if (pthread_cond_timedwait(&job->cond, &job->mutex, &deadline) == ETIMEDOUT)
            break;
    }
    done = job->done;
    pthread_mutex_unlock(&job->mutex);
    pthread_mutex_lock(&cl_mutex);

    if (!done)
        WARN("A kernel build has taken %g s; the kernel's dispatches do nothing until it has finished.\n", wait);
    return done;
}

/* Lets go of "job": frees it if it has ended, or leaves that to its thread. */
static void build_job_abandon(struct cl_build_job *job)
{
    BOOL done;

    pthread_mutex_lock(&job->mutex);
    done = job->done;
    job->abandoned = !done;
    pthread_mutex_unlock(&job->mutex);
    if (done)
        build_job_free(job);
}

static void print_log(const char *log, cl_int err)
{
    const char *line, *end;

    if (!log)
    {
        if (err)
            ERR("Failed to build an OpenCL kernel, error %d.\n", err);
        return;
    }
    if (err)
        ERR("Failed to build an OpenCL kernel, error %d:\n", err);
    if (!err && !TRACE_ON(d3d_cl))
        return;
    /* A line at a time: Wine's debug output takes a few hundred bytes per call. */
    for (line = log; *line; line = *end ? end + 1 : end)
    {
        if (!(end = strchr(line, '\n')))
            end = line + strlen(line);
        if (err)
            ERR("    %.*s\n", (int)min(end - line, 400), line);
        else
            TRACE("    %.*s\n", (int)min(end - line, 400), line);
    }
}

static void print_build_log(cl_program program, cl_device_id device, cl_int err)
{
    char *log = build_log(program, device);

    print_log(log, err);
    free(log);
}

/* After a build in build_context() has ended: prints its log, and makes its program in "ctx"'s context from the
 * binary. FALSE, with no program, if the source is to be built in "ctx"'s context instead: on every failure but the
 * compiler's (CL_BUILD_PROGRAM_FAILURE), which a build in any context of the device meets, the same compiler building
 * the same source with the same options. Called with cl_mutex held. */
static BOOL build_job_finish(struct cl_device_context *ctx, struct cl_build_job *job, cl_program *program,
        cl_int *err)
{
    *program = NULL;
    if ((*err = job->err) == CL_BUILD_PROGRAM_FAILURE)
    {
        print_log(job->log, job->err);
        return TRUE;
    }
    if (!job->err && job->binary)
    {
        print_log(job->log, 0);
        if ((*program = program_from_binary(ctx, job->binary, job->binary_size)))
            return TRUE;
    }
    WARN("A kernel build in the context for builds gave no program, error %d; building it in the shared context.\n",
            job->err);
    return FALSE;
}

/* Builds "source" in "ctx"'s context, waiting for the build at most WINESKIN_CL_BUILD_WAIT seconds if "wait".
 * Returns NULL when the build has ended, with the program, or with no program and the error, or the job of a build
 * still running, with its program. Called with cl_mutex held, which is released while it waits. */
static struct cl_build_job *build_shared(struct cl_device_context *ctx, const char *source, BOOL wait,
        cl_program *program, cl_int *err)
{
    struct cl_build_job *job;

    if (!(*program = create_program(ctx->context, source, err)))
    {
        ERR("Failed to create an OpenCL program, error %d.\n", *err);
        return NULL;
    }
    if (!(job = build_job_start(ctx->device, *program, NULL, NULL)))
    {
        *err = clBuildProgram(*program, 1, &ctx->device, cl_build_options, NULL, NULL);
    }
    else
    {
        if (!build_job_done(job) && (!wait || !build_job_wait(job)))
            return job;
        *err = job->err;
        build_job_free(job);
    }
    print_build_log(*program, ctx->device, *err);
    if (*err)
    {
        clReleaseProgram(*program);
        *program = NULL;
    }
    return NULL;
}

/* Builds "source" for "ctx": in build_context(), the program then made in "ctx"'s context from the binary, or, if
 * that fails (build_job_finish()), in "ctx"'s context. Waits for the build at most WINESKIN_CL_BUILD_WAIT seconds:
 * returns NULL when it has ended, with the program, or with no program and the error, or the job of a build still
 * running, with no program for a build in build_context(). Called with cl_mutex held, which is released while it
 * waits. */
static struct cl_build_job *build_source(struct cl_device_context *ctx, const char *source, cl_program *program,
        cl_int *err)
{
    struct cl_build_job *job;
    cl_context context;
    BOOL finished;

    *program = NULL;
    if ((context = build_context(ctx->device)) && (job = build_job_start(ctx->device, NULL, context, source)))
    {
        if (!build_job_done(job) && !build_job_wait(job))
            return job;
        finished = build_job_finish(ctx, job, program, err);
        build_job_free(job);
        if (finished)
            return NULL;
    }
    return build_shared(ctx, source, TRUE, program, err);
}

/* Makes the kernel of a built program; false if it has none, or a work
 * group smaller than the shader's thread group. */
static BOOL create_kernel(struct cl_kernel *kernel, size_t *wg)
{
    cl_int err;

    if (!(kernel->kernel = clCreateKernel(kernel->program, "wined3d_cs", &err)))
    {
        ERR("Failed to create the OpenCL kernel, error %d.\n", err);
        return FALSE;
    }
    if (clGetKernelWorkGroupInfo(kernel->kernel, kernel->ctx->device, CL_KERNEL_WORK_GROUP_SIZE, sizeof(*wg), wg, NULL))
        *wg = 0;
    return TRUE;
}

/* Whether a kernel can run: one whose build went on in the background is
 * made once the build has finished. Called with cl_mutex held. */
static BOOL kernel_ready(struct cl_kernel *kernel)
{
    struct cl_build_job *job = kernel->job;
    cl_int err;
    size_t wg;

    if (kernel->kernel)
        return TRUE;
    if (!job || !build_job_done(job))
        return FALSE;

    kernel->job = NULL;
    if (!job->context)
    {
        err = job->err;
        print_build_log(kernel->program, kernel->ctx->device, err);
    }
    else if (!build_job_finish(kernel->ctx, job, &kernel->program, &err))
        kernel->job = build_shared(kernel->ctx, job->source, FALSE, &kernel->program, &err);
    build_job_free(job);
    if (kernel->job)
        return FALSE;
    if (!err && kernel->program && create_kernel(kernel, &wg))
    {
        if (wg >= kernel->group_threads)
        {
            TRACE("Kernel %p built in the background.\n", kernel);
        }
        else
        {
            FIXME("The kernel's work group size %zu is smaller than its thread group (%u threads).\n",
                    wg, kernel->group_threads);
            clReleaseKernel(kernel->kernel);
            kernel->kernel = NULL;
        }
    }
    return !!kernel->kernel;
}

static NTSTATUS cl_build(void *args)
{
    struct wined3d_cl_build_params *params = args;
    const char *source = (const char *)(ULONG_PTR)params->source;
    struct cl_build_job *job = NULL;
    struct cl_device_context *ctx;
    cl_program program = NULL;
    struct cl_kernel *kernel;
    unsigned char *binary;
    size_t wg, binary_size;
    unsigned int number;
    cl_int err = 0;

    params->kernel = 0;
    /* a binary the kernel record kept is not among the thread's sources */
    if (params->binary && params->binary_size)
    {
        binary = NULL;
        params->ahead = WINED3D_CL_AHEAD_RECORDED;
        params->ahead_us = params->thread_done = params->thread_count = params->thread_busy_us = 0;
    }
    else
    {
        prebuild_check(params, source, &binary, &binary_size);
    }

    pthread_mutex_lock(&cl_mutex);
    if (!(ctx = get_device_context()))
    {
        pthread_mutex_unlock(&cl_mutex);
        free(binary);
        return STATUS_NOT_SUPPORTED;
    }

    /* the program of the record's binary, or of the one the thread built of this source, made in this context */
    if (params->ahead == WINED3D_CL_AHEAD_RECORDED && !(program = program_from_binary(ctx,
            (const unsigned char *)(ULONG_PTR)params->binary, params->binary_size)))
    {
        WARN("Failed to make a program from a recorded binary; building its source.\n");
        params->ahead = WINED3D_CL_AHEAD_NONE;
    }
    if (binary && !(program = program_from_binary(ctx, binary, binary_size)))
        WARN("Failed to make a program from a binary built ahead; building its source.\n");
    free(binary);

    number = cl_kernel_count++;
    if (cl_prof > 0)
        fprintf(stderr, "CLPROF kernel %u is %.*s\n", number, (int)strcspn(source, "\n"), source);
    if (!program)
    {
        prebuild_foreground(1);
        job = build_source(ctx, source, &program, &err);
        prebuild_foreground(-1);
    }
    {
        /* WINESKIN_CL_DUMP names a directory that receives the source of
         * every kernel; the first line of a compute shader's kernel
         * names the shader. */
        const char *dir = getenv("WINESKIN_CL_DUMP");
        char path[1024];
        FILE *f;

        if (dir && strlen(dir) < sizeof(path) - 40)
        {
            snprintf(path, sizeof(path), "%s/kernel-%u%s.cl", dir, number,
                    job ? "-slow" : err ? "-failed" : "");
            if ((f = fopen(path, "w")))
            {
                fputs(source, f);
                fclose(f);
            }
        }
    }
    if (!program && !job)
    {
        pthread_mutex_unlock(&cl_mutex);
        return STATUS_UNSUCCESSFUL;
    }

    if (!(kernel = calloc(1, sizeof(*kernel))))
    {
        if (job)
            build_job_abandon(job);
        if (program)
            clReleaseProgram(program);
        pthread_mutex_unlock(&cl_mutex);
        return STATUS_NO_MEMORY;
    }
    kernel->ctx = ctx;
    kernel->program = program;
    kernel->job = job;
    kernel->number = number;
    kernel->group_threads = params->group_size[0] * params->group_size[1] * params->group_size[2];
    if (job)
    {
        /* Checked when the build has finished (kernel_ready()). */
        clGetDeviceInfo(ctx->device, CL_DEVICE_MAX_WORK_GROUP_SIZE, sizeof(wg), &wg, NULL);
    }
    else if (!create_kernel(kernel, &wg))
    {
        clReleaseProgram(program);
        free(kernel);
        pthread_mutex_unlock(&cl_mutex);
        return STATUS_UNSUCCESSFUL;
    }
    ++ctx->refcount;
    cl_context_add_group(ctx, params->group);
    params->work_group_size = wg;
    pthread_mutex_unlock(&cl_mutex);

    params->kernel = (ULONG_PTR)kernel;
    return STATUS_SUCCESS;
}

static NTSTATUS cl_kernel_binary(void *args)
{
    struct wined3d_cl_kernel_binary_params *params = args;
    struct cl_kernel *kernel = (struct cl_kernel *)(ULONG_PTR)params->kernel;
    unsigned char *buffer = (unsigned char *)(ULONG_PTR)params->buffer;
    size_t size = 0;

    if (!kernel)
        return STATUS_INVALID_PARAMETER;
    pthread_mutex_lock(&cl_mutex);
    if (kernel->kernel && kernel->program)
    {
        if (clGetProgramInfo(kernel->program, CL_PROGRAM_BINARY_SIZES, sizeof(size), &size, NULL))
            size = 0;
        if (size && buffer && (params->size < size
                || clGetProgramInfo(kernel->program, CL_PROGRAM_BINARIES, sizeof(buffer), &buffer, NULL)))
            size = 0;
    }
    /* a build that went on in the background and has ended, before a dispatch made the kernel (kernel_ready()) */
    else if (kernel->job && kernel->job->context && build_job_done(kernel->job) && !kernel->job->err
            && kernel->job->binary)
    {
        size = kernel->job->binary_size;
        if (buffer && params->size >= size)
            memcpy(buffer, kernel->job->binary, size);
        else if (buffer)
            size = 0;
    }
    pthread_mutex_unlock(&cl_mutex);
    params->size = size;
    return STATUS_SUCCESS;
}

static NTSTATUS cl_release_kernel(void *args)
{
    const struct wined3d_cl_release_kernel_params *params = args;
    struct cl_kernel *kernel = (struct cl_kernel *)(ULONG_PTR)params->kernel;

    if (!kernel)
        return STATUS_SUCCESS;
    pthread_mutex_lock(&cl_mutex);
    batch_flush_users(kernel->ctx, NULL, kernel); /* WINESKIN */
    if (kernel->job)
        build_job_abandon(kernel->job);
    if (kernel->kernel)
        clReleaseKernel(kernel->kernel);
    if (kernel->program)
        clReleaseProgram(kernel->program);
    cl_context_release(kernel->ctx);
    pthread_mutex_unlock(&cl_mutex);
    free(kernel);
    return STATUS_SUCCESS;
}

/* WINESKIN_CL_STATS=1 prints, every 1000 dispatches, the time each part of a
 * dispatch took on average, in microseconds. */
enum cl_stat
{
    CL_STAT_ARGS,
    CL_STAT_WRITE,
    CL_STAT_GL_FLUSH,
    CL_STAT_ACQUIRE,
    CL_STAT_ENQUEUE,
    CL_STAT_RELEASE,
    CL_STAT_CL_FLUSH,
    CL_STAT_REGISTER,
    CL_STAT_COUNT
};

static uint64_t cl_stat_time[CL_STAT_COUNT], cl_stat_last;
static unsigned int cl_stat_dispatches, cl_stat_registers, cl_stat_host, cl_stat_gl_buffers;
static unsigned int cl_stat_batches;

static void cl_stat(enum cl_stat stat)
{
    uint64_t now;

    if (!cl_stats)
        return;
    now = mach_absolute_time();
    if (stat < CL_STAT_COUNT)
        cl_stat_time[stat] += now - cl_stat_last;
    cl_stat_last = now;
}

/* The event to time a command of type "type" by, or NULL. */
static cl_event *cl_prof_add_kernel(enum cl_prof_type type, unsigned int kernel, const size_t *global)
{
    if (cl_prof <= 0 || cl_prof_count == CL_PROF_MAX)
        return NULL;
    cl_prof_events[cl_prof_count].type = type;
    cl_prof_events[cl_prof_count].kernel = kernel;
    if (global)
        memcpy(cl_prof_events[cl_prof_count].global, global, sizeof(cl_prof_events[cl_prof_count].global));
    cl_prof_events[cl_prof_count].event = NULL;
    return &cl_prof_events[cl_prof_count++].event;
}

static cl_event *cl_prof_add(enum cl_prof_type type)
{
    return cl_prof_add_kernel(type, CL_PROF_KERNELS, NULL);
}

static void cl_prof_print(void)
{
    static const char *names[CL_PROF_COUNT] = {"write", "acquire", "kernel", "copy", "load", "release"};
    cl_ulong t[4], busy[CL_PROF_COUNT] = {0}, latency[CL_PROF_COUNT] = {0}, span = 0, batch_start = 0;
    unsigned int i, counts[CL_PROF_COUNT] = {0};
    char line[512];
    int len;

    for (i = 0; i < cl_prof_count; ++i)
    {
        cl_event event = cl_prof_events[i].event;
        enum cl_prof_type type = cl_prof_events[i].type;

        if (!event)
            continue;
        clWaitForEvents(1, &event);
        if (!clGetEventProfilingInfo(event, CL_PROFILING_COMMAND_QUEUED, sizeof(t[0]), &t[0], NULL)
                && !clGetEventProfilingInfo(event, CL_PROFILING_COMMAND_SUBMIT, sizeof(t[1]), &t[1], NULL)
                && !clGetEventProfilingInfo(event, CL_PROFILING_COMMAND_START, sizeof(t[2]), &t[2], NULL)
                && !clGetEventProfilingInfo(event, CL_PROFILING_COMMAND_END, sizeof(t[3]), &t[3], NULL))
        {
            ++counts[type];
            busy[type] += t[3] - t[2];
            if (type == CL_PROF_KERNEL && cl_prof_events[i].kernel < CL_PROF_KERNELS)
            {
                cl_prof_kernels[cl_prof_events[i].kernel].ns += t[3] - t[2];
                ++cl_prof_kernels[cl_prof_events[i].kernel].count;
                memcpy(cl_prof_kernels[cl_prof_events[i].kernel].global, cl_prof_events[i].global, sizeof(cl_prof_events[i].global));
            }
            latency[type] += t[2] - t[0];
            if (type == CL_PROF_ACQUIRE)
                batch_start = t[2];
            else if (type == CL_PROF_RELEASE && batch_start)
                span += t[3] - batch_start;
        }
        clReleaseEvent(event);
    }
    len = snprintf(line, sizeof(line), "CLPROF GPU per command (us), queued-to-start in brackets:");
    for (i = 0; i < CL_PROF_COUNT; ++i)
        len += snprintf(line + len, sizeof(line) - len, " %s %u x %.1f [%.1f]", names[i], counts[i],
                counts[i] ? busy[i] / 1000.0 / counts[i] : 0.0, counts[i] ? latency[i] / 1000.0 / counts[i] : 0.0);
    snprintf(line + len, sizeof(line) - len, "; batch span %.1f us, kernels %.1f ms in total\n",
            counts[CL_PROF_RELEASE] ? span / 1000.0 / counts[CL_PROF_RELEASE] : 0.0, busy[CL_PROF_KERNEL] / 1.0e6);
    fputs(line, stderr);
    /* The kernels that took the most time since the last report, and the global size of their last run. */
    for (len = 0; len < 12; ++len)
    {
        unsigned int best = CL_PROF_KERNELS;

        for (i = 0; i < CL_PROF_KERNELS; ++i)
            if (cl_prof_kernels[i].ns && (best == CL_PROF_KERNELS || cl_prof_kernels[i].ns > cl_prof_kernels[best].ns))
                best = i;
        if (best == CL_PROF_KERNELS)
            break;
        fprintf(stderr, "CLPROF kernel %u: %u x %.1f us, %.1f ms, last of %zux%zux%zu\n", best, cl_prof_kernels[best].count,
                cl_prof_kernels[best].ns / 1000.0 / cl_prof_kernels[best].count, cl_prof_kernels[best].ns / 1.0e6,
                cl_prof_kernels[best].global[0], cl_prof_kernels[best].global[1], cl_prof_kernels[best].global[2]);
        cl_prof_kernels[best].ns = cl_prof_kernels[best].count = 0;
    }
    memset(cl_prof_kernels, 0, sizeof(cl_prof_kernels));
    cl_prof_count = 0;
}

static void cl_stats_dispatch_done(void)
{
    static const char *names[CL_STAT_COUNT] = {"args", "write", "glFlush", "acquire", "enqueue", "release", "clFlush", "register"};
    mach_timebase_info_data_t tb;
    char line[512];
    unsigned int i, len;

    if (++cl_stat_dispatches < 1000)
        return;
    mach_timebase_info(&tb);
    len = snprintf(line, sizeof(line), "CLSTATS time per dispatch (us):");
    for (i = 0; i < CL_STAT_COUNT; ++i)
    {
        len += snprintf(line + len, sizeof(line) - len, " %s %.1f", names[i],
                cl_stat_time[i] * (double)tb.numer / tb.denom / 1000.0 / cl_stat_dispatches);
        cl_stat_time[i] = 0;
    }
    len += snprintf(line + len, sizeof(line) - len, "; per dispatch: batches %.2f, registers %.2f, host copies %.2f,"
            " buffers %.2f", cl_stat_batches / 1000.0, cl_stat_registers / 1000.0, cl_stat_host / 1000.0,
            cl_stat_gl_buffers / 1000.0);
    snprintf(line + len, sizeof(line) - len, "; host bytes per batch %.0f; waits %u in %.1f ms, ring waits %u in %.1f ms\n",
            cl_stat_batches ? (double)cl_stat_host_bytes / cl_stat_batches : 0.0,
            cl_stat_waits, cl_stat_wait_time * (double)tb.numer / tb.denom / 1.0e6,
            cl_stat_reserves, cl_stat_reserve_time * (double)tb.numer / tb.denom / 1.0e6);
    fputs(line, stderr);
    if (cl_prof > 0)
        cl_prof_print();
    cl_stat_dispatches = cl_stat_registers = cl_stat_host = cl_stat_gl_buffers = 0;
    cl_stat_batches = 0;
    cl_stat_waits = cl_stat_reserves = 0;
    cl_stat_wait_time = cl_stat_reserve_time = cl_stat_host_bytes = 0;
}

static unsigned int mem_hash(UINT32 name)
{
    return (name * 2654435761u) >> 22;
}

static UINT32 mem_type(const struct wined3d_cl_arg *arg)
{
    return arg->type == WINED3D_CL_ARG_GL_BUFFER ? WINED3D_CL_OBJECT_BUFFER : WINED3D_CL_OBJECT_TEXTURE;
}

/* The memory object of a registered OpenGL object, or NULL.
 *
 * A buffer's memory object reads what the buffer holds when it is acquired,
 * however the buffer was written since it was made (glBufferSubData(),
 * glBufferData(), a map that invalidates it; checked in Bit.Trip Rerunner by
 * reading 15800 such buffers through their memory object and through a new
 * one, and natively by ~/WineskinTests/d3d11tools/probe/clrename.c), so it
 * lives as long as the buffer. */
static struct cl_mem_entry *get_gl_entry(struct cl_device_context *ctx, UINT64 group, const struct wined3d_cl_arg *arg)
{
    UINT32 type = mem_type(arg);
    struct cl_mem_entry *entry;

    for (entry = ctx->mems[mem_hash(arg->gl_name) % CL_MEM_HASH_SIZE]; entry; entry = entry->next)
    {
        if (entry->group != group || entry->type != type || entry->name != arg->gl_name)
            continue;
        if (type == WINED3D_CL_OBJECT_BUFFER)
            return entry;
        if (entry->target == arg->gl_target && entry->level == arg->level)
            return entry;
    }
    return NULL;
}

static cl_mem get_gl_mem(struct cl_device_context *ctx, UINT64 group, const struct wined3d_cl_arg *arg)
{
    struct cl_mem_entry *entry = get_gl_entry(ctx, group, arg);

    return entry ? entry->mem : NULL;
}

/* WINESKIN: an image format as kernels decode it (WINED3D_CL_FORMAT_*) and the size of its texels, or
 * FALSE for a format they don't. */
static BOOL get_words_format(const cl_image_format *format, UINT32 *code, size_t *size)
{
    unsigned int count, bytes;

    switch (format->image_channel_order)
    {
        case CL_R: *code = 0; count = 1; break;
        case CL_RG: *code = 1; count = 2; break;
        case CL_RGBA: *code = 3; count = 4; break;
        case CL_BGRA: *code = 3 | WINED3D_CL_FORMAT_BGRA; count = 4; break;
        default: return FALSE;
    }
    switch (format->image_channel_data_type)
    {
        case CL_UNORM_INT8: *code |= WINED3D_CL_FORMAT_8 | WINED3D_CL_FORMAT_UNORM; bytes = 1; break;
        case CL_SNORM_INT8: *code |= WINED3D_CL_FORMAT_8 | WINED3D_CL_FORMAT_SNORM; bytes = 1; break;
        case CL_UNSIGNED_INT8: *code |= WINED3D_CL_FORMAT_8 | WINED3D_CL_FORMAT_UINT; bytes = 1; break;
        case CL_SIGNED_INT8: *code |= WINED3D_CL_FORMAT_8 | WINED3D_CL_FORMAT_SINT; bytes = 1; break;
        case CL_UNORM_INT16: *code |= WINED3D_CL_FORMAT_16 | WINED3D_CL_FORMAT_UNORM; bytes = 2; break;
        case CL_SNORM_INT16: *code |= WINED3D_CL_FORMAT_16 | WINED3D_CL_FORMAT_SNORM; bytes = 2; break;
        case CL_UNSIGNED_INT16: *code |= WINED3D_CL_FORMAT_16 | WINED3D_CL_FORMAT_UINT; bytes = 2; break;
        case CL_SIGNED_INT16: *code |= WINED3D_CL_FORMAT_16 | WINED3D_CL_FORMAT_SINT; bytes = 2; break;
        case CL_HALF_FLOAT: *code |= WINED3D_CL_FORMAT_16 | WINED3D_CL_FORMAT_FLOAT; bytes = 2; break;
        case CL_UNSIGNED_INT32: *code |= WINED3D_CL_FORMAT_32 | WINED3D_CL_FORMAT_UINT; bytes = 4; break;
        case CL_SIGNED_INT32: *code |= WINED3D_CL_FORMAT_32 | WINED3D_CL_FORMAT_SINT; bytes = 4; break;
        case CL_FLOAT: *code |= WINED3D_CL_FORMAT_32 | WINED3D_CL_FORMAT_FLOAT; bytes = 4; break;
        default: return FALSE;
    }
    *size = count * bytes;
    return TRUE;
}

/* WINESKIN: marks every tile of a buffer of texels unwritten (WINED3D_CL_TILE_*). */
static void clear_tile_map(struct cl_device_context *ctx, const struct cl_mem_entry *entry)
{
    static const cl_uchar zero;
    cl_int err;

    if ((err = clEnqueueFillBuffer(ctx->queue, entry->words, &zero, sizeof(zero), entry->tile_info[7],
            entry->tiles[0] * entry->tiles[1] * entry->tiles[2], 0, NULL, NULL)))
        ERR("Failed to clear a tile map, error %d.\n", err);
}

/* WINESKIN: the buffer of an image's texels (WINED3D_CL_ARG_GL_TEXTURE_WORDS), made the first time it
 * is needed. */
static cl_int get_words(struct cl_device_context *ctx, struct cl_mem_entry *entry, BOOL atomic)
{
    size_t element = 0, width = 0, height = 0, depth = 0, layers = 0, size;
    cl_mem_object_type type = 0;
    cl_image_format format;
    cl_int err;

    if (entry->words)
        return atomic && entry->words_element != 4 ? CL_IMAGE_FORMAT_NOT_SUPPORTED : CL_SUCCESS;
    if ((err = clGetImageInfo(entry->mem, CL_IMAGE_FORMAT, sizeof(format), &format, NULL))
            || (err = clGetImageInfo(entry->mem, CL_IMAGE_ELEMENT_SIZE, sizeof(element), &element, NULL))
            || (err = clGetImageInfo(entry->mem, CL_IMAGE_WIDTH, sizeof(width), &width, NULL))
            || (err = clGetImageInfo(entry->mem, CL_IMAGE_HEIGHT, sizeof(height), &height, NULL))
            || (err = clGetImageInfo(entry->mem, CL_IMAGE_DEPTH, sizeof(depth), &depth, NULL))
            || (err = clGetImageInfo(entry->mem, CL_IMAGE_ARRAY_SIZE, sizeof(layers), &layers, NULL))
            || (err = clGetMemObjectInfo(entry->mem, CL_MEM_TYPE, sizeof(type), &type, NULL)))
        return err;
    if (!get_words_format(&format, &entry->words_format, &size) || size != element || (atomic && element != 4))
    {
        FIXME("No texel buffer for an image of %zu-byte texels, order %#x, type %#x%s.\n", element,
                format.image_channel_order, format.image_channel_data_type, atomic ? ", for atomics" : "");
        return CL_IMAGE_FORMAT_NOT_SUPPORTED;
    }
    entry->words_element = element;
    entry->words_region[0] = width;
    entry->words_region[1] = 1;
    entry->words_region[2] = 1;
    switch (type)
    {
        case CL_MEM_OBJECT_IMAGE1D_ARRAY: entry->words_region[1] = layers; break;
        case CL_MEM_OBJECT_IMAGE2D: entry->words_region[1] = height; break;
        case CL_MEM_OBJECT_IMAGE2D_ARRAY: entry->words_region[1] = height; entry->words_region[2] = layers; break;
        case CL_MEM_OBJECT_IMAGE3D: entry->words_region[1] = height; entry->words_region[2] = depth; break;
        default: break;
    }
    /* The tile map, after the texels (WINED3D_CL_TILE_*). */
    entry->tile_info[0] = width;
    entry->tile_info[1] = 1;
    entry->tile_info[2] = 1;
    entry->tile_info[3] = 1;
    entry->tile_info[6] = entry->words_format;
    entry->tile_group[0] = entry->tile_group[1] = WINED3D_CL_TILE_GROUP_2D;
    entry->tile_group[2] = 1;
    entry->tiles[0] = (width + (1u << WINED3D_CL_TILE_SHIFT_2D) - 1) >> WINED3D_CL_TILE_SHIFT_2D;
    entry->tiles[1] = (height + (1u << WINED3D_CL_TILE_SHIFT_2D) - 1) >> WINED3D_CL_TILE_SHIFT_2D;
    entry->tiles[2] = 1;
    switch (type)
    {
        case CL_MEM_OBJECT_IMAGE1D:
        case CL_MEM_OBJECT_IMAGE1D_ARRAY:
            entry->tile_group[0] = WINED3D_CL_TILE_GROUP_1D;
            entry->tile_group[1] = 1;
            entry->tiles[0] = (width + (1u << WINED3D_CL_TILE_SHIFT_1D) - 1) >> WINED3D_CL_TILE_SHIFT_1D;
            entry->tiles[1] = 1;
            if (type == CL_MEM_OBJECT_IMAGE1D_ARRAY)
                entry->tile_info[2] = entry->tiles[2] = layers;
            break;
        case CL_MEM_OBJECT_IMAGE2D_ARRAY:
            entry->tile_info[1] = height;
            entry->tile_info[2] = entry->tiles[2] = layers;
            break;
        case CL_MEM_OBJECT_IMAGE3D:
            entry->tile_info[1] = height;
            entry->tile_info[2] = depth;
            entry->tiles[0] = (width + (1u << WINED3D_CL_TILE_SHIFT_3D) - 1) >> WINED3D_CL_TILE_SHIFT_3D;
            entry->tiles[1] = (height + (1u << WINED3D_CL_TILE_SHIFT_3D) - 1) >> WINED3D_CL_TILE_SHIFT_3D;
            entry->tiles[2] = (depth + (1u << WINED3D_CL_TILE_SHIFT_3D) - 1) >> WINED3D_CL_TILE_SHIFT_3D;
            break;
        default:
            entry->tile_info[1] = height;
            break;
    }
    size = element * entry->words_region[0] * entry->words_region[1] * entry->words_region[2];
    size = (size + 15) & ~(size_t)15;
    entry->tile_info[7] = size;
    entry->words = clCreateBuffer(ctx->context, CL_MEM_READ_WRITE,
            size + entry->tiles[0] * entry->tiles[1] * entry->tiles[2], NULL, &err);
    if (!err)
        clear_tile_map(ctx, entry);
    entry->words_current = FALSE;
    TRACE("Words of image %p: %zux%zux%zu, buffer %p, %zux%zux%zu tiles, error %d.\n", entry->mem, entry->words_region[0],
            entry->words_region[1], entry->words_region[2], entry->words, entry->tiles[0], entry->tiles[1],
            entry->tiles[2], err);
    return err;
}

/* The host OpenGL's query for the texture bound to the target an image
 * target belongs to. */
static GLenum texture_binding_query(GLenum target)
{
    switch (target)
    {
        case 0x0de0 /* GL_TEXTURE_1D */: return 0x8068;
        case 0x0de1 /* GL_TEXTURE_2D */: return 0x8069;
        case 0x806f /* GL_TEXTURE_3D */: return 0x806a;
        case 0x84f5 /* GL_TEXTURE_RECTANGLE */: return 0x84f6;
        case 0x8c18 /* GL_TEXTURE_1D_ARRAY */: return 0x8c1c;
        case 0x8c1a /* GL_TEXTURE_2D_ARRAY */: return 0x8c1d;
        case 0x9100 /* GL_TEXTURE_2D_MULTISAMPLE */: return 0x9104;
        case 0x9102 /* GL_TEXTURE_2D_MULTISAMPLE_ARRAY */: return 0x9105;
        case 0x9009 /* GL_TEXTURE_CUBE_MAP_ARRAY */: return 0x900a;
        default:
            if (target >= 0x8515 && target <= 0x851a) /* cube map faces */
                return 0x8514;
            return 0;
    }
}

static NTSTATUS cl_register(void *args)
{
    const struct wined3d_cl_register_params *params = args;
    struct cl_mem_entry *entry, **bucket;
    struct cl_device_context *ctx;
    GLint host_name = 0;
    uint64_t start = 0;
    GLenum query;
    cl_int err;
    cl_mem mem;

    if (cl_stats > 0)
        start = mach_absolute_time();
    pthread_mutex_lock(&cl_mutex);
    if (!(ctx = get_device_context()))
    {
        pthread_mutex_unlock(&cl_mutex);
        return STATUS_NOT_SUPPORTED;
    }

    query = params->type == WINED3D_CL_OBJECT_BUFFER ? 0x8f36 /* GL_COPY_READ_BUFFER_BINDING */
            : texture_binding_query(params->target);
    if (query)
        glGetIntegerv(query, &host_name);
    if (!host_name)
    {
        pthread_mutex_unlock(&cl_mutex);
        ERR("No host name for %s %u (target %#x).\n",
                params->type == WINED3D_CL_OBJECT_BUFFER ? "buffer" : "texture", params->name, params->target);
        return STATUS_INVALID_PARAMETER;
    }

    if (params->type == WINED3D_CL_OBJECT_BUFFER)
        mem = clCreateFromGLBuffer(ctx->context, CL_MEM_READ_WRITE, host_name, &err);
    else
        mem = clCreateFromGLTexture(ctx->context, CL_MEM_READ_WRITE, params->target, params->level, host_name, &err);
    if (!mem)
    {
        pthread_mutex_unlock(&cl_mutex);
        WARN("Failed to share %s %u (host name %u, target %#x, level %u), error %d.\n",
                params->type == WINED3D_CL_OBJECT_BUFFER ? "buffer" : "texture", params->name,
                (unsigned int)host_name, params->target, params->level, err);
        return STATUS_UNSUCCESSFUL;
    }
    TRACE("Created OpenCL memory %p for %s %u of group %#llx (host name %u), target %#x, level %u.\n", mem,
            params->type == WINED3D_CL_OBJECT_BUFFER ? "buffer" : "texture", params->name,
            (unsigned long long)params->group, (unsigned int)host_name, params->target, params->level);

    /* if (!(entry = malloc(sizeof(*entry)))) */
    if (!(entry = calloc(1, sizeof(*entry)))) /* WINESKIN: the word buffer starts out none */
    {
        clReleaseMemObject(mem);
        pthread_mutex_unlock(&cl_mutex);
        return STATUS_NO_MEMORY;
    }
    entry->group = params->group;
    entry->type = params->type;
    entry->name = params->name;
    entry->target = params->target;
    entry->level = params->level;
    entry->host_name = host_name;
    entry->mem = mem;
    bucket = &ctx->mems[mem_hash(params->name) % CL_MEM_HASH_SIZE];
    entry->next = *bucket;
    *bucket = entry;
    cl_context_add_group(ctx, params->group);
    if (start)
    {
        ++cl_stat_registers;
        cl_stat_time[CL_STAT_REGISTER] += mach_absolute_time() - start;
    }
    pthread_mutex_unlock(&cl_mutex);
    return STATUS_SUCCESS;
}

static cl_mem get_null_image(struct cl_device_context *ctx, UINT32 image_type, UINT32 channel, cl_int *err)
{
    static const UINT32 zero[4];
    struct cl_null_image *entry;
    cl_image_format format;
    cl_image_desc desc;
    cl_mem mem;

    for (entry = ctx->null_images; entry; entry = entry->next)
    {
        if (entry->image_type == image_type && entry->channel == channel)
            return entry->mem;
    }

    memset(&desc, 0, sizeof(desc));
    switch (image_type)
    {
        case WINED3D_CL_IMAGE_1D: desc.image_type = CL_MEM_OBJECT_IMAGE1D; break;
        case WINED3D_CL_IMAGE_1D_ARRAY: desc.image_type = CL_MEM_OBJECT_IMAGE1D_ARRAY; break;
        case WINED3D_CL_IMAGE_2D_ARRAY: desc.image_type = CL_MEM_OBJECT_IMAGE2D_ARRAY; break;
        case WINED3D_CL_IMAGE_3D: desc.image_type = CL_MEM_OBJECT_IMAGE3D; break;
        case WINED3D_CL_IMAGE_2D: desc.image_type = CL_MEM_OBJECT_IMAGE2D; break;
        default:
            *err = CL_INVALID_IMAGE_DESCRIPTOR;
            ERR("No null image of type %u.\n", image_type);
            return NULL;
    }
    desc.image_width = 1;
    desc.image_height = 1;
    desc.image_depth = 1;
    desc.image_array_size = 1;
    format.image_channel_order = CL_RGBA;
    switch (channel)
    {
        case WINED3D_CL_CHANNEL_INT: format.image_channel_data_type = CL_SIGNED_INT32; break;
        case WINED3D_CL_CHANNEL_UINT: format.image_channel_data_type = CL_UNSIGNED_INT32; break;
        /* A depth image is declared as a colour image (shader_cl_image_type()), and this device
         * makes no CL_DEPTH images of these types: the stand-in is a float image. */
        default: format.image_channel_data_type = CL_FLOAT; break;
    }
    if (!(mem = clCreateImage(ctx->context, CL_MEM_READ_WRITE | CL_MEM_COPY_HOST_PTR,
            &format, &desc, (void *)zero, err)))
    {
        ERR("Failed to create a null image of type %u, channel %u, error %d.\n", image_type, channel, *err);
        return NULL;
    }
    if (!(entry = malloc(sizeof(*entry))))
    {
        clReleaseMemObject(mem);
        return NULL;
    }
    entry->image_type = image_type;
    entry->channel = channel;
    entry->mem = mem;
    entry->next = ctx->null_images;
    ctx->null_images = entry;
    return mem;
}

static cl_sampler get_sampler(struct cl_device_context *ctx, const struct wined3d_cl_sampler_desc *desc, cl_int *err)
{
    struct cl_sampler_entry *entry;
    cl_addressing_mode address;
    cl_sampler sampler;

    for (entry = ctx->samplers; entry; entry = entry->next)
    {
        if (!memcmp(&entry->desc, desc, sizeof(*desc)))
            return entry->sampler;
    }

    /* enum wined3d_texture_address; OpenCL has no "mirror once". */
    switch (desc->address_mode)
    {
        case 1: address = CL_ADDRESS_REPEAT; break;
        case 2: address = CL_ADDRESS_MIRRORED_REPEAT; break;
        case 4: address = CL_ADDRESS_CLAMP; break;
        default: address = CL_ADDRESS_CLAMP_TO_EDGE; break;
    }
    if (!(sampler = clCreateSampler(ctx->context, CL_TRUE, address,
            desc->linear ? CL_FILTER_LINEAR : CL_FILTER_NEAREST, err)))
    {
        ERR("Failed to create a sampler (address %u, linear %u), error %d.\n",
                desc->address_mode, desc->linear, *err);
        return NULL;
    }
    if (!(entry = malloc(sizeof(*entry))))
    {
        clReleaseSampler(sampler);
        return NULL;
    }
    entry->desc = *desc;
    entry->sampler = sampler;
    entry->next = ctx->samplers;
    ctx->samplers = entry;
    return sampler;
}

/* Room for "size" bytes of WINED3D_CL_ARG_HOST_DATA copies; see struct cl_batch_state. */
static BOOL host_reserve(struct cl_device_context *ctx, struct cl_batch_state *b, size_t size, size_t *pos)
{
    unsigned int segment, next;
    cl_int err;

    if (size > CL_HOST_SEGMENT_SIZE)
        return FALSE;
    if (!b->host_ring)
    {
        if (!(b->host_staging = malloc(CL_HOST_RING_SIZE)))
            return FALSE;
        if (!(b->host_ring = clCreateBuffer(ctx->context, CL_MEM_READ_ONLY, CL_HOST_RING_SIZE, NULL, &err)))
        {
            ERR("Failed to create a buffer for constant data, error %d.\n", err);
            free(b->host_staging);
            b->host_staging = NULL;
            return FALSE;
        }
        b->host_pos = 0;
        b->host_segment = 0;
    }

    segment = b->host_segment;
    if (b->host_pos + size > (segment + 1) * (size_t)CL_HOST_SEGMENT_SIZE)
    {
        next = (segment + 1) % CL_HOST_RING_SEGMENTS;
        if (b->host_markers[segment])
            clReleaseEvent(b->host_markers[segment]);
        if ((err = clEnqueueMarkerWithWaitList(ctx->queue, 0, NULL, &b->host_markers[segment])))
        {
            ERR("Failed to enqueue a marker, error %d.\n", err);
            b->host_markers[segment] = NULL;
            clFinish(ctx->queue);
        }
        if (b->host_markers[next])
        {
            uint64_t stat_start = cl_stats > 0 ? mach_absolute_time() : 0;

            clWaitForEvents(1, &b->host_markers[next]);
            if (stat_start)
            {
                ++cl_stat_reserves;
                cl_stat_reserve_time += mach_absolute_time() - stat_start;
            }
            clReleaseEvent(b->host_markers[next]);
            b->host_markers[next] = NULL;
        }
        b->host_segment = next;
        b->host_pos = next * (size_t)CL_HOST_SEGMENT_SIZE;
    }
    *pos = b->host_pos;
    b->host_pos += size;
    return TRUE;
}

/* WINESKIN: copies words back to their image (struct cl_words_copy), which OpenCL must hold (acquired). */
/* WINESKIN: puts words back into their image: the tiles the map marks written, with the store kernel
 * (WINED3D_CL_TILE_*). Without one, and for signed normalised texels (whose -128 or -32768 a kernel's image
 * write would make -127 or -32767), all of them go back. */
static void store_words(struct cl_device_context *ctx, const struct cl_mem_entry *entry)
{
    const struct cl_kernel *kernel = (const struct cl_kernel *)(ULONG_PTR)entry->store_kernel;
    static const size_t origin[3];
    size_t global[3];
    unsigned int i;
    cl_int err;

    if (kernel && kernel->kernel && (entry->words_format & (7u << 4)) != WINED3D_CL_FORMAT_SNORM)
    {
        for (i = 0; i < 3; ++i)
            global[i] = entry->tiles[i] * entry->tile_group[i];
        if (!(err = clSetKernelArg(kernel->kernel, 0, sizeof(cl_mem), &entry->words))
                && !(err = clSetKernelArg(kernel->kernel, 1, sizeof(cl_mem), &entry->mem))
                && !(err = clSetKernelArg(kernel->kernel, 2, sizeof(entry->tile_info), entry->tile_info))
                && !(err = clEnqueueNDRangeKernel(ctx->queue, kernel->kernel, 3, NULL, global, entry->tile_group,
                0, NULL, cl_prof_add(CL_PROF_COPY))))
            return;
        ERR("Failed to store the written tiles of words, error %d.\n", err);
    }
    if ((err = clEnqueueCopyBufferToImage(ctx->queue, entry->words, entry->mem, 0, origin, entry->words_region,
            0, NULL, cl_prof_add(CL_PROF_COPY))))
        ERR("Failed to copy words back to their image, error %d.\n", err);
    else
        clear_tile_map(ctx, entry);
}

/* WINESKIN: the index of an entry in the batch's dirty_words; dirty_count if it isn't there. */
static unsigned int dirty_index(const struct cl_batch_state *b, const struct cl_mem_entry *entry)
{
    unsigned int i;

    for (i = 0; i < b->dirty_count && b->dirty_words[i] != entry; ++i)
        ;
    return i;
}

/* WINESKIN: the words of an entry whose memory objects go are no longer newer than anything. */
static void forget_dirty_words(struct cl_device_context *ctx, const struct cl_mem_entry *entry)
{
    struct cl_batch_state *b;
    unsigned int i;

    for (b = ctx->batches; b; b = b->next)
    {
        if ((i = dirty_index(b, entry)) < b->dirty_count)
            b->dirty_words[i] = b->dirty_words[--b->dirty_count];
    }
}

/* OpenGL commands issued after the batch's release must see its results. WINESKIN_CL_SYNC=1 waits for every
 * batch, to tell ordering faults from others. */
static void batch_sync(struct cl_device_context *ctx)
{
    static int force_sync = -1;

    if (force_sync < 0)
        force_sync = getenv("WINESKIN_CL_SYNC") != NULL;
    if (force_sync || !ctx->implicit_sync)
    {
        cl_finish_bounded(ctx, "batch without implicit sync", FALSE);
        ctx->pending = FALSE;
    }
    else
    {
        clFlush(ctx->queue);
        ctx->pending = TRUE;
    }
}

/* Enqueues the open batch's kernels; see struct cl_batch_state. Called with
 * cl_mutex held, on the thread whose OpenGL context issued the commands the
 * kernels must follow. */
static void batch_flush(struct cl_device_context *ctx, struct cl_batch_state *b)
{
    const struct cl_batch_dispatch *dispatch;
    unsigned int i, j, k; /* WINESKIN: k */
    cl_int err;

    /* Objects and copies count only with a dispatch that uses them. */
    if (!b->batch_count)
    {
        b->batch_arg_count = 0;
        b->batch_object_count = 0;
        b->batch_host_start = b->batch_host_end = 0;
        return;
    }
    /* WINESKIN: nothing new reaches the GPU of a process being terminated (cl_terminate_drain) */
    if (__atomic_load_n(&cl_draining, __ATOMIC_SEQ_CST))
    {
        b->batch_count = 0;
        b->batch_copy_count = 0; /* WINESKIN */
        b->batch_arg_count = 0;
        b->batch_object_count = 0;
        b->batch_host_start = b->batch_host_end = 0;
        return;
    }

    cl_stat(CL_STAT_COUNT);
    cl_stat_host_bytes += b->batch_host_end - b->batch_host_start;
    if (b->batch_host_end > b->batch_host_start
            && (err = clEnqueueWriteBuffer(ctx->queue, b->host_ring, CL_FALSE, b->batch_host_start,
            b->batch_host_end - b->batch_host_start, b->host_staging + b->batch_host_start, 0, NULL,
            cl_prof_add(CL_PROF_WRITE))))
        ERR("Failed to write constant data, error %d.\n", err);
    cl_stat(CL_STAT_WRITE);

    /* The kernels must run after the OpenGL commands issued so far, and
     * OpenGL commands issued later must see their results; see implicit_sync. */
    if (ctx->implicit_sync)
        glFlush();
    else
        glFinish();
    cl_stat(CL_STAT_GL_FLUSH);
    /* A failed acquire acquires none of the objects: kernels using them would run on OpenGL objects
     * OpenCL doesn't hold, so the batch is dropped. */
    if (b->batch_object_count && (err = clEnqueueAcquireGLObjects(ctx->queue,
            b->batch_object_count, b->batch_objects, 0, NULL, cl_prof_add(CL_PROF_ACQUIRE))))
    {
        ERR("Failed to acquire OpenGL objects, error %d; %u dispatches dropped.\n", err, b->batch_count);
        /* WINESKIN: the dropped loads leave the words as they were; newer words stay current */
        for (i = 0; i < b->batch_copy_count; ++i)
        {
            if (dirty_index(b, b->batch_copies[i].entry) == b->dirty_count)
                b->batch_copies[i].entry->words_current = FALSE;
        }
        b->batch_count = 0;
        b->batch_copy_count = 0; /* WINESKIN */
        b->batch_arg_count = 0;
        b->batch_object_count = 0;
        b->batch_host_start = b->batch_host_end = 0;
        return;
    }
    cl_stat(CL_STAT_ACQUIRE);

    for (i = 0; i < b->batch_count; ++i)
    {
        dispatch = &b->batch[i];
        for (j = 0; j < dispatch->arg_count; ++j)
        {
            const struct cl_batch_arg *arg = &b->batch_args[dispatch->arg_start + j];

            if ((err = clSetKernelArg(dispatch->kernel->kernel, j, arg->size, arg->data)))
                ERR("Failed to set argument %u, error %d.\n", j, err);
        }
        /* WINESKIN: see struct cl_words_copy. Words newer than their image go back to it before a
         * kernel that uses the image itself, or that loads the words anew; the kernel holds the image. */
        for (k = 0; k < b->dirty_count; )
        {
            const struct cl_mem_entry *entry = b->dirty_words[k];
            BOOL store = FALSE;

            for (j = 0; j < dispatch->arg_count && !store; ++j)
            {
                const struct cl_batch_arg *arg = &b->batch_args[dispatch->arg_start + j];

                store = arg->size == sizeof(cl_mem) && !memcmp(arg->data, &entry->mem, sizeof(cl_mem));
            }
            for (j = 0; j < dispatch->copy_count && !store; ++j)
            {
                const struct cl_words_copy *copy = &b->batch_copies[dispatch->copy_start + j];

                store = copy->load && copy->image == entry->mem;
            }
            if (store)
            {
                store_words(ctx, entry);
                b->dirty_words[k] = b->dirty_words[--b->dirty_count];
            }
            else
                ++k;
        }
        for (j = 0; j < dispatch->copy_count; ++j)
        {
            const struct cl_words_copy *copy = &b->batch_copies[dispatch->copy_start + j];
            static const size_t origin[3];

            if (copy->load && (err = clEnqueueCopyImageToBuffer(ctx->queue, copy->image, copy->words, origin,
                    copy->region, 0, 0, NULL, cl_prof_add(CL_PROF_LOAD))))
                ERR("Failed to copy an image to its words, error %d.\n", err);
        }
        if ((err = clEnqueueNDRangeKernel(ctx->queue, dispatch->kernel->kernel, 3, NULL,
                dispatch->global, dispatch->local, 0, NULL,
                cl_prof_add_kernel(CL_PROF_KERNEL, dispatch->kernel->number, dispatch->global))))
            ERR("Failed to enqueue the kernel (global %zux%zux%zu, local %zux%zux%zu), error %d.\n",
                    dispatch->global[0], dispatch->global[1], dispatch->global[2],
                    dispatch->local[0], dispatch->local[1], dispatch->local[2], err);
        /* WINESKIN: see struct cl_words_copy; with no room to keep an entry, its words go back now */
        for (j = 0; j < dispatch->copy_count; ++j)
        {
            struct cl_mem_entry *entry = b->batch_copies[dispatch->copy_start + j].entry;

            if (!b->batch_copies[dispatch->copy_start + j].write || dirty_index(b, entry) < b->dirty_count)
                continue;
            if (b->dirty_count < ARRAY_SIZE(b->dirty_words))
                b->dirty_words[b->dirty_count++] = entry;
            else
                store_words(ctx, entry);
        }
    }
    cl_stat(CL_STAT_ENQUEUE);

    if (b->batch_object_count && (err = clEnqueueReleaseGLObjects(ctx->queue,
            b->batch_object_count, b->batch_objects, 0, NULL, cl_prof_add(CL_PROF_RELEASE))))
        ERR("Failed to release OpenGL objects, error %d.\n", err);
    cl_stat(CL_STAT_RELEASE);

    batch_sync(ctx);
    cl_stat(CL_STAT_CL_FLUSH);
    ++cl_stat_batches;

    b->batch_count = 0;

    b->batch_copy_count = 0; /* WINESKIN */
    b->batch_arg_count = 0;
    b->batch_object_count = 0;
    b->batch_host_start = b->batch_host_end = 0;
}

static BOOL host_fits(const struct cl_batch_state *b, size_t size)
{
    return b->host_ring && b->host_pos + size <= (b->host_segment + 1) * (size_t)CL_HOST_SEGMENT_SIZE;
}

/* Adds a dispatch to the open batch, and enqueues the batch unless the
 * dispatch asks to wait for more. */
static NTSTATUS cl_dispatch(void *args)
{
    const struct wined3d_cl_dispatch_params *params = args;
    struct cl_kernel *kernel = (struct cl_kernel *)(ULONG_PTR)params->kernel;
    struct wined3d_cl_arg *cl_args = (struct wined3d_cl_arg *)(ULONG_PTR)params->args;
    size_t host_size = 0, host_start = 0, host_pos = 0, host_offset = 0;
    unsigned int i, j, object_args = 0, old_object_count;
    unsigned int words_args = 0, old_copy_count; /* WINESKIN */
    size_t old_host_start, old_host_end;
    struct cl_batch_dispatch *dispatch;
    struct cl_device_context *ctx;
    struct cl_batch_state *b; /* WINESKIN */
    NTSTATUS status = STATUS_SUCCESS;
    struct cl_batch_arg *value;
    cl_sampler sampler;
    cl_int err;
    cl_mem mem;

    if (!kernel)
        return STATUS_INVALID_PARAMETER;
    ctx = kernel->ctx;

    pthread_mutex_lock(&cl_mutex);

    if (ctx->released)
    {
        pthread_mutex_unlock(&cl_mutex);
        WARN("The kernel's OpenCL context is released.\n");
        return STATUS_INVALID_PARAMETER;
    }

    /* A kernel still building, or whose build failed, runs nothing. */
    if (!kernel_ready(kernel))
    {
        pthread_mutex_unlock(&cl_mutex);
        return STATUS_PENDING;
    }

    if (!(b = get_batch_state(ctx, params->group, TRUE))) /* WINESKIN */
    {
        pthread_mutex_unlock(&cl_mutex);
        return STATUS_NO_MEMORY;
    }

    if (cl_stats < 0)
        cl_stats = !!getenv("WINESKIN_CL_STATS");
    cl_stat(CL_STAT_COUNT);

    /* Every OpenGL object must be registered before any argument is set. */
    for (i = 0; i < params->arg_count; ++i)
    {
        struct wined3d_cl_arg *arg = &cl_args[i];

        arg->status = 0;
        if (arg->type == WINED3D_CL_ARG_GL_BUFFER || arg->type == WINED3D_CL_ARG_GL_TEXTURE
                || arg->type == WINED3D_CL_ARG_GL_TEXTURE_WORDS) /* WINESKIN */
        {
            ++object_args;
            if (arg->type == WINED3D_CL_ARG_GL_TEXTURE_WORDS) ++words_args;
            if (!get_gl_mem(ctx, params->group, arg))
            {
                arg->status = WINED3D_CL_UNREGISTERED;
                status = STATUS_OBJECT_NAME_NOT_FOUND;
            }
        }
        else if (arg->type == WINED3D_CL_ARG_HOST_DATA)
        {
            host_size += (arg->size + CL_HOST_ALIGN - 1) & ~(size_t)(CL_HOST_ALIGN - 1);
        }
    }
    if (status)
    {
        pthread_mutex_unlock(&cl_mutex);
        return status;
    }

    /* Room in the batch, and for the copies in the segment of host_ring the
     * batch's copies are in. */
    if (b->batch_count && (b->batch_count == CL_BATCH_MAX_DISPATCHES
            || b->batch_arg_count + params->arg_count > CL_BATCH_MAX_ARGS
            || b->batch_object_count + object_args > CL_BATCH_MAX_OBJECTS
            || b->batch_copy_count + words_args > CL_BATCH_MAX_COPIES /* WINESKIN */
            || (host_size && b->batch_host_end > b->batch_host_start && !host_fits(b, host_size))))
        batch_flush(ctx, b);
    if (params->arg_count > CL_BATCH_MAX_ARGS || object_args > CL_BATCH_MAX_OBJECTS
            || words_args > CL_BATCH_MAX_COPIES) /* WINESKIN */
    {
        pthread_mutex_unlock(&cl_mutex);
        ERR("Too many arguments (%u).\n", params->arg_count);
        return STATUS_INVALID_PARAMETER;
    }
    if (!b->batch && (!(b->batch = malloc(CL_BATCH_MAX_DISPATCHES * sizeof(*b->batch)))
            || !(b->batch_args = malloc(CL_BATCH_MAX_ARGS * sizeof(*b->batch_args)))))
    {
        free(b->batch);
        b->batch = NULL;
        pthread_mutex_unlock(&cl_mutex);
        return STATUS_NO_MEMORY;
    }
    /* What the batch holds without this dispatch, to which a dispatch that fails returns it: a
     * memory object it added could be released (cl_forget()) before the batch is enqueued. */
    old_object_count = b->batch_object_count;
    old_copy_count = b->batch_copy_count; /* WINESKIN */
    old_host_start = b->batch_host_start;
    old_host_end = b->batch_host_end;
    if (host_size)
    {
        if (!host_reserve(ctx, b, host_size, &host_start))
        {
            pthread_mutex_unlock(&cl_mutex);
            return STATUS_NO_MEMORY;
        }
        if (b->batch_host_end == b->batch_host_start)
            b->batch_host_start = host_start;
        b->batch_host_end = host_start + host_size;
    }
    host_pos = host_start;

    for (i = 0; i < params->arg_count; ++i)
    {
        struct wined3d_cl_arg *arg = &cl_args[i];

        value = &b->batch_args[b->batch_arg_count + i];
        value->size = sizeof(cl_mem);
        err = CL_SUCCESS;
        switch (arg->type)
        {
            case WINED3D_CL_ARG_VALUE:
                if (arg->size > sizeof(value->data))
                {
                    err = CL_INVALID_ARG_SIZE;
                    break;
                }
                value->size = arg->size;
                memcpy(value->data, arg->data, arg->size);
                if (i && cl_args[i - 1].type == WINED3D_CL_ARG_HOST_DATA && arg->size >= sizeof(UINT32))
                {
                    UINT32 offset;

                    memcpy(&offset, arg->data, sizeof(offset));
                    offset += host_offset;
                    memcpy(value->data, &offset, sizeof(offset));
                }
                /* WINESKIN: see WINED3D_CL_ARG_GL_TEXTURE_WORDS */
                if (i && cl_args[i - 1].type == WINED3D_CL_ARG_GL_TEXTURE_WORDS && arg->size == 8 * sizeof(UINT32))
                {
                    const struct cl_mem_entry *entry = get_gl_entry(ctx, params->group, &cl_args[i - 1]);

                    memcpy(value->data + 6 * sizeof(UINT32), &entry->words_format, sizeof(entry->words_format));
                    memcpy(value->data + 7 * sizeof(UINT32), &entry->tile_info[7], sizeof(entry->tile_info[7]));
                }
                break;

            case WINED3D_CL_ARG_HOST_DATA:
            {
                UINT64 ptr;

                memcpy(&ptr, arg->data, sizeof(ptr));
                memcpy(b->host_staging + host_pos, (const void *)(ULONG_PTR)ptr, arg->size);
                host_offset = host_pos;
                host_pos += (arg->size + CL_HOST_ALIGN - 1) & ~(size_t)(CL_HOST_ALIGN - 1);
                memcpy(value->data, &b->host_ring, sizeof(cl_mem));
                ++cl_stat_host;
                break;
            }

            case WINED3D_CL_ARG_GL_BUFFER:
            case WINED3D_CL_ARG_GL_TEXTURE:
                mem = get_gl_mem(ctx, params->group, arg);
                for (j = 0; j < b->batch_object_count; ++j)
                {
                    if (b->batch_objects[j] == mem)
                        break;
                }
                if (j == b->batch_object_count)
                    b->batch_objects[b->batch_object_count++] = mem;
                memcpy(value->data, &mem, sizeof(mem));
                if (arg->type == WINED3D_CL_ARG_GL_BUFFER)
                    ++cl_stat_gl_buffers;
                break;

            /* WINESKIN: see struct cl_words_copy */
            case WINED3D_CL_ARG_GL_TEXTURE_WORDS:
            {
                struct cl_mem_entry *entry = get_gl_entry(ctx, params->group, arg);
                struct wined3d_cl_texture_words words;
                struct cl_words_copy *copy;

                memcpy(&words, arg->data, sizeof(words));
                if ((err = get_words(ctx, entry, words.atomic)))
                    break;
                if (words.store_kernel)
                    entry->store_kernel = words.store_kernel;
                for (j = 0; j < b->batch_object_count; ++j)
                {
                    if (b->batch_objects[j] == entry->mem)
                        break;
                }
                if (j == b->batch_object_count)
                    b->batch_objects[b->batch_object_count++] = entry->mem;
                copy = &b->batch_copies[b->batch_copy_count++];
                copy->entry = entry;
                copy->image = entry->mem;
                copy->words = entry->words;
                memcpy(copy->region, entry->words_region, sizeof(copy->region));
                copy->load = !entry->words_current || entry->words_serial != words.serial_before;
                copy->write = !words.read_only;
                entry->words_serial = words.serial_after;
                entry->words_current = TRUE;
                memcpy(value->data, &entry->words, sizeof(cl_mem));
                break;
            }

            case WINED3D_CL_ARG_NULL_BUFFER:
                memcpy(value->data, &ctx->null_buffer, sizeof(cl_mem));
                break;

            case WINED3D_CL_ARG_NULL_IMAGE:
                if (!(mem = get_null_image(ctx, arg->image_type, arg->channel, &err)))
                    break;
                memcpy(value->data, &mem, sizeof(mem));
                break;

            case WINED3D_CL_ARG_SAMPLER:
                if (!(sampler = get_sampler(ctx, (const struct wined3d_cl_sampler_desc *)arg->data, &err)))
                    break;
                value->size = sizeof(sampler);
                memcpy(value->data, &sampler, sizeof(sampler));
                break;

            default:
                err = CL_INVALID_VALUE;
                break;
        }
        arg->status = err;
        if (err)
        {
            WARN("Failed to set argument %u (type %u, name %u, target %#x, level %u), error %d.\n",
                    i, arg->type, arg->gl_name, arg->gl_target, arg->level, err);
            status = STATUS_INVALID_PARAMETER;
        }
    }

    if (!status)
    {
        dispatch = &b->batch[b->batch_count++];
        dispatch->kernel = kernel;
        dispatch->copy_start = old_copy_count; /* WINESKIN */
        dispatch->copy_count = b->batch_copy_count - old_copy_count;
        dispatch->arg_start = b->batch_arg_count;
        dispatch->arg_count = params->arg_count;
        for (i = 0; i < 3; ++i)
        {
            dispatch->local[i] = params->group_size[i];
            dispatch->global[i] = (size_t)params->group_count[i] * params->group_size[i];
        }
        b->batch_arg_count += params->arg_count;
    }
    else
    {
        for (i = 0; i < params->arg_count; ++i) /* WINESKIN */
        {
            if (cl_args[i].type == WINED3D_CL_ARG_GL_TEXTURE_WORDS)
                get_gl_entry(ctx, params->group, &cl_args[i])->words_current = FALSE;
        }
        b->batch_object_count = old_object_count;
        b->batch_copy_count = old_copy_count; /* WINESKIN */
        b->batch_host_start = old_host_start;
        b->batch_host_end = old_host_end;
    }
    cl_stat(CL_STAT_ARGS);

    if (!params->batch || params->sync)
        batch_flush(ctx, b);
    if (params->sync && ctx->pending)
    {
        cl_finish_bounded(ctx, "dispatch", FALSE);
        ctx->pending = FALSE;
    }
    if (cl_stats)
        cl_stats_dispatch_done();

    pthread_mutex_unlock(&cl_mutex);
    return status;
}

/* Enqueues the open batch of the current OpenGL context's share group. */
/* The share group of the current OpenGL context. CGLGetShareGroup() waits for the multithreaded
 * OpenGL engine to run every queued command, and a frame flushes hundreds of times (17% of the
 * command stream thread in ABZU), so the group of the last context asked about is kept; a
 * context's group never changes. Called with cl_mutex held; cl_release_context() forgets it. */
static CGLContextObj cl_share_group_context;
static CGLShareGroupObj cl_share_group;

static CGLShareGroupObj cl_get_share_group(CGLContextObj gl_context)
{
    if (gl_context != cl_share_group_context)
    {
        cl_share_group = CGLGetShareGroup(gl_context);
        cl_share_group_context = gl_context;
    }
    return cl_share_group;
}

/* WINESKIN: puts the words that are newer than their images back into them (struct cl_words_copy). Called
 * with cl_mutex held, after batch_flush(). */
static void store_dirty_words(struct cl_device_context *ctx, struct cl_batch_state *b)
{
    cl_mem objects[ARRAY_SIZE(b->dirty_words)];
    unsigned int i;
    cl_int err;

    if (!b->dirty_count || __atomic_load_n(&cl_draining, __ATOMIC_SEQ_CST))
        return;
    for (i = 0; i < b->dirty_count; ++i)
        objects[i] = b->dirty_words[i]->mem;
    /* The copies must follow the OpenGL commands issued so far, as kernels do (batch_flush()). */
    if (ctx->implicit_sync)
        glFlush();
    else
        glFinish();
    if ((err = clEnqueueAcquireGLObjects(ctx->queue, b->dirty_count, objects, 0, NULL, cl_prof_add(CL_PROF_ACQUIRE))))
    {
        ERR("Failed to acquire %u images for their words, error %d.\n", b->dirty_count, err);
        return;
    }
    for (i = 0; i < b->dirty_count; ++i)
        store_words(ctx, b->dirty_words[i]);
    if ((err = clEnqueueReleaseGLObjects(ctx->queue, b->dirty_count, objects, 0, NULL, cl_prof_add(CL_PROF_RELEASE))))
        ERR("Failed to release images after their words, error %d.\n", err);
    b->dirty_count = 0;
    batch_sync(ctx);
}

/* WINESKIN: the batch of the group in the params (struct wined3d_cl_flush_params). */
static NTSTATUS cl_flush(void *args)
{
    const struct wined3d_cl_flush_params *params = args;
    CGLContextObj gl_context = CGLGetCurrentContext();
    struct cl_device_context *ctx;
    struct cl_batch_state *b;

    if (!gl_context)
        return STATUS_INVALID_PARAMETER;
    pthread_mutex_lock(&cl_mutex);
    for (ctx = cl_contexts; ctx; ctx = ctx->next)
    {
        if (ctx->share_group == cl_get_share_group(gl_context)
                && (b = get_batch_state(ctx, params->group, FALSE)))
        {
            batch_flush(ctx, b);
            if (params->store_words) /* WINESKIN */
                store_dirty_words(ctx, b);
        }
    }
    pthread_mutex_unlock(&cl_mutex);
    return STATUS_SUCCESS;
}

/* Waits for the kernels in flight; OpenGL may use their results afterwards. WINESKIN: the open
 * batch enqueued first is the one of the group in the params (struct wined3d_cl_flush_params). */
static NTSTATUS cl_finish(void *args)
{
    const struct wined3d_cl_flush_params *params = args;
    struct cl_device_context *ctx;
    struct cl_batch_state *b;

    pthread_mutex_lock(&cl_mutex);
    for (ctx = cl_contexts; ctx; ctx = ctx->next)
    {
        if ((b = get_batch_state(ctx, params->group, FALSE)))
            batch_flush(ctx, b);
        if (ctx->pending)
        {
            cl_finish_bounded(ctx, "flush", FALSE);
            ctx->pending = FALSE;
        }
    }
    pthread_mutex_unlock(&cl_mutex);
    return STATUS_SUCCESS;
}

/* WINESKIN: the memory objects of OpenGL objects that were to be deleted while OpenCL work that
 * may use them was running. Waiting for that work there stopped the command stream until the
 * GPU had caught up (Stray: 48% of its time). A marker after the work tells when it is over;
 * until unix_cl_collect reports the entry, its OpenGL object is kept. */
struct cl_deferred
{
    struct cl_deferred *next;
    UINT32 id;
    cl_event marker;
    struct cl_mem_entry *entry;
};
static struct cl_deferred *cl_deferred_list;
static UINT32 cl_deferred_id;

static NTSTATUS cl_collect(void *args)
{
    struct wined3d_cl_collect_params *params = args;
    struct cl_deferred *deferred, **prev;
    cl_int status;

    params->count = 0;
    pthread_mutex_lock(&cl_mutex);
    for (prev = &cl_deferred_list; (deferred = *prev) && params->count < ARRAY_SIZE(params->ids);)
    {
        if (params->wait)
            clWaitForEvents(1, &deferred->marker);
        /* An event that cannot be asked is not waited for. */
        if (!params->wait && !clGetEventInfo(deferred->marker, CL_EVENT_COMMAND_EXECUTION_STATUS,
                sizeof(status), &status, NULL) && status > CL_COMPLETE)
        {
            prev = &deferred->next;
            continue;
        }
        *prev = deferred->next;
        params->ids[params->count++] = deferred->id;
        clReleaseEvent(deferred->marker);
        release_mem_entry(deferred->entry);
        free(deferred);
    }
    pthread_mutex_unlock(&cl_mutex);
    return STATUS_SUCCESS;
}

/* Releases the memory objects of an OpenGL object that is being deleted. */
static NTSTATUS cl_forget(void *args)
{
    /* const struct wined3d_cl_forget_params *params = args; */
    struct wined3d_cl_forget_params *params = args; /* WINESKIN */
    struct cl_mem_entry *entry, **prev;
    struct cl_device_context *ctx;

    params->deferred = 0; /* WINESKIN */
    pthread_mutex_lock(&cl_mutex);
    for (ctx = cl_contexts; ctx; ctx = ctx->next)
    {
        prev = &ctx->mems[mem_hash(params->name) % CL_MEM_HASH_SIZE];
        while ((entry = *prev))
        {
            if (entry->type == params->type && entry->name == params->name
                    && (!params->group || entry->group == params->group))
            {
                TRACE("Releasing OpenCL memory %p for %s %u.\n", entry->mem,
                        params->type == WINED3D_CL_OBJECT_BUFFER ? "buffer" : "texture", params->name);
                batch_flush_users(ctx, entry->mem, NULL); /* WINESKIN */
                forget_dirty_words(ctx, entry); /* WINESKIN */
                /* WINESKIN: see struct cl_deferred; one entry of an object is deferred, a
                 * further one (another context's) waits */
                if (ctx->pending && !params->deferred)
                {
                    struct cl_deferred *deferred;
                    cl_event marker;

                    if ((deferred = malloc(sizeof(*deferred)))
                            && !clEnqueueMarkerWithWaitList(ctx->queue, 0, NULL, &marker))
                    {
                        clFlush(ctx->queue);
                        if (!++cl_deferred_id)
                            ++cl_deferred_id;
                        deferred->id = params->deferred = cl_deferred_id;
                        deferred->marker = marker;
                        deferred->entry = entry;
                        deferred->next = cl_deferred_list;
                        cl_deferred_list = deferred;
                        *prev = entry->next;
                        continue;
                    }
                    free(deferred);
                }
                if (ctx->pending)
                {
                    cl_finish_bounded(ctx, "memory object release", TRUE);
                    ctx->pending = FALSE;
                }
                *prev = entry->next;
                release_mem_entry(entry);
                continue;
            }
            prev = &entry->next;
        }
    }
    pthread_mutex_unlock(&cl_mutex);
    return STATUS_SUCCESS;
}

/* Releases the memory objects of a group whose OpenGL contexts are about to
 * be destroyed, and the OpenCL context when no group is left: its share
 * group may go with the last OpenGL context. */
static NTSTATUS cl_release_context(void *args)
{
    const struct wined3d_cl_release_context_params *params = args;
    struct cl_device_context *ctx, **prev_ctx;
    struct cl_mem_entry *entry, **prev;
    unsigned int i;

    pthread_mutex_lock(&cl_mutex);
    cl_share_group_context = NULL;
    for (prev_ctx = &cl_contexts; (ctx = *prev_ctx);)
    {
        for (i = 0; i < ctx->group_count; ++i)
        {
            if (ctx->groups[i] == params->group)
                break;
        }
        if (i == ctx->group_count)
        {
            prev_ctx = &ctx->next;
            continue;
        }
        ctx->groups[i] = ctx->groups[--ctx->group_count];

        /* The group's OpenGL objects go with it: nothing may be in flight. */
        {
            struct cl_batch_state *b, **prev_b; /* WINESKIN */

            for (prev_b = &ctx->batches; (b = *prev_b); prev_b = &b->next)
            {
                if (b->group != params->group)
                    continue;
                batch_flush(ctx, b);
                *prev_b = b->next;
                free_batch_state(b);
                break;
            }
        }
        cl_finish_bounded(ctx, "share group release", TRUE);
        ctx->pending = FALSE;
        for (i = 0; i < CL_MEM_HASH_SIZE; ++i)
        {
            for (prev = &ctx->mems[i]; (entry = *prev);)
            {
                if (entry->group != params->group)
                {
                    prev = &entry->next;
                    continue;
                }
                *prev = entry->next;
                release_mem_entry(entry);
            }
        }

        if (ctx->group_count)
        {
            prev_ctx = &ctx->next;
            continue;
        }
        *prev_ctx = ctx->next;
        ctx->released = TRUE;
        TRACE("Released the OpenCL context %p.\n", ctx->context);
        cl_context_release(ctx);
    }
    pthread_mutex_unlock(&cl_mutex);
    return STATUS_SUCCESS;
}

#if !defined(SONAME_LIBVA) || !defined(SONAME_LIBVA_DRM)

static NTSTATUS va_unsupported(void *args)
{
    return STATUS_NOT_SUPPORTED;
}

/* WINESKIN: the NVIDIA pixel-shader UAV fast path (nv_fastpath.c). */
extern NTSTATUS nv_fastpath_init(void *args);
extern NTSTATUS nv_fastpath_buffer_va(void *args);
extern NTSTATUS nv_fastpath_register_program(void *args);
extern NTSTATUS nv_fastpath_program_state(void *args);

const unixlib_entry_t __wine_unix_call_funcs[] =
{
    [unix_va_get_profiles_vk] = va_unsupported,
    [unix_va_decoder_create_vk] = va_unsupported,
    [unix_va_decoder_destroy_vk] = va_unsupported,
    [unix_va_decoder_decode] = va_unsupported,
    [unix_cl_init] = cl_init,
    [unix_cl_build] = cl_build,
    [unix_cl_release_kernel] = cl_release_kernel,
    [unix_cl_dispatch] = cl_dispatch,
    [unix_cl_forget] = cl_forget,
    [unix_cl_finish] = cl_finish,
    [unix_cl_release_context] = cl_release_context,
    [unix_cl_register] = cl_register,
    [unix_cl_flush] = cl_flush,
    [unix_cl_collect] = cl_collect,
    [unix_nv_fastpath_init] = nv_fastpath_init,
    [unix_nv_fastpath_buffer_va] = nv_fastpath_buffer_va,
    [unix_nv_fastpath_register_program] = nv_fastpath_register_program,
    [unix_nv_fastpath_program_state] = nv_fastpath_program_state,
    [unix_cl_prebuild] = cl_prebuild,
    [unix_cl_prebuild_stop] = cl_prebuild_stop,
    [unix_cl_kernel_binary] = cl_kernel_binary,
};

/* The parameter structures hold no pointer-sized fields. */
const unixlib_entry_t __wine_unix_call_wow64_funcs[] =
{
    [unix_va_get_profiles_vk] = va_unsupported,
    [unix_va_decoder_create_vk] = va_unsupported,
    [unix_va_decoder_destroy_vk] = va_unsupported,
    [unix_va_decoder_decode] = va_unsupported,
    [unix_cl_init] = cl_init,
    [unix_cl_build] = cl_build,
    [unix_cl_release_kernel] = cl_release_kernel,
    [unix_cl_dispatch] = cl_dispatch,
    [unix_cl_forget] = cl_forget,
    [unix_cl_finish] = cl_finish,
    [unix_cl_release_context] = cl_release_context,
    [unix_cl_register] = cl_register,
    [unix_cl_flush] = cl_flush,
    [unix_cl_collect] = cl_collect,
    [unix_nv_fastpath_init] = nv_fastpath_init,
    [unix_nv_fastpath_buffer_va] = nv_fastpath_buffer_va,
    [unix_nv_fastpath_register_program] = nv_fastpath_register_program,
    [unix_nv_fastpath_program_state] = nv_fastpath_program_state,
    [unix_cl_prebuild] = cl_prebuild,
    [unix_cl_prebuild_stop] = cl_prebuild_stop,
    [unix_cl_kernel_binary] = cl_kernel_binary,
};

#endif

#endif /* __APPLE__ */
