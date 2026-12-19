/*
 * WINESKIN: GLSL shaders compiled ahead of their first use.
 *
 * OS X 10.9's OpenGL offers no program binary formats, so nothing a driver
 * compiled can be kept on disk, and a shader is compiled when a draw first
 * needs it: tens of milliseconds, sometimes hundreds, in the frame where
 * something first appears.
 *
 * This file, which glsl_shader.c includes, keeps per program the GLSL source
 * of every shader object wined3d compiled for it (shader_glsl_compile asks
 * here first). On a
 * later run a worker thread with an OpenGL context of its own, in the device's
 * share group, compiles those sources in the order they were first needed,
 * while the game loads. When the command stream thread then generates the same
 * source, it takes the compiled shader object in place of the one it was about
 * to compile. A source the worker has not reached is compiled by the command
 * stream thread as before; one it is compiling is waited for.
 *
 * This is the cache of Dolphin and DXVK as far as this OpenGL allows: the
 * driver can't hand out what it compiled, so the cache keeps what to compile,
 * and the work moves from the frame that first needs a shader to the next
 * launch's loading time.
 *
 * The file is <folder>/Shaders/<hash of the program's path and the device's
 * feature level>.glsl-cache, where the folder is the wrapper's own in
 * ~/Library/Caches (WINESKIN_CACHE_FOLDER, which the wrapper's launcher sets)
 * or, for a program run without a launcher, ~/Library/Caches/Wineskin. (A
 * game's Direct3D 9 and Direct3D 11 renderers need different shaders, and each
 * would compile the other's.) It has a header naming this build of wined3d and the OpenGL
 * renderer (another renderer starts an empty file), then one record per
 * source. Shaders are keyed by their GLSL text, so the generator runs as it
 * always does and whatever selects a variant is part of the key. Programs are
 * linked on the command stream thread as before. One device at a time is
 * served: the one whose shaders were compiled first.
 *
 * A file of another build of wined3d for the same renderer is read, but the
 * worker waits: the sources the program asks for are compared with the file's.
 * A source found in it, byte for byte, is the shader the file recorded, as the
 * text is all the driver compiles. When at least 90 % of the first 48 sources
 * asked for are found, this build generates the program's shaders as the other
 * did: the header names this build and the worker starts. Otherwise the file
 * keeps only the sources asked for in this run and the programs made of them.
 * A device that stops before it asked for 48 is judged the same way by those
 * it asked for, if they are 16 or more or as many as the file has; with fewer
 * the file stays as it is. What a run adds before the judgement is written
 * after it, and not at all if there is none.
 *
 * The driver generates a program's code at its first draw, which can take far
 * longer than compiling and linking (~/WineskinTests/perf/tools/prelink.c: 95
 * ms for a draw after a 14 ms link). It keeps that code by the program's
 * contents, for every context of the share group: once any context has drawn
 * with a program, a program linked from the same sources costs 2 ms at its
 * first draw. Of the draw state only the sample count matters. So the file
 * also records each program wined3d links, as the hashes of its shaders'
 * sources, the sample count of its first draw's framebuffer and its kind of
 * primitive; the worker compiles what it needs of the sources, links each recorded
 * program and draws once with it into a tiny framebuffer of that sample count. It leaves out the
 * programs the command stream thread has linked for a draw of its own in this run: the driver
 * has their code. (Unity draws with all the shaders of a game while it loads.) Each step
 * (a shader, or linking and drawing) takes the OpenGL calls for itself, so that the command stream
 * thread can go on between them (precompile_gl_lock()).
 *
 * NVIDIA's driver also keeps the code on the disk, in a file for each executable, for the processes
 * that start later (~/WineskinTests/perf/tools/procwarm.c: a first draw takes 2.4 ms in the next one,
 * 143 ms in the first). Linking and drawing ahead then saves the program nothing, and the worker only
 * compiles the shaders: once PRECOMPILE_CACHED_DRAWS draws in a row were quick, it draws with one program in
 * PRECOMPILE_CACHED_PROBE, and with all again when such a draw is slow.
 *
 * A 32-bit process can run out of address space, and a compiled shader
 * object that waits to be taken holds about 120 KB of it. When little is left,
 * objects are given up (glsl_shader.c wined3d_glsl_make_shader_room()): first
 * the code of those the program has linked from, then those that wait to be
 * taken, of the sources used least recently first. The latter sources are not
 * compiled ahead at later launches either, so that the set that is settles on one
 * that fits; the worker stops compiling ahead when little is left and no object
 * of the first kind. Which launch last used a source, and whether it was given up,
 * is kept beside the cache in <name>.glsl-cache.use; a source given up that
 * the program uses again is compiled when it is drawn with, like one never
 * seen, and is compiled ahead from then on. Nothing is given up for its age
 * or number alone. After its pass the worker stays in such a process to write that file,
 * without its OpenGL context (while a worker has one, the command stream thread locks each operation).
 *
 * HKCU\Software\Wine\Direct3D\ShaderPrecompile "n" (or WINE_D3D_CONFIG
 * "ShaderPrecompile=n") turns it off. WINEDEBUG=+d3d_perf reports what the
 * worker compiled and what was taken.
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

#define PRECOMPILE_MAGIC        0x43505357  /* "WSPC" */
#define PRECOMPILE_VERSION      3
#define PRECOMPILE_MAX_FILE     (64 * 1024 * 1024)
#define PRECOMPILE_MAX_SOURCE   (1024 * 1024)
#define PRECOMPILE_USE_MAGIC    0x55505357  /* "WSPU" */
#define SHADER_LOW_SPACE        (160u * 1024 * 1024)
#define PRECOMPILE_JUDGE        48          /* sources asked for that decide about another build's file */
#define PRECOMPILE_JUDGE_STOP   16          /* the fewest that decide when the device stops */
#define PRECOMPILE_CACHED_US    10000       /* a first draw that takes less had the program's code from the driver's cache */
#define PRECOMPILE_CACHED_DRAWS 16          /* so many of them in a row, and only one program in */
#define PRECOMPILE_CACHED_PROBE 8           /* so many is still drawn with */

struct precompile_header
{
    DWORD magic;
    DWORD version;
    DWORD wined3d_timestamp;    /* link time of this wined3d.dll */
    DWORD renderer;             /* hash of GL_RENDERER and GL_VERSION */
};

struct precompile_record
{
    DWORD type;                 /* GL_VERTEX_SHADER, ..., or 0 for a program (struct precompile_program_data) */
    DWORD size;                 /* bytes of source that follow, no terminator */
    UINT64 hash;
};

struct precompile_program_data
{
    UINT64 shaders[4];          /* source hashes: vertex, geometry, pixel, and the second vertex stage object
                                 * of a program for shaders before version 4 (the one that passes the vertex
                                 * shader's outputs on); 0 for none */
    DWORD samples;              /* of the framebuffer of its first draw, 0 for one sample */
    DWORD primitive;            /* GL_POINTS, GL_LINES, GL_TRIANGLES or an adjacency kind */
};

struct precompile_program
{
    UINT64 hash;
    struct precompile_program_data data;
    BOOL used;                  /* the command stream thread has linked it for a draw in this run */
};

enum precompile_state
{
    PRECOMPILE_PENDING,         /* read from the file, the worker has not reached it */
    PRECOMPILE_BUSY,            /* the worker is compiling it */
    PRECOMPILE_READY,           /* compiled, id is the shader object */
    PRECOMPILE_DONE,            /* taken, compiled by the command stream thread, or failed */
};

struct precompile_entry
{
    UINT64 hash;
    enum precompile_state state;
    GLenum type;
    GLuint id;
    char *source;               /* until the device stops */
    DWORD last_launch;          /* the launch that last used the source (32-bit processes) */
    BOOL dropped;               /* given up for want of address space: not compiled ahead */
    BOOL used;                  /* asked for in this run */
    DWORD offset;               /* of its record in the file, 0 for none (wined3d_shader_precompile_source()) */
};

/* <name>.glsl-cache.use: this header, then a record for each source */
struct precompile_use_header
{
    DWORD magic;
    DWORD launch;               /* the number of the launch that wrote the file */
};

struct precompile_use_record
{
    UINT64 hash;
    DWORD last_launch;
    DWORD dropped;
};

/* the shader object the command stream attached for a source */
struct precompile_object
{
    GLuint id;
    UINT64 hash;
};

