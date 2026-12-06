/*
 * WINESKIN: the command stream's last operations in a file that outlives the process, for faults that stop
 * the GPU's channel ("NVDA(OpenGL): Channel exception!" in the system log) and leave nothing else behind.
 *
 * With WINESKIN_OP_RING=<Unix path>, the device's first command stream maps a file of that name (with
 * "-<pid>" appended) and writes a record of 32 bytes for every operation it executes and for some events
 * inside them: each draw's program with the draws counted against it (shader_glsl_count_program_draw()),
 * the blitter's draws, flushes, buffer swaps and OpenCL batches. The records go round a ring of
 * WINED3D_OP_RING_RECORDS; the header says where the next one goes and pairs the performance counter
 * with the system time, so that a record's time compares with the system log's. The mapping is shared
 * with the file, so the records are in it whatever ends the process. ~/WineskinTests/perf/tools/opring.py
 * reads it.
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

#define WINED3D_OP_RING_RECORDS (1u << 20)

struct wined3d_op_ring_header
{
    char magic[8];             /* "WSOPRNG1" */
    uint32_t record_size, record_count;
    LONGLONG frequency;        /* of the performance counter */
    LONGLONG start_counter;    /* the counter at start_time */
    ULONGLONG start_time;      /* FILETIME, UTC */
    uint32_t pid;
    volatile LONG next;        /* the serial of the next record; it goes to next % record_count */
    char op_names[WINED3D_HITCH_OPS][32]; /* the command stream operations' names, by kind */
    uint32_t pad[500];
};

C_ASSERT(sizeof(struct wined3d_op_ring_header) == 4096);
C_ASSERT(sizeof(struct wined3d_op_ring_record) == 32);

struct wined3d_op_ring_record *wined3d_op_ring;
static struct wined3d_op_ring_header *op_ring_header;

void wined3d_op_ring_init(void)
{
    static LONG done;
    char path[MAX_PATH + 64], *p;
    const char *env;
    LARGE_INTEGER counter, frequency;
    HANDLE file, mapping;
    FILETIME now;
    unsigned int i;
    void *view;
    DWORD size;

    if (InterlockedExchange(&done, 1) || !(env = getenv("WINESKIN_OP_RING")) || !*env)
        return;

    snprintf(path, sizeof(path), "\\\\?\\unix%s-%lu", env, GetCurrentProcessId());
    for (p = path + 8; *p; ++p)
    {
        if (*p == '/')
            *p = '\\';
    }
    size = sizeof(*op_ring_header) + WINED3D_OP_RING_RECORDS * sizeof(*wined3d_op_ring);
    file = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE)
    {
        ERR("Failed to create %s, error %lu.\n", debugstr_a(path), GetLastError());
        return;
    }
    mapping = CreateFileMappingA(file, NULL, PAGE_READWRITE, 0, size, NULL);
    CloseHandle(file);
    if (!mapping)
    {
        ERR("Failed to map %s, error %lu.\n", debugstr_a(path), GetLastError());
        return;
    }
    view = MapViewOfFile(mapping, FILE_MAP_WRITE, 0, 0, size);
    CloseHandle(mapping);
    if (!view)
    {
        ERR("Failed to map a view of %s, error %lu.\n", debugstr_a(path), GetLastError());
        return;
    }

    op_ring_header = view;
    memcpy(op_ring_header->magic, "WSOPRNG1", 8);
    op_ring_header->record_size = sizeof(*wined3d_op_ring);
    op_ring_header->record_count = WINED3D_OP_RING_RECORDS;
    QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&counter);
    GetSystemTimeAsFileTime(&now);
    op_ring_header->frequency = frequency.QuadPart;
    op_ring_header->start_counter = counter.QuadPart;
    op_ring_header->start_time = ((ULONGLONG)now.dwHighDateTime << 32) | now.dwLowDateTime;
    op_ring_header->pid = GetCurrentProcessId();
    for (i = 0; i < WINED3D_HITCH_OPS; ++i)
        lstrcpynA(op_ring_header->op_names[i], wined3d_cs_op_name(i), sizeof(op_ring_header->op_names[i]));
    op_ring_header->next = 0;
    wined3d_op_ring = (struct wined3d_op_ring_record *)(op_ring_header + 1);
    MESSAGE("wined3d: recording the command stream's operations in %s.\n", path + 8);
}

void wined3d_op_ring_write(uint16_t kind, uint32_t a, uint32_t b, uint32_t c, uint32_t d)
{
    struct wined3d_op_ring_record *record;
    LARGE_INTEGER counter;
    LONG serial;

    serial = InterlockedIncrement(&op_ring_header->next) - 1;
    record = &wined3d_op_ring[(ULONG)serial % WINED3D_OP_RING_RECORDS];
    QueryPerformanceCounter(&counter);
    record->counter = counter.QuadPart;
    record->serial = serial;
    record->kind = kind;
    record->thread = GetCurrentThreadId();
    record->a = a;
    record->b = b;
    record->c = c;
    record->d = d;
}
