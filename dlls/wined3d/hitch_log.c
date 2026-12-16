/*
 * WINESKIN: a log of long frames and what they held, for stutter that only shows in play.
 *
 * While the directory ~/Library/Logs/WineskinHitch exists (or the one WINESKIN_HITCH_LOG names),
 * each process that presents frames appends to <program>-<pid>.log there: a line for every frame
 * longer than 40 ms (WINESKIN_HITCH_MS), with the number and time of the shader programs compiled
 * and linked and of the OpenCL kernels built in it, the time the command stream thread waited for
 * the program's commands (the program itself was slow), the time of the buffer swap and the rest (the command
 * stream's own work), the three kinds of its operations that took longest and the longest single one with what it worked on, a line for
 * each shader program build of 20 ms or more, and a line for every kernel build: the hash the kernel record
 * (cl_precompile.h) keeps its source by, so that builds can be compared between runs and with the record, its time
 * (with the record's reads and writes), and whether it was made from the record's binary, or the record's thread
 * had built it ahead (and in how long: a build the system's compile service still has takes about half a
 * millisecond, a cold one tens to hundreds), was building it, or had not reached it, how far that thread had got and
 * how long it had been building another source, which a build at once waits for in the compile service. With OS X's
 * multithreaded OpenGL engine a program's shaders are compiled when the command
 * stream next waits for the engine, which is at the latest when it asks whether the program
 * linked, so a program's time is taken from its creation to that answer. The directory is looked
 * for when the device's first frame is presented and every 600 frames after that; nothing is
 * measured while it is absent.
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

#include "wined3d_private.h"

WINE_DEFAULT_DEBUG_CHANNEL(d3d);

bool wined3d_hitch_log_on;

static HANDLE hitch_file = INVALID_HANDLE_VALUE;
static LONGLONG hitch_freq, hitch_last_frame, hitch_time[WINED3D_HITCH_KIND_COUNT];
static unsigned int hitch_count[WINED3D_HITCH_KIND_COUNT], hitch_frames, hitch_threshold_ms = 40;
static ULONGLONG hitch_frame_ticks; /* the time-stamp counter at the last frame, for the counter's rate */
static char hitch_op[256]; /* the longest operation since then */

ULONGLONG wined3d_hitch_longest_op;
ULONGLONG wined3d_hitch_op_ticks[WINED3D_HITCH_OPS];
unsigned int wined3d_hitch_op_count[WINED3D_HITCH_OPS];

/* The three kinds of operations with the most time since the last frame, "name ms (number)". */
static void hitch_print_ops(char *buffer, size_t size, ULONGLONG frame_ticks, double frame_ms)
{
    unsigned int i, j, best, len = 0;
    ULONGLONG left[WINED3D_HITCH_OPS];

    *buffer = 0;
    memcpy(left, wined3d_hitch_op_ticks, sizeof(left));
    for (i = 0; i < 3 && frame_ticks; ++i)
    {
        for (j = best = 0; j < WINED3D_HITCH_OPS; ++j)
            if (left[j] > left[best]) best = j;
        if (!left[best] || len >= size)
            break;
        len += snprintf(buffer + len, size - len, "%s%s %.1f ms (%u)", i ? ", " : "", wined3d_cs_op_name(best),
                (double)left[best] / frame_ticks * frame_ms, wined3d_hitch_op_count[best]);
        left[best] = 0;
    }
}

static const char *const hitch_names[WINED3D_HITCH_KIND_COUNT] = {"shader program", "OpenCL kernel", "idle time", "buffer swap"};

static LONGLONG hitch_now(void)
{
    LARGE_INTEGER t;

    QueryPerformanceCounter(&t);
    return t.QuadPart;
}

static void hitch_write(const char *format, ...) __WINE_PRINTF_ATTR(1, 2);
static void hitch_write(const char *format, ...)
{
    char line[512];
    SYSTEMTIME now;
    va_list args;
    DWORD written;
    int len;

    if (hitch_file == INVALID_HANDLE_VALUE)
        return;
    GetLocalTime(&now);
    len = snprintf(line, sizeof(line), "%02u:%02u:%02u.%03u ", now.wHour, now.wMinute, now.wSecond, now.wMilliseconds);
    va_start(args, format);
    len += vsnprintf(line + len, sizeof(line) - len - 2, format, args);
    va_end(args);
    len = min(len, (int)sizeof(line) - 2);
    line[len++] = '\n';
    WriteFile(hitch_file, line, len, &written, NULL);
}

