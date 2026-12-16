/*
 * WINESKIN: OpenCL kernels kept between runs.
 *
 * A compute shader's kernel (cl_compute.c, glsl_cl.h) is built when a
 * dispatch first needs it. A cold build takes tens of milliseconds to seconds
 * (Nex Machina's kernels of 30-170 KB: 55 ms to 15 s), and builds go one at a
 * time, whatever thread or context asks: a build waits for the one in flight,
 * and so does making a program from a binary. The system's compile service
 * keeps what it built for a while, so a kernel built again soon takes about
 * half a millisecond, but not for long: builds three to thirteen minutes old
 * were found cold again while the same compiler process ran
 * (~/WineskinTests/agcl/NOTES.md). What a build gives is the GPU's code: the
 * program's binary (CL_PROGRAM_BINARIES; NVIDIA: an ELF of the GPU's
 * instructions in a property list, from 3 KB to about the source's size),
 * which makes a program in about 0.2 ms with no compile, in any later process.
 *
 * This file, which cl_compute.c includes, keeps per program the source of
 * every kernel it built, and with it the binary of the build. A build asks
 * here first: a recorded source equal to the dispatch's byte for byte, with
 * its binary intact (a hash of it is recorded), gives the program from that
 * binary (unix_cl_build, wined3d_cl_build_params.binary); if OpenCL refuses
 * the binary, the source is built. So what runs is always this device's build
 * of the source the dispatch generated, with the usual options, made in this
 * run or an earlier one. A build that gives a binary appends it with its
 * source at once (a program can be ended at any time); a build still going on
 * in the background past WINESKIN_CL_BUILD_WAIT appends the source alone, and
 * its binary is appended once it has ended: dispatches look for it twice a
 * second, and so does the kernel's release.
 *
 * Sources recorded without a binary (a run ended while their build went on)
 * are built ahead: when a device starts, a thread on the Unix side
 * (unix_cl_prebuild, cl.c) builds them in the order they were recorded, while
 * the game loads; every other build, and every program made from a binary,
 * waits for the thread's build in flight. A build that a dispatch then asks
 * for takes the thread's program of the same source, byte for byte; one the
 * thread is making is waited for, and one it has not reached is built at once,
 * with the thread waiting meanwhile.
 *
 * The file is <folder>/Shaders/<hash of the program's path>.cl-cache, in the
 * folder of the GLSL record (shader_precompile.h): the wrapper's own in
 * ~/Library/Caches (WINESKIN_CACHE_FOLDER, which the wrapper's launcher sets)
 * or, for a program run without a launcher, ~/Library/Caches/Wineskin, made
 * when the program first builds a kernel. It has a header naming this build
 * of wined3d and the OpenCL device (its name and version, its driver's
 * version, the OpenCL version of the system, the build options and the
 * process's pointer size: another device, or a file of another version of this
 * format, starts an empty file), then one record per build, in the order the
 * sources were first built: the source, and the binary unless there is none.
 * A later record of a source with a binary takes the place of an earlier one.
 * Only sources that built, or are still building, are recorded.
 *
 * A file of another build of wined3d for the same device is read, and its
 * binaries are used as above, but nothing is built ahead or written: the
 * sources asked for are compared with the file's. When at least 90 % of the
 * first 16 asked for are in it, byte for byte, this build generates the
 * kernels as the other did: the header names this build, and the rest of the
 * file is built ahead where it has no binary. Otherwise the file keeps only
 * the sources asked for in this run. A device that stops before it asked for
 * 16 is judged the same way by those it asked for, if they are 4 or more or as
 * many as the file has; with fewer the file stays as it is. What a run adds
 * before the judgement is written after it, and not at all if there is none.
 *
 * The device whose creation started the record (or, after it has stopped, the
 * next to build a kernel) owns the file and the thread; every device's kernels
 * are recorded while it lives.
 *
 * WINESKIN_CL_SALT (cl.c create_program()) changes what is built, not the
 * sources: binaries recorded while it is set are of the salted builds, which
 * do the same work, and a source the record has a binary of is not built,
 * whatever the salt.
 *
 * HKCU\Software\Wine\Direct3D\KernelPrecompile "n" (or WINE_D3D_CONFIG
 * "KernelPrecompile=n") turns it off. WINEDEBUG=+d3d_perf reports each build's
 * time and what the thread did; the hitch log (hitch_log.c) names every build.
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
#define CL_RECORD_VERSION       2
#define CL_RECORD_MAX_FILE      (256 * 1024 * 1024)
#define CL_RECORD_MAX_SOURCE    (1024 * 1024)
#define CL_RECORD_MAX_BINARY    (8 * 1024 * 1024)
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
    DWORD binary_size;          /* bytes of the build's binary after the source; 0 for none */
    UINT64 hash;                /* of the source */
    UINT64 binary_hash;         /* of the binary */
};

