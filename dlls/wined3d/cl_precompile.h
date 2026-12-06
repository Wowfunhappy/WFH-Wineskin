/*
 * WINESKIN: OpenCL kernels built ahead of their first use.
 *
 * A compute shader's kernel (cl_compute.c, glsl_cl.h) is built when a
 * dispatch first needs it. The driver's compile server (CVMServer) keeps
 * builds by the kernel's code until the Mac restarts, so a kernel built once
 * since then takes about half a millisecond, but after a restart, or when the
 * generated code changed, every kernel is built cold, one after another
 * (BIT.TRIP Rerunner's loading frame: 81 kernels, ~109 ms each, 14 s instead
 * of 5.3 s). Builds on several threads take as long as one after another.
 *
 * This file, which cl_compute.c includes, keeps the source of every kernel a
 * program built, and when a device starts, a thread on the Unix side
 * (unix_cl_prebuild, cl.c) builds those sources in the order they were first
 * needed, while the game loads. A build that a dispatch then asks for takes
 * the thread's program of the same source, byte for byte; one the thread is
 * making is waited for, and one it has not reached is built at once, with the
 * thread waiting meanwhile. The file holds only sources: what runs is always
 * a build, in this process, on this device and with the usual options, of the
 * source the dispatch generated, so a record can make a build quicker, never
 * another kernel.
 *
 * The file is <folder>/Shaders/<hash of the program's path>.cl-cache, in the
 * folder of the GLSL record (shader_precompile.h): the wrapper's own in
 * ~/Library/Caches (WINESKIN_CACHE_FOLDER, which the wrapper's launcher sets)
 * or, for a program run without a launcher, ~/Library/Caches/Wineskin, made
 * when the program first builds a kernel. It has
 * a header naming this build of wined3d and the OpenCL device (its name and
 * version, its driver's version and the build options: another device starts
 * an empty file), then one record per source, in the order the sources were
 * first built. Only sources that built are recorded.
 *
 * A file of another build of wined3d for the same device is read, but nothing
 * is built ahead: the sources asked for are compared with the file's. When at
 * least 90 % of the first 16 asked for are in it, byte for byte, this build
 * generates the kernels as the other did: the header names this build and the
 * rest of the file is built ahead. Otherwise the file keeps only the sources
 * asked for in this run. A device that stops before it asked for 16 is judged
 * the same way by those it asked for, if they are 4 or more or as many as the
 * file has; with fewer the file stays as it is. What a run adds before the
 * judgement is written after it, and not at all if there is none.
 *
 * The device whose creation started the record (or, after it has stopped, the
 * next to build a kernel) owns the file and the thread; every device's kernels
 * are recorded while it lives.
 *
 * HKCU\Software\Wine\Direct3D\KernelPrecompile "n" (or WINE_D3D_CONFIG
 * "KernelPrecompile=n") turns it off. WINEDEBUG=+d3d_perf reports each build's
 * time and what the thread did.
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

#include "winreg.h"

WINE_DECLARE_DEBUG_CHANNEL(d3d_perf);

#define CL_RECORD_MAGIC         0x4c435357  /* "WSCL" */
#define CL_RECORD_VERSION       1
#define CL_RECORD_MAX_FILE      (64 * 1024 * 1024)
#define CL_RECORD_MAX_SOURCE    (1024 * 1024)
#define CL_RECORD_JUDGE         16          /* sources asked for that decide about another build's file */
#define CL_RECORD_JUDGE_STOP    4           /* the fewest that decide when the device stops */

struct cl_record_header
{
    DWORD magic;
    DWORD version;
    DWORD wined3d_timestamp;    /* link time of this wined3d.dll */
    DWORD padding;
    UINT64 device_key;          /* struct wined3d_cl_init_params */
};

struct cl_record_data
{
    DWORD size;                 /* bytes of source that follow, no terminator */
    DWORD padding;
    UINT64 hash;
};

struct cl_record_entry
{
    UINT64 hash;
    char *source;               /* the file's, until it is built ahead or decided about; this run's, until it is
                                 * written */
    BOOL used;                  /* built in this run */
};

