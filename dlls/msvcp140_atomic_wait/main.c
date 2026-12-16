/*
 * Copyright 2022 Daniel Lehman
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

#include <stdarg.h>
#include <float.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "stdint.h"
#include "windef.h"
#include "winbase.h"
#include "wine/debug.h"
#include "wine/list.h"

#undef environ /* <stdlib.h>'s; __std_create_threadpool_work() has a parameter of that name */

WINE_DEFAULT_DEBUG_CHANNEL(msvcp);

extern unsigned int __cdecl _Thrd_hardware_concurrency(void);

unsigned int __stdcall __std_parallel_algorithms_hw_threads(void)
{
    TRACE("()\n");
    return _Thrd_hardware_concurrency();
}

void __stdcall __std_bulk_submit_threadpool_work(PTP_WORK work, size_t count)
{
    TRACE("(%p %Iu)\n", work, count);
    while (count--)
        SubmitThreadpoolWork(work);
}

void __stdcall __std_close_threadpool_work(PTP_WORK work)
{
    TRACE("(%p)\n", work);
    return CloseThreadpoolWork(work);
}

PTP_WORK __stdcall __std_create_threadpool_work(PTP_WORK_CALLBACK callback, void *context,
                                                PTP_CALLBACK_ENVIRON environ)
{
    TRACE("(%p %p %p)\n", callback, context, environ);
    return CreateThreadpoolWork(callback, context, environ);
}

void __stdcall __std_submit_threadpool_work(PTP_WORK work)
{
    TRACE("(%p)\n", work);
    return SubmitThreadpoolWork(work);
}

void __stdcall __std_wait_for_threadpool_work_callbacks(PTP_WORK work, BOOL cancel)
{
    TRACE("(%p %d)\n", work, cancel);
    return WaitForThreadpoolWorkCallbacks(work, cancel);
}

void __stdcall __std_atomic_notify_one_direct(void *addr)
{
    TRACE("(%p)\n", addr);
    WakeByAddressSingle(addr);
}

void __stdcall __std_atomic_notify_all_direct(void *addr)
{
    TRACE("(%p)\n", addr);
    WakeByAddressAll(addr);
}

BOOL __stdcall __std_atomic_wait_direct(volatile void *addr, void *cmp,
                                        SIZE_T size, DWORD timeout)
{
    TRACE("(%p %p %Id %ld)\n", addr, cmp, size, timeout);
    return WaitOnAddress(addr, cmp, size, timeout);
}

void __stdcall __std_execution_wait_on_uchar(void *addr, unsigned char val)
{
    TRACE("(%p %d)\n", addr, val);
    WaitOnAddress(addr, &val, sizeof(val), INFINITE);
}

void __stdcall __std_execution_wake_by_address_all(void *addr)
{
    TRACE("(%p)\n", addr);
    WakeByAddressAll(addr);
}

typedef struct
{
    SRWLOCK srwlock;
} shared_mutex;

struct shared_mutex_elem
{
    struct list entry;
    int ref;
    void *ptr;
    shared_mutex mutex;
};

static CRITICAL_SECTION shared_mutex_cs;
static CRITICAL_SECTION_DEBUG shared_mutex_cs_debug =
{
    0, 0, &shared_mutex_cs,
    { &shared_mutex_cs_debug.ProcessLocksList, &shared_mutex_cs_debug.ProcessLocksList },
      0, 0, { (DWORD_PTR)(__FILE__ ": shared_mutex_cs") }
};
static CRITICAL_SECTION shared_mutex_cs = { &shared_mutex_cs_debug, -1, 0, 0, 0, 0 };
static struct list shared_mutex_list = LIST_INIT(shared_mutex_list);

/* shared_mutex_cs must be held by caller */
static struct shared_mutex_elem* find_shared_mutex(void *ptr)
{
    struct shared_mutex_elem *sme;

    LIST_FOR_EACH_ENTRY(sme, &shared_mutex_list, struct shared_mutex_elem, entry)
    {
        if (sme->ptr == ptr)
            return sme;
    }
    return NULL;
}

shared_mutex* __stdcall __std_acquire_shared_mutex_for_instance(void *ptr)
{
    struct shared_mutex_elem *sme;

    TRACE("(%p)\n", ptr);

    EnterCriticalSection(&shared_mutex_cs);
    sme = find_shared_mutex(ptr);
    if (sme)
    {
        sme->ref++;
        LeaveCriticalSection(&shared_mutex_cs);
        return &sme->mutex;
    }

    sme = malloc(sizeof(*sme));
    sme->ref = 1;
    sme->ptr = ptr;
    InitializeSRWLock(&sme->mutex.srwlock);
    list_add_head(&shared_mutex_list, &sme->entry);
    LeaveCriticalSection(&shared_mutex_cs);
    return &sme->mutex;
}

