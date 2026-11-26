/* Avrt dll implementation
 *
 * Copyright (C) 2009 Maarten Lankhorst
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this program; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

#include <stdarg.h>

#include "windef.h"
#include "winbase.h"
#include "winnls.h"
#include "wine/debug.h"
#include "avrt.h"

WINE_DEFAULT_DEBUG_CHANNEL(avrt);

static inline WCHAR *strdupAW(const char *src)
{
    int len;
    WCHAR *dst;
    if (!src) return NULL;
    len = MultiByteToWideChar(CP_ACP, 0, src, -1, NULL, 0);
    if ((dst = malloc(len * sizeof(*dst)))) MultiByteToWideChar(CP_ACP, 0, src, -1, dst, len);
    return dst;
}

HANDLE WINAPI AvSetMmThreadCharacteristicsA(const char *name, DWORD *index)
{
    WCHAR *nameW = NULL;
    HANDLE ret;

    if (name && !(nameW = strdupAW(name)))
    {
        SetLastError(ERROR_OUTOFMEMORY);
        return NULL;
    }

    ret = AvSetMmThreadCharacteristicsW(nameW, index);

    free(nameW);
    return ret;
}

/* WINESKIN: a thread that joins a multimedia task runs at the task's thread
 * priority until it reverts: time critical for the audio tasks, whose threads
 * the Multimedia Class Scheduler puts above every ordinary one, and highest
 * for the others. The handle remembers the thread and the priority it had. */
#define MM_TASK_MAGIC 0x6b73744d

struct mm_task
{
    DWORD magic;
    DWORD thread_id;
    int previous_priority;
    int task_priority;
};

static int mm_task_priority(const WCHAR *name)
{
    if (!wcsicmp(name, L"Pro Audio") || !wcsicmp(name, L"Audio"))
        return THREAD_PRIORITY_TIME_CRITICAL;
    return THREAD_PRIORITY_HIGHEST;
}

static struct mm_task *mm_task_from_handle(HANDLE handle)
{
    struct mm_task *task = handle;

    if (!task || IsBadReadPtr(task, sizeof(*task)) || task->magic != MM_TASK_MAGIC
            || task->thread_id != GetCurrentThreadId())
        return NULL;
    return task;
}

static HANDLE mm_task_join(const WCHAR *name)
{
    struct mm_task *task;

    if (!(task = malloc(sizeof(*task))))
    {
        SetLastError(ERROR_OUTOFMEMORY);
        return NULL;
    }
    task->magic = MM_TASK_MAGIC;
    task->thread_id = GetCurrentThreadId();
    task->previous_priority = GetThreadPriority(GetCurrentThread());
    task->task_priority = mm_task_priority(name);
    if (task->previous_priority == THREAD_PRIORITY_ERROR_RETURN)
        task->previous_priority = THREAD_PRIORITY_NORMAL;
    if (task->previous_priority < task->task_priority)
        SetThreadPriority(GetCurrentThread(), task->task_priority);
    TRACE("Thread %04lx joins %s: priority %d -> %d.\n", task->thread_id, debugstr_w(name),
            task->previous_priority, GetThreadPriority(GetCurrentThread()));
    return task;
}

HANDLE WINAPI AvSetMmThreadCharacteristicsW(const WCHAR *name, DWORD *index)
{
    TRACE("(%s,%p)\n", debugstr_w(name), index);

    if (!name)
    {
        SetLastError(ERROR_INVALID_TASK_NAME);
        return NULL;
    }

    if (!index)
    {
        SetLastError(ERROR_INVALID_HANDLE);
        return NULL;
    }

    return mm_task_join(name);
}

BOOL WINAPI AvQuerySystemResponsiveness(HANDLE AvrtHandle, ULONG *value)
{
    FIXME("(%p, %p): stub\n", AvrtHandle, value);
    return FALSE;
}

BOOL WINAPI AvRevertMmThreadCharacteristics(HANDLE AvrtHandle)
{
    struct mm_task *task = mm_task_from_handle(AvrtHandle);

    TRACE("(%p)\n", AvrtHandle);

    if (!task)
    {
        SetLastError(ERROR_INVALID_HANDLE);
        return FALSE;
    }
    SetThreadPriority(GetCurrentThread(), task->previous_priority);
    task->magic = 0;
    free(task);
    return TRUE;
}

BOOL WINAPI AvSetMmThreadPriority(HANDLE AvrtHandle, AVRT_PRIORITY prio)
{
    struct mm_task *task = mm_task_from_handle(AvrtHandle);
    int priority;

    TRACE("(%p)->(%d)\n", AvrtHandle, prio);

    if (!task)
    {
        SetLastError(ERROR_INVALID_HANDLE);
        return FALSE;
    }
    /* Relative to the task's own priority, never below the one the thread came with. */
    switch (prio)
    {
        case AVRT_PRIORITY_CRITICAL:
        case AVRT_PRIORITY_HIGH:
            priority = THREAD_PRIORITY_TIME_CRITICAL;
            break;
        case AVRT_PRIORITY_NORMAL:
            priority = task->task_priority;
            break;
        default:
            priority = THREAD_PRIORITY_ABOVE_NORMAL;
            break;
    }
    SetThreadPriority(GetCurrentThread(), max(priority, task->previous_priority));
    return TRUE;
}

HANDLE WINAPI AvSetMmMaxThreadCharacteristicsA(const char *task1, const char *task2, DWORD *index)
{
    WCHAR *task1W = NULL, *task2W = NULL;
    HANDLE ret;

    if (task1 && !(task1W = strdupAW(task1)))
    {
        SetLastError(ERROR_OUTOFMEMORY);
        return NULL;
    }

    if (task2 && !(task2W = strdupAW(task2)))
    {
        SetLastError(ERROR_OUTOFMEMORY);
        return NULL;
    }

    ret = AvSetMmMaxThreadCharacteristicsW(task1W, task2W, index);

    free(task2W);
    free(task1W);
    return ret;
}

HANDLE WINAPI AvSetMmMaxThreadCharacteristicsW(const WCHAR *task1, const WCHAR *task2, DWORD *index)
{
    TRACE("(%s,%s,%p)\n", debugstr_w(task1), debugstr_w(task2), index);

    if (!task1 || task2)
    {
        SetLastError(ERROR_INVALID_TASK_NAME);
        return NULL;
    }

    if (!index)
    {
        SetLastError(ERROR_INVALID_HANDLE);
        return NULL;
    }

    return mm_task_join(task1);
}