static CRITICAL_SECTION cl_record_cs;
static CRITICAL_SECTION_DEBUG cl_record_cs_debug =
{
    0, 0, &cl_record_cs,
    {&cl_record_cs_debug.ProcessLocksList,
    &cl_record_cs_debug.ProcessLocksList},
    0, 0, {(DWORD_PTR)(__FILE__ ": cl_record_cs")}
};
static CRITICAL_SECTION cl_record_cs = {&cl_record_cs_debug, -1, 0, 0, 0, 0};

/* cl_record_cs guards all of it */
static struct
{
    BOOL started, disabled;
    const struct wined3d_device *device;    /* the owner */
    struct cl_record_entry *entries;
    unsigned int count, capacity;
    unsigned int loaded;        /* entries read from the file */
    HANDLE file;                /* open for appending, or INVALID_HANDLE_VALUE */
    DWORD file_size;            /* 0 until the header is written */
    WCHAR path[MAX_PATH + 64];  /* of a file to create with the first record, or empty */
    struct cl_record_header header;     /* of this build; the device's key once OpenCL is known */
    BOOL unverified;            /* the file is another build's: nothing is written until it is decided about */
    unsigned int asked, found;  /* sources asked for while unverified, and those of them found in the file */
    BOOL prebuild_started;      /* the file's sources went to unix_cl_prebuild */
    unsigned int ahead[WINED3D_CL_AHEAD_FIRST + 1];     /* builds by enum wined3d_cl_ahead */
    LONGLONG build_time;        /* of the builds, in performance counter ticks */
}
cl_record = { .file = INVALID_HANDLE_VALUE };

static UINT64 cl_record_hash(UINT64 hash, const void *data, size_t size)
{
    const unsigned char *p = data;

    while (size--)
        hash = (hash ^ *p++) * 0x100000001b3ull;    /* FNV-1a */
    return hash;
}

#define CL_RECORD_HASH_INIT 0xcbf29ce484222325ull

static BOOL cl_record_enabled(void)
{
    const char *env = getenv("WINE_D3D_CONFIG"), *p;
    char buffer[8];
    DWORD size = sizeof(buffer);

    if (env && (p = strstr(env, "KernelPrecompile=")))
        return p[17] != 'n' && p[17] != 'N';
    if (!RegGetValueA(HKEY_CURRENT_USER, "Software\\Wine\\Direct3D", "KernelPrecompile",
            RRF_RT_REG_SZ, NULL, buffer, &size))
        return buffer[0] != 'n' && buffer[0] != 'N';
    return TRUE;
}

static struct cl_record_entry *cl_record_find(UINT64 hash)
{
    unsigned int i;

    /* a few hundred entries, looked up once per build */
    for (i = 0; i < cl_record.count; ++i)
    {
        if (cl_record.entries[i].hash == hash)
            return &cl_record.entries[i];
    }
    return NULL;
}

static struct cl_record_entry *cl_record_add(UINT64 hash, char *source)
{
    struct cl_record_entry *entry;

    if (cl_record.count == cl_record.capacity)
    {
        unsigned int capacity = max(64, cl_record.capacity * 2);

        if (!(entry = realloc(cl_record.entries, capacity * sizeof(*entry))))
            return NULL;
        cl_record.entries = entry;
        cl_record.capacity = capacity;
    }
    entry = &cl_record.entries[cl_record.count++];
    entry->hash = hash;
    entry->source = source;
    entry->used = FALSE;
    return entry;
}