static CRITICAL_SECTION precompile_cs;
static CRITICAL_SECTION_DEBUG precompile_cs_debug =
{
    0, 0, &precompile_cs,
    {&precompile_cs_debug.ProcessLocksList,
    &precompile_cs_debug.ProcessLocksList},
    0, 0, {(DWORD_PTR)(__FILE__ ": precompile_cs")}
};
static CRITICAL_SECTION precompile_cs = {&precompile_cs_debug, -1, 0, 0, 0, 0};

/* precompile_cs guards all of it */
static struct
{
    BOOL started, disabled;
    DWORD owner;                /* the thread that compiles the device's shaders; another device's is left alone */
    const struct wined3d_gl_info *gl_info;
    struct precompile_entry *entries;
    unsigned int count, capacity;
    struct precompile_program *programs;
    unsigned int program_count, program_capacity, programs_loaded;
    struct precompile_object *objects;
    unsigned int object_count, object_capacity;
    unsigned int loaded;        /* entries read from the file, which the worker walks */
    HANDLE file;                /* open for appending, or INVALID_HANDLE_VALUE */
    DWORD file_size;
    struct precompile_header header;    /* of this build and renderer */
    BOOL unverified;            /* the file is another build's: nothing is appended until it is decided about */
    unsigned int asked, found;  /* sources asked for while unverified, and those of them found in the file */
    HANDLE thread, progress;    /* progress is set each time the worker finishes a shader */
    BOOL stop;
    HGLRC share_ctx;
    int pixel_format;
    DWORD launch;               /* this launch's number in the .use file */
    BOOL use_changed;           /* since the .use file was written */
    const LONG *releasable;     /* how many shader objects can be released before one compiled ahead is given up */
    WCHAR use_path[MAX_PATH + 72];
}
precompile = { .file = INVALID_HANDLE_VALUE };

static UINT64 hash_bytes(UINT64 hash, const void *data, size_t size)
{
    const unsigned char *p = data;

    while (size--)
        hash = (hash ^ *p++) * 0x100000001b3ull;    /* FNV-1a */
    return hash;
}

#define HASH_INIT 0xcbf29ce484222325ull

static BOOL precompile_enabled(void)
{
    const char *env = getenv("WINE_D3D_CONFIG"), *p;
    char buffer[8];
    DWORD size = sizeof(buffer);

    if (env && (p = strstr(env, "ShaderPrecompile=")))
        return p[17] != 'n' && p[17] != 'N';
    if (!RegGetValueA(HKEY_CURRENT_USER, "Software\\Wine\\Direct3D", "ShaderPrecompile",
            RRF_RT_REG_SZ, NULL, buffer, &size))
        return buffer[0] != 'n' && buffer[0] != 'N';
    return TRUE;
}

static struct precompile_entry *find_entry(UINT64 hash)
{
    unsigned int i;

    /* a few hundred entries, looked up once per shader object */
    for (i = 0; i < precompile.count; ++i)
    {
        if (precompile.entries[i].hash == hash)
            return &precompile.entries[i];
    }
    return NULL;
}

static struct precompile_entry *add_entry(UINT64 hash, GLenum type, enum precompile_state state, char *source)
{
    struct precompile_entry *entry;

    if (precompile.count == precompile.capacity)
    {
        unsigned int capacity = max(256, precompile.capacity * 2);

        if (!(entry = realloc(precompile.entries, capacity * sizeof(*entry))))
            return NULL;
        precompile.entries = entry;
        precompile.capacity = capacity;
    }
    entry = &precompile.entries[precompile.count++];
    entry->hash = hash;
    entry->state = state;
    entry->type = type;
    entry->id = 0;
    entry->source = source;
    entry->last_launch = precompile.launch;
    entry->dropped = FALSE;
    entry->used = FALSE;
    entry->offset = 0;
    return entry;
}

static struct precompile_program *find_program(UINT64 hash)
{
    unsigned int i;

    for (i = 0; i < precompile.program_count; ++i)
        if (precompile.programs[i].hash == hash) return &precompile.programs[i];
    return NULL;
}

static BOOL add_program(UINT64 hash, const struct precompile_program_data *data)
{
    if (precompile.program_count == precompile.program_capacity)
    {
        unsigned int capacity = max(64, precompile.program_capacity * 2);
        struct precompile_program *p;

        if (!(p = realloc(precompile.programs, capacity * sizeof(*p))))
            return FALSE;
        precompile.programs = p;
        precompile.program_capacity = capacity;
    }
    precompile.programs[precompile.program_count].hash = hash;
    precompile.programs[precompile.program_count].data = *data;
    precompile.programs[precompile.program_count++].used = FALSE;
    return TRUE;
}

static void set_object_hash(GLuint id, UINT64 hash)
{
    unsigned int i;

    for (i = 0; i < precompile.object_count; ++i)
    {
        if (precompile.objects[i].id == id)
        {
            precompile.objects[i].hash = hash;
            return;
        }
    }
    if (precompile.object_count == precompile.object_capacity)
    {
        unsigned int capacity = max(256, precompile.object_capacity * 2);
        struct precompile_object *o;

        if (!(o = realloc(precompile.objects, capacity * sizeof(*o))))
            return;
        precompile.objects = o;
        precompile.object_capacity = capacity;
    }
    precompile.objects[precompile.object_count].id = id;
    precompile.objects[precompile.object_count++].hash = hash;
}

static UINT64 get_object_hash(GLuint id)
{
    unsigned int i;

    for (i = 0; id && i < precompile.object_count; ++i)
        if (precompile.objects[i].id == id) return precompile.objects[i].hash;
    return 0;
}

static BOOL get_cache_path(WCHAR *path, unsigned int size)
{
    const struct wined3d_context_gl *context_gl;
    WCHAR module[MAX_PATH], dir[MAX_PATH];
    UINT64 hash, plain_hash;
    unsigned int len, i;

    if (!(len = GetModuleFileNameW(NULL, module, ARRAY_SIZE(module))) || len == ARRAY_SIZE(module))
        return FALSE;
    CharLowerBuffW(module, len);
    hash = hash_bytes(HASH_INIT, module, len * sizeof(*module));
    plain_hash = hash;
    if ((context_gl = wined3d_context_gl_get_current()) && context_gl->c.device && context_gl->c.device->cs)
    {
        DWORD level = context_gl->c.device->cs->c.state->feature_level;

        hash = hash_bytes(hash, &level, sizeof(level));
    }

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
    CreateDirectoryW(dir, NULL);
    wcscat(dir, L"\\Shaders");
    CreateDirectoryW(dir, NULL);
    if (wcslen(dir) + 32 > size)
        return FALSE;
    /* a file named after the path alone belongs to no device */
    wcscpy(path, dir);
    len = wcslen(path);
    path[len++] = '\\';
    for (i = 0; i < 16; ++i)
        path[len++] = L"0123456789abcdef"[(plain_hash >> (60 - 4 * i)) & 0xf];
    wcscpy(path + len, L".glsl-cache");
    if (plain_hash != hash)
        DeleteFileW(path);

    len -= 16;
    for (i = 0; i < 16; ++i)
        path[len++] = L"0123456789abcdef"[(hash >> (60 - 4 * i)) & 0xf];
    wcscpy(path + len, L".glsl-cache");
    return TRUE;
}