void __stdcall __std_release_shared_mutex_for_instance(void *ptr)
{
    struct shared_mutex_elem *sme;

    TRACE("(%p)\n", ptr);

    EnterCriticalSection(&shared_mutex_cs);
    sme = find_shared_mutex(ptr);
    if (!sme)
    {
        LeaveCriticalSection(&shared_mutex_cs);
        return;
    }

    sme->ref--;
    if (!sme->ref)
    {
        list_remove(&sme->entry);
        free(sme);
    }
    LeaveCriticalSection(&shared_mutex_cs);
}

void* __stdcall __std_calloc_crt(size_t count, size_t size)
{
    return calloc(count, size);
}

void __stdcall __std_free_crt(void *ptr)
{
    free(ptr);
}

enum tzdb_error
{
    TZDB_ERROR_SUCCESS,
    TZDB_ERROR_WIN,
    TZDB_ERROR_ICU,
};

struct tzdb_time_zones
{
    enum tzdb_error error;
    char *ver;
    size_t count;
    char **names;
    char **links;
};

struct tzdb_current_zone
{
    enum tzdb_error error;
    char *name;
};

struct tzdb_sys_info
{
    enum tzdb_error error;
    double begin;
    double end;
    int32_t offset;
    int32_t save;
    const char *abbrev;
};

struct tzdb_leap_second
{
    uint16_t year;
    uint16_t month;
    uint16_t day;
    uint16_t hour;
    uint16_t negative;
    uint16_t reserved;
};

/* WINESKIN: the time zone database is the IANA one, as Windows' implementation (on ICU) gives it: the host's
 * tzdata, the TZif files of /usr/share/zoneinfo, read through \\?\unix\ paths (no drive mapping needed). A zone's
 * name is its file's path below that directory; the current zone is the file /etc/localtime is (or the TZ
 * variable names); a sys_info comes from the zone's transitions, and after the last of them from the POSIX TZ
 * rule at the end of a version 2 file, or the rule a version 1 file's last years follow (tzdb_infer_rule()).
 * Leap seconds are none beyond the library's own list, as on a Windows without the registry's leap second
 * information. */
#define TZDB_ROOT L"\\\\?\\unix\\usr\\share\\zoneinfo\\"

static char *tzdb_dup_name(const WCHAR *name)
{
    char *ret;
    size_t i, len = wcslen(name);

    if (!(ret = malloc(len + 1)))
        return NULL;
    for (i = 0; i <= len; ++i)
        ret[i] = name[i] == '\\' ? '/' : (char)name[i];
    return ret;
}

/* Reads a whole file of at most 4 MB. */
static BYTE *tzdb_read_file(const WCHAR *path, DWORD *size)
{
    HANDLE file;
    BYTE *data = NULL;
    DWORD read;

    file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE)
        return NULL;
    *size = GetFileSize(file, NULL);
    if (*size != INVALID_FILE_SIZE && *size <= (4u << 20) && (data = malloc(*size + 1)))
    {
        if (!ReadFile(file, data, *size, &read, NULL) || read != *size)
        {
            free(data);
            data = NULL;
        }
        else
            data[*size] = 0;
    }
    CloseHandle(file);
    return data;
}

/* The path of zone "name" (ASCII, '/' separators, "len" bytes) below TZDB_ROOT, or FALSE for a name that leaves
 * the directory. */
static BOOL tzdb_zone_path(const char *name, size_t len, WCHAR *path, size_t size)
{
    size_t i, root = wcslen(TZDB_ROOT);

    if (!len || len + root >= size || name[0] == '/' || name[0] == '.')
        return FALSE;
    wcscpy(path, TZDB_ROOT);
    for (i = 0; i < len; ++i)
    {
        if (!name[i] || name[i] == '\\' || (name[i] == '.' && i && name[i - 1] == '/'))
            return FALSE;
        path[root + i] = name[i] == '/' ? '\\' : (unsigned char)name[i];
    }
    path[root + len] = 0;
    return TRUE;
}

static BOOL tzdb_is_tzif(const WCHAR *path)
{
    HANDLE file;
    char magic[4];
    DWORD read;
    BOOL ret;

    file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE)
        return FALSE;
    ret = ReadFile(file, magic, 4, &read, NULL) && read == 4 && !memcmp(magic, "TZif", 4);
    CloseHandle(file);
    return ret;
}

struct tzdb_names
{
    char **names;
    size_t count, size;
};