static BOOL cl_record_path(WCHAR *path, unsigned int size)
{
    WCHAR module[MAX_PATH], dir[MAX_PATH];
    unsigned int len, i;
    UINT64 hash;

    if (!(len = GetModuleFileNameW(NULL, module, ARRAY_SIZE(module))) || len == ARRAY_SIZE(module))
        return FALSE;
    CharLowerBuffW(module, len);
    hash = cl_record_hash(CL_RECORD_HASH_INIT, module, len * sizeof(*module));

    /* WINESKIN_CACHE_FOLDER is a Unix path. */
    len = GetEnvironmentVariableW(L"WINESKIN_CACHE_FOLDER", dir + 8, ARRAY_SIZE(dir) - 8);
    if (len && len < ARRAY_SIZE(dir) - 64 && dir[8] == '/')
    {
        memcpy(dir, L"\\\\?\\unix", 8 * sizeof(*dir));
        for (i = 8; dir[i]; ++i)
            if (dir[i] == '/') dir[i] = '\\';
    }
    /* WINEHOMEDIR is the Mac home folder as an NT path, \??\Z:\Users\<name> */
    else if ((len = GetEnvironmentVariableW(L"WINEHOMEDIR", dir, ARRAY_SIZE(dir))) && len <= ARRAY_SIZE(dir) - 64
            && len >= 5 && !wcsncmp(dir, L"\\??\\", 4))
    {
        memmove(dir, dir + 4, (len - 3) * sizeof(*dir));
        wcscat(dir, L"\\Library\\Caches\\Wineskin");
    }
    else
    {
        return FALSE;
    }
    wcscat(dir, L"\\Shaders");
    if (wcslen(dir) + 32 > size)
        return FALSE;
    wcscpy(path, dir);
    len = wcslen(path);
    path[len++] = '\\';
    for (i = 0; i < 16; ++i)
        path[len++] = L"0123456789abcdef"[(hash >> (60 - 4 * i)) & 0xf];
    wcscpy(path + len, L".cl-cache");
    return TRUE;
}

/* Writes a record of "source", after the header if the file has none yet. */
static void cl_record_append(UINT64 hash, const char *source, size_t size)
{
    struct cl_record_data record;
    DWORD written;

    if (cl_record.file == INVALID_HANDLE_VALUE && cl_record.path[0])
    {
        WCHAR *p = wcsrchr(cl_record.path, '\\');

        /* the folder and its Shaders folder */
        *p = 0;
        if (!CreateDirectoryW(cl_record.path, NULL) && GetLastError() == ERROR_PATH_NOT_FOUND)
        {
            WCHAR *q = wcsrchr(cl_record.path, '\\');

            *q = 0;
            CreateDirectoryW(cl_record.path, NULL);
            *q = '\\';
            CreateDirectoryW(cl_record.path, NULL);
        }
        *p = '\\';
        cl_record.file = CreateFileW(cl_record.path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_NEW,
                FILE_ATTRIBUTE_NORMAL, NULL);
        cl_record.path[0] = 0;
        cl_record.file_size = 0;
    }
    if (cl_record.file == INVALID_HANDLE_VALUE || cl_record.unverified || !size || size > CL_RECORD_MAX_SOURCE
            || cl_record.file_size + sizeof(cl_record.header) + sizeof(record) + size > CL_RECORD_MAX_FILE)
        return;
    if (!cl_record.file_size)
    {
        /* OpenCL built the source: its device is known */
        cl_record.header.device_key = cl_caps.device_key;
        if (!WriteFile(cl_record.file, &cl_record.header, sizeof(cl_record.header), &written, NULL)
                || written != sizeof(cl_record.header))
            goto fail;
        cl_record.file_size = sizeof(cl_record.header);
    }
    record.size = size;
    record.padding = 0;
    record.hash = hash;
    if (!WriteFile(cl_record.file, &record, sizeof(record), &written, NULL) || written != sizeof(record)
            || !WriteFile(cl_record.file, source, size, &written, NULL) || written != size)
        goto fail;
    cl_record.file_size += sizeof(record) + size;
    return;

fail:
    WARN_(d3d)("Failed to write an OpenCL kernel record, error %lu.\n", GetLastError());
    CloseHandle(cl_record.file);
    cl_record.file = INVALID_HANDLE_VALUE;
}

/* Opens the program's file and reads its records; the file is left open, positioned after the last whole one.
 * Called with the device's OpenGL context current. */