#ifndef _WIN64
/* Reads which launch last used each source and which sources were given up. precompile_cs is held. */
static void load_use_file(const WCHAR *cache_path)
{
    struct precompile_use_header header;
    struct precompile_use_record record;
    struct precompile_entry *entry;
    unsigned int i;
    HANDLE file;
    DWORD read;

    wcscpy(precompile.use_path, cache_path);
    wcscat(precompile.use_path, L".use");
    precompile.launch = 1;
    file = CreateFileW(precompile.use_path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (file != INVALID_HANDLE_VALUE && ReadFile(file, &header, sizeof(header), &read, NULL)
            && read == sizeof(header) && header.magic == PRECOMPILE_USE_MAGIC)
        precompile.launch = header.launch + 1;
    else if (file != INVALID_HANDLE_VALUE)
    {
        CloseHandle(file);
        file = INVALID_HANDLE_VALUE;
    }
    /* a source the file does not have was recorded by the launch before this one */
    for (i = 0; i < precompile.count; ++i)
        precompile.entries[i].last_launch = precompile.launch - 1;
    while (file != INVALID_HANDLE_VALUE && ReadFile(file, &record, sizeof(record), &read, NULL)
            && read == sizeof(record))
    {
        if (!(entry = find_entry(record.hash)))
            continue;
        entry->last_launch = record.last_launch;
        if ((entry->dropped = !!record.dropped) && entry->state == PRECOMPILE_PENDING)
            entry->state = PRECOMPILE_DONE;
    }
    if (file != INVALID_HANDLE_VALUE)
        CloseHandle(file);
}

/* precompile_cs is held. */
static void save_use_file(void)
{
    struct precompile_use_header *header;
    struct precompile_use_record *records;
    WCHAR tmp[MAX_PATH + 80];
    unsigned int i;
    DWORD written;
    HANDLE file;
    size_t size;

    if (!precompile.use_path[0] || !precompile.count)
        return;
    size = sizeof(*header) + precompile.count * sizeof(*records);
    if (!(header = malloc(size)))
        return;
    header->magic = PRECOMPILE_USE_MAGIC;
    header->launch = precompile.launch;
    records = (struct precompile_use_record *)(header + 1);
    for (i = 0; i < precompile.count; ++i)
    {
        records[i].hash = precompile.entries[i].hash;
        records[i].last_launch = precompile.entries[i].last_launch;
        records[i].dropped = precompile.entries[i].dropped;
    }
    precompile.use_changed = FALSE;
    wcscpy(tmp, precompile.use_path);
    wcscat(tmp, L".tmp");
    file = CreateFileW(tmp, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file != INVALID_HANDLE_VALUE)
    {
        BOOL ok = WriteFile(file, header, size, &written, NULL) && written == size;

        CloseHandle(file);
        if (!ok || !MoveFileExW(tmp, precompile.use_path, MOVEFILE_REPLACE_EXISTING))
            DeleteFileW(tmp);
    }
    free(header);
}

/* Whether little address space is left to the Mac's side of the process, and how much ("space", or NULL). */
static BOOL precompile_space_low(SIZE_T *space)
{
    static SIZE_T limit;
    SIZE_T size[2];

    if (!limit)
    {
        const char *env = getenv("WINESKIN_SHADER_LOW_SPACE");

        limit = env && *env ? (SIZE_T)strtoul(env, NULL, 10) << 20 : SHADER_LOW_SPACE;
    }
    if (NtQueryInformationProcess(GetCurrentProcess(), ProcessWineskinHostFreeSpace, size, sizeof(size), NULL)
            || size[0] >= limit)
        return FALSE;
    if (space)
        *space = size[0];
    return TRUE;
}

/* Deletes up to "max" shader objects that wait to be taken, those of the sources used least
 * recently first (of equally recent ones, those recorded first), and gives those sources up. With an OpenGL context of
 * the share group current, on the thread that compiles the device's shaders. Returns how many. */
static unsigned int precompile_evict(const struct wined3d_gl_info *gl_info, unsigned int max)
{
    unsigned int i, count = 0;

    if (!precompile.started || precompile.owner != GetCurrentThreadId())
        return 0;

    EnterCriticalSection(&precompile_cs);
    while (count < max)
    {
        struct precompile_entry *oldest = NULL;

        for (i = 0; i < precompile.loaded; ++i)
        {
            struct precompile_entry *entry = &precompile.entries[i];

            if (entry->state == PRECOMPILE_READY && (!oldest || entry->last_launch < oldest->last_launch))
                oldest = entry;
        }
        if (!oldest)
            break;
        GL_EXTCALL(glDeleteShader(oldest->id));
        oldest->id = 0;
        oldest->state = PRECOMPILE_DONE;
        oldest->dropped = TRUE;
        ++count;
    }
    if (count)
        save_use_file();
    LeaveCriticalSection(&precompile_cs);
    if (count)
        gl_info->gl_ops.gl.p_glFlush();
    return count;
}
#endif /* _WIN64 */

/* Open the program's file and read its records. The file is left open, positioned at its end. */
static void load_cache(const struct wined3d_gl_info *gl_info)
{
    const IMAGE_NT_HEADERS *nt = RtlImageNtHeader(GetModuleHandleW(L"wined3d.dll"));
    const char *renderer = (const char *)gl_info->gl_ops.gl.p_glGetString(GL_RENDERER);
    const char *version = (const char *)gl_info->gl_ops.gl.p_glGetString(GL_VERSION);
    struct precompile_header header, expected;
    struct precompile_record record;
    WCHAR path[MAX_PATH + 64];
    DWORD size, read, offset;
    UINT64 hash = HASH_INIT;
    char *data = NULL;
    HANDLE file;

    if (renderer) hash = hash_bytes(hash, renderer, strlen(renderer));
    if (version) hash = hash_bytes(hash, version, strlen(version));
    expected.magic = PRECOMPILE_MAGIC;
    expected.version = PRECOMPILE_VERSION;
    expected.wined3d_timestamp = nt ? nt->FileHeader.TimeDateStamp : 0;
    expected.renderer = (DWORD)hash ^ (DWORD)(hash >> 32);

    if (!get_cache_path(path, ARRAY_SIZE(path)))
        return;
    file = CreateFileW(path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, NULL, OPEN_ALWAYS,
            FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE)
    {
        /* another process of the same program has it */
        WARN_(d3d)("Failed to open %s, error %lu.\n", debugstr_w(path), GetLastError());
        return;
    }

    size = GetFileSize(file, NULL);
    offset = 0;
    memset(&header, 0, sizeof(header));
    if (size >= sizeof(header) && size <= PRECOMPILE_MAX_FILE && (data = malloc(size))
            && ReadFile(file, data, size, &read, NULL) && read == size)
        memcpy(&header, data, sizeof(header));
    precompile.unverified = FALSE;
    precompile.asked = precompile.found = 0;
    if (header.magic == expected.magic && header.version == expected.version && header.renderer == expected.renderer)
    {
        /* a file of another build of wined3d for this renderer waits for the sources the program asks for */
        precompile.unverified = header.wined3d_timestamp != expected.wined3d_timestamp;
        offset = sizeof(header);
        while (size - offset >= sizeof(record))
        {
            char *source;

            memcpy(&record, data + offset, sizeof(record));
            if (!record.size || record.size > PRECOMPILE_MAX_SOURCE || record.size > size - offset - sizeof(record))
                break;
            if (!record.type)
            {
                struct precompile_program_data program;

                if (record.size != sizeof(program))
                    break;
                memcpy(&program, data + offset + sizeof(record), sizeof(program));
                if (!find_program(record.hash))
                    add_program(record.hash, &program);
            }
            else if (!find_entry(record.hash) && (source = malloc(record.size + 1)))
            {
                struct precompile_entry *entry;

                memcpy(source, data + offset + sizeof(record), record.size);
                source[record.size] = 0;
                if (!(entry = add_entry(record.hash, record.type, PRECOMPILE_PENDING, source)))
                    free(source);
                else
                    entry->offset = offset;
            }
            offset += sizeof(record) + record.size;
        }
    }
    free(data);

    if (!offset || (precompile.unverified && !precompile.count))
    {
        /* a new file, one of another renderer, or one of another build without sources */
        precompile.unverified = FALSE;
        precompile.program_count = 0;
        SetFilePointer(file, 0, NULL, FILE_BEGIN);
        WriteFile(file, &expected, sizeof(expected), &read, NULL);
        offset = sizeof(expected);
    }
    /* drop anything after the last whole record */
    SetFilePointer(file, offset, NULL, FILE_BEGIN);
    SetEndOfFile(file);

    precompile.file = file;
    precompile.file_size = offset;
    precompile.header = expected;
    precompile.loaded = precompile.count;
    precompile.programs_loaded = precompile.program_count;
#ifndef _WIN64
    load_use_file(path);
#endif
    TRACE_(d3d_perf)("Shader cache %s: %u sources, %u programs%s.\n", debugstr_w(path), precompile.loaded,
            precompile.programs_loaded, precompile.unverified ? ", of another build of wined3d" : "");
}

static void append_record_data(GLenum type, UINT64 hash, const void *source, size_t size)
{
    struct precompile_record record;
    DWORD written;

    if (precompile.file == INVALID_HANDLE_VALUE || precompile.unverified || !size || size > PRECOMPILE_MAX_SOURCE
            || precompile.file_size + sizeof(record) + size > PRECOMPILE_MAX_FILE)
        return;
    record.type = type;
    record.size = size;
    record.hash = hash;
    if (!WriteFile(precompile.file, &record, sizeof(record), &written, NULL)
            || !WriteFile(precompile.file, source, size, &written, NULL))
    {
        WARN_(d3d)("Failed to write a shader record, error %lu.\n", GetLastError());
        CloseHandle(precompile.file);
        precompile.file = INVALID_HANDLE_VALUE;
        return;
    }
    precompile.file_size += sizeof(record) + size;
}

static void append_record(GLenum type, UINT64 hash, const char *source)
{
    append_record_data(type, hash, source, strlen(source));
}

/* Appends the record of an entry and notes where it is. */
static void append_entry(struct precompile_entry *entry, const char *source)
{
    DWORD offset = precompile.file_size;

    append_record(entry->type, entry->hash, source);
    if (precompile.file_size != offset)
        entry->offset = offset;
}

/* Decides about a file of another build of wined3d by the sources asked for so far (see the top of this file), and
 * writes what this run added to it. Returns whether the file is kept whole. precompile_cs is held. */
static BOOL precompile_judge(void)
{
    unsigned int i, k, count, added = precompile.count - precompile.loaded;
    BOOL keep = precompile.found * 10 >= precompile.asked * 9;
    unsigned int first = precompile.loaded, first_program = precompile.programs_loaded;
    DWORD written;

    TRACE_(d3d_perf)("Shader cache of another build of wined3d: %u of the %u sources asked for are in it; %s.\n",
            precompile.found, precompile.asked, keep ? "kept" : "only those asked for are kept");
    precompile.unverified = FALSE;
    if (!keep)
    {
        /* the sources asked for in this run, then the programs whose sources are all among them */
        for (i = count = 0; i < precompile.count; ++i)
        {
            if (i < precompile.loaded && !precompile.entries[i].used)
                free(precompile.entries[i].source);
            else
                precompile.entries[count++] = precompile.entries[i];
        }
        precompile.count = count;
        /* the file is written anew below */
        for (i = 0; i < precompile.count; ++i)
            precompile.entries[i].offset = 0;
        for (i = count = 0; i < precompile.program_count; ++i)
        {
            const struct precompile_program_data *data = &precompile.programs[i].data;

            for (k = 0; k < ARRAY_SIZE(data->shaders); ++k)
                if (data->shaders[k] && !find_entry(data->shaders[k])) break;
            if (k == ARRAY_SIZE(data->shaders))
                precompile.programs[count++] = precompile.programs[i];
        }
        precompile.program_count = count;
        /* everything left was asked for already: nothing is compiled ahead */
        precompile.loaded = precompile.programs_loaded = 0;
        first = first_program = 0;
    }

    if (precompile.file != INVALID_HANDLE_VALUE)
    {
        SetFilePointer(precompile.file, 0, NULL, FILE_BEGIN);
        if (!keep)
        {
            /* written from its start, record by record, as a new file is */
            SetEndOfFile(precompile.file);
            precompile.file_size = sizeof(precompile.header);
        }
        if (WriteFile(precompile.file, &precompile.header, sizeof(precompile.header), &written, NULL)
                && written == sizeof(precompile.header))
        {
            SetFilePointer(precompile.file, precompile.file_size, NULL, FILE_BEGIN);
        }
        else
        {
            WARN_(d3d)("Failed to write a shader cache header, error %lu.\n", GetLastError());
            CloseHandle(precompile.file);
            precompile.file = INVALID_HANDLE_VALUE;
        }
    }
    for (i = first; i < precompile.count; ++i)
    {
        if (precompile.entries[i].source)
            append_entry(&precompile.entries[i], precompile.entries[i].source);
    }
    /* the sources this run added are copied only to be written here */
    for (i = precompile.count - added; i < precompile.count; ++i)
    {
        free(precompile.entries[i].source);
        precompile.entries[i].source = NULL;
    }
    for (i = first_program; i < precompile.program_count; ++i)
        append_record_data(0, precompile.programs[i].hash, &precompile.programs[i].data,
                sizeof(precompile.programs[i].data));
    return keep;
}

/* The index of the entry for "hash", or -1. Called with precompile_cs held. */
static int find_entry_index(UINT64 hash)
{
    struct precompile_entry *entry = find_entry(hash);

    return entry ? entry - precompile.entries : -1;
}

/* Compile "source" on the worker's context; 0 when it fails. */
static GLuint precompile_compile(const struct wined3d_gl_info *gl_info, GLenum type, const char *source)
{
    const char *strings[3];
    GLint lengths[3], status = 0;
    unsigned int count;
    GLuint id;

    if (!(id = GL_EXTCALL(glCreateShader(type))))
        return 0;
    /* without the declarations the source does not use, as shader_glsl_compile() compiles it */
    count = shader_glsl_used_source(source, strings, lengths);
    GL_EXTCALL(glShaderSource(id, count, strings, lengths));
    GL_EXTCALL(glCompileShader(id));
    GL_EXTCALL(glGetShaderiv(id, GL_COMPILE_STATUS, &status));
    if (!status)
    {
        GL_EXTCALL(glDeleteShader(id));
        return 0;
    }
    return id;
}

static BOOL precompile_gl_lock(void);
static void precompile_gl_unlock(void);

/* Gives each sampler of the current program a texture unit of its own. They all have unit 0 after a link, and OpenGL
 * refuses a draw with samplers of two types at one unit, for which the driver then generates no code. */
static void precompile_set_sampler_units(const struct wined3d_gl_info *gl_info, GLuint program)
{
    GLint count = 0, size, location, units[32], unit = 0, i, j;
    char name[128];
    GLenum type;

    GL_EXTCALL(glGetProgramiv(program, GL_ACTIVE_UNIFORMS, &count));
    for (i = 0; i < count; ++i)
    {
        name[0] = 0;
        GL_EXTCALL(glGetActiveUniform(program, i, sizeof(name), NULL, &size, &type, name));
        switch (type)
        {
            case GL_SAMPLER_1D: case GL_SAMPLER_2D: case GL_SAMPLER_3D: case GL_SAMPLER_CUBE:
            case GL_SAMPLER_1D_SHADOW: case GL_SAMPLER_2D_SHADOW: case GL_SAMPLER_CUBE_SHADOW:
            case GL_SAMPLER_2D_RECT: case GL_SAMPLER_2D_RECT_SHADOW:
            case GL_SAMPLER_1D_ARRAY: case GL_SAMPLER_2D_ARRAY: case GL_SAMPLER_CUBE_MAP_ARRAY:
            case GL_SAMPLER_1D_ARRAY_SHADOW: case GL_SAMPLER_2D_ARRAY_SHADOW: case GL_SAMPLER_CUBE_MAP_ARRAY_SHADOW:
            case GL_SAMPLER_2D_MULTISAMPLE: case GL_SAMPLER_2D_MULTISAMPLE_ARRAY: case GL_SAMPLER_BUFFER:
            case GL_INT_SAMPLER_1D: case GL_INT_SAMPLER_2D: case GL_INT_SAMPLER_3D: case GL_INT_SAMPLER_CUBE:
            case GL_INT_SAMPLER_2D_RECT: case GL_INT_SAMPLER_1D_ARRAY: case GL_INT_SAMPLER_2D_ARRAY:
            case GL_INT_SAMPLER_CUBE_MAP_ARRAY: case GL_INT_SAMPLER_2D_MULTISAMPLE:
            case GL_INT_SAMPLER_2D_MULTISAMPLE_ARRAY: case GL_INT_SAMPLER_BUFFER:
            case GL_UNSIGNED_INT_SAMPLER_1D: case GL_UNSIGNED_INT_SAMPLER_2D: case GL_UNSIGNED_INT_SAMPLER_3D:
            case GL_UNSIGNED_INT_SAMPLER_CUBE: case GL_UNSIGNED_INT_SAMPLER_2D_RECT:
            case GL_UNSIGNED_INT_SAMPLER_1D_ARRAY: case GL_UNSIGNED_INT_SAMPLER_2D_ARRAY:
            case GL_UNSIGNED_INT_SAMPLER_CUBE_MAP_ARRAY: case GL_UNSIGNED_INT_SAMPLER_2D_MULTISAMPLE:
            case GL_UNSIGNED_INT_SAMPLER_2D_MULTISAMPLE_ARRAY: case GL_UNSIGNED_INT_SAMPLER_BUFFER:
                break;
            default:
                continue;
        }
        size = min(size, (GLint)ARRAY_SIZE(units));
        for (j = 0; j < size; ++j)
            units[j] = unit++;
        location = GL_EXTCALL(glGetUniformLocation(program, name));
        GL_EXTCALL(glUniform1iv(location, size, units));
    }
}

/* The worker's draw with recorded program "idx": link it and draw once into a
 * framebuffer of its sample count. First its shaders, each while this thread
 * has the OpenGL calls: an entry the worker has not compiled yet it compiles
 * now; for one the command stream thread has taken or compiled itself, the
 * worker compiles a copy of its own. Then the link and the draw, for which the
 * entries' objects are held (busy) while they are linked, so that the command
 * stream thread takes them only afterwards. No entry is busy while this
 * thread waits for the OpenGL calls: the command stream thread may wait for a
 * busy one while it has them. Without "draw" only the shaders that nobody has compiled yet are compiled.
 * Returns whether the draw was made, and in "draw_us" how long it took; "compiled" counts the shaders. */
static BOOL precompile_warm_program(const struct wined3d_gl_info *gl_info, unsigned int idx,
        GLuint fbo[2], GLuint vao, BOOL draw, unsigned int *draw_us, unsigned int *compiled)
{
    LARGE_INTEGER start, end, frequency;
    GLuint ids[4] = {0}, own[4] = {0}, program;
    struct precompile_program_data data;
    int held[4] = {-1, -1, -1, -1};
    BOOL ok = FALSE, used, locked = FALSE;
    GLint status = 0;
    unsigned int i;

    EnterCriticalSection(&precompile_cs);
    data = precompile.programs[idx].data;
    LeaveCriticalSection(&precompile_cs);

    for (i = 0; i <= 4; ++i)
    {
        unsigned int first = i, last = i, k;

        if (i < 4)
        {
            int e;

            /* no turn for a shader that needs no work */
            if (!data.shaders[i])
                continue;
            EnterCriticalSection(&precompile_cs);
            used = (e = find_entry_index(data.shaders[i])) >= 0 && (precompile.entries[e].state == PRECOMPILE_READY
                    || (!draw && precompile.entries[e].state != PRECOMPILE_PENDING));
            LeaveCriticalSection(&precompile_cs);
            if (used)
                continue;
        }
        else if (!draw)
        {
            goto done;
        }
        if (!(locked = precompile_gl_lock()))
            goto done;
        EnterCriticalSection(&precompile_cs);
        used = precompile.programs[idx].used;
        LeaveCriticalSection(&precompile_cs);
        if (used)
            goto done;
        if (i == 4)
        {
            first = 0;
            last = 3;
        }
        /* one shader, or before the link each that is still missing */
        for (k = first; k <= last; ++k)
        {
            struct precompile_entry *entry;
            const char *source;
            GLenum type;
            int e;

            if (!data.shaders[k])
                continue;
            EnterCriticalSection(&precompile_cs);
            if ((e = find_entry_index(data.shaders[k])) < 0 || !precompile.entries[e].source
                    || precompile.entries[e].dropped)
            {
                LeaveCriticalSection(&precompile_cs);
                goto done;
            }
            entry = &precompile.entries[e];
            source = entry->source; /* freed only when the device stops, which waits for this thread */
            type = entry->type;
            if (entry->state == PRECOMPILE_READY)
            {
                if (i == 4)
                {
                    entry->state = PRECOMPILE_BUSY;
                    ids[k] = entry->id;
                    held[k] = e;
                }
                LeaveCriticalSection(&precompile_cs);
                continue;
            }
            if (entry->state == PRECOMPILE_PENDING)
            {
                GLuint id;

                entry->state = PRECOMPILE_BUSY;
                LeaveCriticalSection(&precompile_cs);
                id = precompile_compile(gl_info, type, source);
                /* other contexts of the share group see the object once this one has flushed */
                gl_info->gl_ops.gl.p_glFlush();
                EnterCriticalSection(&precompile_cs);
                entry = &precompile.entries[e];
                if ((entry->id = id))
                    ++*compiled;
                if (id && i == 4)
                {
                    ids[k] = id;
                    held[k] = e;
                }
                else
                {
                    entry->state = id ? PRECOMPILE_READY : PRECOMPILE_DONE;
                    SetEvent(precompile.progress);
                }
                LeaveCriticalSection(&precompile_cs);
                if (!id)
                    goto done;
                continue;
            }
            LeaveCriticalSection(&precompile_cs);
            if (!own[k] && !(own[k] = precompile_compile(gl_info, type, source)))
                goto done;
            if (i == 4)
                ids[k] = own[k];
        }
        if (i < 4)
        {
            precompile_gl_unlock();
            locked = FALSE;
        }
    }

    if (!(program = GL_EXTCALL(glCreateProgram())))
        goto done;
    for (i = 0; i < 4; ++i)
        if (ids[i]) GL_EXTCALL(glAttachShader(program, ids[i]));
    GL_EXTCALL(glLinkProgram(program));
    for (i = 0; i < 4; ++i)
        if (ids[i]) GL_EXTCALL(glDetachShader(program, ids[i]));
    GL_EXTCALL(glGetProgramiv(program, GL_LINK_STATUS, &status));

    /* the shaders are free for the command stream thread to take */
    EnterCriticalSection(&precompile_cs);
    for (i = 0; i < 4; ++i)
    {
        if (held[i] >= 0)
            precompile.entries[held[i]].state = PRECOMPILE_READY;
        held[i] = -1;
    }
    SetEvent(precompile.progress);
    LeaveCriticalSection(&precompile_cs);

    if (status)
    {
        GL_EXTCALL(glBindFramebuffer(GL_FRAMEBUFFER, fbo[data.samples > 1]));
        GL_EXTCALL(glBindVertexArray(vao));
        GL_EXTCALL(glUseProgram(program));
        precompile_set_sampler_units(gl_info, program);
        QueryPerformanceCounter(&start);
        gl_info->gl_ops.gl.p_glDrawArrays(data.primitive, 0, data.primitive == GL_TRIANGLES_ADJACENCY ? 6
                : data.primitive == GL_LINES_ADJACENCY ? 4 : 3);
        GL_EXTCALL(glUseProgram(0));
        gl_info->gl_ops.gl.p_glFinish();
        QueryPerformanceCounter(&end);
        QueryPerformanceFrequency(&frequency);
        *draw_us = (end.QuadPart - start.QuadPart) * 1000000 / frequency.QuadPart;
        ok = gl_info->gl_ops.gl.p_glGetError() == GL_NO_ERROR;
    }
    GL_EXTCALL(glDeleteProgram(program));

done:
    EnterCriticalSection(&precompile_cs);
    for (i = 0; i < 4; ++i)
        if (held[i] >= 0) precompile.entries[held[i]].state = PRECOMPILE_READY;
    SetEvent(precompile.progress);
    LeaveCriticalSection(&precompile_cs);
    if (locked)
    {
        while (gl_info->gl_ops.gl.p_glGetError() != GL_NO_ERROR);
        for (i = 0; i < 4; ++i)
            if (own[i]) GL_EXTCALL(glDeleteShader(own[i]));
        precompile_gl_unlock();
    }
    return ok;
}

/* A framebuffer of 4x4 RGBA8 pixels, multisampled with "samples" samples when more than 1. */
static GLuint precompile_create_fbo(const struct wined3d_gl_info *gl_info, unsigned int samples)
{
    GLuint fbo = 0, rb = 0;

    GL_EXTCALL(glGenFramebuffers(1, &fbo));
    GL_EXTCALL(glBindFramebuffer(GL_FRAMEBUFFER, fbo));
    GL_EXTCALL(glGenRenderbuffers(1, &rb));
    GL_EXTCALL(glBindRenderbuffer(GL_RENDERBUFFER, rb));
    if (samples > 1)
        GL_EXTCALL(glRenderbufferStorageMultisample(GL_RENDERBUFFER, samples, GL_RGBA8, 4, 4));
    else
        GL_EXTCALL(glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, 4, 4));
    GL_EXTCALL(glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, rb));
    gl_info->gl_ops.gl.p_glViewport(0, 0, 4, 4);
    return fbo;
}