static void tzdb_add_name(struct tzdb_names *list, const WCHAR *name)
{
    char *copy;

    if (list->count == list->size)
    {
        size_t size = list->size ? list->size * 2 : 512;
        char **names = realloc(list->names, size * sizeof(*names));

        if (!names)
            return;
        list->names = names;
        list->size = size;
    }
    if ((copy = tzdb_dup_name(name)))
        list->names[list->count++] = copy;
}

/* Adds the zones of directory "dir" (relative to TZDB_ROOT, empty or ending in a backslash). The "posix" and
 * "right" trees repeat the others. */
static void tzdb_walk(struct tzdb_names *list, const WCHAR *dir)
{
    WCHAR path[MAX_PATH], rel[MAX_PATH];
    WIN32_FIND_DATAW data;
    HANDLE find;

    if (wcslen(TZDB_ROOT) + wcslen(dir) + 2 >= MAX_PATH)
        return;
    swprintf(path, ARRAY_SIZE(path), L"%s%s*", TZDB_ROOT, dir);
    if ((find = FindFirstFileW(path, &data)) == INVALID_HANDLE_VALUE)
        return;
    do
    {
        if (data.cFileName[0] == '.' || wcslen(dir) + wcslen(data.cFileName) + 2 >= MAX_PATH)
            continue;
        swprintf(rel, ARRAY_SIZE(rel), L"%s%s", dir, data.cFileName);
        if (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
        {
            if (!dir[0] && (!wcscmp(data.cFileName, L"posix") || !wcscmp(data.cFileName, L"right")))
                continue;
            wcscat(rel, L"\\");
            tzdb_walk(list, rel);
            continue;
        }
        if (!dir[0] && (!wcscmp(data.cFileName, L"posixrules") || !wcscmp(data.cFileName, L"localtime")))
            continue;
        swprintf(path, ARRAY_SIZE(path), L"%s%s", TZDB_ROOT, rel);
        if (tzdb_is_tzif(path))
            tzdb_add_name(list, rel);
    } while (FindNextFileW(find, &data));
    FindClose(find);
}

static int __cdecl tzdb_compare_names(const void *a, const void *b)
{
    return strcmp(*(char *const *)a, *(char *const *)b);
}

static void tzdb_get_names(struct tzdb_names *list)
{
    memset(list, 0, sizeof(*list));
    tzdb_walk(list, L"");
    if (list->count)
        qsort(list->names, list->count, sizeof(*list->names), tzdb_compare_names);
}

static void tzdb_free_names(struct tzdb_names *list)
{
    size_t i;

    for (i = 0; i < list->count; ++i)
        free(list->names[i]);
    free(list->names);
}

struct tzdb_time_zones * __stdcall __std_tzdb_get_time_zones(void)
{
    struct tzdb_time_zones *z;
    struct tzdb_names list;
    DWORD size, i;
    BYTE *ver;

    TRACE("()\n");

    if (!(z = calloc(1, sizeof(*z))))
        return NULL;
    tzdb_get_names(&list);
    if (!list.count)
    {
        z->error = TZDB_ERROR_ICU;
        tzdb_free_names(&list);
        return z;
    }
    if ((ver = tzdb_read_file(TZDB_ROOT L"+VERSION", &size)))
    {
        for (i = 0; i < size && ver[i] > ' '; ++i) ;
        ver[i] = 0;
    }
    z->ver = ver && ver[0] ? (char *)ver : strdup("unknown");
    if (ver && !ver[0])
        free(ver);
    z->count = list.count;
    z->names = list.names;
    z->links = calloc(list.count, sizeof(*z->links));
    return z;
}

void __stdcall __std_tzdb_delete_time_zones(struct tzdb_time_zones *z)
{
    size_t i;

    TRACE("(%p)\n", z);

    if (!z)
        return;
    for (i = 0; i < z->count; ++i)
    {
        free(z->names[i]);
        if (z->links)
            free(z->links[i]);
    }
    free(z->names);
    free(z->links);
    free(z->ver);
    free(z);
}

static BOOL tzdb_file_id(const WCHAR *path, BY_HANDLE_FILE_INFORMATION *info)
{
    HANDLE file;
    BOOL ret;

    file = CreateFileW(path, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE)
        return FALSE;
    ret = GetFileInformationByHandle(file, info);
    CloseHandle(file);
    return ret;
}

/* Whether zone "name" is the file /etc/localtime is: the same file, or one of the same contents. */
static BOOL tzdb_is_localtime(const char *name, const BY_HANDLE_FILE_INFORMATION *local_id,
        const BYTE *local, DWORD local_size, BOOL by_contents)
{
    BY_HANDLE_FILE_INFORMATION id;
    WCHAR path[MAX_PATH];
    DWORD size;
    BYTE *data;
    BOOL ret;

    if (!tzdb_zone_path(name, strlen(name), path, ARRAY_SIZE(path)))
        return FALSE;
    if (!by_contents)
        return tzdb_file_id(path, &id) && id.dwVolumeSerialNumber == local_id->dwVolumeSerialNumber
                && id.nFileIndexHigh == local_id->nFileIndexHigh && id.nFileIndexLow == local_id->nFileIndexLow;
    if (!local || !(data = tzdb_read_file(path, &size)))
        return FALSE;
    ret = size == local_size && !memcmp(data, local, size);
    free(data);
    return ret;
}

/* The canonical zones of zone.tab, which name a zone where several names are one file. */
static BOOL tzdb_is_canonical(const char *tab, const char *name)
{
    size_t len = strlen(name);
    const char *p;

    for (p = tab; p && (p = strstr(p, name)); p += len)
    {
        if (p > tab && p[-1] == '\t' && (p[len] == '\n' || p[len] == '\t' || p[len] == '\r' || !p[len]))
            return TRUE;
    }
    return FALSE;
}

static char *tzdb_current_name(void)
{
    BY_HANDLE_FILE_INFORMATION local_id;
    struct tzdb_names list;
    char *tab, *ret = NULL;
    WCHAR path[MAX_PATH];
    char env[256], *name;
    DWORD size, local_size;
    BYTE *local;
    size_t i;
    int pass;

    /* the TZ variable, as the host's own time functions take it */
    if ((size = GetEnvironmentVariableA("TZ", env, sizeof(env))) && size < sizeof(env))
    {
        name = env[0] == ':' ? env + 1 : env;
        if (tzdb_zone_path(name, strlen(name), path, ARRAY_SIZE(path)) && tzdb_is_tzif(path))
            return strdup(name);
    }

    if (!tzdb_file_id(L"\\\\?\\unix\\etc\\localtime", &local_id))
        return NULL;
    local = tzdb_read_file(L"\\\\?\\unix\\etc\\localtime", &local_size);
    tab = (char *)tzdb_read_file(TZDB_ROOT L"zone.tab", &size);
    tzdb_get_names(&list);
    /* the same file, then a file of the same contents; zone.tab's names before the others */
    for (pass = 0; pass < 4 && !ret; ++pass)
    {
        for (i = 0; i < list.count && !ret; ++i)
        {
            BOOL canonical = tab && tzdb_is_canonical(tab, list.names[i]);

            if (canonical != !(pass & 1))
                continue;
            if (tzdb_is_localtime(list.names[i], &local_id, local, local_size, pass >= 2))
                ret = strdup(list.names[i]);
        }
    }
    tzdb_free_names(&list);
    free(tab);
    free(local);
    return ret;
}

struct tzdb_current_zone * __stdcall __std_tzdb_get_current_zone(void)
{
    struct tzdb_current_zone *c;

    TRACE("()\n");

    if (!(c = calloc(1, sizeof(*c))))
        return NULL;
    if (!(c->name = tzdb_current_name()))
        c->error = TZDB_ERROR_ICU;
    return c;
}

void __stdcall __std_tzdb_delete_current_zone(struct tzdb_current_zone *c)
{
    TRACE("(%p)\n", c);

    if (!c)
        return;
    free(c->name);
    free(c);
}

struct tzdb_type
{
    int32_t gmtoff; /* seconds east of UTC */
    BOOL isdst;
    char abbrev[16];
};

/* A rule date of a POSIX TZ string: 'J' (day 1-365, February 29 not counted), 'N' (day 0-365) or 'M'
 * (month, week 1-5, weekday 0-6), and the local time of day in seconds. */
struct tzdb_rule_date
{
    char kind;
    int a, b, c;
    int time;
};

struct tzdb_rule
{
    struct tzdb_type std, dst;
    BOOL has_dst;
    struct tzdb_rule_date start, end;
};

struct tzdb_zone
{
    struct list entry;
    char *name;
    size_t count, type_count;
    int64_t *times;
    unsigned char *idx;
    struct tzdb_type *types;
    BOOL has_rule;
    struct tzdb_rule rule;
};

static struct list tzdb_zones = LIST_INIT(tzdb_zones);
static CRITICAL_SECTION tzdb_cs;
static CRITICAL_SECTION_DEBUG tzdb_cs_debug =
{
    0, 0, &tzdb_cs,
    { &tzdb_cs_debug.ProcessLocksList, &tzdb_cs_debug.ProcessLocksList },
      0, 0, { (DWORD_PTR)(__FILE__ ": tzdb_cs") }
};
static CRITICAL_SECTION tzdb_cs = { &tzdb_cs_debug, -1, 0, 0, 0, 0 };

static uint32_t tzdb_be32(const BYTE *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static int64_t tzdb_be64(const BYTE *p)
{
    return (int64_t)(((uint64_t)tzdb_be32(p) << 32) | tzdb_be32(p + 4));
}

static int64_t tzdb_days_from_civil(int64_t y, unsigned int m, unsigned int d)
{
    int64_t era;
    unsigned int yoe, doy, doe;

    y -= m <= 2;
    era = (y >= 0 ? y : y - 399) / 400;
    yoe = (unsigned int)(y - era * 400);
    doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (int64_t)doe - 719468;
}

static int64_t tzdb_year_from_days(int64_t z)
{
    int64_t era, y;
    unsigned int doe, yoe, doy, mp;

    z += 719468;
    era = (z >= 0 ? z : z - 146096) / 146097;
    doe = (unsigned int)(z - era * 146097);
    yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    y = (int64_t)yoe + era * 400;
    doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    mp = (5 * doy + 2) / 153;
    return y + (mp >= 10);
}

static BOOL tzdb_is_leap(int64_t y)
{
    return !(y % 4) && ((y % 100) || !(y % 400));
}

/* A name of a TZ string: letters, or anything between < and >. */
static const char *tzdb_parse_name(const char *p, char *name, size_t size)
{
    size_t len = 0;

    if (*p == '<')
    {
        for (++p; *p && *p != '>'; ++p)
            if (len + 1 < size) name[len++] = *p;
        if (*p != '>')
            return NULL;
        ++p;
    }
    else
    {
        for (; (*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z'); ++p)
            if (len + 1 < size) name[len++] = *p;
    }
    name[len] = 0;
    return len ? p : NULL;
}

/* [+-]hh[:mm[:ss]] in seconds. */
static const char *tzdb_parse_time(const char *p, int *seconds)
{
    int sign = 1, h = 0, m = 0, s = 0;

    if (*p == '+' || *p == '-')
        sign = *p++ == '-' ? -1 : 1;
    if (*p < '0' || *p > '9')
        return NULL;
    while (*p >= '0' && *p <= '9') h = h * 10 + *p++ - '0';
    if (*p == ':')
    {
        for (++p; *p >= '0' && *p <= '9'; ++p) m = m * 10 + *p - '0';
        if (*p == ':')
            for (++p; *p >= '0' && *p <= '9'; ++p) s = s * 10 + *p - '0';
    }
    *seconds = sign * (h * 3600 + m * 60 + s);
    return p;
}

static const char *tzdb_parse_date(const char *p, struct tzdb_rule_date *date)
{
    date->a = date->b = date->c = 0;
    if (*p == 'M')
    {
        date->kind = 'M';
        for (++p; *p >= '0' && *p <= '9'; ++p) date->a = date->a * 10 + *p - '0';
        if (*p++ != '.') return NULL;
        for (; *p >= '0' && *p <= '9'; ++p) date->b = date->b * 10 + *p - '0';
        if (*p++ != '.') return NULL;
        for (; *p >= '0' && *p <= '9'; ++p) date->c = date->c * 10 + *p - '0';
        if (date->a < 1 || date->a > 12 || date->b < 1 || date->b > 5 || date->c > 6) return NULL;
    }
    else
    {
        date->kind = 'N';
        if (*p == 'J')
        {
            date->kind = 'J';
            ++p;
        }
        if (*p < '0' || *p > '9') return NULL;
        for (; *p >= '0' && *p <= '9'; ++p) date->a = date->a * 10 + *p - '0';
    }
    date->time = 7200;
    if (*p == '/' && !(p = tzdb_parse_time(p + 1, &date->time)))
        return NULL;
    return p;
}

/* The POSIX TZ string of a version 2 file's footer. */
static BOOL tzdb_parse_rule(const char *p, struct tzdb_rule *rule)
{
    int off;

    memset(rule, 0, sizeof(*rule));
    if (!(p = tzdb_parse_name(p, rule->std.abbrev, sizeof(rule->std.abbrev))) || !(p = tzdb_parse_time(p, &off)))
        return FALSE;
    rule->std.gmtoff = -off;
    if (!*p)
        return TRUE;
    if (!(p = tzdb_parse_name(p, rule->dst.abbrev, sizeof(rule->dst.abbrev))))
        return FALSE;
    rule->has_dst = TRUE;
    rule->dst.isdst = TRUE;
    rule->dst.gmtoff = rule->std.gmtoff + 3600;
    if (*p && *p != ',')
    {
        if (!(p = tzdb_parse_time(p, &off)))
            return FALSE;
        rule->dst.gmtoff = -off;
    }
    if (!*p)
        p = ",M3.2.0,M11.1.0";
    if (*p++ != ',' || !(p = tzdb_parse_date(p, &rule->start)) || *p++ != ',' || !(p = tzdb_parse_date(p, &rule->end)))
        return FALSE;
    return !*p;
}

/* The time (UTC seconds) of a rule date in year "y", whose local time is "gmtoff" east of UTC. */
static int64_t tzdb_rule_time(const struct tzdb_rule_date *date, int64_t y, int32_t gmtoff)
{
    static const unsigned char month_days[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    int64_t day = tzdb_days_from_civil(y, 1, 1);

    if (date->kind == 'J')
        day += date->a - 1 + (tzdb_is_leap(y) && date->a >= 60);
    else if (date->kind == 'N')
        day += date->a;
    else
    {
        int64_t first = tzdb_days_from_civil(y, date->a, 1);
        int length = month_days[date->a - 1] + (date->a == 2 && tzdb_is_leap(y));
        int weekday = (int)(((first % 7) + 11) % 7); /* day 0 was a Thursday */
        int mday = 1 + (date->c - weekday + 7) % 7 + 7 * (date->b - 1);

        while (mday > length) mday -= 7;
        day = first + mday - 1;
    }
    return day * 86400 + date->time - gmtoff;
}

/* The period of the rule around "t": its type, and when it began and ends (INT64_MIN and INT64_MAX: never). */
static const struct tzdb_type *tzdb_rule_period(const struct tzdb_rule *rule, int64_t t, int64_t *begin, int64_t *end)
{
    struct { int64_t time; BOOL dst; } events[10], swap;
    unsigned int count = 0, i, j;
    int64_t y;

    *begin = INT64_MIN;
    *end = INT64_MAX;
    if (!rule->has_dst)
        return &rule->std;
    y = tzdb_year_from_days((t + rule->std.gmtoff) / 86400 - ((t + rule->std.gmtoff) % 86400 < 0));
    for (j = 0; j < 5; ++j)
    {
        events[count].time = tzdb_rule_time(&rule->start, y - 2 + j, rule->std.gmtoff);
        events[count++].dst = TRUE;
        events[count].time = tzdb_rule_time(&rule->end, y - 2 + j, rule->dst.gmtoff);
        events[count++].dst = FALSE;
    }
    for (i = 1; i < count; ++i)
        for (j = i; j && events[j - 1].time > events[j].time; --j)
        {
            swap = events[j];
            events[j] = events[j - 1];
            events[j - 1] = swap;
        }
    for (i = count; i && events[i - 1].time > t; --i) ;
    if (!i)
    {
        *end = events[0].time;
        return events[0].dst ? &rule->std : &rule->dst;
    }
    *begin = events[i - 1].time;
    if (i < count)
        *end = events[i].time;
    return events[i - 1].dst ? &rule->dst : &rule->std;
}

/* The rule date of transition time "t" (UTC) whose local time is "gmtoff" east of UTC, as an 'M' date: its month,
 * its week (5 for the last such weekday of the month) and weekday, and its local time of day. */
static void tzdb_rule_date_of(int64_t t, int32_t gmtoff, struct tzdb_rule_date *date)
{
    static const unsigned char month_days[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    int64_t local = t + gmtoff, days = local / 86400 - (local % 86400 < 0), y = tzdb_year_from_days(days);
    int m, mday, length;

    for (m = 12; tzdb_days_from_civil(y, m, 1) > days; --m) ;
    mday = (int)(days - tzdb_days_from_civil(y, m, 1)) + 1;
    length = month_days[m - 1] + (m == 2 && tzdb_is_leap(y));
    date->kind = 'M';
    date->a = m;
    date->b = mday + 7 > length ? 5 : (mday - 1) / 7 + 1;
    date->c = (int)(((days % 7) + 11) % 7);
    date->time = (int)(local - days * 86400);
}

/* A file without a TZ string (version 1, as macOS 10.9's tzdata) ends its transitions in 2037. Where its last years
 * have one change to daylight time and one back each year, by the same rule dates, that rule goes on after them, as the
 * TZ string of a version 2 file would say. */
static void tzdb_infer_rule(struct tzdb_zone *zone)
{
    const struct tzdb_type *a, *b;
    struct tzdb_rule rule;
    size_t n = zone->count, i;

    if (n < 6)
        return;
    a = &zone->types[zone->idx[n - 2]];
    b = &zone->types[zone->idx[n - 1]];
    if (a->isdst == b->isdst)
        return;
    memset(&rule, 0, sizeof(rule));
    rule.has_dst = TRUE;
    rule.std = a->isdst ? *b : *a;
    rule.dst = a->isdst ? *a : *b;
    tzdb_rule_date_of(zone->times[a->isdst ? n - 2 : n - 1], rule.std.gmtoff, &rule.start);
    tzdb_rule_date_of(zone->times[a->isdst ? n - 1 : n - 2], rule.dst.gmtoff, &rule.end);
    /* the rule must give the four transitions before the last two too, and nothing between */
    for (i = n - 6; i < n; ++i)
    {
        int64_t begin, end;
        const struct tzdb_type *type = tzdb_rule_period(&rule, zone->times[i], &begin, &end);
        const struct tzdb_type *real = &zone->types[zone->idx[i]];

        if (begin != zone->times[i] || type->gmtoff != real->gmtoff || type->isdst != real->isdst)
            return;
    }
    zone->rule = rule;
    zone->has_rule = TRUE;
}

static void tzdb_free_zone(struct tzdb_zone *zone)
{
    free(zone->name);
    free(zone->times);
    free(zone->idx);
    free(zone->types);
    free(zone);
}

static struct tzdb_zone *tzdb_load_zone(const char *name, size_t len)
{
    unsigned int isutcnt, isstdcnt, leapcnt, timecnt, typecnt, charcnt, i, tsize = 4;
    struct tzdb_zone *zone;
    const BYTE *p, *chars;
    WCHAR path[MAX_PATH];
    size_t block;
    DWORD size;
    BYTE *data;

    if (!tzdb_zone_path(name, len, path, ARRAY_SIZE(path)) || !(data = tzdb_read_file(path, &size)))
        return NULL;
    if (size < 44 || memcmp(data, "TZif", 4) || !(zone = calloc(1, sizeof(*zone))))
    {
        free(data);
        return NULL;
    }
    p = data;
    for (;;)
    {
        isutcnt = tzdb_be32(p + 20);
        isstdcnt = tzdb_be32(p + 24);
        leapcnt = tzdb_be32(p + 28);
        timecnt = tzdb_be32(p + 32);
        typecnt = tzdb_be32(p + 36);
        charcnt = tzdb_be32(p + 40);
        block = (size_t)timecnt * (tsize + 1) + typecnt * 6 + charcnt + (size_t)leapcnt * (tsize + 4) + isstdcnt + isutcnt;
        if (timecnt > 100000 || typecnt > 256 || !typecnt || charcnt > 65536 || p + 44 + block > data + size)
            goto fail;
        /* version 2 and later: the 64-bit data follow the 32-bit data */
        if (tsize == 4 && data[4] >= '2' && p + 44 + block + 44 <= data + size && !memcmp(p + 44 + block, "TZif", 4))
        {
            p += 44 + block;
            tsize = 8;
            continue;
        }
        break;
    }
    zone->count = timecnt;
    zone->type_count = typecnt;
    if (!(zone->times = malloc((timecnt + 1) * sizeof(*zone->times))) || !(zone->idx = malloc(timecnt + 1))
            || !(zone->types = calloc(typecnt, sizeof(*zone->types))))
        goto fail;
    p += 44;
    for (i = 0; i < timecnt; ++i, p += tsize)
        zone->times[i] = tsize == 8 ? tzdb_be64(p) : (int32_t)tzdb_be32(p);
    for (i = 0; i < timecnt; ++i, ++p)
    {
        if (*p >= typecnt)
            goto fail;
        zone->idx[i] = *p;
    }
    chars = p + typecnt * 6;
    for (i = 0; i < typecnt; ++i, p += 6)
    {
        zone->types[i].gmtoff = (int32_t)tzdb_be32(p);
        zone->types[i].isdst = !!p[4];
        if (p[5] < charcnt)
            lstrcpynA(zone->types[i].abbrev, (const char *)chars + p[5],
                    min(sizeof(zone->types[i].abbrev), charcnt - p[5] + 1));
    }
    p += charcnt + (size_t)leapcnt * (tsize + 4) + isstdcnt + isutcnt;
    if (tsize == 8 && p < data + size && *p == '\n')
    {
        const char *rule = (const char *)p + 1;
        char *nl = memchr(rule, '\n', (const char *)data + size - rule);

        if (nl)
        {
            *nl = 0;
            zone->has_rule = *rule && tzdb_parse_rule(rule, &zone->rule);
            if (*rule && !zone->has_rule)
                FIXME("time zone %s: TZ string %s not understood.\n", debugstr_an(name, len), debugstr_a(rule));
        }
    }
    if (!zone->has_rule)
        tzdb_infer_rule(zone);
    if (!(zone->name = malloc(len + 1)))
        goto fail;
    memcpy(zone->name, name, len);
    zone->name[len] = 0;
    free(data);
    return zone;

fail:
    free(data);
    tzdb_free_zone(zone);
    return NULL;
}

/* Zones stay loaded for the process. */
static struct tzdb_zone *tzdb_get_zone(const char *name, size_t len)
{
    struct tzdb_zone *zone;

    EnterCriticalSection(&tzdb_cs);
    LIST_FOR_EACH_ENTRY(zone, &tzdb_zones, struct tzdb_zone, entry)
    {
        if (strlen(zone->name) == len && !memcmp(zone->name, name, len))
        {
            LeaveCriticalSection(&tzdb_cs);
            return zone;
        }
    }
    if ((zone = tzdb_load_zone(name, len)))
        list_add_head(&tzdb_zones, &zone->entry);
    LeaveCriticalSection(&tzdb_cs);
    return zone;
}

/* The offset of standard time where transition "i" is to daylight time: the nearest standard time type around. */
static int32_t tzdb_standard_offset(const struct tzdb_zone *zone, size_t i)
{
    size_t j;

    for (j = i + 1; j-- > 0;)
        if (!zone->types[zone->idx[j]].isdst)
            return zone->types[zone->idx[j]].gmtoff;
    for (j = i + 1; j < zone->count; ++j)
        if (!zone->types[zone->idx[j]].isdst)
            return zone->types[zone->idx[j]].gmtoff;
    return zone->types[zone->idx[i]].gmtoff - 3600;
}

struct tzdb_sys_info * __stdcall __std_tzdb_get_sys_info(const char *tz, size_t tz_len, double sys)
{
    const struct tzdb_type *type;
    struct tzdb_sys_info *info;
    struct tzdb_zone *zone;
    int64_t t, begin, end;
    int32_t save = 0;
    size_t lo, hi;

    TRACE("(%s %Iu %f)\n", debugstr_an(tz, tz_len), tz_len, sys);

    if (!(info = calloc(1, sizeof(*info) + 16)))
        return NULL;
    if (!(zone = tzdb_get_zone(tz, tz_len)))
    {
        info->error = TZDB_ERROR_ICU;
        return info;
    }
    if (sys != sys || sys <= -9.0e21)
        t = INT64_MIN / 2;
    else if (sys >= 9.0e21)
        t = INT64_MAX / 2;
    else
        t = (int64_t)floor(sys / 1000.0);

    if (!zone->count || t < zone->times[0])
    {
        if (!zone->count && zone->has_rule)
        {
            type = tzdb_rule_period(&zone->rule, t, &begin, &end);
            if (type->isdst)
                save = type->gmtoff - zone->rule.std.gmtoff;
        }
        else
        {
            type = &zone->types[0];
            begin = INT64_MIN;
            end = zone->count ? zone->times[0] : INT64_MAX;
            if (type->isdst)
                save = 3600;
        }
    }
    else
    {
        for (lo = 0, hi = zone->count; hi - lo > 1;)
        {
            size_t mid = (lo + hi) / 2;

            if (zone->times[mid] <= t) lo = mid;
            else hi = mid;
        }
        if (lo == zone->count - 1 && zone->has_rule)
        {
            type = tzdb_rule_period(&zone->rule, t, &begin, &end);
            if (begin < zone->times[lo])
                begin = zone->times[lo];
            if (type->isdst)
                save = type->gmtoff - zone->rule.std.gmtoff;
        }
        else
        {
            type = &zone->types[zone->idx[lo]];
            begin = zone->times[lo];
            end = lo + 1 < zone->count ? zone->times[lo + 1] : INT64_MAX;
            if (type->isdst)
                save = type->gmtoff - tzdb_standard_offset(zone, lo);
        }
    }

    info->begin = begin == INT64_MIN ? -DBL_MAX : (double)begin * 1000.0;
    info->end = end == INT64_MAX ? DBL_MAX : (double)end * 1000.0;
    info->offset = (type->gmtoff - save) * 1000;
    info->save = save * 1000;
    lstrcpynA((char *)(info + 1), type->abbrev, 16);
    info->abbrev = (const char *)(info + 1);
    return info;
}

void __stdcall __std_tzdb_delete_sys_info(struct tzdb_sys_info *info)
{
    TRACE("(%p)\n", info);

    free(info);
}

struct tzdb_leap_second * __stdcall __std_tzdb_get_leap_seconds(size_t prev_size, size_t *new_size)
{
    FIXME("(%#Ix %p) stub\n", prev_size, new_size);

    *new_size = 0;
    return NULL;
}

void __stdcall __std_tzdb_delete_leap_seconds(struct tzdb_leap_second *l)
{
    TRACE("(%p)\n", l);

    free(l);
}