static void cl_record_load(struct wined3d_context_gl *context_gl)
{
    const IMAGE_NT_HEADERS *nt = RtlImageNtHeader(GetModuleHandleW(L"wined3d.dll"));
    struct cl_record_header header;
    struct cl_record_data record;
    WCHAR path[MAX_PATH + 64];
    DWORD size, read, offset = 0;
    char *data = NULL;
    HANDLE file;

    memset(&cl_record.header, 0, sizeof(cl_record.header));
    cl_record.header.magic = CL_RECORD_MAGIC;
    cl_record.header.version = CL_RECORD_VERSION;
    cl_record.header.wined3d_timestamp = nt ? nt->FileHeader.TimeDateStamp : 0;
    cl_record.unverified = FALSE;
    cl_record.asked = cl_record.found = 0;

    cl_record.path[0] = 0;
    if (!cl_record_path(path, ARRAY_SIZE(path)))
        return;
    file = CreateFileW(path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, NULL, OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE)
    {
        /* a program that has built no kernel has no file until it does */
        if (GetLastError() == ERROR_FILE_NOT_FOUND || GetLastError() == ERROR_PATH_NOT_FOUND)
            wcscpy(cl_record.path, path);
        else /* another process of the same program has it */
            WARN_(d3d)("Failed to open %s, error %lu.\n", debugstr_w(path), GetLastError());
        return;
    }

    size = GetFileSize(file, NULL);
    memset(&header, 0, sizeof(header));
    if (size > sizeof(header) && size <= CL_RECORD_MAX_FILE && (data = malloc(size))
            && ReadFile(file, data, size, &read, NULL) && read == size)
        memcpy(&header, data, sizeof(header));
    /* a file with records starts OpenCL now, which a dispatch would start later */
    if (header.magic == CL_RECORD_MAGIC && header.version == CL_RECORD_VERSION && wined3d_cl_available(context_gl)
            && header.device_key == cl_caps.device_key)
    {
        offset = sizeof(header);
        while (size - offset >= sizeof(record))
        {
            char *source;

            memcpy(&record, data + offset, sizeof(record));
            if (!record.size || record.size > CL_RECORD_MAX_SOURCE || record.size > size - offset - sizeof(record))
                break;
            if (!cl_record_find(record.hash) && (source = malloc(record.size + 1)))
            {
                memcpy(source, data + offset + sizeof(record), record.size);
                source[record.size] = 0;
                if (strlen(source) != record.size || !cl_record_add(record.hash, source))
                    free(source);
            }
            offset += sizeof(record) + record.size;
        }
    }
    free(data);

    if (cl_record.count)
    {
        /* a file of another build of wined3d waits for the sources the program asks for */
        cl_record.unverified = header.wined3d_timestamp != cl_record.header.wined3d_timestamp;
        cl_record.header.device_key = header.device_key;
        cl_record.file_size = offset;
    }
    else
    {
        /* a new file, one of another device, or one without records: the header is written with the first */
        offset = 0;
        cl_record.file_size = 0;
    }
    SetFilePointer(file, offset, NULL, FILE_BEGIN);
    SetEndOfFile(file);
    cl_record.file = file;
    cl_record.loaded = cl_record.count;
    TRACE_(d3d_perf)("OpenCL kernel record %s: %u sources%s.\n", debugstr_w(path), cl_record.loaded,
            cl_record.unverified ? ", of another build of wined3d" : "");
}

/* Decides about a file of another build of wined3d by the sources asked for so far (see the top of this file),
 * and writes what this run added to it. Returns whether the file is kept whole. */