struct cl_record_entry
{
    UINT64 hash;
    DWORD offset;               /* of the source in the file; 0 while it has no record there */
    DWORD size;                 /* of the source */
    DWORD binary_size;          /* of the binary after it in the file; 0 for none */
    UINT64 binary_hash;
    /* a record to write once another build's file is decided about, or to write again when the file is cut
     * down to this run's sources */
    char *source;
    unsigned char *binary;
    DWORD new_binary_size;
    BOOL used;                  /* built in this run */
    UINT64 kernel;              /* this run's kernel of the source while its build goes on in the background */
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
    HANDLE file;                /* open for reading and appending, or INVALID_HANDLE_VALUE */
    DWORD file_size;            /* 0 until the header is written */
    WCHAR path[MAX_PATH + 64];  /* of a file to create with the first record, or empty */
    struct cl_record_header header;     /* of this build; the device's key once OpenCL is known */
    BOOL unverified;            /* the file is another build's: nothing is written until it is decided about */
    unsigned int asked, found;  /* sources asked for while unverified, and those of them found in the file */
    BOOL prebuild_started;      /* the file's sources without binaries went to unix_cl_prebuild */
    unsigned int ahead[WINED3D_CL_AHEAD_RECORDED + 1];  /* builds by enum wined3d_cl_ahead */
    LONGLONG build_time;        /* of the builds, in performance counter ticks */
    unsigned int pending;       /* entries with a kernel */
    ULONGLONG polled;           /* GetTickCount64() when they were last looked at */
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

static struct cl_record_entry *cl_record_add(UINT64 hash)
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
    memset(entry, 0, sizeof(*entry));
    entry->hash = hash;
    return entry;
}

/* Lets go of the record "entry" was to write. */
static void cl_record_entry_drop(struct cl_record_entry *entry)
{
    free(entry->source);
    free(entry->binary);
    entry->source = NULL;
    entry->binary = NULL;
    entry->new_binary_size = 0;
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

/* Reads "size" bytes at "offset" of the file. */
static BOOL cl_record_read(DWORD offset, void *buffer, DWORD size)
{
    DWORD read;

    return SetFilePointer(cl_record.file, offset, NULL, FILE_BEGIN) == offset
            && ReadFile(cl_record.file, buffer, size, &read, NULL) && read == size;
}

/* The recorded source of "entry", which the caller frees, or NULL. */
static char *cl_record_read_source(const struct cl_record_entry *entry)
{
    char *source;

    if (!entry->offset || !(source = malloc(entry->size + 1)))
        return NULL;
    if (!cl_record_read(entry->offset, source, entry->size))
    {
        free(source);
        return NULL;
    }
    source[entry->size] = 0;
    if (strlen(source) != entry->size)
    {
        free(source);
        return NULL;
    }
    return source;
}

/* Appends a record of "source" for "entry", with "binary" unless it is NULL, after the header if the file has none
 * yet. */
static void cl_record_append(struct cl_record_entry *entry, const char *source, size_t size,
        const unsigned char *binary, size_t binary_size)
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
    if (!binary || binary_size > CL_RECORD_MAX_BINARY)
        binary_size = 0;
    if (cl_record.file == INVALID_HANDLE_VALUE || cl_record.unverified || !size || size > CL_RECORD_MAX_SOURCE
            || (UINT64)cl_record.file_size + sizeof(cl_record.header) + sizeof(record) + size + binary_size
            > CL_RECORD_MAX_FILE)
        return;
    if (!cl_record.file_size)
    {
        /* OpenCL built the source: its device is known */
        cl_record.header.device_key = cl_caps.device_key;
        SetFilePointer(cl_record.file, 0, NULL, FILE_BEGIN);
        if (!WriteFile(cl_record.file, &cl_record.header, sizeof(cl_record.header), &written, NULL)
                || written != sizeof(cl_record.header))
            goto fail;
        cl_record.file_size = sizeof(cl_record.header);
    }
    record.size = size;
    record.binary_size = binary_size;
    record.hash = entry->hash;
    record.binary_hash = binary_size ? cl_record_hash(CL_RECORD_HASH_INIT, binary, binary_size) : 0;
    /* lookups read elsewhere in the file */
    if (SetFilePointer(cl_record.file, cl_record.file_size, NULL, FILE_BEGIN) != cl_record.file_size
            || !WriteFile(cl_record.file, &record, sizeof(record), &written, NULL) || written != sizeof(record)
            || !WriteFile(cl_record.file, source, size, &written, NULL) || written != size
            || (binary_size && (!WriteFile(cl_record.file, binary, binary_size, &written, NULL)
            || written != binary_size)))
        goto fail;
    /* a binary is the entry's from now on; a source alone only takes the place of none */
    if (binary_size || !entry->offset)
    {
        entry->offset = cl_record.file_size + sizeof(record);
        entry->size = size;
        entry->binary_size = binary_size;
        entry->binary_hash = record.binary_hash;
    }
    cl_record.file_size += sizeof(record) + size + binary_size;
    return;

fail:
    WARN_(d3d)("Failed to write an OpenCL kernel record, error %lu.\n", GetLastError());
    CloseHandle(cl_record.file);
    cl_record.file = INVALID_HANDLE_VALUE;
}