/* The worker: a hidden window to make a context current on, a context in the
 * device's share group, then the recorded programs in the order they were
 * first linked, each linked and drawn with once (compiling its shaders as it
 * goes), and last the file's other sources compiled one by one. A window needs
 * its thread to answer messages, so the thread looks at its queue between
 * programs and shaders and is gone when the list is done. */
/* The worker makes its OpenGL calls holding wined3d_command_cs, between the command stream thread's
 * operations (wined3d_cs_command_lock()), one step (a shader, or a link and a draw) at a time. A step can take 95 ms
 * and can't be interrupted, and a command stream thread that has something to do meanwhile waits. How long it has
 * waited is what the worker costs the program, and the worker keeps that to PRECOMPILE_SHARE percent of the
 * time: it has a credit that grows by that share of the time, up to PRECOMPILE_CREDIT_US, and that each wait is taken
 * from. A step may overdraw it, and the next one then begins only when it is made up for.
 *
 * - It begins with a credit of PRECOMPILE_OPENING_US. A pass whose programs the driver has on its disk takes seconds
 *   (The Witness, 531 programs: 5 s of OpenGL calls), and the first seconds after a program made its device are the
 *   ones in which waiting is noticed least.
 * - While the command stream has nothing to do (a program that loads, or one that waits for the display) steps make
 *   nobody wait and follow each other.
 * - In a running program a step begins when the command stream has had nothing to do for PRECOMPILE_IDLE_US,
 *   which is more often the end of a frame than a gap inside one.
 * - A program that leaves no such time (without vertical sync, or slower than the display) gets a step whenever
 *   the credit is full, so that the pass ends there too.
 *
 * For tests, WINESKIN_PRECOMPILE_SHARE=<percent> sets the share, 100 for no limit, and
 * WINESKIN_PRECOMPILE_OPENING=<milliseconds> the first credit. */