/* Opens the log if its directory exists, closes it if the directory is gone. */
static void hitch_check(void)
{
    char dir[MAX_PATH], path[MAX_PATH + 64], module[MAX_PATH], *name, *p;
    /* Wine gives the Unix home directory as WINEHOMEDIR, an NT path: \??\unix\Users\... */
    const char *env = getenv("WINESKIN_HITCH_LOG"), *home = getenv("WINEHOMEDIR"), *ms = getenv("WINESKIN_HITCH_MS");
    LARGE_INTEGER freq;
    DWORD attrs;

    if (env)
        snprintf(dir, sizeof(dir), "\\\\?\\unix%s", env);
    else if (home && !strncmp(home, "\\??\\", 4))
        snprintf(dir, sizeof(dir), "\\\\?\\%s\\Library\\Logs\\WineskinHitch", home + 4);
    else
        return;
    for (p = dir + 8; *p; ++p)
    {
        if (*p == '/')
            *p = '\\';
    }
    attrs = GetFileAttributesA(dir);
    if (attrs == INVALID_FILE_ATTRIBUTES || !(attrs & FILE_ATTRIBUTE_DIRECTORY))
    {
        if (hitch_file != INVALID_HANDLE_VALUE)
        {
            CloseHandle(hitch_file);
            hitch_file = INVALID_HANDLE_VALUE;
        }
        wined3d_hitch_log_on = false;
        return;
    }
    if (hitch_file != INVALID_HANDLE_VALUE)
        return;

    if (ms && atoi(ms) > 0)
        hitch_threshold_ms = atoi(ms);
    QueryPerformanceFrequency(&freq);
    hitch_freq = freq.QuadPart;
    module[0] = 0;
    GetModuleFileNameA(NULL, module, sizeof(module));
    name = strrchr(module, '\\') ? strrchr(module, '\\') + 1 : module;
    snprintf(path, sizeof(path), "%s\\%s-%lu.log", dir, *name ? name : "wine", GetCurrentProcessId());
    hitch_file = CreateFileA(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
            OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hitch_file == INVALID_HANDLE_VALUE)
    {
        WARN("Failed to open %s, error %lu.\n", debugstr_a(path), GetLastError());
        return;
    }
    memset(hitch_time, 0, sizeof(hitch_time));
    memset(hitch_count, 0, sizeof(hitch_count));
    hitch_last_frame = 0;
    wined3d_hitch_log_on = true;
    hitch_write("%s: frames longer than %u ms, and the shader programs and OpenCL kernels built in them", module,
            hitch_threshold_ms);
}

/* The start of a build; see wined3d_hitch_end(). */
LONGLONG wined3d_hitch_begin(void)
{
    return hitch_now();
}

/* A shader program was compiled and linked, or an OpenCL kernel built, since "start". */
void wined3d_hitch_end(enum wined3d_hitch_kind kind, LONGLONG start, unsigned int id)
{
    LONGLONG elapsed = hitch_now() - start;

    hitch_time[kind] += elapsed;
    ++hitch_count[kind];
    if (kind == WINED3D_HITCH_PROGRAM && elapsed * 1000 >= 20 * hitch_freq)
        hitch_write("  %s %u: %.1f ms", hitch_names[kind], id, elapsed * 1000.0 / hitch_freq);
}

/* An OpenCL kernel whose source has "size" bytes and the kernel record's hash "hash" was built since "start";
 * "how" says what the build was. */
void wined3d_hitch_end_kernel(LONGLONG start, UINT64 hash, unsigned int size, const char *how)
{
    LONGLONG elapsed = hitch_now() - start;

    hitch_time[WINED3D_HITCH_KERNEL] += elapsed;
    ++hitch_count[WINED3D_HITCH_KERNEL];
    hitch_write("  OpenCL kernel %08x%08x, %u bytes: %.1f ms, %s", (unsigned int)(hash >> 32), (unsigned int)hash,
            size, elapsed * 1000.0 / hitch_freq, how);
}

/* The longest operation since the last frame took "ticks" of the time-stamp counter; the text says what it was.
 * The caller checks wined3d_hitch_longest_op first. */
void wined3d_hitch_op(ULONGLONG ticks, const char *format, ...)
{
    va_list args;

    wined3d_hitch_longest_op = ticks;
    va_start(args, format);
    vsnprintf(hitch_op, sizeof(hitch_op), format, args);
    va_end(args);
}

/* A frame was presented. */
void wined3d_hitch_frame(void)
{
    ULONGLONG ticks = wined3d_hitch_ticks();
    LONGLONG now, elapsed;

    if (!(hitch_frames++ % 600))
        hitch_check();
    if (!wined3d_hitch_log_on)
        return;
    now = hitch_now();
    elapsed = now - hitch_last_frame;
    if (hitch_last_frame && elapsed * 1000 >= hitch_threshold_ms * hitch_freq)
    {
        LONGLONG builds = hitch_time[WINED3D_HITCH_PROGRAM] + hitch_time[WINED3D_HITCH_KERNEL];
        char ops[256];
        double op_ms = wined3d_hitch_longest_op && ticks > hitch_frame_ticks
                ? (double)wined3d_hitch_longest_op / (ticks - hitch_frame_ticks) * elapsed * 1000.0 / hitch_freq : 0.0;

        hitch_print_ops(ops, sizeof(ops), ticks - hitch_frame_ticks, elapsed * 1000.0 / hitch_freq);
        hitch_write("frame %u: %.1f ms; %u shader programs %.1f ms, %u OpenCL kernels %.1f ms, idle %.1f ms, swap %.1f ms,"
                " the rest %.1f ms; %s; longest operation %.1f ms: %s",
                hitch_frames, elapsed * 1000.0 / hitch_freq,
                hitch_count[WINED3D_HITCH_PROGRAM], hitch_time[WINED3D_HITCH_PROGRAM] * 1000.0 / hitch_freq,
                hitch_count[WINED3D_HITCH_KERNEL], hitch_time[WINED3D_HITCH_KERNEL] * 1000.0 / hitch_freq,
                hitch_time[WINED3D_HITCH_IDLE] * 1000.0 / hitch_freq, hitch_time[WINED3D_HITCH_SWAP] * 1000.0 / hitch_freq,
                (elapsed - builds - hitch_time[WINED3D_HITCH_IDLE] - hitch_time[WINED3D_HITCH_SWAP]) * 1000.0 / hitch_freq,
                ops, op_ms, wined3d_hitch_longest_op ? hitch_op : "none");
    }
    hitch_last_frame = now;
    hitch_frame_ticks = ticks;
    wined3d_hitch_longest_op = 0;
    memset(wined3d_hitch_op_ticks, 0, sizeof(wined3d_hitch_op_ticks));
    memset(wined3d_hitch_op_count, 0, sizeof(wined3d_hitch_op_count));
    memset(hitch_time, 0, sizeof(hitch_time));
    memset(hitch_count, 0, sizeof(hitch_count));
}