/* Opens the program's file and reads its records; the file is left open, cut after the last whole one. Called with
 * the device's OpenGL context current. */
static void cl_record_load(struct wined3d_context_gl *context_gl)
{
    const IMAGE_NT_HEADERS *nt = RtlImageNtHeader(GetModuleHandleW(L"wined3d.dll"));
    struct cl_record_header header;
    struct cl_record_entry *entry;
    struct cl_record_data record;
    DWORD size, offset = 0;
    WCHAR path[MAX_PATH + 64];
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
    cl_record.file = file;

    size = GetFileSize(file, NULL);
    memset(&header, 0, sizeof(header));
    if (size > sizeof(header) && size <= CL_RECORD_MAX_FILE)
        cl_record_read(0, &header, sizeof(header));
    /* a file with records starts OpenCL now, which a dispatch would start later */
    if (header.magic == CL_RECORD_MAGIC && header.version == CL_RECORD_VERSION && wined3d_cl_available(context_gl)
            && header.device_key == cl_caps.device_key)
    {
        offset = sizeof(header);
        while (size - offset >= sizeof(record) && cl_record_read(offset, &record, sizeof(record)))
        {
            DWORD data = offset + sizeof(record);

            if (!record.size || record.size > CL_RECORD_MAX_SOURCE || record.binary_size > CL_RECORD_MAX_BINARY
                    || record.size + record.binary_size > size - data)
                break;
            /* a later record of a source takes the place of one without a binary */
            if (!(entry = cl_record_find(record.hash)))
                entry = cl_record_add(record.hash);
            else if (!record.binary_size && entry->binary_size)
                entry = NULL;
            if (entry)
            {
                entry->offset = data;
                entry->size = record.size;
                entry->binary_size = record.binary_size;
                entry->binary_hash = record.binary_hash;
            }
            offset = data + record.size + record.binary_size;
        }
    }

    if (cl_record.count)
    {
        /* a file of another build of wined3d waits for the sources the program asks for */
        cl_record.unverified = header.wined3d_timestamp != cl_record.header.wined3d_timestamp;
        cl_record.header.device_key = header.device_key;
        cl_record.file_size = offset;
    }
    else
    {
        /* a new file, one of another device or version, or one without records: the header is written with the
         * first */
        offset = 0;
        cl_record.file_size = 0;
    }
    SetFilePointer(file, offset, NULL, FILE_BEGIN);
    SetEndOfFile(file);
    cl_record.loaded = cl_record.count;
    TRACE_(d3d_perf)("OpenCL kernel record %s: %u sources%s.\n", debugstr_w(path), cl_record.loaded,
            cl_record.unverified ? ", of another build of wined3d" : "");
}

/* Decides about a file of another build of wined3d by the sources asked for so far (see the top of this file),
 * and writes what this run added to it. Returns whether the file is kept whole. */