#define PRECOMPILE_SHARE        5
#define PRECOMPILE_OPENING_US   4000000
#define PRECOMPILE_CREDIT_US    30000
#define PRECOMPILE_IDLE_US      300

static struct
{
    LONGLONG frequency, last, credit, waited, waited_before;
    unsigned int share, count;
}
precompile_turns;

static BOOL precompile_turn_due(void)
{
    LONGLONG now, waited, idle_since, full;
    LARGE_INTEGER counter;

    QueryPerformanceCounter(&counter);
    now = counter.QuadPart;
    waited = InterlockedCompareExchange64(&wined3d_gl_worker_waited, 0, 0);
    if (!precompile_turns.frequency)
    {
        const char *env = getenv("WINESKIN_PRECOMPILE_SHARE"), *opening = getenv("WINESKIN_PRECOMPILE_OPENING");

        precompile_turns.share = env && *env ? strtoul(env, NULL, 10) : PRECOMPILE_SHARE;
        QueryPerformanceFrequency(&counter);
        precompile_turns.frequency = counter.QuadPart;
        precompile_turns.credit = precompile_turns.frequency
                * (opening && *opening ? (LONGLONG)strtoul(opening, NULL, 10) * 1000 : PRECOMPILE_OPENING_US) / 1000000;
        precompile_turns.last = now;
        precompile_turns.waited = precompile_turns.waited_before = waited;
    }
    if (precompile_turns.share >= 100)
        return TRUE;
    full = precompile_turns.frequency * PRECOMPILE_CREDIT_US / 1000000;
    if (precompile_turns.credit < full)
        precompile_turns.credit = min(full, precompile_turns.credit
                + (now - precompile_turns.last) * precompile_turns.share / 100);
    precompile_turns.credit -= waited - precompile_turns.waited;
    precompile_turns.last = now;
    precompile_turns.waited = waited;

    if (precompile_turns.credit >= full)
        return TRUE;
    idle_since = InterlockedCompareExchange64(&wined3d_gl_worker_cs->idle_since, 0, 0);
    return precompile_turns.credit > 0 && idle_since
            && now - idle_since >= precompile_turns.frequency * PRECOMPILE_IDLE_US / 1000000;
}