static BOOL cl_record_judge(void)
{
    BOOL keep = cl_record.found * 10 >= cl_record.asked * 9;
    unsigned int i, count, first = cl_record.loaded;
    DWORD written;

    TRACE_(d3d_perf)("OpenCL kernel record of another build of wined3d: %u of the %u sources asked for are in it; "
            "%s.\n", cl_record.found, cl_record.asked, keep ? "kept" : "only those asked for are kept");
    cl_record.unverified = FALSE;
    if (!keep)
    {
        /* the sources asked for in this run, written from the file's start, record by record, as a new file is */
        for (i = count = 0; i < cl_record.count; ++i)
        {
            if (cl_record.entries[i].used)
                cl_record.entries[count++] = cl_record.entries[i];
            else
                free(cl_record.entries[i].source);
        }
        cl_record.count = count;
        cl_record.loaded = first = 0;
        if (cl_record.file != INVALID_HANDLE_VALUE)
        {
            SetFilePointer(cl_record.file, 0, NULL, FILE_BEGIN);
            SetEndOfFile(cl_record.file);
        }
        cl_record.file_size = 0;
    }
    else if (cl_record.file != INVALID_HANDLE_VALUE)
    {
        /* the header first: a file cut short holds the old sources under this build's name, never new ones
         * under the other's */
        SetFilePointer(cl_record.file, 0, NULL, FILE_BEGIN);
        if (WriteFile(cl_record.file, &cl_record.header, sizeof(cl_record.header), &written, NULL)
                && written == sizeof(cl_record.header))
        {
            SetFilePointer(cl_record.file, cl_record.file_size, NULL, FILE_BEGIN);
        }
        else
        {
            WARN_(d3d)("Failed to write an OpenCL kernel record header, error %lu.\n", GetLastError());
            CloseHandle(cl_record.file);
            cl_record.file = INVALID_HANDLE_VALUE;
        }
    }
    for (i = first; i < cl_record.count; ++i)
    {
        struct cl_record_entry *entry = &cl_record.entries[i];

        if (entry->source)
            cl_record_append(entry->hash, entry->source, strlen(entry->source));
        /* this run's copies were kept only to be written here; the file's go to the thread, if it starts */
        if (i >= cl_record.loaded)
        {
            free(entry->source);
            entry->source = NULL;
        }
    }
    return keep;
}

/* Hands the file's sources not built yet in this run to unix_cl_prebuild. Called on a thread with an OpenGL
 * context of the device's share group current. */
static void cl_record_prebuild(void)
{
    struct wined3d_cl_prebuild_params params = {0};
    unsigned int i, count = 0;
    UINT64 *sources;
    NTSTATUS status;

    cl_record.prebuild_started = TRUE;
    if (cl_record.loaded && (sources = malloc(cl_record.loaded * sizeof(*sources))))
    {
        for (i = 0; i < cl_record.loaded; ++i)
        {
            if (!cl_record.entries[i].used && cl_record.entries[i].source)
                sources[count++] = (ULONG_PTR)cl_record.entries[i].source;
        }
        params.group = (ULONG_PTR)cl_record.device;
        params.sources = (ULONG_PTR)sources;
        params.count = count;
        if (count && (status = WINE_UNIX_CALL(unix_cl_prebuild, &params)))
            WARN_(d3d)("Failed to build OpenCL kernels ahead, status %#lx.\n", status);
        else if (count)
            TRACE_(d3d_perf)("Building %u OpenCL kernels ahead.\n", count);
        free(sources);
    }
    /* the Unix side has its own copies */
    for (i = 0; i < cl_record.loaded; ++i)
    {
        free(cl_record.entries[i].source);
        cl_record.entries[i].source = NULL;
    }
}

/* Called with cl_record_cs held and an OpenGL context of "device" current. */
static void cl_record_start(struct wined3d_context_gl *context_gl)
{
    cl_record.started = TRUE;
    cl_record.device = context_gl->c.device;
    cl_record.prebuild_started = FALSE;
    memset(cl_record.ahead, 0, sizeof(cl_record.ahead));
    cl_record.build_time = 0;
    if (!wined3d_settings.opencl_compute || !cl_record_enabled())
    {
        cl_record.disabled = TRUE;
        return;
    }
    cl_record_load(context_gl);
}

/* WINESKIN: a device has made its first OpenGL context, which is current. */
void wined3d_cl_precompile_start(struct wined3d_context_gl *context_gl)
{
    EnterCriticalSection(&cl_record_cs);
    if (!cl_record.started)
    {
        cl_record_start(context_gl);
        if (!cl_record.disabled && cl_record.loaded && !cl_record.unverified)
            cl_record_prebuild();
    }
    LeaveCriticalSection(&cl_record_cs);
}

/* After unix_cl_build built "source" in "ticks", which "ahead" (enum wined3d_cl_ahead) says what the thread had
 * done with: records the source, or counts it while another build's file is decided about. With an OpenGL context
 * current. */