static BOOL cl_record_judge(void)
{
    BOOL keep = cl_record.found * 10 >= cl_record.asked * 9;
    unsigned int i, count;
    DWORD written;

    TRACE_(d3d_perf)("OpenCL kernel record of another build of wined3d: %u of the %u sources asked for are in it; "
            "%s.\n", cl_record.found, cl_record.asked, keep ? "kept" : "only those asked for are kept");
    cl_record.unverified = FALSE;
    if (!keep)
    {
        /* the sources asked for in this run, written from the file's start, record by record, as a new file is;
         * those the file has are read from it first */
        for (i = count = 0; i < cl_record.count; ++i)
        {
            struct cl_record_entry *entry = &cl_record.entries[i];

            if (!entry->used)
            {
                cl_record_entry_drop(entry);
                continue;
            }
            if (!entry->source && entry->offset && (entry->source = cl_record_read_source(entry))
                    && entry->binary_size && (entry->binary = malloc(entry->binary_size)))
            {
                if (cl_record_read(entry->offset + entry->size, entry->binary, entry->binary_size))
                    entry->new_binary_size = entry->binary_size;
                else
                {
                    free(entry->binary);
                    entry->binary = NULL;
                }
            }
            entry->offset = entry->binary_size = 0;
            cl_record.entries[count++] = *entry;
        }
        cl_record.count = count;
        cl_record.loaded = 0;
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
        if (!WriteFile(cl_record.file, &cl_record.header, sizeof(cl_record.header), &written, NULL)
                || written != sizeof(cl_record.header))
        {
            WARN_(d3d)("Failed to write an OpenCL kernel record header, error %lu.\n", GetLastError());
            CloseHandle(cl_record.file);
            cl_record.file = INVALID_HANDLE_VALUE;
        }
    }
    for (i = 0; i < cl_record.count; ++i)
    {
        struct cl_record_entry *entry = &cl_record.entries[i];

        if (entry->source)
            cl_record_append(entry, entry->source, strlen(entry->source), entry->binary, entry->new_binary_size);
        cl_record_entry_drop(entry);
    }
    return keep;
}

/* Hands the file's sources without binaries that this run has not built yet to unix_cl_prebuild. Called on a
 * thread with an OpenGL context of the device's share group current. */