/* FALSE when the device stops first, whose thread holds the lock and waits for the worker. The lock is taken when it is
 * free and everything is flushed, or else handed over by the command stream thread (wined3d_cs_command_lock()). A
 * turn that isn't handed over soon is asked for again only if one is still due: the command stream may have gone on. */
static BOOL precompile_gl_lock(void)
{
    for (;;)
    {
        if (precompile.stop)
        {
            InterlockedExchange(&wined3d_gl_worker_waiting, 0);
            InterlockedExchange(&wined3d_gl_worker_handover, 0);
            return FALSE;
        }
        if (!ReadNoFence(&wined3d_gl_worker_handover))
        {
            if (!precompile_turn_due())
            {
                Sleep(1);
                continue;
            }
            if (TryEnterCriticalSection(&wined3d_command_cs))
            {
                if (!ReadNoFence(&wined3d_gl_worker_cs->gl_unflushed))
                    break;
                LeaveCriticalSection(&wined3d_command_cs);
            }
            InterlockedExchange(&wined3d_gl_worker_waiting, 1);
            WaitForSingleObject(wined3d_gl_worker_event, 5);
            InterlockedExchange(&wined3d_gl_worker_waiting, 0);
        }
        if (ReadNoFence(&wined3d_gl_worker_handover))
        {
            EnterCriticalSection(&wined3d_command_cs);
            break;
        }
    }
    InterlockedExchange(&wined3d_gl_worker_handover, 0);
    ++precompile_turns.count;
    return TRUE;
}

static void precompile_gl_unlock(void)
{
    LeaveCriticalSection(&wined3d_command_cs);
}