static void cl_record_built(const char *source, unsigned int ahead, LONGLONG ticks)
{
    struct wined3d_context_gl *context_gl = wined3d_context_gl_get_current();
    struct cl_record_entry *entry;
    size_t size = strlen(source);
    UINT64 hash;

    if (!context_gl || !context_gl->c.device)
        return;
    hash = cl_record_hash(CL_RECORD_HASH_INIT, source, size);

    EnterCriticalSection(&cl_record_cs);
    if (!cl_record.started)
        cl_record_start(context_gl);
    if (cl_record.disabled)
    {
        LeaveCriticalSection(&cl_record_cs);
        return;
    }
    ++cl_record.ahead[min(ahead, WINED3D_CL_AHEAD_FIRST)];
    cl_record.build_time += ticks;

    if (!(entry = cl_record_find(hash)))
    {
        char *copy = NULL;

        /* written once another build's file is decided about */
        if (cl_record.unverified)
            copy = strdup(source);
        if ((entry = cl_record_add(hash, copy)))
        {
            entry->used = TRUE;
            if (cl_record.unverified)
                ++cl_record.asked;
            else
                cl_record_append(hash, source, size);
        }
        else
        {
            free(copy);
        }
    }
    else if (!entry->used)
    {
        entry->used = TRUE;
        if (cl_record.unverified)
        {
            ++cl_record.asked;
            if ((unsigned int)(entry - cl_record.entries) < cl_record.loaded && entry->source
                    && !strcmp(entry->source, source))
            {
                ++cl_record.found;
            }
            else
            {
                /* the same hash for another text: the record is to hold this run's */
                free(entry->source);
                entry->source = strdup(source);
            }
        }
    }
    if (cl_record.unverified && cl_record.asked >= CL_RECORD_JUDGE)
        cl_record_judge();
    if (!cl_record.unverified && !cl_record.prebuild_started)
        cl_record_prebuild();
    LeaveCriticalSection(&cl_record_cs);
}

/* The device is going: its OpenGL context is current. */
static void cl_record_stop(const struct wined3d_device *device)
{
    unsigned int i;

    EnterCriticalSection(&cl_record_cs);
    if (!cl_record.started || cl_record.device != device)
    {
        LeaveCriticalSection(&cl_record_cs);
        return;
    }
    if (cl_record.prebuild_started)
    {
        struct wined3d_cl_prebuild_params params = {.group = (ULONG_PTR)device};

        WINE_UNIX_CALL(unix_cl_prebuild_stop, &params);
        if (params.built || params.failed || params.waited || params.first)
            TRACE_(d3d_perf)("OpenCL kernels built ahead: %u, %u failed; asked for while being built %u, before %u.\n",
                    params.built, params.failed, params.waited, params.first);
    }
    if (TRACE_ON(d3d_perf) && !cl_record.disabled)
    {
        LARGE_INTEGER frequency;

        QueryPerformanceFrequency(&frequency);
        TRACE_(d3d_perf)("OpenCL kernel builds: %u built ahead, %u waited for, %u failed ahead, %u asked for first, "
                "%u others; %u ms in all.\n", cl_record.ahead[WINED3D_CL_AHEAD_BUILT],
                cl_record.ahead[WINED3D_CL_AHEAD_WAITED], cl_record.ahead[WINED3D_CL_AHEAD_FAILED],
                cl_record.ahead[WINED3D_CL_AHEAD_FIRST], cl_record.ahead[WINED3D_CL_AHEAD_NONE],
                (unsigned int)(cl_record.build_time * 1000 / frequency.QuadPart));
    }
    /* with fewer sources asked for, another build's file stays as it is, and what this run added is not written */
    if (cl_record.unverified && cl_record.asked >= min(CL_RECORD_JUDGE_STOP, cl_record.loaded))
        cl_record_judge();
    cl_record.unverified = FALSE;
    for (i = 0; i < cl_record.count; ++i)
        free(cl_record.entries[i].source);
    free(cl_record.entries);
    cl_record.entries = NULL;
    cl_record.count = cl_record.capacity = cl_record.loaded = 0;
    if (cl_record.file != INVALID_HANDLE_VALUE)
        CloseHandle(cl_record.file);
    cl_record.file = INVALID_HANDLE_VALUE;
    cl_record.file_size = 0;
    cl_record.path[0] = 0;
    cl_record.device = NULL;
    cl_record.started = cl_record.disabled = cl_record.prebuild_started = FALSE;
    LeaveCriticalSection(&cl_record_cs);
}