static void cl_record_prebuild(void)
{
    struct wined3d_cl_prebuild_params params = {0};
    unsigned int i, count = 0;
    UINT64 *sources;
    NTSTATUS status;

    cl_record.prebuild_started = TRUE;
    if (!cl_record.loaded || !(sources = malloc(cl_record.loaded * sizeof(*sources))))
        return;
    for (i = 0; i < cl_record.loaded; ++i)
    {
        const struct cl_record_entry *entry = &cl_record.entries[i];
        char *source;

        if (!entry->used && !entry->binary_size && (source = cl_record_read_source(entry)))
            sources[count++] = (ULONG_PTR)source;
    }
    params.group = (ULONG_PTR)cl_record.device;
    params.sources = (ULONG_PTR)sources;
    params.count = count;
    if (count && (status = WINE_UNIX_CALL(unix_cl_prebuild, &params)))
        WARN_(d3d)("Failed to build OpenCL kernels ahead, status %#lx.\n", status);
    else if (count)
        TRACE_(d3d_perf)("Building %u OpenCL kernels ahead.\n", count);
    /* the Unix side has its own copies */
    for (i = 0; i < count; ++i)
        free((char *)(ULONG_PTR)sources[i]);
    free(sources);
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

/* The recorded binary of "source", which the caller frees, or NULL: one the record has of that source byte for
 * byte, intact. With an OpenGL context current. */
static unsigned char *cl_record_binary(const char *source, DWORD *binary_size)
{
    struct wined3d_context_gl *context_gl = wined3d_context_gl_get_current();
    unsigned char *data = NULL, *binary = NULL;
    struct cl_record_entry *entry;
    size_t size = strlen(source);

    *binary_size = 0;
    if (!context_gl || !context_gl->c.device)
        return NULL;
    EnterCriticalSection(&cl_record_cs);
    if (!cl_record.started)
        cl_record_start(context_gl);
    if (!cl_record.disabled && cl_record.file != INVALID_HANDLE_VALUE
            && (entry = cl_record_find(cl_record_hash(CL_RECORD_HASH_INIT, source, size)))
            && entry->offset && entry->binary_size && (data = malloc(entry->size + entry->binary_size))
            && cl_record_read(entry->offset, data, entry->size + entry->binary_size))
    {
        if (entry->size == size && !memcmp(data, source, size)
                && cl_record_hash(CL_RECORD_HASH_INIT, data + size, entry->binary_size) == entry->binary_hash)
        {
            if ((binary = malloc(entry->binary_size)))
            {
                memcpy(binary, data + size, entry->binary_size);
                *binary_size = entry->binary_size;
            }
        }
        else
        {
            /* a damaged binary, or another source of the same hash: this build's is recorded in its place */
            WARN_(d3d)("The OpenCL kernel record's binary of source %s does not match.\n",
                    wine_dbgstr_longlong(entry->hash));
            entry->binary_size = 0;
        }
    }
    LeaveCriticalSection(&cl_record_cs);
    free(data);
    return binary;
}

/* Records the source "source" of "entry" with "binary" (NULL for none), which it takes: appended, or kept until
 * another build's file is decided about. */
static void cl_record_write(struct cl_record_entry *entry, const char *source, unsigned char *binary,
        DWORD binary_size)
{
    if (!cl_record.unverified)
    {
        cl_record_append(entry, source, strlen(source), binary, binary_size);
        free(binary);
        return;
    }
    if (source != entry->source)
    {
        cl_record_entry_drop(entry);
        if (!(entry->source = strdup(source)))
        {
            free(binary);
            return;
        }
    }
    free(entry->binary);
    entry->binary = binary;
    entry->new_binary_size = binary ? binary_size : 0;
}

/* The binary of the program of "kernel" (unix_cl_kernel_binary), which the caller frees, or NULL. */
static unsigned char *cl_record_kernel_binary(uint64_t kernel, DWORD *size)
{
    struct wined3d_cl_kernel_binary_params params = {.kernel = kernel};
    unsigned char *binary;

    *size = 0;
    if (WINE_UNIX_CALL(unix_cl_kernel_binary, &params) || !params.size || params.size > CL_RECORD_MAX_BINARY
            || !(binary = malloc(params.size)))
        return NULL;
    params.buffer = (ULONG_PTR)binary;
    if (WINE_UNIX_CALL(unix_cl_kernel_binary, &params) || !params.size)
    {
        free(binary);
        return NULL;
    }
    *size = params.size;
    return binary;
}

/* After unix_cl_build built "source" as "kernel" in "ticks", which "ahead" (enum wined3d_cl_ahead) says what the
 * thread had done with, and "refused" whether OpenCL refused the record's binary of it: records the source and the
 * build's binary, or counts it while another build's file is decided about. With an OpenGL context current. */
static void cl_record_built(const char *source, unsigned int ahead, LONGLONG ticks, uint64_t kernel, BOOL refused)
{
    struct wined3d_context_gl *context_gl = wined3d_context_gl_get_current();
    unsigned char *binary = NULL;
    struct cl_record_entry *entry;
    size_t size = strlen(source);
    DWORD binary_size = 0;
    BOOL first;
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
    ++cl_record.ahead[min(ahead, WINED3D_CL_AHEAD_RECORDED)];
    cl_record.build_time += ticks;

    if (!(entry = cl_record_find(hash)) && !(entry = cl_record_add(hash)))
    {
        LeaveCriticalSection(&cl_record_cs);
        return;
    }
    first = !entry->used;
    entry->used = TRUE;
    /* this build's binary takes its place */
    if (refused)
        entry->binary_size = 0;
    if (cl_record.unverified && first)
    {
        char *recorded = NULL;

        ++cl_record.asked;
        if ((unsigned int)(entry - cl_record.entries) < cl_record.loaded && entry->size == size
                && (recorded = cl_record_read_source(entry)) && !strcmp(recorded, source))
            ++cl_record.found;
        else if (entry->offset)
            /* the same hash for another text: the record is to hold this run's */
            entry->offset = entry->binary_size = 0;
        free(recorded);
    }
    /* a source the record does not have, or has without a binary, which this build gives */
    if (!entry->binary_size && !entry->binary && ahead != WINED3D_CL_AHEAD_RECORDED)
    {
        /* none while the build goes on in the background */
        if (!(binary = cl_record_kernel_binary(kernel, &binary_size)))
        {
            if (!entry->kernel)
                ++cl_record.pending;
            entry->kernel = kernel;
        }
    }
    if ((!entry->offset && !entry->source) || (binary && !entry->binary_size && !entry->binary))
        cl_record_write(entry, source, binary, binary_size);
    else
        free(binary);
    if (cl_record.unverified && cl_record.asked >= CL_RECORD_JUDGE)
        cl_record_judge();
    if (!cl_record.unverified && !cl_record.prebuild_started)
        cl_record_prebuild();
    LeaveCriticalSection(&cl_record_cs);
}

/* Records the binary of the kernel of "entry" if its build has ended; returns whether it has. Called with
 * cl_record_cs held. */
static BOOL cl_record_take_binary(struct cl_record_entry *entry)
{
    unsigned char *binary;
    DWORD binary_size;
    char *source;

    if (!(binary = cl_record_kernel_binary(entry->kernel, &binary_size)))
        return FALSE;
    entry->kernel = 0;
    --cl_record.pending;
    if (entry->binary_size || entry->binary)
        free(binary);
    else if (entry->source)
        cl_record_write(entry, entry->source, binary, binary_size);
    else if ((source = cl_record_read_source(entry)))
    {
        cl_record_write(entry, source, binary, binary_size);
        free(source);
    }
    else
        free(binary);
    return TRUE;
}

/* A dispatch: records the binaries of builds that went on in the background and have ended since, looking at most
 * twice a second. */
static void cl_record_poll(void)
{
    unsigned int i;
    ULONGLONG now;

    if (!cl_record.pending || (now = GetTickCount64()) - cl_record.polled < 500)
        return;
    EnterCriticalSection(&cl_record_cs);
    cl_record.polled = now;
    for (i = 0; i < cl_record.count && cl_record.pending; ++i)
    {
        if (cl_record.entries[i].kernel)
            cl_record_take_binary(&cl_record.entries[i]);
    }
    LeaveCriticalSection(&cl_record_cs);
}

/* "kernel" is being released: its binary is recorded if its build has ended, and it is looked at no more. */
static void cl_record_release(uint64_t kernel)
{
    unsigned int i;

    if (!cl_record.pending)
        return;
    EnterCriticalSection(&cl_record_cs);
    for (i = 0; i < cl_record.count; ++i)
    {
        struct cl_record_entry *entry = &cl_record.entries[i];

        if (entry->kernel != kernel)
            continue;
        if (!cl_record_take_binary(entry))
        {
            entry->kernel = 0;
            --cl_record.pending;
        }
        break;
    }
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
    /* what has ended of the builds in the background */
    for (i = 0; i < cl_record.count && cl_record.pending; ++i)
    {
        if (cl_record.entries[i].kernel)
            cl_record_take_binary(&cl_record.entries[i]);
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
        TRACE_(d3d_perf)("OpenCL kernel builds: %u from recorded binaries, %u built ahead, %u waited for, "
                "%u failed ahead, %u asked for first, %u others; %u ms in all.\n",
                cl_record.ahead[WINED3D_CL_AHEAD_RECORDED], cl_record.ahead[WINED3D_CL_AHEAD_BUILT],
                cl_record.ahead[WINED3D_CL_AHEAD_WAITED], cl_record.ahead[WINED3D_CL_AHEAD_FAILED],
                cl_record.ahead[WINED3D_CL_AHEAD_FIRST], cl_record.ahead[WINED3D_CL_AHEAD_NONE],
                (unsigned int)(cl_record.build_time * 1000 / frequency.QuadPart));
    }
    /* with fewer sources asked for, another build's file stays as it is, and what this run added is not written */
    if (cl_record.unverified && cl_record.asked >= min(CL_RECORD_JUDGE_STOP, cl_record.loaded))
        cl_record_judge();
    cl_record.unverified = FALSE;
    for (i = 0; i < cl_record.count; ++i)
        cl_record_entry_drop(&cl_record.entries[i]);
    free(cl_record.entries);
    cl_record.entries = NULL;
    cl_record.count = cl_record.capacity = cl_record.loaded = 0;
    if (cl_record.file != INVALID_HANDLE_VALUE)
        CloseHandle(cl_record.file);
    cl_record.file = INVALID_HANDLE_VALUE;
    cl_record.file_size = 0;
    cl_record.path[0] = 0;
    cl_record.device = NULL;
    cl_record.pending = 0;
    cl_record.started = cl_record.disabled = cl_record.prebuild_started = FALSE;
    LeaveCriticalSection(&cl_record_cs);
}