static DWORD WINAPI precompile_thread(void *arg)
{
    const struct wined3d_gl_info *gl_info = precompile.gl_info;
    unsigned int i, compiled = 0, failed = 0, warmed = 0, skipped = 0, samples = 0, cached = 0, undrawn = 0, draw_us;
    LARGE_INTEGER start, now, frequency;
    GLuint fbo[2] = {0}, vao = 0;
    PIXELFORMATDESCRIPTOR pfd;
    HGLRC ctx = NULL;
    HDC dc = NULL;
    HWND window;
    BOOL locked = FALSE;
    MSG msg;

    SetThreadDescription(GetCurrentThread(), L"wined3d_shader_precompile");
    TRACE_(d3d_perf)("Shader precompile worker started.\n");

    memset(&precompile_turns, 0, sizeof(precompile_turns));
    if (!(window = CreateWindowA(WINED3D_OPENGL_WINDOW_CLASS_NAME, "WineD3D shader precompile window",
            WS_OVERLAPPEDWINDOW, 10, 10, 10, 10, NULL, NULL, NULL, NULL))
            || !(dc = GetDC(window)))
    {
        ERR("Failed to create the shader precompile window, error %lu.\n", GetLastError());
        TRACE_(d3d_perf)("Failed to create the shader precompile window, error %lu.\n", GetLastError());
        goto done;
    }
    if (!DescribePixelFormat(dc, precompile.pixel_format, sizeof(pfd), &pfd)
            || !SetPixelFormat(dc, precompile.pixel_format, &pfd))
    {
        ERR("Failed to set pixel format %d for shader precompiling, error %lu.\n", precompile.pixel_format, GetLastError());
        TRACE_(d3d_perf)("Failed to set pixel format %d, error %lu.\n", precompile.pixel_format, GetLastError());
        goto done;
    }
    if (!(locked = precompile_gl_lock()))
        goto done;
    if (!(ctx = context_create_wgl_attribs(gl_info, dc, precompile.share_ctx)) || !wglMakeCurrent(dc, ctx))
    {
        ERR("Failed to create the shader precompile context, error %lu.\n", GetLastError());
        TRACE_(d3d_perf)("Failed to create the shader precompile context, error %lu.\n", GetLastError());
        goto done;
    }

    TRACE_(d3d_perf)("Shader precompile context %p current.\n", ctx);
    QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&start);

    if (precompile.programs_loaded)
    {
        EnterCriticalSection(&precompile_cs);
        for (i = 0; i < precompile.programs_loaded; ++i)
            samples = max(samples, precompile.programs[i].data.samples);
        LeaveCriticalSection(&precompile_cs);
        fbo[1] = samples > 1 ? precompile_create_fbo(gl_info, samples) : 0;
        fbo[0] = precompile_create_fbo(gl_info, 0);
        GL_EXTCALL(glGenVertexArrays(1, &vao));
    }
    precompile_gl_unlock();
    locked = FALSE;
    for (i = 0; i < precompile.programs_loaded && !precompile.stop; ++i)
    {
        DWORD program_samples;
        BOOL used, draw;

        EnterCriticalSection(&precompile_cs);
        program_samples = precompile.programs[i].data.samples;
        used = precompile.programs[i].used;
        LeaveCriticalSection(&precompile_cs);
        if (used)
        {
            ++skipped;
            continue;
        }
        if (program_samples > 1 && program_samples != samples)
            continue;
#ifndef _WIN64
        if (!(i & 31) && precompile_space_low(NULL)
                && !(precompile.releasable && ReadNoFence(precompile.releasable)))
        {
            TRACE_(d3d_perf)("Little address space is left: no more programs are drawn with.\n");
            break;
        }
#endif
        draw = cached < PRECOMPILE_CACHED_DRAWS || !(i % PRECOMPILE_CACHED_PROBE);
        if (precompile_warm_program(gl_info, i, fbo, vao, draw, &draw_us, &compiled))
        {
            ++warmed;
            cached = draw_us < PRECOMPILE_CACHED_US ? cached + 1 : 0;
        }
        else if (!draw)
        {
            ++undrawn;
        }
        while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE))
            DispatchMessageW(&msg);
    }
    if (vao && (locked || (locked = precompile_gl_lock())))
    {
        GL_EXTCALL(glDeleteVertexArrays(1, &vao));
        GL_EXTCALL(glDeleteFramebuffers(fbo[1] ? 2 : 1, fbo));
    }
    if (locked)
    {
        precompile_gl_unlock();
        locked = FALSE;
    }
    QueryPerformanceCounter(&now);
    TRACE_(d3d_perf)("Drew with %u of %u programs (%u left out, in use already, %u as the driver has their code) in %u ms.\n",
            warmed, precompile.programs_loaded, skipped, undrawn,
            (unsigned int)((now.QuadPart - start.QuadPart) * 1000 / frequency.QuadPart));

    for (i = 0; i < precompile.loaded && !precompile.stop; ++i)
    {
        struct precompile_entry *entry;
        const char *source;
        GLenum type;
        BOOL pending;
        GLuint id;

        EnterCriticalSection(&precompile_cs);
        pending = precompile.entries[i].state == PRECOMPILE_PENDING;
        LeaveCriticalSection(&precompile_cs);
        if (!pending)
            continue;
        if (!(locked = precompile_gl_lock()))
            break;
#ifndef _WIN64
        if (!(i & 31) && precompile_space_low(NULL)
                && !(precompile.releasable && ReadNoFence(precompile.releasable)))
        {
            TRACE_(d3d_perf)("Little address space is left: no more shaders are compiled ahead.\n");
            break;
        }
#endif
        EnterCriticalSection(&precompile_cs);
        entry = &precompile.entries[i];
        if (entry->state != PRECOMPILE_PENDING)
        {
            LeaveCriticalSection(&precompile_cs);
            precompile_gl_unlock();
            locked = FALSE;
            continue;
        }
        entry->state = PRECOMPILE_BUSY;
        source = entry->source;
        type = entry->type;
        LeaveCriticalSection(&precompile_cs);

        id = precompile_compile(gl_info, type, source);
        gl_info->gl_ops.gl.p_glFlush();

        EnterCriticalSection(&precompile_cs);
        entry = &precompile.entries[i];
        entry->id = id;
        entry->state = id ? PRECOMPILE_READY : PRECOMPILE_DONE;
        SetEvent(precompile.progress);
        LeaveCriticalSection(&precompile_cs);
        precompile_gl_unlock();
        locked = FALSE;
        if (id) ++compiled; else ++failed;

        while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE))
            DispatchMessageW(&msg);
    }

    if (locked)
    {
        precompile_gl_unlock();
        locked = FALSE;
    }

    QueryPerformanceCounter(&now);
    TRACE_(d3d_perf)("Precompiled %u shaders in %u ms, %u failed.\n", compiled,
            (unsigned int)((now.QuadPart - start.QuadPart) * 1000 / frequency.QuadPart), failed);
    TRACE_(d3d_perf)("Precompiled in %u turns; the command stream waited %u ms for them.\n", precompile_turns.count,
            (unsigned int)((InterlockedCompareExchange64(&wined3d_gl_worker_waited, 0, 0) - precompile_turns.waited_before)
            * 1000 / frequency.QuadPart));

done:
    /* without the lock when the device stops: its thread waits for this one meanwhile */
    if (!locked)
        locked = precompile_gl_lock();
    wglMakeCurrent(NULL, NULL);
    if (ctx) wglDeleteContext(ctx);
    if (locked)
        precompile_gl_unlock();
    if (dc) ReleaseDC(window, dc);
    if (window) DestroyWindow(window);

    /* nothing is busy any more; whoever waits for an entry looks again */
    EnterCriticalSection(&precompile_cs);
    for (i = 0; i < precompile.loaded; ++i)
    {
        if (precompile.entries[i].state == PRECOMPILE_PENDING || precompile.entries[i].state == PRECOMPILE_BUSY)
            precompile.entries[i].state = PRECOMPILE_DONE;
    }
#ifndef _WIN64
    if (ctx)
        save_use_file();
#endif
    SetEvent(precompile.progress);
    LeaveCriticalSection(&precompile_cs);
    InterlockedDecrement(&wined3d_gl_workers);

#ifndef _WIN64
    for (i = 1; ctx && !precompile.stop; ++i)
    {
        Sleep(250);
        if (i & 3)
            continue;
        /* the program may end without stopping the device: what it used is written every 10 s */
        if (!(i % 40) && precompile.use_changed)
        {
            EnterCriticalSection(&precompile_cs);
            save_use_file();
            LeaveCriticalSection(&precompile_cs);
        }
    }
#endif
    return 0;
}

/* Called with the device's OpenGL context current, on the thread that compiles its shaders, and precompile_cs held. */
static void precompile_start_worker(void)
{
    const struct wined3d_context_gl *context_gl;

    /* wined3d sets its pixel formats with wglSetPixelFormatWINE, which GetPixelFormat() does not report */
    if ((context_gl = wined3d_context_gl_get_current()))
    {
        precompile.share_ctx = context_gl->gl_ctx;
        precompile.pixel_format = context_gl->pixel_format;
    }
    /* while the worker exists, the command stream thread holds wined3d_command_cs for its OpenGL calls,
     * starting with this operation's */
    if (context_gl && precompile.share_ctx && precompile.pixel_format)
        wined3d_cs_begin_gl_worker(context_gl->c.device->cs);
    if (!wined3d_gl_worker_event) /* kept for the next device's worker */
        wined3d_gl_worker_event = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!precompile.share_ctx || !precompile.pixel_format || !wined3d_gl_worker_event
            || !(precompile.progress = CreateEventW(NULL, TRUE, FALSE, NULL))
            || !(precompile.thread = CreateThread(NULL, 0, precompile_thread, NULL, 0, NULL)))
    {
        unsigned int i;

        if (context_gl && precompile.share_ctx && precompile.pixel_format)
            InterlockedDecrement(&wined3d_gl_workers);

        ERR("Not precompiling shaders, error %lu.\n", GetLastError());
        TRACE_(d3d_perf)("Not precompiling shaders: context %p, pixel format %d, error %lu.\n",
                precompile.share_ctx, precompile.pixel_format, GetLastError());
        for (i = 0; i < precompile.loaded; ++i)
            precompile.entries[i].state = PRECOMPILE_DONE;
    }
}

/* Called with the device's OpenGL context current, on the thread that compiles its shaders, and precompile_cs held. */
static void precompile_start(const struct wined3d_gl_info *gl_info, const LONG *releasable)
{
    precompile.started = TRUE;
    precompile.owner = GetCurrentThreadId();
    if (!precompile_enabled() || !gl_info->p_wglCreateContextAttribsARB)
    {
        precompile.disabled = TRUE;
        return;
    }

    precompile.gl_info = gl_info;
    precompile.releasable = releasable;
    precompile.stop = FALSE;
    load_cache(gl_info);
    if (precompile.loaded && !precompile.unverified)
        precompile_start_worker();
}

/* The shader object to attach for "source": one the worker compiled, in which case "shader" is deleted,
 * or 0 when the caller is to compile "shader" itself. "releasable": see struct precompile. */
static GLuint wined3d_shader_precompile_take(const struct wined3d_gl_info *gl_info, const LONG *releasable, GLuint shader,
        const char *source)
{
    struct precompile_entry *entry;
    GLuint id = 0;
    UINT64 hash;

    if (precompile.disabled || (precompile.started && precompile.owner != GetCurrentThreadId()))
        return 0;

    hash = hash_bytes(HASH_INIT, source, strlen(source));

    EnterCriticalSection(&precompile_cs);
    if (!precompile.started)
        precompile_start(gl_info, releasable);

    while ((entry = find_entry(hash)) && entry->state == PRECOMPILE_BUSY)
    {
        /* the worker is on this one: its compile is the one this thread would otherwise make */
        ResetEvent(precompile.progress);
        LeaveCriticalSection(&precompile_cs);
        WaitForSingleObject(precompile.progress, 1000);
        EnterCriticalSection(&precompile_cs);
    }

    if (!entry)
    {
        GLint type = 0;

        if (!precompile.disabled)
        {
            struct precompile_entry *added;
            char *copy = NULL;

            GL_EXTCALL(glGetShaderiv(shader, GL_SHADER_TYPE, &type));
            /* written once another build's file is decided about */
            if (type && precompile.unverified)
                copy = strdup(source);
            if (type && (added = add_entry(hash, type, PRECOMPILE_DONE, copy)))
            {
                added->used = TRUE;
                if (precompile.unverified)
                    ++precompile.asked;
                append_entry(added, source);
            }
            else
            {
                free(copy);
            }
        }
    }
    else if (entry->state == PRECOMPILE_READY)
    {
        id = entry->id;
        entry->id = 0;
        entry->state = PRECOMPILE_DONE;
    }
    else if (entry->state == PRECOMPILE_PENDING)
    {
        /* this thread got here first */
        entry->state = PRECOMPILE_DONE;
    }
    if (entry && (entry->last_launch != precompile.launch || entry->dropped))
    {
        entry->last_launch = precompile.launch;
        entry->dropped = FALSE;
        precompile.use_changed = TRUE;
    }
    if (entry && !entry->used)
    {
        entry->used = TRUE;
        if (precompile.unverified)
        {
            ++precompile.asked;
            if ((unsigned int)(entry - precompile.entries) < precompile.loaded && entry->source
                    && !strcmp(entry->source, source))
                ++precompile.found;
        }
    }
    if (!precompile.disabled)
        set_object_hash(id ? id : shader, hash);
    if (precompile.unverified && precompile.asked >= PRECOMPILE_JUDGE && precompile_judge() && precompile.loaded)
        precompile_start_worker();
    LeaveCriticalSection(&precompile_cs);

    if (id)
    {
        TRACE_(d3d_perf)("Took precompiled shader %u in place of %u.\n", id, shader);
        GL_EXTCALL(glDeleteShader(shader));
    }
    return id;
}

/* The command stream linked a program from these shader objects ("vs2": see
 * struct precompile_program_data), for a draw
 * into a framebuffer of "samples" samples, of primitives of "primitive". */
static void wined3d_shader_precompile_program(GLuint vs, GLuint gs, GLuint ps, GLuint vs2, unsigned int samples,
        enum wined3d_primitive_type primitive)
{
    struct precompile_program_data data;
    struct precompile_program *program;
    UINT64 hash;

    if (precompile.disabled || !precompile.started || precompile.owner != GetCurrentThreadId())
        return;

    memset(&data, 0, sizeof(data));
    data.samples = samples > 1 ? samples : 0;
    switch (primitive)
    {
        case WINED3D_PT_POINTLIST: data.primitive = GL_POINTS; break;
        case WINED3D_PT_LINELIST: case WINED3D_PT_LINESTRIP: data.primitive = GL_LINES; break;
        case WINED3D_PT_LINELIST_ADJ: case WINED3D_PT_LINESTRIP_ADJ: data.primitive = GL_LINES_ADJACENCY; break;
        case WINED3D_PT_TRIANGLELIST_ADJ: case WINED3D_PT_TRIANGLESTRIP_ADJ: data.primitive = GL_TRIANGLES_ADJACENCY; break;
        case WINED3D_PT_PATCH: return;
        default: data.primitive = GL_TRIANGLES; break;
    }

    EnterCriticalSection(&precompile_cs);
    data.shaders[0] = get_object_hash(vs);
    data.shaders[1] = get_object_hash(gs);
    data.shaders[2] = get_object_hash(ps);
    data.shaders[3] = get_object_hash(vs2);
    hash = hash_bytes(HASH_INIT, &data, sizeof(data));
    if ((!vs || data.shaders[0]) && (!gs || data.shaders[1]) && (!ps || data.shaders[2]) && (!vs2 || data.shaders[3]))
    {
        if ((program = find_program(hash)))
            program->used = TRUE;
        else if (add_program(hash, &data))
            append_record_data(0, hash, &data, sizeof(data));
    }
    LeaveCriticalSection(&precompile_cs);
}

/* WINESKIN: the source of "hash" (to be freed), for a shader object compiled again from it (glsl_shader.c
 * shader_glsl_restore_object()): the one read from the file, or else the file's record of it; NULL for none. On
 * the thread that compiles the device's shaders. */
static char *wined3d_shader_precompile_source(UINT64 hash)
{
    struct precompile_entry *entry;
    struct precompile_record record;
    char *source = NULL;
    DWORD read;

    if (precompile.disabled || !precompile.started || precompile.owner != GetCurrentThreadId())
        return NULL;

    EnterCriticalSection(&precompile_cs);
    entry = find_entry(hash);
    if (entry && entry->source)
    {
        source = strdup(entry->source);
    }
    else if (entry && entry->offset && precompile.file != INVALID_HANDLE_VALUE)
    {
        if (SetFilePointer(precompile.file, entry->offset, NULL, FILE_BEGIN) == entry->offset
                && ReadFile(precompile.file, &record, sizeof(record), &read, NULL) && read == sizeof(record)
                && record.hash == hash && record.type && record.size && record.size <= PRECOMPILE_MAX_SOURCE
                && (source = malloc(record.size + 1)))
        {
            if (ReadFile(precompile.file, source, record.size, &read, NULL) && read == record.size)
            {
                source[record.size] = 0;
            }
            else
            {
                free(source);
                source = NULL;
            }
        }
        /* records are appended at the end */
        SetFilePointer(precompile.file, precompile.file_size, NULL, FILE_BEGIN);
    }
    LeaveCriticalSection(&precompile_cs);

    if (source && hash_bytes(HASH_INIT, source, strlen(source)) != hash)
    {
        free(source);
        source = NULL;
    }
    return source;
}

/* The device is deleting its shaders and contexts: called with its OpenGL context current. */
static void wined3d_shader_precompile_stop(void)
{
    const struct wined3d_gl_info *gl_info = precompile.gl_info;
    unsigned int i;

    if (!precompile.started || precompile.owner != GetCurrentThreadId())
        return;

    if (precompile.thread)
    {
        precompile.stop = TRUE;
        WaitForSingleObject(precompile.thread, INFINITE);
        CloseHandle(precompile.thread);
        precompile.thread = NULL;
    }

    EnterCriticalSection(&precompile_cs);
    /* with fewer sources asked for, another build's file stays as it is, and what this run added is not written */
    if (precompile.unverified && precompile.asked >= min(PRECOMPILE_JUDGE_STOP, precompile.loaded))
        precompile_judge();
    precompile.unverified = FALSE;
#ifndef _WIN64
    save_use_file();
    precompile.use_path[0] = 0;
#endif
    for (i = 0; i < precompile.count; ++i)
    {
        if (precompile.entries[i].id)
            GL_EXTCALL(glDeleteShader(precompile.entries[i].id));
        free(precompile.entries[i].source);
    }
    free(precompile.entries);
    precompile.entries = NULL;
    precompile.count = precompile.capacity = precompile.loaded = 0;
    free(precompile.programs);
    precompile.programs = NULL;
    precompile.program_count = precompile.program_capacity = precompile.programs_loaded = 0;
    free(precompile.objects);
    precompile.objects = NULL;
    precompile.object_count = precompile.object_capacity = 0;
    if (precompile.file != INVALID_HANDLE_VALUE)
        CloseHandle(precompile.file);
    precompile.file = INVALID_HANDLE_VALUE;
    if (precompile.progress)
        CloseHandle(precompile.progress);
    precompile.progress = NULL;
    precompile.started = precompile.disabled = FALSE;
    LeaveCriticalSection(&precompile_cs);
}
