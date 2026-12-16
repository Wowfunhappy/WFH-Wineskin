/* IDirectMusicPerformance Implementation
 *
 * Copyright (C) 2003-2004 Rok Mandeljc
 * Copyright (C) 2003-2004 Raphael Junqueira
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

#include "dmime_private.h"
#include "dmusic_midi.h"
#include "dmusbuff.h"
#include "dmksctrl.h"
#include "wine/rbtree.h"
#include <math.h>

WINE_DEFAULT_DEBUG_CHANNEL(dmime);

/* WINESKIN */
#define MIDI_CC_VOLUME          0x07
#define MIDI_CC_SUSTAIN         0x40
#define MIDI_CC_ALL_SOUND_OFF   0x78
#define MIDI_CC_RESET_ALL       0x79
#define MIDI_DEFAULT_VOLUME     100

enum dmus_internal_message_type
{
    DMUS_PMSGT_INTERNAL_FIRST = 0x10,
    DMUS_PMSGT_INTERNAL_SEGMENT_END = DMUS_PMSGT_INTERNAL_FIRST,
    DMUS_PMSGT_INTERNAL_SEGMENT_TICK,
    DMUS_PMSGT_INTERNAL_PATH_VOLUME, /* WINESKIN: see performance_set_path_volume() */
};

struct channel
{
    DWORD midi_group;
    DWORD midi_channel;
    IDirectMusicPort *port;
    /* WINESKIN: the channel's volume controller as messages set it, and as the port has it, with the volume of
       the audio path */
    BYTE volume, port_volume;
};

struct channel_block
{
    DWORD block_num;   /* Block 0 is PChannels 0-15, Block 1 is PChannels 16-31, etc */
    struct path_channels *path; /* WINESKIN: the audio path the PChannels are of, or NULL */
    BOOL used; /* WINESKIN: a message went to one of the PChannels */
    struct channel channels[16];
    struct wine_rb_entry entry;
};

struct performance
{
    IDirectMusicPerformance8 IDirectMusicPerformance8_iface;
    IDirectMusicGraph IDirectMusicGraph_iface;
    IDirectMusicTool IDirectMusicTool_iface;
    LONG ref;
    IDirectMusic *dmusic;
    IDirectSound *dsound;
    IDirectMusicGraph *pToolGraph;
    BOOL fAutoDownload;
    char cMasterGrooveLevel;
    float fMasterTempo;
    long lMasterVolume;
    /* performance channels */
    struct wine_rb_tree channel_blocks;

    BOOL audio_paths_enabled;
    IDirectMusicAudioPath *pDefaultPath;
    struct list audio_paths; /* WINESKIN: the struct path_channels of the audio paths */
    IDirectMusicPort *path_port; /* WINESKIN: the audio paths' port */
    struct list shared_buffers; /* WINESKIN: the struct path_buffer the audio paths share */
    DWORD dynamic_buses[4]; /* WINESKIN: the dynamic buses (DSBUSID_DYNAMIC_0 + n) the paths' buffers have */
    REFERENCE_TIME latency_offset;
    REFERENCE_TIME queue_time; /* WINESKIN: the latest time of the messages sent to the ports */
    DWORD dwBumperLength;
    DWORD dwPrepareTime;

    HANDLE message_thread;
    CRITICAL_SECTION safe;
    CONDITION_VARIABLE cond;

    IReferenceClock *master_clock;
    REFERENCE_TIME init_time;
    /* WINESKIN: the tempo map, see performance_set_tempo(): base is the tempo the music has, tempo that times the
     * master tempo (GUID_PerfMasterTempo), which the conversions use */
    struct tempo_change { MUSIC_TIME music_time; REFERENCE_TIME time; double base, tempo; } tempo_changes[64];
    UINT tempo_change_count;
    struct list messages;

    struct list notifications;
    REFERENCE_TIME notification_timeout;
    HANDLE notification_event;
    BOOL notification_performance;
    BOOL notification_segment;

    IDirectMusicSegment *primary_segment;
    IDirectMusicSegment *control_segment;
};

struct message
{
    struct list entry;
    /* WINESKIN: a note whose note-on went to the port: the music time it is at, and the reference time it was sent
     * for, which a tempo change doesn't move */
    BOOL note_on_sent;
    MUSIC_TIME note_on_music_time;
    REFERENCE_TIME note_on_time;
    DMUS_PMSG msg;
};

static inline struct message *message_from_DMUS_PMSG(DMUS_PMSG *msg)
{
    return msg ? CONTAINING_RECORD(msg, struct message, msg) : NULL;
}

static struct message *performance_get_message(struct performance *This, DWORD *timeout)
{
    static const DWORD delivery_flags = DMUS_PMSGF_TOOL_IMMEDIATE | DMUS_PMSGF_TOOL_QUEUE | DMUS_PMSGF_TOOL_ATTIME;
    IDirectMusicPerformance *performance = (IDirectMusicPerformance *)&This->IDirectMusicPerformance8_iface;
    REFERENCE_TIME latency, offset = 0;
    struct message *message;
    struct list *ptr;

    if (!(ptr = list_head(&This->messages)))
        return NULL;
    message = LIST_ENTRY(ptr, struct message, entry);

    if (FAILED(IDirectMusicPerformance_GetLatencyTime(performance, &latency)))
        return NULL;

    switch (message->msg.dwFlags & delivery_flags)
    {
    default:
        WARN("No delivery flag found for message %p\n", &message->msg);
        break;
    case DMUS_PMSGF_TOOL_QUEUE:
        offset = This->dwBumperLength * 10000;
        /* fallthrough */
    case DMUS_PMSGF_TOOL_ATTIME:
        if (message->msg.rtTime >= offset && message->msg.rtTime - offset >= latency)
        {
            *timeout = (message->msg.rtTime - offset - latency) / 10000;
            return NULL;
        }
        break;
    }

    return message;
}

static HRESULT performance_process_message(struct performance *This, DMUS_PMSG *msg)
{
    IDirectMusicPerformance *performance = (IDirectMusicPerformance *)&This->IDirectMusicPerformance8_iface;
    IDirectMusicTool *tool;
    HRESULT hr;

    if (!(tool = msg->pTool)) tool = &This->IDirectMusicTool_iface;

    hr = IDirectMusicTool_ProcessPMsg(tool, performance, msg);

    if (hr == DMUS_S_FREE) hr = IDirectMusicPerformance_FreePMsg(performance, msg);
    if (FAILED(hr)) WARN("Failed to process message, hr %#lx\n", hr);
    return hr;
}

static HRESULT performance_queue_message(struct performance *This, struct message *message)
{
    static const DWORD delivery_flags = DMUS_PMSGF_TOOL_IMMEDIATE | DMUS_PMSGF_TOOL_QUEUE | DMUS_PMSGF_TOOL_ATTIME;
    struct message *prev;
    HRESULT hr;

    while ((message->msg.dwFlags & delivery_flags) == DMUS_PMSGF_TOOL_IMMEDIATE)
    {
        hr = performance_process_message(This, &message->msg);
        if (hr != DMUS_S_REQUEUE)
            return hr;
    }

    LIST_FOR_EACH_ENTRY_REV(prev, &This->messages, struct message, entry)
    {
        if (&prev->entry == &This->messages) break;
        if (prev->msg.rtTime <= message->msg.rtTime) break;
    }

    list_add_after(&prev->entry, &message->entry);

    return S_OK;
}

/* WINESKIN: the tempo map changed from a music time on. A message's reference time that isn't locked to it
 * (DMUS_PMSGF_LOCKTOREFTIME) is overridden by a tempo change: the waiting messages from that music time on take the
 * reference time of their music time, and the queue stays in time order. */
static void performance_retime_messages(struct performance *This, MUSIC_TIME music_time)
{
    IDirectMusicPerformance8 *iface = &This->IDirectMusicPerformance8_iface;
    struct list moved = LIST_INIT(moved);
    struct message *message, *next, *prev;
    REFERENCE_TIME time;

    LIST_FOR_EACH_ENTRY_SAFE(message, next, &This->messages, struct message, entry)
    {
        if ((message->msg.dwFlags & DMUS_PMSGF_LOCKTOREFTIME) || !(message->msg.dwFlags & DMUS_PMSGF_MUSICTIME)
                || message->msg.mtTime < music_time)
            continue;
        if (FAILED(IDirectMusicPerformance8_MusicToReferenceTime(iface, message->msg.mtTime, &time))
                || time == message->msg.rtTime)
            continue;
        TRACE("message %p type %#lx music time %ld: %I64d -> %I64d\n", &message->msg, message->msg.dwType,
                message->msg.mtTime, message->msg.rtTime, time);
        message->msg.rtTime = time;
        list_remove(&message->entry);
        list_add_tail(&moved, &message->entry);
    }

    while (!list_empty(&moved))
    {
        message = LIST_ENTRY(list_head(&moved), struct message, entry);
        list_remove(&message->entry);
        LIST_FOR_EACH_ENTRY_REV(prev, &This->messages, struct message, entry)
            if (prev->msg.rtTime <= message->msg.rtTime) break;
        list_add_after(&prev->entry, &message->entry);
    }

    WakeConditionVariable(&This->cond);
}

static DWORD WINAPI message_thread_proc(void *args)
{
    struct performance *This = args;
    HRESULT hr;

    TRACE("performance %p message thread\n", This);
    SetThreadDescription(GetCurrentThread(), L"wine_dmime_message");

    EnterCriticalSection(&This->safe);

    while (This->message_thread)
    {
        DWORD timeout = INFINITE;
        struct message *message;

        if (!(message = performance_get_message(This, &timeout)))
        {
            SleepConditionVariableCS(&This->cond, &This->safe, timeout);
            continue;
        }

        list_remove(&message->entry);
        list_init(&message->entry);

        hr = performance_process_message(This, &message->msg);
        if (hr == DMUS_S_REQUEUE) performance_queue_message(This, message);
    }

    LeaveCriticalSection(&This->safe);

    TRACE("(%p): Exiting\n", This);
    return 0;
}

static HRESULT performance_send_pmsg(struct performance *This, MUSIC_TIME music_time, DWORD flags,
        DWORD type, IUnknown *object)
{
    IDirectMusicPerformance8 *performance = &This->IDirectMusicPerformance8_iface;
    IDirectMusicGraph *graph = &This->IDirectMusicGraph_iface;
    DMUS_PMSG *msg;
    HRESULT hr;

    if (FAILED(hr = IDirectMusicPerformance8_AllocPMsg(performance, sizeof(*msg), &msg)))
        return hr;

    msg->mtTime = music_time;
    msg->dwFlags = DMUS_PMSGF_MUSICTIME | flags;
    msg->dwType = type;
    if ((msg->punkUser = object)) IUnknown_AddRef(object);

    if ((type < DMUS_PMSGT_INTERNAL_FIRST && FAILED(hr = IDirectMusicGraph_StampPMsg(graph, msg)))
            || FAILED(hr = IDirectMusicPerformance8_SendPMsg(performance, msg)))
        IDirectMusicPerformance8_FreePMsg(performance, msg);

    return hr;
}

static HRESULT performance_send_notification_pmsg(struct performance *This, MUSIC_TIME music_time, BOOL stamp,
        GUID type, DWORD option, IUnknown *object)
{
    IDirectMusicPerformance8 *performance = &This->IDirectMusicPerformance8_iface;
    IDirectMusicGraph *graph = &This->IDirectMusicGraph_iface;
    DMUS_NOTIFICATION_PMSG *msg;
    HRESULT hr;

    if (FAILED(hr = IDirectMusicPerformance8_AllocPMsg(performance, sizeof(*msg), (DMUS_PMSG **)&msg)))
        return hr;

    msg->mtTime = music_time;
    msg->dwFlags = DMUS_PMSGF_MUSICTIME | DMUS_PMSGF_TOOL_IMMEDIATE;
    msg->dwType = DMUS_PMSGT_NOTIFICATION;
    if ((msg->punkUser = object)) IUnknown_AddRef(object);
    msg->guidNotificationType = type;
    msg->dwNotificationOption = option;

    /* only stamp the message if notifications are enabled, otherwise send them directly to the output tool */
    if ((stamp && FAILED(hr = IDirectMusicGraph_StampPMsg(graph, (DMUS_PMSG *)msg)))
            || FAILED(hr = IDirectMusicPerformance8_SendPMsg(performance, (DMUS_PMSG *)msg)))
        IDirectMusicPerformance8_FreePMsg(performance, (DMUS_PMSG *)msg);

    return hr;
}

static int channel_block_compare(const void *key, const struct wine_rb_entry *entry)
{
    const struct channel_block *b = WINE_RB_ENTRY_VALUE(entry, const struct channel_block, entry);
    return *(DWORD *)key - b->block_num;
}

static void channel_block_free(struct wine_rb_entry *entry, void *context)
{
    struct channel_block *block = WINE_RB_ENTRY_VALUE(entry, struct channel_block, entry);
    UINT i;

    for (i = 0; i < ARRAY_SIZE(block->channels); i++)
    {
        struct channel *channel = block->channels + i;
        if (channel->port) IDirectMusicPort_Release(channel->port);
    }

    free(block);
}

static struct channel *performance_get_channel(struct performance *This, DWORD channel_num)
{
    DWORD block_num = channel_num / 16;
    struct wine_rb_entry *entry;
    if (!(entry = wine_rb_get(&This->channel_blocks, &block_num))) return NULL;
    return WINE_RB_ENTRY_VALUE(entry, struct channel_block, entry)->channels + channel_num % 16;
}

static HRESULT channel_block_init(struct performance *This, DWORD block_num,
        IDirectMusicPort *port, DWORD midi_group)
{
    struct channel_block *block;
    struct wine_rb_entry *entry;
    UINT i;

    if ((entry = wine_rb_get(&This->channel_blocks, &block_num)))
        block = WINE_RB_ENTRY_VALUE(entry, struct channel_block, entry);
    else
    {
        if (!(block = calloc(1, sizeof(*block)))) return E_OUTOFMEMORY;
        block->block_num = block_num;
        wine_rb_put(&This->channel_blocks, &block_num, &block->entry);
    }

    for (i = 0; i < ARRAY_SIZE(block->channels); ++i)
    {
        struct channel *channel = block->channels + i;
        channel->midi_group = midi_group;
        channel->midi_channel = i;
        channel->volume = channel->port_volume = MIDI_DEFAULT_VOLUME; /* WINESKIN */
        if (channel->port) IDirectMusicPort_Release(channel->port);
        if ((channel->port = port)) IDirectMusicPort_AddRef(channel->port);
    }

    return S_OK;
}

static inline struct performance *impl_from_IDirectMusicPerformance8(IDirectMusicPerformance8 *iface)
{
    return CONTAINING_RECORD(iface, struct performance, IDirectMusicPerformance8_iface);
}

HRESULT performance_send_segment_start(IDirectMusicPerformance8 *iface, MUSIC_TIME music_time,
        IDirectMusicSegmentState *state)
{
    struct performance *This = impl_from_IDirectMusicPerformance8(iface);
    HRESULT hr;

    if (FAILED(hr = performance_send_notification_pmsg(This, music_time, This->notification_performance,
            GUID_NOTIFICATION_PERFORMANCE, DMUS_NOTIFICATION_MUSICSTARTED, NULL)))
        return hr;
    if (FAILED(hr = performance_send_notification_pmsg(This, music_time, This->notification_segment,
            GUID_NOTIFICATION_SEGMENT, DMUS_NOTIFICATION_SEGSTART, (IUnknown *)state)))
        return hr;
    if (FAILED(hr = performance_send_pmsg(This, music_time, DMUS_PMSGF_TOOL_IMMEDIATE,
            DMUS_PMSGT_DIRTY, NULL)))
        return hr;

    return S_OK;
}

HRESULT performance_send_segment_tick(IDirectMusicPerformance8 *iface, MUSIC_TIME music_time,
        IDirectMusicSegmentState *state)
{
    struct performance *This = impl_from_IDirectMusicPerformance8(iface);
    REFERENCE_TIME time;
    HRESULT hr;

    if (FAILED(hr = IDirectMusicPerformance8_MusicToReferenceTime(iface, music_time, &time)))
        return hr;
    if (FAILED(hr = IDirectMusicPerformance8_ReferenceToMusicTime(iface, time + 2000000, &music_time)))
        return hr;
    if (FAILED(hr = performance_send_pmsg(This, music_time, DMUS_PMSGF_TOOL_QUEUE,
            DMUS_PMSGT_INTERNAL_SEGMENT_TICK, (IUnknown *)state)))
        return hr;

    return S_OK;
}

HRESULT performance_send_segment_end(IDirectMusicPerformance8 *iface, MUSIC_TIME music_time,
        IDirectMusicSegmentState *state, BOOL abort)
{
    struct performance *This = impl_from_IDirectMusicPerformance8(iface);
    HRESULT hr;

    if (!abort)
    {
        if (FAILED(hr = performance_send_notification_pmsg(This, music_time - 1450, This->notification_segment,
                GUID_NOTIFICATION_SEGMENT, DMUS_NOTIFICATION_SEGALMOSTEND, (IUnknown *)state)))
            return hr;
        if (FAILED(hr = performance_send_notification_pmsg(This, music_time, This->notification_segment,
                GUID_NOTIFICATION_SEGMENT, DMUS_NOTIFICATION_SEGEND, (IUnknown *)state)))
            return hr;
    }

    if (FAILED(hr = performance_send_pmsg(This, music_time, DMUS_PMSGF_TOOL_IMMEDIATE,
            DMUS_PMSGT_DIRTY, NULL)))
        return hr;
    if (FAILED(hr = performance_send_notification_pmsg(This, music_time, This->notification_performance,
            GUID_NOTIFICATION_PERFORMANCE, DMUS_NOTIFICATION_MUSICSTOPPED, NULL)))
        return hr;
    if (FAILED(hr = performance_send_pmsg(This, music_time, abort ? DMUS_PMSGF_TOOL_IMMEDIATE : DMUS_PMSGF_TOOL_ATTIME,
            DMUS_PMSGT_INTERNAL_SEGMENT_END, (IUnknown *)state)))
        return hr;

    return S_OK;
}

static void performance_set_primary_segment(struct performance *This, IDirectMusicSegment *segment)
{
    if (This->primary_segment) IDirectMusicSegment_Release(This->primary_segment);
    if ((This->primary_segment = segment)) IDirectMusicSegment_AddRef(This->primary_segment);
}

static void performance_set_control_segment(struct performance *This, IDirectMusicSegment *segment)
{
    if (This->control_segment) IDirectMusicSegment_Release(This->control_segment);
    if ((This->control_segment = segment)) IDirectMusicSegment_AddRef(This->control_segment);
}

/* IDirectMusicPerformance8 IUnknown part: */
static HRESULT WINAPI performance_QueryInterface(IDirectMusicPerformance8 *iface, REFIID riid, void **ret_iface)
{
    struct performance *This = impl_from_IDirectMusicPerformance8(iface);

    TRACE("(%p, %s, %p)\n", iface, debugstr_dmguid(riid), ret_iface);

    if (IsEqualGUID(riid, &IID_IUnknown)
            || IsEqualGUID(riid, &IID_IDirectMusicPerformance)
            || IsEqualGUID(riid, &IID_IDirectMusicPerformance2)
            || IsEqualGUID(riid, &IID_IDirectMusicPerformance8))
    {
        *ret_iface = iface;
        IUnknown_AddRef(iface);
        return S_OK;
    }

    if (IsEqualGUID(riid, &IID_IDirectMusicGraph))
    {
        *ret_iface = &This->IDirectMusicGraph_iface;
        IDirectMusicGraph_AddRef(&This->IDirectMusicGraph_iface);
        return S_OK;
    }

    if (IsEqualGUID(riid, &IID_IDirectMusicTool))
    {
        *ret_iface = &This->IDirectMusicTool_iface;
        IDirectMusicTool_AddRef(&This->IDirectMusicTool_iface);
        return S_OK;
    }

    *ret_iface = NULL;
    WARN("(%p, %s, %p): not found\n", iface, debugstr_dmguid(riid), ret_iface);
    return E_NOINTERFACE;
}

static ULONG WINAPI performance_AddRef(IDirectMusicPerformance8 *iface)
{
  struct performance *This = impl_from_IDirectMusicPerformance8(iface);
  ULONG ref = InterlockedIncrement(&This->ref);

  TRACE("(%p): ref=%ld\n", This, ref);

  return ref;
}

static ULONG WINAPI performance_Release(IDirectMusicPerformance8 *iface)
{
  struct performance *This = impl_from_IDirectMusicPerformance8(iface);
  ULONG ref = InterlockedDecrement(&This->ref);

  TRACE("(%p): ref=%ld\n", This, ref);
  
  if (ref == 0) {
    if (This->channel_blocks.root)
      WARN("(%p): CloseDown was not called on this performance.\n", This);
    if (This->message_thread)
    {
      /* WINESKIN: ends the message thread and leaves the audio paths to their other owners */
      InterlockedIncrement(&This->ref);
      IDirectMusicPerformance8_CloseDown(iface);
    }
    if (This->pToolGraph) IDirectMusicGraph_Release(This->pToolGraph); /* WINESKIN */
    This->safe.DebugInfo->Spare[0] = 0;
    DeleteCriticalSection(&This->safe);
    free(This);
  }

  return ref;
}

static HRESULT performance_init_dsound(struct performance *This, HWND hwnd)
{
    IDirectSound *dsound;
    HRESULT hr;

    if (FAILED(hr = DirectSoundCreate(NULL, &dsound, NULL))) return hr;

    if (!hwnd) hwnd = GetForegroundWindow();
    hr = IDirectSound_SetCooperativeLevel(dsound, hwnd, DSSCL_PRIORITY);

    if (SUCCEEDED(hr)) This->dsound = dsound;
    else IDirectSound_Release(dsound);

    return hr;
}

static HRESULT performance_init_dmusic(struct performance *This, IDirectSound *dsound)
{
    IDirectMusic *dmusic;
    HRESULT hr;

    if (FAILED(hr = CoCreateInstance(&CLSID_DirectMusic, NULL, CLSCTX_INPROC_SERVER,
            &IID_IDirectMusic8, (void **)&dmusic)))
        return hr;

    hr = IDirectMusic_SetDirectSound(dmusic, dsound, NULL);

    if (SUCCEEDED(hr)) This->dmusic = dmusic;
    else IDirectSound_Release(dmusic);

    return hr;
}

static HRESULT performance_send_midi_pmsg(struct performance *This, DMUS_PMSG *msg, UINT flags,
        BYTE status, BYTE byte1, BYTE byte2)
{
    IDirectMusicPerformance8 *performance = &This->IDirectMusicPerformance8_iface;
    DMUS_MIDI_PMSG *midi;
    HRESULT hr;

    if (FAILED(hr = IDirectMusicPerformance8_AllocPMsg(performance, sizeof(*midi),
            (DMUS_PMSG **)&midi)))
        return hr;

    if (flags & DMUS_PMSGF_REFTIME) midi->rtTime = msg->rtTime;
    if (flags & DMUS_PMSGF_MUSICTIME) midi->mtTime = msg->mtTime;
    midi->dwFlags = flags;
    midi->dwPChannel = msg->dwPChannel;
    midi->dwVirtualTrackID = msg->dwVirtualTrackID;
    midi->dwVoiceID = msg->dwVoiceID;
    midi->dwGroupID = msg->dwGroupID;
    midi->dwType = DMUS_PMSGT_MIDI;
    midi->bStatus = status;
    midi->bByte1 = byte1;
    midi->bByte2 = byte2;

    if (FAILED(hr = IDirectMusicPerformance8_SendPMsg(performance, (DMUS_PMSG *)midi)))
        IDirectMusicPerformance8_FreePMsg(performance, (DMUS_PMSG *)midi);

    return hr;
}

static HRESULT WINAPI performance_Init(IDirectMusicPerformance8 *iface, IDirectMusic **dmusic,
        IDirectSound *dsound, HWND hwnd)
{
    struct performance *This = impl_from_IDirectMusicPerformance8(iface);
    HRESULT hr;

    TRACE("(%p, %p, %p, %p)\n", iface, dmusic, dsound, hwnd);

    if (This->dmusic) return DMUS_E_ALREADY_INITED;

    if ((This->dsound = dsound)) IDirectSound_AddRef(This->dsound);
    else if (FAILED(hr = performance_init_dsound(This, hwnd))) return hr;

    if (dmusic && (This->dmusic = *dmusic)) IDirectMusic_AddRef(This->dmusic);
    else if (FAILED(hr = performance_init_dmusic(This, This->dsound)))
    {
        IDirectMusicPerformance8_CloseDown(iface);
        return hr;
    }

    /* if (FAILED(hr = IDirectMusic_GetMasterClock(This->dmusic, NULL, &This->master_clock))
            || FAILED(hr = IDirectMusicPerformance8_GetTime(iface, &This->init_time, NULL))) */
    if (FAILED(hr = IDirectMusic_GetMasterClock(This->dmusic, NULL, &This->master_clock))) /* WINESKIN */
    {
        IDirectMusicPerformance8_CloseDown(iface);
        return hr;
    }

    /* WINESKIN: the thread runs while message_thread is set, and looks at it inside the lock: it is set there */
    EnterCriticalSection(&This->safe);
    This->message_thread = CreateThread(NULL, 0, message_thread_proc, This, 0, NULL);
    LeaveCriticalSection(&This->safe);
    if (!This->message_thread)
    {
        ERR("Failed to start performance message thread, error %lu\n", GetLastError());
        IDirectMusicPerformance8_CloseDown(iface);
        return HRESULT_FROM_WIN32(GetLastError());
    }

    /* WINESKIN: music time 0 is when the performance is ready, after its message thread starts (which waits for
       messages): a segment played right after Init starts at music time 0 as on native, its tempo changes at
       their times (the tempo track test); see performance_set_tempo() */
    if (FAILED(hr = IDirectMusicPerformance8_GetTime(iface, &This->init_time, NULL)))
    {
        IDirectMusicPerformance8_CloseDown(iface);
        return hr;
    }
    This->tempo_changes[0].music_time = 0;
    This->tempo_changes[0].time = This->init_time;
    This->tempo_changes[0].base = 120.0;
    This->tempo_changes[0].tempo = 120.0 * This->fMasterTempo;
    This->tempo_change_count = 1;

    if (dmusic && !*dmusic)
    {
        *dmusic = This->dmusic;
        IDirectMusic_AddRef(*dmusic);
    }
    return S_OK;
}

static HRESULT WINAPI performance_PlaySegment(IDirectMusicPerformance8 *iface, IDirectMusicSegment *segment,
        DWORD segment_flags, INT64 start_time, IDirectMusicSegmentState **ret_state)
{
    struct performance *This = impl_from_IDirectMusicPerformance8(iface);

    TRACE("(%p, %p, %ld, %I64d, %p)\n", This, segment, segment_flags, start_time, ret_state);

    return IDirectMusicPerformance8_PlaySegmentEx(iface, (IUnknown *)segment, NULL, NULL,
            segment_flags, start_time, ret_state, NULL, NULL);
}

struct state_entry
{
    struct list entry;
    IDirectMusicSegmentState *state;
};

static void state_entry_destroy(struct state_entry *entry)
{
    list_remove(&entry->entry);
    IDirectMusicSegmentState_Release(entry->state);
    free(entry);
}

static void enum_segment_states(struct performance *This, IDirectMusicSegment *segment, struct list *list)
{
    struct state_entry *entry;
    struct message *message;

    LIST_FOR_EACH_ENTRY(message, &This->messages, struct message, entry)
    {
        IDirectMusicSegmentState *message_state;

        if (message->msg.dwType != DMUS_PMSGT_INTERNAL_SEGMENT_TICK
                && message->msg.dwType != DMUS_PMSGT_INTERNAL_SEGMENT_END)
            continue;

        message_state = (IDirectMusicSegmentState *)message->msg.punkUser;
        if (segment && !segment_state_has_segment(message_state, segment)) continue;

        if (!(entry = malloc(sizeof(*entry)))) return;
        entry->state = message_state;
        IDirectMusicSegmentState_AddRef(entry->state);
        list_add_tail(list, &entry->entry);
    }
}

static BOOL message_needs_flushing(struct message *message, IDirectMusicSegmentState *state)
{
    if (!state) return TRUE;

    switch (message->msg.dwType)
    {
    case DMUS_PMSGT_MIDI:
    case DMUS_PMSGT_NOTE:
    case DMUS_PMSGT_SYSEX: /* WINESKIN */
    case DMUS_PMSGT_CURVE:
    case DMUS_PMSGT_PATCH:
    case DMUS_PMSGT_WAVE:
        if (!segment_state_has_track(state, message->msg.dwVirtualTrackID)) return FALSE;
        break;

    case DMUS_PMSGT_NOTIFICATION:
    {
        DMUS_NOTIFICATION_PMSG *notif = (DMUS_NOTIFICATION_PMSG *)&message->msg;
        if (!IsEqualGUID(&notif->guidNotificationType, &GUID_NOTIFICATION_SEGMENT)) return FALSE;
        if ((IDirectMusicSegmentState *)message->msg.punkUser != state) return FALSE;
        break;
    }

    case DMUS_PMSGT_INTERNAL_SEGMENT_TICK:
    case DMUS_PMSGT_INTERNAL_SEGMENT_END:
        if ((IDirectMusicSegmentState *)message->msg.punkUser != state) return FALSE;
        break;

    case DMUS_PMSGT_INTERNAL_PATH_VOLUME: /* WINESKIN */
        return FALSE;

    default:
        FIXME("Unhandled message type %#lx\n", message->msg.dwType);
        break;
    }

    return TRUE;
}

static HRESULT performance_get_queue_time(struct performance *This, REFERENCE_TIME *time); /* WINESKIN */

/* static void performance_flush_messages(struct performance *This, IDirectMusicSegmentState *state) */
/* WINESKIN: notes_off: a flushed note whose note-on is played (the message waits for its note-off) is
 * turned off at music time notes_off_time, as native's output tool turns off the notes of flushed
 * messages; a segment stopped while it plays leaves no notes sounding (Game Maker 8 stops a room's
 * music for the next one's, and a held note of the old music would sound under the new) */
static void performance_flush_messages(struct performance *This, IDirectMusicSegmentState *state,
        BOOL notes_off, MUSIC_TIME notes_off_time)
{
    IDirectMusicPerformance8 *iface = (IDirectMusicPerformance8 *)&This->IDirectMusicPerformance8_iface;
    struct list sounding = LIST_INIT(sounding); /* WINESKIN */
    struct message *message, *next;
    HRESULT hr;

    LIST_FOR_EACH_ENTRY_SAFE(message, next, &This->messages, struct message, entry)
    {
        if (!message_needs_flushing(message, state)) continue;
        /* WINESKIN: an audio path's volume goes on changing when everything is stopped, until the performance closes */
        if (message->msg.dwType == DMUS_PMSGT_INTERNAL_PATH_VOLUME && This->message_thread) continue;

        list_remove(&message->entry);
        list_init(&message->entry);

        /* WINESKIN: a flushed wave whose voice plays (DMUS_PMSGT_WAVE in performance_tool_ProcessPMsg()) stops when
           the notes do, else as soon as possible, and not before it starts */
        if (message->msg.dwType == DMUS_PMSGT_WAVE && (((DMUS_WAVE_PMSG *)&message->msg)->bFlags & DMUS_WAVEF_OFF))
        {
            DMUS_WAVE_PMSG *wave = (DMUS_WAVE_PMSG *)&message->msg;
            REFERENCE_TIME time;

            hr = notes_off ? IDirectMusicPerformance8_MusicToReferenceTime(iface, notes_off_time, &time) : E_FAIL;
            if (FAILED(hr) && FAILED(performance_get_queue_time(This, &time))) time = 0;
            message->msg.rtTime = max(time, message->msg.rtTime - wave->rtDuration);
            IDirectMusicTool_ProcessPMsg(&This->IDirectMusicTool_iface, (IDirectMusicPerformance *)iface, &message->msg);
        }

        /* WINESKIN: see above */
        if (notes_off && message->msg.dwType == DMUS_PMSGT_NOTE
                && !(((DMUS_NOTE_PMSG *)&message->msg)->bFlags & DMUS_NOTEF_NOTEON))
        {
            list_add_tail(&sounding, &message->entry);
            continue;
        }

        if (FAILED(hr = IDirectMusicPerformance8_FreePMsg(iface, &message->msg)))
            ERR("Failed to free message %p, hr %#lx\n", message, hr);
    }

    /* WINESKIN: see above */
    LIST_FOR_EACH_ENTRY_SAFE(message, next, &sounding, struct message, entry)
    {
        DMUS_NOTE_PMSG *note = (DMUS_NOTE_PMSG *)&message->msg;
        /* the note-on went to the port with its time, which can be after the flush: a note-off before it
           would leave the note sounding for good (Kirby's music stopped at a room change) */
        MUSIC_TIME note_on_time = note->mtTime - max(1, note->mtDuration - 1) + note->nOffset;

        list_remove(&message->entry);
        list_init(&message->entry);

        /* note->mtTime = notes_off_time; */
        note->mtTime = max(notes_off_time, note_on_time + 1);
        if (FAILED(hr = performance_send_midi_pmsg(This, (DMUS_PMSG *)note,
                DMUS_PMSGF_MUSICTIME | DMUS_PMSGF_TOOL_IMMEDIATE, MIDI_NOTE_OFF, note->bMidiValue, 0)))
            WARN("Failed to turn off a flushed note, hr %#lx\n", hr);
        if (FAILED(hr = IDirectMusicPerformance8_FreePMsg(iface, &message->msg)))
            ERR("Failed to free message %p, hr %#lx\n", message, hr);
    }

    LIST_FOR_EACH_ENTRY_SAFE(message, next, &This->notifications, struct message, entry)
    {
        if (!message_needs_flushing(message, state)) continue;

        list_remove(&message->entry);
        list_init(&message->entry);

        if (FAILED(hr = IDirectMusicPerformance8_FreePMsg(iface, &message->msg)))
            ERR("Failed to free message %p, hr %#lx\n", message, hr);
    }
}

static void performance_reset_controllers(struct performance *This, struct path_channels *path, MUSIC_TIME music_time); /* WINESKIN */

/* WINESKIN: the earliest reference time that nothing sent to the ports is after: the latest time of the messages sent, at
 * most a bumper length after the latency time (a message can be sent any time ahead), and the latency time at least */
static HRESULT performance_get_queue_time(struct performance *This, REFERENCE_TIME *time)
{
    REFERENCE_TIME latency_time;
    HRESULT hr;

    if (FAILED(hr = IDirectMusicPerformance8_GetLatencyTime(&This->IDirectMusicPerformance8_iface, &latency_time)))
        return hr;
    EnterCriticalSection(&This->safe);
    *time = max(latency_time, min(This->queue_time, latency_time + This->dwBumperLength * (REFERENCE_TIME)10000));
    LeaveCriticalSection(&This->safe);

    return S_OK;
}

/* WINESKIN: "as soon as possible" for a segment or a stop: no port has played the time yet, so that the events from then on
 * play at their times, and no event of what plays until then comes later */
HRESULT performance_get_start_time(IDirectMusicPerformance8 *iface, MUSIC_TIME *music_time)
{
    struct performance *This = impl_from_IDirectMusicPerformance8(iface);
    REFERENCE_TIME time, queue_time;
    HRESULT hr;

    if (FAILED(hr = performance_get_queue_time(This, &queue_time))) return hr;
    if (FAILED(hr = IDirectMusicPerformance8_ReferenceToMusicTime(iface, queue_time, music_time))) return hr;
    /* the music time is rounded; the events just before it come after the last ones sent */
    if (This->queue_time && FAILED(hr = IDirectMusicPerformance8_MusicToReferenceTime(iface, *music_time, &time))) return hr;
    if (This->queue_time && time <= min(This->queue_time, queue_time)) *music_time += 1;
    return S_OK;
}

static HRESULT WINAPI performance_Stop(IDirectMusicPerformance8 *iface, IDirectMusicSegment *segment,
        IDirectMusicSegmentState *state, MUSIC_TIME music_time, DWORD flags)
{
    struct performance *This = impl_from_IDirectMusicPerformance8(iface);
    struct list states = LIST_INIT(states);
    struct state_entry *entry, *next;
    DMUS_PMSG msg = {.mtTime = -1};
    BOOL primary_stopped = FALSE; /* WINESKIN */
    struct path_channels *path = NULL; /* WINESKIN: the stopped primary segment's */
    HRESULT hr;

    FIXME("(%p, %p, %p, %ld, %ld): semi-stub\n", This, segment, state, music_time, flags);

    if (music_time) FIXME("time parameter %lu not implemented\n", music_time);
    if (flags != DMUS_SEGF_DEFAULT) FIXME("flags parameter %#lx not implemented\n", flags);

    if (!music_time && FAILED(hr = performance_get_start_time(iface, &music_time))) /* WINESKIN */
        return hr;

    EnterCriticalSection(&This->safe);

    if (!state)
        enum_segment_states(This, segment, &states);
    else if ((entry = malloc(sizeof(*entry))))
    {
        entry->state = state;
        IDirectMusicSegmentState_AddRef(entry->state);
        list_add_tail(&states, &entry->entry);
    }

    if (!segment && !state)
        /* performance_flush_messages(This, NULL); */
        performance_flush_messages(This, NULL, FALSE, 0); /* WINESKIN: the MIDI reset below turns notes off */
    else LIST_FOR_EACH_ENTRY(entry, &states, struct state_entry, entry)
        /* performance_flush_messages(This, entry->state); */
        performance_flush_messages(This, entry->state, TRUE, music_time); /* WINESKIN */

    LIST_FOR_EACH_ENTRY_SAFE(entry, next, &states, struct state_entry, entry)
    {
        /* WINESKIN: see below */
        if (This->primary_segment && segment_state_has_segment(entry->state, This->primary_segment))
        {
            primary_stopped = TRUE;
            path = audiopath_get_channels(segment_state_get_audio_path(entry->state));
        }
        if (FAILED(hr = performance_send_notification_pmsg(This, music_time, This->notification_segment,
                GUID_NOTIFICATION_SEGMENT, DMUS_NOTIFICATION_SEGABORT, (IUnknown *)entry->state)))
            ERR("Failed to send DMUS_NOTIFICATION_SEGABORT, hr %#lx\n", hr);
        if (FAILED(hr = segment_state_stop(entry->state, iface)))
            ERR("Failed to stop segment state, hr %#lx\n", hr);

        IDirectMusicSegmentState_Release(entry->state);
        list_remove(&entry->entry);
        free(entry);
    }

    /* WINESKIN: a stopped primary segment leaves the PChannels with their controllers reset, the sustain pedal
       up first: its sounding notes are turned off above, and a note held by the pedal would ring on until the
       next primary segment (performance_reset_controllers()) */
    if (primary_stopped && (state || segment)) performance_reset_controllers(This, path, music_time);

    if (!state && !segment)
    {
        msg.mtTime = music_time; /* WINESKIN: after the notes that are with the ports */
        if (FAILED(hr = performance_send_midi_pmsg(This, &msg, DMUS_PMSGF_MUSICTIME | DMUS_PMSGF_TOOL_IMMEDIATE,
                MIDI_SYSTEM_RESET, 0, 0)))
            ERR("Failed to send MIDI_SYSTEM_RESET message, hr %#lx\n", hr);
    }

    LeaveCriticalSection(&This->safe);

    return S_OK;
}

static HRESULT WINAPI performance_GetSegmentState(IDirectMusicPerformance8 *iface,
        IDirectMusicSegmentState **state, MUSIC_TIME time)
{
    struct performance *This = impl_from_IDirectMusicPerformance8(iface);
    struct list *ptr, states = LIST_INIT(states);
    struct state_entry *entry, *next;
    HRESULT hr = S_OK;

    TRACE("(%p, %p, %ld)\n", This, state, time);

    if (!state) return E_POINTER;

    EnterCriticalSection(&This->safe);

    enum_segment_states(This, This->primary_segment, &states);

    if (!(ptr = list_head(&states))) hr = DMUS_E_NOT_FOUND;
    else
    {
        entry = LIST_ENTRY(ptr, struct state_entry, entry);

        *state = entry->state;
        IDirectMusicSegmentState_AddRef(entry->state);

        LIST_FOR_EACH_ENTRY_SAFE(entry, next, &states, struct state_entry, entry)
            state_entry_destroy(entry);
    }

    LeaveCriticalSection(&This->safe);

    return hr;
}

static HRESULT WINAPI performance_SetPrepareTime(IDirectMusicPerformance8 *iface, DWORD dwMilliSeconds)
{
  struct performance *This = impl_from_IDirectMusicPerformance8(iface);

  TRACE("(%p, %ld)\n", This, dwMilliSeconds);
  This->dwPrepareTime = dwMilliSeconds;
  return S_OK;
}

static HRESULT WINAPI performance_GetPrepareTime(IDirectMusicPerformance8 *iface, DWORD *pdwMilliSeconds)
{
  struct performance *This = impl_from_IDirectMusicPerformance8(iface);

  TRACE("(%p, %p)\n", This, pdwMilliSeconds);
  if (NULL == pdwMilliSeconds) {
    return E_POINTER;
  }
  *pdwMilliSeconds = This->dwPrepareTime;
  return S_OK;
}

static HRESULT WINAPI performance_SetBumperLength(IDirectMusicPerformance8 *iface, DWORD dwMilliSeconds)
{
  struct performance *This = impl_from_IDirectMusicPerformance8(iface);

  TRACE("(%p, %ld)\n", This, dwMilliSeconds);
  This->dwBumperLength =  dwMilliSeconds;
  return S_OK;
}

static HRESULT WINAPI performance_GetBumperLength(IDirectMusicPerformance8 *iface, DWORD *pdwMilliSeconds)
{
  struct performance *This = impl_from_IDirectMusicPerformance8(iface);

  TRACE("(%p, %p)\n", This, pdwMilliSeconds);
  if (NULL == pdwMilliSeconds) {
    return E_POINTER;
  }
  *pdwMilliSeconds = This->dwBumperLength;
  return S_OK;
}

static HRESULT WINAPI performance_SendPMsg(IDirectMusicPerformance8 *iface, DMUS_PMSG *msg)
{
    const DWORD delivery_flags = DMUS_PMSGF_TOOL_IMMEDIATE | DMUS_PMSGF_TOOL_QUEUE | DMUS_PMSGF_TOOL_ATTIME;
    struct performance *This = impl_from_IDirectMusicPerformance8(iface);
    struct message *message;
    HRESULT hr;

    TRACE("(%p, %p)\n", This, msg);

    if (!(message = message_from_DMUS_PMSG(msg))) return E_POINTER;
    if (!This->dmusic) return DMUS_E_NO_MASTER_CLOCK;
    if (!(msg->dwFlags & (DMUS_PMSGF_MUSICTIME | DMUS_PMSGF_REFTIME))) return E_INVALIDARG;

    EnterCriticalSection(&This->safe);

    if (!list_empty(&message->entry))
        hr = DMUS_E_ALREADY_SENT;
    else
    {
        if (!(msg->dwFlags & delivery_flags)) msg->dwFlags |= DMUS_PMSGF_TOOL_IMMEDIATE;
        if (!list_empty(&This->audio_paths)) /* WINESKIN */
        {
            switch (msg->dwType)
            {
            case DMUS_PMSGT_MIDI:
            case DMUS_PMSGT_NOTE:
            case DMUS_PMSGT_SYSEX:
            case DMUS_PMSGT_PATCH:
            case DMUS_PMSGT_TRANSPOSE:
            case DMUS_PMSGT_CHANNEL_PRIORITY:
            case DMUS_PMSGT_CURVE:
            case DMUS_PMSGT_WAVE:
                segment_states_convert_pchannel(msg->dwVirtualTrackID, &msg->dwPChannel);
                break;
            }
        }
        if (!(msg->dwFlags & DMUS_PMSGF_MUSICTIME))
        {
            if (FAILED(hr = IDirectMusicPerformance8_ReferenceToMusicTime(iface,
                    msg->rtTime, &msg->mtTime)))
                goto done;
            msg->dwFlags |= DMUS_PMSGF_MUSICTIME;
        }
        if (!(msg->dwFlags & DMUS_PMSGF_REFTIME))
        {
            if (FAILED(hr = IDirectMusicPerformance8_MusicToReferenceTime(iface,
                    msg->mtTime == -1 ? 0 : msg->mtTime, &msg->rtTime)))
                goto done;
            msg->dwFlags |= DMUS_PMSGF_REFTIME;
        }

        hr = performance_queue_message(This, message);
    }

done:
    LeaveCriticalSection(&This->safe);
    if (SUCCEEDED(hr)) WakeConditionVariable(&This->cond);

    return hr;
}

/* static HRESULT WINAPI performance_MusicToReferenceTime(IDirectMusicPerformance8 *iface, */
/*         MUSIC_TIME music_time, REFERENCE_TIME *time) */
/* { */
/*     struct performance *This = impl_from_IDirectMusicPerformance8(iface); */
/*     MUSIC_TIME tempo_time, next = 0; */
/*     DMUS_TEMPO_PARAM param; */
/*     double tempo, duration; */
/*     HRESULT hr; */

/*     TRACE("(%p, %ld, %p)\n", This, music_time, time); */

/*     if (!time) return E_POINTER; */
/*     *time = 0; */

/*     if (!This->master_clock) return DMUS_E_NO_MASTER_CLOCK; */

/*     EnterCriticalSection(&This->safe); */

/*     for (tempo = 120.0, duration = tempo_time = 0; music_time > 0; tempo_time += next) */
/*     { */
/*         if (FAILED(hr = IDirectMusicPerformance8_GetParam(iface, &GUID_TempoParam, -1, DMUS_SEG_ALLTRACKS, */
/*                 tempo_time, &next, &param))) */
/*             break; */

/*         if (!next) next = music_time; */
/*         else next = min(next, music_time); */

/*         if (param.mtTime <= 0) tempo = param.dblTempo; */
/*         duration += (600000000.0 * next) / (tempo * DMUS_PPQ); */
/*         music_time -= next; */
/*     } */

/*     duration += (600000000.0 * music_time) / (tempo * DMUS_PPQ); */
/*     *time = This->init_time + duration; */

/*     LeaveCriticalSection(&This->safe); */

/*     return S_OK; */
/* } */

/* static HRESULT WINAPI performance_ReferenceToMusicTime(IDirectMusicPerformance8 *iface, */
/*         REFERENCE_TIME time, MUSIC_TIME *music_time) */
/* { */
/*     struct performance *This = impl_from_IDirectMusicPerformance8(iface); */
/*     MUSIC_TIME tempo_time, next = 0; */
/*     double tempo, duration, step; */
/*     DMUS_TEMPO_PARAM param; */
/*     HRESULT hr; */

/*     TRACE("(%p, %I64d, %p)\n", This, time, music_time); */

/*     if (!music_time) return E_POINTER; */
/*     *music_time = 0; */

/*     if (!This->master_clock) return DMUS_E_NO_MASTER_CLOCK; */

/*     EnterCriticalSection(&This->safe); */

/*     duration = time - This->init_time; */

/*     for (tempo = 120.0, tempo_time = 0; duration > 0; tempo_time += next, duration -= step) */
/*     { */
/*         if (FAILED(hr = IDirectMusicPerformance8_GetParam(iface, &GUID_TempoParam, -1, DMUS_SEG_ALLTRACKS, */
/*                 tempo_time, &next, &param))) */
/*             break; */

/*         if (param.mtTime <= 0) tempo = param.dblTempo; */
/*         step = (600000000.0 * next) / (tempo * DMUS_PPQ); */
/*         if (!next || duration < step) break; */
/*         *music_time = *music_time + next; */
/*     } */

/*     *music_time = *music_time + round((duration * tempo * DMUS_PPQ) / 600000000.0); */

/*     LeaveCriticalSection(&This->safe); */

/*     return S_OK; */
/* } */

/* WINESKIN: the conversions follow the tempo map, the tempos the control or primary segments play from the
 * music time they play them (performance_set_tempo()): a segment's tempo track is in the segment's time,
 * and a piece started minutes into a game has its tempo changes at its own times */
static const struct tempo_change *performance_tempo_at_music_time(struct performance *This, MUSIC_TIME music_time)
{
    UINT i = This->tempo_change_count;
    while (i > 1 && This->tempo_changes[i - 1].music_time > music_time) i--;
    return &This->tempo_changes[i - 1];
}

static const struct tempo_change *performance_tempo_at_time(struct performance *This, REFERENCE_TIME time)
{
    UINT i = This->tempo_change_count;
    while (i > 1 && This->tempo_changes[i - 1].time > time) i--;
    return &This->tempo_changes[i - 1];
}

static HRESULT WINAPI performance_MusicToReferenceTime(IDirectMusicPerformance8 *iface,
        MUSIC_TIME music_time, REFERENCE_TIME *time)
{
    struct performance *This = impl_from_IDirectMusicPerformance8(iface);
    const struct tempo_change *change;

    TRACE("(%p, %ld, %p)\n", This, music_time, time);

    if (!time) return E_POINTER;
    *time = 0;

    if (!This->master_clock) return DMUS_E_NO_MASTER_CLOCK;

    EnterCriticalSection(&This->safe);
    change = performance_tempo_at_music_time(This, music_time);
    *time = change->time + (600000000.0 * (music_time - change->music_time)) / (change->tempo * DMUS_PPQ);
    LeaveCriticalSection(&This->safe);

    return S_OK;
}

static HRESULT WINAPI performance_ReferenceToMusicTime(IDirectMusicPerformance8 *iface,
        REFERENCE_TIME time, MUSIC_TIME *music_time)
{
    struct performance *This = impl_from_IDirectMusicPerformance8(iface);
    const struct tempo_change *change;

    TRACE("(%p, %I64d, %p)\n", This, time, music_time);

    if (!music_time) return E_POINTER;
    *music_time = 0;

    if (!This->master_clock) return DMUS_E_NO_MASTER_CLOCK;

    EnterCriticalSection(&This->safe);
    change = performance_tempo_at_time(This, time);
    *music_time = change->music_time + round(((time - change->time) * change->tempo * DMUS_PPQ) / 600000000.0);
    LeaveCriticalSection(&This->safe);

    return S_OK;
}

/* WINESKIN: a control or primary segment plays its tempo from a music time: later changes in the map are
 * replaced (a segment stopped, or one replaced, before its queued changes), and the waiting messages from that music
 * time on follow the new map (performance_retime_messages()); the map keeps its latest 64 */
void performance_set_tempo(IDirectMusicPerformance8 *iface, MUSIC_TIME music_time, double tempo)
{
    struct performance *This = impl_from_IDirectMusicPerformance8(iface);
    REFERENCE_TIME time;

    if (!This->master_clock || tempo <= 0) return;

    EnterCriticalSection(&This->safe);
    IDirectMusicPerformance8_MusicToReferenceTime(iface, music_time, &time);
    while (This->tempo_change_count > 1 && This->tempo_changes[This->tempo_change_count - 1].music_time >= music_time)
        This->tempo_change_count--;
    if (This->tempo_change_count == 1 && This->tempo_changes[0].music_time >= music_time)
        This->tempo_change_count = 0;
    if (This->tempo_change_count == ARRAY_SIZE(This->tempo_changes))
    {
        memmove(This->tempo_changes, This->tempo_changes + 1, (ARRAY_SIZE(This->tempo_changes) - 1) * sizeof(*This->tempo_changes));
        This->tempo_change_count--;
    }
    This->tempo_changes[This->tempo_change_count].music_time = music_time;
    This->tempo_changes[This->tempo_change_count].time = time;
    This->tempo_changes[This->tempo_change_count].base = tempo;
    This->tempo_changes[This->tempo_change_count].tempo = tempo * This->fMasterTempo;
    This->tempo_change_count++;
    TRACE("tempo %f from music time %ld (%I64d), %u changes\n", tempo, music_time, time, This->tempo_change_count);
    performance_retime_messages(This, music_time);
    LeaveCriticalSection(&This->safe);
}

/* WINESKIN: the master tempo scales the music's tempo from now on: the map gets a change at the current time, and
 * the changes after it, which control or primary segments have queued, keep their music times and move in time, as
 * the waiting messages do (performance_retime_messages()) */
static HRESULT performance_set_master_tempo(struct performance *This, float scale)
{
    struct tempo_change *changes = This->tempo_changes, now;
    MUSIC_TIME music_time;
    REFERENCE_TIME time;
    UINT i;

    if (!(scale >= DMUS_MASTERTEMPO_MIN && scale <= DMUS_MASTERTEMPO_MAX)) return E_INVALIDARG;

    EnterCriticalSection(&This->safe);
    This->fMasterTempo = scale;
    if (!This->master_clock || FAILED(IDirectMusicPerformance8_GetTime(&This->IDirectMusicPerformance8_iface, &time, &music_time)))
    {
        /* no clock yet: Init() starts the map with it */
        for (i = 0; i < This->tempo_change_count; i++) changes[i].tempo = changes[i].base * scale;
    }
    else
    {
        for (i = This->tempo_change_count; i > 1 && changes[i - 1].music_time > music_time; i--) ;
        now.music_time = music_time;
        now.time = time;
        now.base = changes[i - 1].base;
        now.tempo = now.base * scale;
        if (changes[i - 1].music_time == music_time) i--;
        else if (This->tempo_change_count == ARRAY_SIZE(This->tempo_changes))
        {
            memmove(changes, changes + 1, (ARRAY_SIZE(This->tempo_changes) - 1) * sizeof(*changes));
            This->tempo_change_count--;
            i--;
        }
        if (changes[i].music_time != music_time || i == This->tempo_change_count)
        {
            memmove(changes + i + 1, changes + i, (This->tempo_change_count - i) * sizeof(*changes));
            This->tempo_change_count++;
        }
        changes[i] = now;
        for (i++; i < This->tempo_change_count; i++)
        {
            changes[i].time = changes[i - 1].time + (600000000.0 * (changes[i].music_time - changes[i - 1].music_time))
                    / (changes[i - 1].tempo * DMUS_PPQ);
            changes[i].tempo = changes[i].base * scale;
        }
        performance_retime_messages(This, music_time);
    }
    TRACE("master tempo %f, %u changes\n", scale, This->tempo_change_count);
    LeaveCriticalSection(&This->safe);
    return S_OK;
}

/* WINESKIN: whether the segment's tempo is the performance's (the control segment, or the primary) */
BOOL performance_is_tempo_segment(IDirectMusicPerformance8 *iface, IDirectMusicSegment *segment)
{
    struct performance *This = impl_from_IDirectMusicPerformance8(iface);
    return segment && (segment == This->control_segment || segment == This->primary_segment);
}

static HRESULT WINAPI performance_IsPlaying(IDirectMusicPerformance8 *iface,
        IDirectMusicSegment *pSegment, IDirectMusicSegmentState *pSegState)
{
        struct performance *This = impl_from_IDirectMusicPerformance8(iface);

	FIXME("(%p, %p, %p): stub\n", This, pSegment, pSegState);
	return S_FALSE;
}

static HRESULT WINAPI performance_GetTime(IDirectMusicPerformance8 *iface, REFERENCE_TIME *time, MUSIC_TIME *music_time)
{
    struct performance *This = impl_from_IDirectMusicPerformance8(iface);
    REFERENCE_TIME now;
    HRESULT hr;

    TRACE("(%p, %p, %p)\n", iface, time, music_time);

    if (!This->master_clock) return DMUS_E_NO_MASTER_CLOCK;
    if (FAILED(hr = IReferenceClock_GetTime(This->master_clock, &now))) return hr;

    if (time) *time = now;
    if (music_time) hr = IDirectMusicPerformance8_ReferenceToMusicTime(iface, now, music_time);

    return hr;
}

static HRESULT WINAPI performance_AllocPMsg(IDirectMusicPerformance8 *iface, ULONG size, DMUS_PMSG **msg)
{
    struct performance *This = impl_from_IDirectMusicPerformance8(iface);
    struct message *message;

    TRACE("(%p, %ld, %p)\n", This, size, msg);

    if (!msg) return E_POINTER;
    if (size < sizeof(DMUS_PMSG)) return E_INVALIDARG;

    if (!(message = calloc(1, size - sizeof(DMUS_PMSG) + sizeof(struct message)))) return E_OUTOFMEMORY;
    message->msg.dwSize = size;
    list_init(&message->entry);
    *msg = &message->msg;

    return S_OK;
}

static HRESULT WINAPI performance_FreePMsg(IDirectMusicPerformance8 *iface, DMUS_PMSG *msg)
{
    struct performance *This = impl_from_IDirectMusicPerformance8(iface);
    struct message *message;
    HRESULT hr;

    TRACE("(%p, %p)\n", This, msg);

    if (!(message = message_from_DMUS_PMSG(msg))) return E_POINTER;

    EnterCriticalSection(&This->safe);
    hr = !list_empty(&message->entry) ? DMUS_E_CANNOT_FREE : S_OK;
    LeaveCriticalSection(&This->safe);

    if (SUCCEEDED(hr))
    {
        if (msg->pTool) IDirectMusicTool_Release(msg->pTool);
        if (msg->pGraph) IDirectMusicGraph_Release(msg->pGraph);
        if (msg->punkUser) IUnknown_Release(msg->punkUser);
        free(message);
    }

    return hr;
}

static HRESULT WINAPI performance_GetGraph(IDirectMusicPerformance8 *iface, IDirectMusicGraph **graph)
{
    struct performance *This = impl_from_IDirectMusicPerformance8(iface);

    TRACE("(%p, %p)\n", This, graph);

    if (!graph)
        return E_POINTER;

    *graph = This->pToolGraph;
    if (This->pToolGraph) {
        IDirectMusicGraph_AddRef(*graph);
    }

    return *graph ? S_OK : DMUS_E_NOT_FOUND;
}

static HRESULT WINAPI performance_SetGraph(IDirectMusicPerformance8 *iface, IDirectMusicGraph *pGraph)
{
  struct performance *This = impl_from_IDirectMusicPerformance8(iface);

  FIXME("(%p, %p): to check\n", This, pGraph);
  
  if (NULL != This->pToolGraph) {
    /* Todo clean buffers and tools before */
    IDirectMusicGraph_Release(This->pToolGraph);
  }
  This->pToolGraph = pGraph;
  if (NULL != This->pToolGraph) {
    IDirectMusicGraph_AddRef(This->pToolGraph);
  }
  return S_OK;
}

static HRESULT WINAPI performance_SetNotificationHandle(IDirectMusicPerformance8 *iface,
        HANDLE notification_event, REFERENCE_TIME minimum_time)
{
    struct performance *This = impl_from_IDirectMusicPerformance8(iface);

    TRACE("(%p, %p, %I64d)\n", This, notification_event, minimum_time);

    This->notification_event = notification_event;
    if (minimum_time)
        This->notification_timeout = minimum_time;
    else if (!This->notification_timeout)
        This->notification_timeout = 20000000; /* 2 seconds */

    return S_OK;
}

static HRESULT WINAPI performance_GetNotificationPMsg(IDirectMusicPerformance8 *iface,
        DMUS_NOTIFICATION_PMSG **ret_msg)
{
    struct performance *This = impl_from_IDirectMusicPerformance8(iface);
    struct list *entry;

    TRACE("(%p, %p)\n", This, ret_msg);

    if (!ret_msg) return E_POINTER;

    EnterCriticalSection(&This->safe);
    if ((entry = list_head(&This->notifications)))
    {
        struct message *message = LIST_ENTRY(entry, struct message, entry);
        list_remove(&message->entry);
        list_init(&message->entry);
        *ret_msg = (DMUS_NOTIFICATION_PMSG *)&message->msg;
    }
    LeaveCriticalSection(&This->safe);

    return entry ? S_OK : S_FALSE;
}

static HRESULT WINAPI performance_AddNotificationType(IDirectMusicPerformance8 *iface, REFGUID type)
{
    struct performance *This = impl_from_IDirectMusicPerformance8(iface);
    HRESULT hr = S_OK;

    FIXME("(%p, %s): stub\n", This, debugstr_dmguid(type));

    if (IsEqualGUID(type, &GUID_NOTIFICATION_PERFORMANCE))
    {
        hr = This->notification_performance ? S_FALSE : S_OK;
        This->notification_performance = TRUE;
    }
    if (IsEqualGUID(type, &GUID_NOTIFICATION_SEGMENT))
    {
        hr = This->notification_segment ? S_FALSE : S_OK;
        This->notification_segment = TRUE;
    }

    return hr;
}

static HRESULT WINAPI performance_RemoveNotificationType(IDirectMusicPerformance8 *iface, REFGUID type)
{
    struct performance *This = impl_from_IDirectMusicPerformance8(iface);
    HRESULT hr = S_FALSE;

    FIXME("(%p, %s): stub\n", This, debugstr_dmguid(type));

    if (IsEqualGUID(type, &GUID_NOTIFICATION_PERFORMANCE))
    {
        hr = This->notification_performance ? S_OK : S_FALSE;
        This->notification_performance = FALSE;
    }
    if (IsEqualGUID(type, &GUID_NOTIFICATION_SEGMENT))
    {
        hr = This->notification_segment ? S_OK : S_FALSE;
        This->notification_segment = FALSE;
    }

    return hr;
}

static void performance_update_latency_time(struct performance *This, IDirectMusicPort *port,
        REFERENCE_TIME *ret_time)
{
    IDirectMusicPerformance8 *iface = &This->IDirectMusicPerformance8_iface;
    REFERENCE_TIME latency_time, current_time;
    IReferenceClock *latency_clock;
    HRESULT hr;

    if (!ret_time) ret_time = &latency_time;
    if (SUCCEEDED(hr = IDirectMusicPort_GetLatencyClock(port, &latency_clock)))
    {
        hr = IReferenceClock_GetTime(latency_clock, ret_time);
        if (SUCCEEDED(hr)) hr = IDirectMusicPerformance8_GetTime(iface, &current_time, NULL);
        if (SUCCEEDED(hr) && This->latency_offset < (*ret_time - current_time))
        {
            TRACE("Updating performance %p latency %I64d -> %I64d\n", This,
                    This->latency_offset, *ret_time - current_time);
            This->latency_offset = *ret_time - current_time;
        }
        IReferenceClock_Release(latency_clock);
    }

    if (FAILED(hr)) ERR("Failed to update performance %p latency, hr %#lx\n", This, hr);
}

static void set_port_volume(IDirectMusicPort *port, LONG volume)
{
    KSPROPERTY volume_prop;
    IKsControl *control;
    DWORD volume_size;

    if (FAILED(IDirectMusicPort_QueryInterface(port, &IID_IKsControl, (void **)&control)))
        return;

    volume_prop.Set = GUID_DMUS_PROP_Volume;
    volume_prop.Id = 0;
    volume_prop.Flags = KSPROPERTY_TYPE_SET;

    IKsControl_KsProperty(control, &volume_prop, sizeof(volume_prop), &volume, sizeof(volume),
            &volume_size);

    IKsControl_Release(control);
}

static HRESULT perf_create_port(struct performance *perf, DMUS_PORTPARAMS *params, IDirectMusicPort **ret_port)
{
    IDirectMusicPort *port;
    GUID guid;
    HRESULT hr;

    if (FAILED(hr = IDirectMusic_GetDefaultPort(perf->dmusic, &guid)))
        return hr;

    if (FAILED(hr = IDirectMusic_CreatePort(perf->dmusic, &guid, params, &port, NULL)))
        return hr;

    if (FAILED(hr = IDirectMusicPort_SetDirectSound(port, perf->dsound, NULL))
            || FAILED(hr = IDirectMusicPort_Activate(port, TRUE)))
    {
        IDirectMusicPort_Release(port);
        return hr;
    }

    performance_update_latency_time(perf, port, NULL);
    set_port_volume(port, perf->lMasterVolume);

    *ret_port = port;
    return S_OK;
}

static HRESULT perf_dmport_create(struct performance *perf, DMUS_PORTPARAMS *params)
{
    IDirectMusicPort *port;
    unsigned int i;
    HRESULT hr;

    if (FAILED(hr = perf_create_port(perf, params, &port)))
        return hr;

    wine_rb_destroy(&perf->channel_blocks, channel_block_free, NULL);

    for (i = 0; i < params->dwChannelGroups; i++)
    {
        if (FAILED(hr = channel_block_init(perf, i, port, i + 1)))
            ERR("Failed to init channel block, hr %#lx\n", hr);
    }

    IDirectMusicPort_Release(port);
    return S_OK;
}

/* WINESKIN: sets a property of a port (dmusic_buses.h) */
static HRESULT port_set_property(IDirectMusicPort *port, const GUID *set, ULONG id, void *data, ULONG size)
{
    KSPROPERTY prop;
    IKsControl *control;
    ULONG ret_size;
    HRESULT hr;

    if (FAILED(hr = IDirectMusicPort_QueryInterface(port, &IID_IKsControl, (void **)&control))) return hr;
    prop.Set = *set;
    prop.Id = id;
    prop.Flags = KSPROPERTY_TYPE_SET;
    hr = IKsControl_KsProperty(control, &prop, sizeof(prop), data, size, &ret_size);
    IKsControl_Release(control);
    return hr;
}

/* WINESKIN: has the port's synthesizer render the PChannels of a path to buses: those of the buffers of their ranges
 * (PATH_BUSES_RANGES, see struct path_channels), DSBUSID_NULL (PATH_BUSES_NULL) or none (PATH_BUSES_NONE) */
enum path_buses
{
    PATH_BUSES_RANGES,
    PATH_BUSES_NULL,
    PATH_BUSES_NONE,
};

static void performance_assign_path_buses(struct performance *This, struct path_channels *path, enum path_buses buses)
{
    struct wine_dmus_channel_buses data = {0};
    struct channel_block *block;
    struct wine_rb_entry *entry;
    DWORD block_num, i, pchannel;
    HRESULT hr;
    UINT j;

    for (block_num = path->base / 16; block_num < (path->base + path->count) / 16; block_num++)
    {
        if (!(entry = wine_rb_get(&This->channel_blocks, &block_num))) continue;
        block = WINE_RB_ENTRY_VALUE(entry, struct channel_block, entry);

        for (i = 0; i < ARRAY_SIZE(block->channels); i++)
        {
            struct channel *channel = &block->channels[i];

            if (!channel->port) continue;
            data.group = channel->midi_group;
            data.channel = channel->midi_channel;
            data.count = 0;
            if (buses == PATH_BUSES_NULL)
            {
                data.count = 1;
                data.buses[0] = DSBUSID_NULL;
            }
            else if (buses == PATH_BUSES_RANGES)
            {
                pchannel = block_num * 16 + i - path->base;
                for (j = 0; j < path->range_count; j++)
                {
                    const struct path_range *range = &path->ranges[j];

                    if (pchannel < range->base || pchannel - range->base >= range->count) continue;
                    data.count = range->bus_count;
                    memcpy(data.buses, range->buses, range->bus_count * sizeof(*range->buses));
                    break;
                }
            }
            if (FAILED(hr = port_set_property(channel->port, &GUID_WINE_DMUS_PROP_ChannelBuses, 0, &data, sizeof(data))))
                WARN("Failed to assign PChannel %lu to buses, hr %#lx\n", block_num * 16 + i, hr);
        }
    }
}

/* WINESKIN: has the sink of the paths' port feed a buffer, or stop; a mix-in buffer, which the sink has nothing for,
 * plays or stops */
static void performance_attach_path_buffer(struct performance *This, struct path_buffer *buffer, BOOL attach)
{
    HRESULT hr;

    if (buffer->attached == attach || !This->path_port) return;
    if (buffer->mixin)
    {
        if (attach) hr = IDirectSoundBuffer_Play(buffer->desc.buffer, 0, 0, DSBPLAY_LOOPING);
        else hr = IDirectSoundBuffer_Stop(buffer->desc.buffer);
        if (FAILED(hr)) WARN("Failed to %s mix-in buffer %p, hr %#lx\n", attach ? "play" : "stop", buffer->desc.buffer, hr);
        else buffer->attached = attach;
        return;
    }
    if (FAILED(hr = port_set_property(This->path_port, &GUID_WINE_DMUS_PROP_BusBuffer, attach ? 0 : 1,
            &buffer->desc, sizeof(buffer->desc))))
        WARN("Failed to %s buffer %p, hr %#lx\n", attach ? "attach" : "detach", buffer->desc.buffer, hr);
    else buffer->attached = attach;
}

/* WINESKIN: a dynamic bus no buffer has */
static DWORD performance_alloc_dynamic_bus(struct performance *This)
{
    UINT i;

    for (i = 0; i < 32 * ARRAY_SIZE(This->dynamic_buses); i++)
    {
        if (This->dynamic_buses[i / 32] & (1u << (i % 32))) continue;
        This->dynamic_buses[i / 32] |= 1u << (i % 32);
        return DSBUSID_DYNAMIC_0 + i;
    }
    return DSBUSID_NULL;
}

/* WINESKIN: the dynamic buses of a buffer are free */
static void performance_free_dynamic_buses(struct performance *This, struct path_buffer *buffer)
{
    UINT i;

    for (i = 0; buffer->owned && i < buffer->desc.bus_count; i++)
    {
        DWORD bus = buffer->desc.buses[i] - DSBUSID_DYNAMIC_0;
        if (bus < 32 * ARRAY_SIZE(This->dynamic_buses)) This->dynamic_buses[bus / 32] &= ~(1u << (bus % 32));
    }
    buffer->owned = FALSE;
}

/* WINESKIN: the standard buffers, by name: stereo, reverb (the synthesizer's reverb, in stereo), mono, 3D and the
 * environmental reverb, a stereo mix-in buffer with an I3DL2 reverb for the sends of other buffers. A shared
 * stereo or reverb one takes the buses its functions name, as the standard audio path of music has them. */
BOOL path_buffer_desc_standard(const GUID *guid, BOOL shared, struct path_buffer_desc *desc)
{
    static struct path_effect_desc env_reverb;

    memset(desc, 0, sizeof(*desc));
    desc->guid = *guid;
    desc->shared = shared;
    desc->flags = DSBCAPS_CTRLFX | DSBCAPS_CTRLVOLUME | DSBCAPS_GLOBALFOCUS;

    if (IsEqualGUID(guid, &GUID_Buffer_Stereo))
    {
        desc->flags |= DSBCAPS_CTRLPAN | DSBCAPS_CTRLFREQUENCY;
        desc->channels = 2;
        desc->bus_count = 2;
        desc->functions[0] = DSBUSID_LEFT;
        desc->functions[1] = DSBUSID_RIGHT;
        desc->named_buses = shared;
    }
    else if (IsEqualGUID(guid, &GUID_Buffer_Reverb))
    {
        desc->channels = 2;
        desc->bus_count = 1;
        desc->functions[0] = DSBUSID_REVERB_SEND;
        desc->named_buses = shared;
    }
    else if (IsEqualGUID(guid, &GUID_Buffer_Mono))
    {
        desc->flags |= DSBCAPS_CTRLPAN | DSBCAPS_CTRLFREQUENCY;
        desc->channels = 1;
        desc->bus_count = 1;
        desc->functions[0] = DSBUSID_DYNAMIC_0;
    }
    else if (IsEqualGUID(guid, &GUID_Buffer_3D_Dry))
    {
        desc->flags |= DSBCAPS_CTRL3D | DSBCAPS_CTRLFREQUENCY | DSBCAPS_MUTE3DATMAXDISTANCE;
        desc->channels = 1;
        desc->bus_count = 1;
        desc->functions[0] = DSBUSID_DYNAMIC_0;
    }
    else if (IsEqualGUID(guid, &GUID_Buffer_EnvReverb))
    {
        env_reverb.header.guidDSFXClass = GUID_DSFX_STANDARD_I3DL2REVERB;
        desc->mixin = TRUE;
        desc->channels = 2;
        desc->effect_count = 1;
        desc->effects = &env_reverb;
    }
    else return FALSE;

    return TRUE;
}

/* WINESKIN: gives a buffer its effects, in their order: the objects of their classes, each of which loads its data
 * (IPersistStream) if it has any. An effect whose header names a send buffer is a send (GUID_DSFX_SEND) to the mix-in
 * buffer of that name among the path's buffers; without that buffer it is left out. A buffer whose effects can't
 * be made plays without them. */
static void path_buffer_set_effects(IDirectSoundBuffer *buffer, const struct path_buffer_desc *desc,
        struct path_buffer **path_buffers, UINT path_buffer_count)
{
    static const LARGE_INTEGER zero;
    IDirectSoundBuffer8 *buffer8;
    IPersistStream *persist;
    DSEFFECTDESC *effects;
    DWORD *results;
    UINT *indexes;
    IStream *stream;
    UINT i, j, count = 0;
    HRESULT hr;

    if (!desc->effect_count) return;
    effects = calloc(desc->effect_count, sizeof(*effects));
    results = calloc(desc->effect_count, sizeof(*results));
    indexes = calloc(desc->effect_count, sizeof(*indexes));
    if (!effects || !results || !indexes) goto done;

    for (i = 0; i < desc->effect_count; i++)
    {
        const DSOUND_IO_DXDMO_HEADER *header = &desc->effects[i].header;

        effects[count].dwSize = sizeof(*effects);
        if (!IsEqualGUID(&header->guidSendBuffer, &GUID_NULL))
        {
            for (j = 0; j < path_buffer_count; j++)
                if (path_buffers[j]->mixin && IsEqualGUID(&path_buffers[j]->guid, &header->guidSendBuffer)) break;
            if (j == path_buffer_count)
            {
                WARN("No mix-in buffer %s for a send of buffer %p\n", debugstr_dmguid(&header->guidSendBuffer), buffer);
                continue;
            }
            effects[count].guidDSFXClass = GUID_DSFX_SEND;
            effects[count].dwReserved1 = (DWORD_PTR)path_buffers[j]->desc.buffer;
        }
        else
        {
            effects[count].dwFlags = header->dwEffectFlags & (DSFX_LOCHARDWARE | DSFX_LOCSOFTWARE);
            effects[count].guidDSFXClass = header->guidDSFXClass;
        }
        indexes[count++] = i;
    }
    if (!count) goto done;

    if (FAILED(hr = IDirectSoundBuffer_QueryInterface(buffer, &IID_IDirectSoundBuffer8, (void **)&buffer8)))
    {
        WARN("Buffer %p has no effects, hr %#lx\n", buffer, hr);
        goto done;
    }
    if (FAILED(hr = IDirectSoundBuffer8_SetFX(buffer8, count, effects, results)))
        WARN("Failed to set the %u effects of buffer %p, hr %#lx\n", count, buffer, hr);
    else for (i = 0; i < count; i++)
    {
        const struct path_effect_desc *effect = &desc->effects[indexes[i]];

        if (!effect->data_size) continue;
        if (FAILED(hr = IDirectSoundBuffer8_GetObjectInPath(buffer8, &GUID_All_Objects, i, &IID_IPersistStream,
                (void **)&persist)))
        {
            WARN("Effect %s can't load its data, hr %#lx\n", debugstr_dmguid(&effect->header.guidDSFXClass), hr);
            continue;
        }
        if (SUCCEEDED(hr = CreateStreamOnHGlobal(NULL, TRUE, &stream)))
        {
            if (SUCCEEDED(hr = IStream_Write(stream, effect->data, effect->data_size, NULL))
                    && SUCCEEDED(hr = IStream_Seek(stream, zero, STREAM_SEEK_SET, NULL)))
                hr = IPersistStream_Load(persist, stream);
            IStream_Release(stream);
        }
        if (FAILED(hr))
            WARN("Effect %s failed to load its data, hr %#lx\n", debugstr_dmguid(&effect->header.guidDSFXClass), hr);
        IPersistStream_Release(persist);
    }
    IDirectSoundBuffer8_Release(buffer8);

done:
    free(effects);
    free(results);
    free(indexes);
}

/* WINESKIN: the speakers of the channels of a buffer of more than two channels (WAVEFORMATEXTENSIBLE.dwChannelMask):
 * those its buses carry, when each channel has a bus of a speaker location of its own, in the order of the locations;
 * otherwise none are named */
static DWORD path_buffer_channel_mask(const struct path_buffer_desc *desc)
{
    DWORD mask = 0;
    UINT i;

    if (desc->bus_count != desc->channels) return 0;
    for (i = 0; i < desc->bus_count; i++)
    {
        if (!DSBUSID_IS_SPKR_LOC(desc->functions[i]) || (i && desc->functions[i] <= desc->functions[i - 1])) return 0;
        mask |= 1u << desc->functions[i];
    }
    return mask;
}

/* WINESKIN: gives a path a buffer (see struct path_buffer_desc): the performance's shared one of that name, made with
 * the first path that has one, or one of its own. Shared buffers are fed from when they are made, a path's own while it
 * is active. Its format is the synthesizer's with the channels asked for, 16-bit (WAVEFORMATEXTENSIBLE for more than
 * two channels), and it holds 2 seconds as the sink's own does. A buffer that is made here has no effects yet (created
 * says so): its sends need the path's other buffers, see performance_start_path_buffer(). */
static HRESULT performance_get_path_buffer(struct performance *This, const struct path_buffer_desc *buffer_desc,
        struct path_buffer **ret_buffer, BOOL *created)
{
    DSBUFFERDESC desc = {.dwSize = sizeof(desc)};
    IDirectSound3DBuffer *buffer_3d;
    struct path_buffer *buffer;
    WAVEFORMATEXTENSIBLE extensible = {{0}};
    WAVEFORMATEX *format = &extensible.Format;
    DWORD size = sizeof(*format);
    HRESULT hr;
    UINT i;

    if (buffer_desc->shared)
    {
        LIST_FOR_EACH_ENTRY(buffer, &This->shared_buffers, struct path_buffer, entry)
        {
            if (!IsEqualGUID(&buffer->guid, &buffer_desc->guid)) continue;
            InterlockedIncrement(&buffer->ref);
            *ret_buffer = buffer;
            *created = FALSE;
            return S_OK;
        }
    }

    if (FAILED(hr = IDirectMusicPort_GetFormat(This->path_port, format, &size, NULL))) return hr;
    if (!(buffer = calloc(1, sizeof(*buffer)))) return E_OUTOFMEMORY;
    list_init(&buffer->entry);
    buffer->ref = 1;
    buffer->guid = buffer_desc->guid;
    buffer->mixin = buffer_desc->mixin;

    format->wFormatTag = WAVE_FORMAT_PCM;
    format->nChannels = buffer_desc->channels;
    format->wBitsPerSample = 16;
    format->nBlockAlign = format->nChannels * format->wBitsPerSample / 8;
    format->nAvgBytesPerSec = format->nSamplesPerSec * format->nBlockAlign;
    format->cbSize = 0;
    if (format->nChannels > 2)
    {
        format->wFormatTag = WAVE_FORMAT_EXTENSIBLE;
        format->cbSize = sizeof(extensible) - sizeof(*format);
        extensible.Samples.wValidBitsPerSample = format->wBitsPerSample;
        extensible.dwChannelMask = path_buffer_channel_mask(buffer_desc);
        extensible.SubFormat = KSDATAFORMAT_SUBTYPE_PCM;
    }
    desc.dwFlags = buffer_desc->flags;
    desc.dwBufferBytes = 2 * format->nAvgBytesPerSec;
    desc.lpwfxFormat = format;
    if (buffer_desc->mixin)
    {
        desc.dwFlags |= DSBCAPS_MIXIN;
        desc.dwBufferBytes = 0;
    }
    if (buffer_desc->params_3d && (desc.dwFlags & DSBCAPS_CTRL3D))
        desc.guid3DAlgorithm = buffer_desc->params_3d->guid3DAlgorithm;

    buffer->desc.bus_count = buffer_desc->bus_count;
    memcpy(buffer->desc.functions, buffer_desc->functions, sizeof(buffer->desc.functions));
    if (buffer_desc->named_buses)
        memcpy(buffer->desc.buses, buffer_desc->functions, sizeof(buffer->desc.buses));
    else
    {
        buffer->owned = TRUE;
        for (i = 0; i < buffer->desc.bus_count; i++)
        {
            if ((buffer->desc.buses[i] = performance_alloc_dynamic_bus(This)) != DSBUSID_NULL) continue;
            WARN("No dynamic bus left\n");
            hr = DSERR_OUTOFMEMORY;
        }
    }

    if (SUCCEEDED(hr) && FAILED(hr = IDirectSound_CreateSoundBuffer(This->dsound, &desc, &buffer->desc.buffer, NULL)))
        WARN("Failed to create a buffer, hr %#lx\n", hr);
    if (FAILED(hr))
    {
        performance_free_dynamic_buses(This, buffer);
        path_buffer_release(buffer);
        return hr;
    }

    if (buffer_desc->volume && (desc.dwFlags & DSBCAPS_CTRLVOLUME)
            && FAILED(hr = IDirectSoundBuffer_SetVolume(buffer->desc.buffer, buffer_desc->volume)))
        WARN("Failed to set the volume %ld, hr %#lx\n", buffer_desc->volume, hr);
    if (buffer_desc->pan && (desc.dwFlags & DSBCAPS_CTRLPAN)
            && FAILED(hr = IDirectSoundBuffer_SetPan(buffer->desc.buffer, buffer_desc->pan)))
        WARN("Failed to set the pan %ld, hr %#lx\n", buffer_desc->pan, hr);
    if (buffer_desc->params_3d && (desc.dwFlags & DSBCAPS_CTRL3D))
    {
        DS3DBUFFER params = buffer_desc->params_3d->ds3d;

        params.dwSize = sizeof(params);
        if (FAILED(hr = IDirectSoundBuffer_QueryInterface(buffer->desc.buffer, &IID_IDirectSound3DBuffer,
                (void **)&buffer_3d)))
            WARN("No 3D interface, hr %#lx\n", hr);
        else
        {
            if (FAILED(hr = IDirectSound3DBuffer_SetAllParameters(buffer_3d, &params, DS3D_IMMEDIATE)))
                WARN("Failed to set the 3D parameters, hr %#lx\n", hr);
            IDirectSound3DBuffer_Release(buffer_3d);
        }
    }
    TRACE("path buffer %p name %s buffer %p\n", buffer, debugstr_dmguid(&buffer->guid), buffer->desc.buffer);
    *ret_buffer = buffer;
    *created = TRUE;
    return S_OK;
}

/* WINESKIN: a buffer that performance_get_path_buffer() made gets its effects, now that the path's buffers are all
 * there; a shared one is the performance's from here on and is fed, or plays */
static void performance_start_path_buffer(struct performance *This, struct path_buffer *buffer,
        const struct path_buffer_desc *buffer_desc, struct path_buffer **path_buffers, UINT path_buffer_count)
{
    path_buffer_set_effects(buffer->desc.buffer, buffer_desc, path_buffers, path_buffer_count);

    if (buffer_desc->shared)
    {
        InterlockedIncrement(&buffer->ref);
        list_add_tail(&This->shared_buffers, &buffer->entry);
        performance_attach_path_buffer(This, buffer, TRUE);
    }
}

/* WINESKIN: a path gives a buffer back: one no other path has goes, its dynamic buses free */
static void performance_release_path_buffer(struct performance *This, struct path_buffer *buffer)
{
    BOOL shared = !list_empty(&buffer->entry);

    if (buffer->ref == 1 + shared)
    {
        performance_attach_path_buffer(This, buffer, FALSE);
        performance_free_dynamic_buses(This, buffer);
        if (shared)
        {
            list_remove(&buffer->entry);
            list_init(&buffer->entry);
            path_buffer_release(buffer);
        }
    }
    path_buffer_release(buffer);
}

/* WINESKIN: see struct path_buffer; a buffer the performance has given back */
void path_buffer_release(struct path_buffer *buffer)
{
    if (InterlockedDecrement(&buffer->ref) > 0) return;
    list_remove(&buffer->entry);
    if (buffer->desc.buffer) IDirectSoundBuffer_Release(buffer->desc.buffer);
    free(buffer);
}

/* WINESKIN: see struct path_channels */
void path_channels_free(struct path_channels *path)
{
    UINT i;

    for (i = 0; i < path->range_count; i++) free(path->ranges[i].buffers);
    free(path->ranges);
    free(path->buffers);
    path->ranges = NULL;
    path->buffers = NULL;
    path->range_count = path->buffer_count = 0;
}

/* WINESKIN: see struct path_channels */
void performance_activate_path(IDirectMusicPerformance8 *iface, struct path_channels *path, BOOL active)
{
    struct performance *This = impl_from_IDirectMusicPerformance8(iface);
    UINT i;

    EnterCriticalSection(&This->safe);
    if (!list_empty(&path->entry))
    {
        for (i = 0; i < path->buffer_count; i++)
            if (list_empty(&path->buffers[i]->entry)) performance_attach_path_buffer(This, path->buffers[i], active);
        performance_assign_path_buses(This, path, active ? PATH_BUSES_RANGES : PATH_BUSES_NULL);
    }
    path->active = active;
    LeaveCriticalSection(&This->safe);
}

/* WINESKIN: gives an audio path count PChannels of its own, in the first PChannel blocks of the performance's that are free:
 * block n is channel group n + 1 of the one port the paths share (native's standard audio paths share its synthesizer
 * too), so an instrument downloaded for one path is there for every one. The port is made with the first path, as params
 * say, and gets more channel groups for the later ones. */
static HRESULT performance_add_path(struct performance *This, struct path_channels *path, DWORD count,
        DMUS_PORTPARAMS *params)
{
    DWORD groups = max(1, (count + 15) / 16), first = 0, block, port_groups = 0;
    struct channel_block *channel_block;
    struct wine_rb_entry *entry;
    HRESULT hr = S_OK;

    EnterCriticalSection(&This->safe);

    for (block = 0; block < first + groups; block++)
    {
        if (!wine_rb_get(&This->channel_blocks, &block)) continue;
        first = max(block + 1, groups); /* see struct path_channels */
        block = first - 1;
    }

    if (!This->path_port)
    {
        params->dwChannelGroups = first + groups;
        hr = perf_create_port(This, params, &This->path_port);
    }
    else if (FAILED(hr = IDirectMusicPort_GetNumChannelGroups(This->path_port, &port_groups)) || port_groups < first + groups)
        hr = IDirectMusicPort_SetNumChannelGroups(This->path_port, first + groups);

    for (block = first; SUCCEEDED(hr) && block < first + groups; block++)
    {
        if (FAILED(hr = channel_block_init(This, block, This->path_port, block + 1))) break;
        entry = wine_rb_get(&This->channel_blocks, &block);
        channel_block = WINE_RB_ENTRY_VALUE(entry, struct channel_block, entry);
        channel_block->path = path;
    }

    if (SUCCEEDED(hr))
    {
        path->base = first * 16;
        path->count = groups * 16;
        path->factor = path->start_factor = 1.0;
        list_add_tail(&This->audio_paths, &path->entry);
        TRACE("path %p has PChannels %lu-%lu\n", path, path->base, path->base + path->count - 1);
    }
    else while (block-- > first)
    {
        if (!(entry = wine_rb_get(&This->channel_blocks, &block))) continue;
        wine_rb_remove(&This->channel_blocks, entry);
        channel_block_free(entry, NULL);
    }

    LeaveCriticalSection(&This->safe);

    if (FAILED(hr)) WARN("Failed to add an audio path of %lu PChannels, hr %#lx\n", count, hr);
    return hr;
}

/* WINESKIN: the PChannels of a path that goes are free for the next one, which finds them silent and as a port starts with
 * them */
void performance_remove_path(IDirectMusicPerformance8 *iface, struct path_channels *path)
{
    static const BYTE reset[][2] =
    {
        {MIDI_CC_ALL_SOUND_OFF, 0}, {MIDI_CC_RESET_ALL, 0}, {MIDI_CC_BANK_MSB, 0}, {MIDI_CC_BANK_LSB, 0},
        {MIDI_CC_VOLUME, MIDI_DEFAULT_VOLUME}, {0x0a /* pan */, 64}, {0x5b /* reverb */, 0}, {0x5d /* chorus */, 0},
        {0x65, 0}, {0x64, 0}, {0x06, 2}, {0x26, 0}, {0x65, 127}, {0x64, 127}, /* pitch bend range */
    };
    struct performance *This = impl_from_IDirectMusicPerformance8(iface);
    DMUS_BUFFERDESC desc = {.dwSize = sizeof(desc), .cbBuffer = (ARRAY_SIZE(reset) + 1) * DMUS_EVENT_SIZE(sizeof(DWORD))};
    struct channel_block *block;
    struct wine_rb_entry *entry;
    IDirectMusicBuffer *buffer;
    DWORD block_num, i, j;
    REFERENCE_TIME time;
    MUSIC_TIME music_time;

    EnterCriticalSection(&This->safe);

    if (!list_empty(&path->entry))
    {
        if (SUCCEEDED(performance_get_start_time(iface, &music_time)))
            performance_reset_controllers(This, path, music_time);

        /* WINESKIN: the PChannels render to no buses, and the path's buffers go */
        performance_assign_path_buses(This, path, PATH_BUSES_NONE);
        while (path->buffer_count) performance_release_path_buffer(This, path->buffers[--path->buffer_count]);

        for (block_num = path->base / 16; block_num < (path->base + path->count) / 16; block_num++)
        {
            if (!(entry = wine_rb_get(&This->channel_blocks, &block_num))) continue;
            block = WINE_RB_ENTRY_VALUE(entry, struct channel_block, entry);

            for (i = 0; block->used && i < ARRAY_SIZE(block->channels); i++)
            {
                struct channel *channel = &block->channels[i];

                if (FAILED(performance_get_queue_time(This, &time))
                        || FAILED(IDirectMusic_CreateMusicBuffer(This->dmusic, &desc, &buffer, NULL)))
                    break;
                for (j = 0; j < ARRAY_SIZE(reset); j++)
                    IDirectMusicBuffer_PackStructured(buffer, time, channel->midi_group,
                            MIDI_CONTROL_CHANGE | channel->midi_channel | (reset[j][0] << 8) | (reset[j][1] << 16));
                IDirectMusicBuffer_PackStructured(buffer, time, channel->midi_group,
                        MIDI_PROGRAM_CHANGE | channel->midi_channel);
                IDirectMusicPort_PlayBuffer(channel->port, buffer);
                IDirectMusicBuffer_Release(buffer);
            }

            wine_rb_remove(&This->channel_blocks, entry);
            channel_block_free(entry, NULL);
        }

        list_remove(&path->entry);
        list_init(&path->entry);
    }

    LeaveCriticalSection(&This->safe);
}

/* WINESKIN: the factor of a path's volume controllers at a time */
static double path_factor_at(const struct path_channels *path, REFERENCE_TIME time)
{
    if (time >= path->end_time) return path->factor;
    if (time <= path->start_time) return path->start_factor;
    return path->start_factor + (path->factor - path->start_factor) * (time - path->start_time)
            / (path->end_time - path->start_time);
}

static BYTE path_channel_volume(const struct path_channels *path, const struct channel *channel, REFERENCE_TIME time)
{
    return lround(channel->volume * path_factor_at(path, time));
}

/* WINESKIN: gives the port the path's volume at a time, for the channels that are used; a channel that isn't gets it
 * with its first message. The channels whose volume is the same as the last one sent only get it if all is set. */
static void performance_send_path_volume(struct performance *This, IDirectMusicAudioPath *audio_path, REFERENCE_TIME time,
        BOOL all)
{
    struct path_channels *path = audiopath_get_channels(audio_path);
    DMUS_BUFFERDESC desc = {.dwSize = sizeof(desc), .cbBuffer = 16 * DMUS_EVENT_SIZE(sizeof(DWORD))};
    DWORD block_num, i;

    for (block_num = path->base / 16; block_num < (path->base + path->count) / 16; block_num++)
    {
        struct wine_rb_entry *entry = wine_rb_get(&This->channel_blocks, &block_num);
        struct channel_block *block = entry ? WINE_RB_ENTRY_VALUE(entry, struct channel_block, entry) : NULL;
        IDirectMusicBuffer *buffer;
        BOOL play = FALSE;

        if (!block || !block->used || FAILED(IDirectMusic_CreateMusicBuffer(This->dmusic, &desc, &buffer, NULL))) continue;
        for (i = 0; i < ARRAY_SIZE(block->channels); i++)
        {
            struct channel *channel = &block->channels[i];
            BYTE volume = path_channel_volume(path, channel, time);

            if (volume == channel->port_volume && !all) continue;
            channel->port_volume = volume;
            play |= SUCCEEDED(IDirectMusicBuffer_PackStructured(buffer, time, channel->midi_group,
                    MIDI_CONTROL_CHANGE | channel->midi_channel | (MIDI_CC_VOLUME << 8) | (volume << 16)));
        }
        if (play) IDirectMusicPort_PlayBuffer(This->path_port, buffer);
        IDirectMusicBuffer_Release(buffer);
    }
}

/* WINESKIN: changes the volume of an audio path, in hundredths of a dB, over duration milliseconds. It applies on top of the
 * volume controllers of what plays on the path: the port gets each channel's volume with the path's in it. A message
 * goes round the performance's queue while the volume changes, and a last time when the events sent with the earlier
 * volume are played. */
void performance_set_path_volume(IDirectMusicPerformance8 *iface, IDirectMusicAudioPath *audio_path, LONG volume,
        DWORD duration)
{
    struct performance *This = impl_from_IDirectMusicPerformance8(iface);
    struct path_channels *path = audiopath_get_channels(audio_path);
    REFERENCE_TIME time;
    DMUS_PMSG *msg;

    EnterCriticalSection(&This->safe);

    if (!list_empty(&path->entry) && SUCCEEDED(IDirectMusicPerformance8_GetLatencyTime(iface, &time)))
    {
        path->start_factor = path_factor_at(path, time);
        path->factor = volume <= -9600 ? 0 : pow(10, volume / 4000.0);
        path->start_time = time;
        path->end_time = time + duration * (REFERENCE_TIME)10000;
        path->settle_time = path->end_time + (This->dwBumperLength + 20) * (REFERENCE_TIME)10000;
        path->serial++;
        TRACE("path %p volume factor %f -> %f in %lu ms\n", path, path->start_factor, path->factor, duration);

        performance_send_path_volume(This, audio_path, time, FALSE);

        if (SUCCEEDED(IDirectMusicPerformance8_AllocPMsg(iface, sizeof(*msg), &msg)))
        {
            msg->rtTime = duration ? time : path->settle_time;
            msg->dwFlags = DMUS_PMSGF_REFTIME | DMUS_PMSGF_LOCKTOREFTIME | DMUS_PMSGF_TOOL_ATTIME;
            msg->dwType = DMUS_PMSGT_INTERNAL_PATH_VOLUME;
            msg->dwVoiceID = path->serial;
            msg->punkUser = (IUnknown *)audio_path;
            IDirectMusicAudioPath_AddRef(audio_path);
            if (FAILED(IDirectMusicPerformance8_SendPMsg(iface, msg))) IDirectMusicPerformance8_FreePMsg(iface, msg);
        }
    }

    LeaveCriticalSection(&This->safe);
}

static HRESULT WINAPI performance_AddPort(IDirectMusicPerformance8 *iface, IDirectMusicPort *port)
{
    struct performance *This = impl_from_IDirectMusicPerformance8(iface);

    FIXME("(%p, %p): semi-stub\n", This, port);

    if (!This->dmusic) return DMUS_E_NOT_INIT;
    if (This->audio_paths_enabled) return DMUS_E_AUDIOPATHS_IN_USE;

    if (!port) {
        DMUS_PORTPARAMS params = {
            .dwSize = sizeof(params),
            .dwValidParams = DMUS_PORTPARAMS_CHANNELGROUPS,
            .dwChannelGroups = 1
        };

        return perf_dmport_create(This, &params);
    }

    IDirectMusicPort_AddRef(port);
    /**
     * We should remember added Ports (for example using a list)
     * and control if Port is registered for each api who use ports
     */

    performance_update_latency_time(This, port, NULL);
    set_port_volume(port, This->lMasterVolume);
    return S_OK;
}

static HRESULT WINAPI performance_RemovePort(IDirectMusicPerformance8 *iface, IDirectMusicPort *pPort)
{
    struct performance *This = impl_from_IDirectMusicPerformance8(iface);

    if (This->audio_paths_enabled) return DMUS_E_AUDIOPATHS_IN_USE;

    FIXME("(%p, %p): stub\n", This, pPort);
    IDirectMusicPort_Release(pPort);
    return S_OK;
}

static HRESULT WINAPI performance_AssignPChannelBlock(IDirectMusicPerformance8 *iface,
        DWORD block_num, IDirectMusicPort *port, DWORD midi_group)
{
    struct performance *This = impl_from_IDirectMusicPerformance8(iface);

    FIXME("(%p, %ld, %p, %ld): semi-stub\n", This, block_num, port, midi_group);

    if (!port) return E_POINTER;
    if (block_num > MAXDWORD / 16) return E_INVALIDARG;
    if (This->audio_paths_enabled) return DMUS_E_AUDIOPATHS_IN_USE;

    return channel_block_init(This, block_num, port, midi_group);
}

static HRESULT WINAPI performance_AssignPChannel(IDirectMusicPerformance8 *iface, DWORD channel_num,
        IDirectMusicPort *port, DWORD midi_group, DWORD midi_channel)
{
    struct performance *This = impl_from_IDirectMusicPerformance8(iface);
    struct channel *channel;
    HRESULT hr;

    FIXME("(%p)->(%ld, %p, %ld, %ld) semi-stub\n", This, channel_num, port, midi_group, midi_channel);

    if (!port) return E_POINTER;
    if (This->audio_paths_enabled) return DMUS_E_AUDIOPATHS_IN_USE;

    if (!(channel = performance_get_channel(This, channel_num)))
    {
        if (FAILED(hr = IDirectMusicPerformance8_AssignPChannelBlock(iface,
                channel_num / 16, port, 0)))
            return hr;
        if (!(channel = performance_get_channel(This, channel_num)))
            return DMUS_E_NOT_FOUND;
    }

    channel->midi_group = midi_group;
    channel->midi_channel = midi_channel;
    if (channel->port) IDirectMusicPort_Release(channel->port);
    if ((channel->port = port)) IDirectMusicPort_AddRef(channel->port);

    return S_OK;
}

static HRESULT WINAPI performance_PChannelInfo(IDirectMusicPerformance8 *iface, DWORD channel_num,
        IDirectMusicPort **port, DWORD *midi_group, DWORD *midi_channel)
{
    struct performance *This = impl_from_IDirectMusicPerformance8(iface);
    struct channel *channel;

    TRACE("(%p)->(%ld, %p, %p, %p)\n", This, channel_num, port, midi_group, midi_channel);

    if (!(channel = performance_get_channel(This, channel_num))) return E_INVALIDARG;
    if (port)
    {
        *port = channel->port;
        IDirectMusicPort_AddRef(*port);
    }
    if (midi_group) *midi_group = channel->midi_group;
    if (midi_channel) *midi_channel = channel->midi_channel;

    return S_OK;
}

static HRESULT WINAPI performance_DownloadInstrument(IDirectMusicPerformance8 *iface,
        IDirectMusicInstrument *instrument, DWORD port_channel,
        IDirectMusicDownloadedInstrument **downloaded, DMUS_NOTERANGE *note_ranges,
        DWORD note_range_count, IDirectMusicPort **port, DWORD *group, DWORD *music_channel)
{
    struct performance *This = impl_from_IDirectMusicPerformance8(iface);
    IDirectMusicPort *tmp_port = NULL;
    HRESULT hr;

    TRACE("(%p, %p, %ld, %p, %p, %ld, %p, %p, %p)\n", This, instrument, port_channel, downloaded,
            note_ranges, note_range_count, port, group, music_channel);

    if (!port) port = &tmp_port;
    if (FAILED(hr = IDirectMusicPerformance8_PChannelInfo(iface, port_channel, port, group, music_channel)))
    {
        /* WINESKIN: a PChannel of an audio path's that the performance doesn't have: the paths share their port */
        if (!This->path_port) return hr;
        *port = This->path_port;
        IDirectMusicPort_AddRef(*port);
        if (group) *group = port_channel / 16 + 1;
        if (music_channel) *music_channel = port_channel % 16;
    }

    hr = IDirectMusicPort_DownloadInstrument(*port, instrument, downloaded, note_ranges, note_range_count);
    if (tmp_port) IDirectMusicPort_Release(tmp_port);
    return hr;
}

static HRESULT WINAPI performance_Invalidate(IDirectMusicPerformance8 *iface, MUSIC_TIME mtTime, DWORD dwFlags)
{
        struct performance *This = impl_from_IDirectMusicPerformance8(iface);

	FIXME("(%p, %ld, %ld): stub\n", This, mtTime, dwFlags);
	return S_OK;
}

static HRESULT WINAPI performance_GetParam(IDirectMusicPerformance8 *iface, REFGUID type,
        DWORD group, DWORD index, MUSIC_TIME music_time, MUSIC_TIME *next_time, void *param)
{
    struct performance *This = impl_from_IDirectMusicPerformance8(iface);
    HRESULT hr;

    TRACE("(%p, %s, %ld, %ld, %ld, %p, %p)\n", This, debugstr_dmguid(type), group, index, music_time, next_time, param);

    if (next_time) *next_time = 0;

    if (!This->control_segment) hr = DMUS_E_NOT_FOUND;
    else hr = IDirectMusicSegment_GetParam(This->control_segment, type, group, index, music_time, next_time, param);

    if (FAILED(hr))
    {
        if (!This->primary_segment) hr = DMUS_E_NOT_FOUND;
        else hr = IDirectMusicSegment_GetParam(This->primary_segment, type, group, index, music_time, next_time, param);
    }

    return hr;
}

static HRESULT WINAPI performance_SetParam(IDirectMusicPerformance8 *iface, REFGUID rguidType,
        DWORD dwGroupBits, DWORD dwIndex, MUSIC_TIME mtTime, void *pParam)
{
        struct performance *This = impl_from_IDirectMusicPerformance8(iface);

	FIXME("(%p, %s, %ld, %ld, %ld, %p): stub\n", This, debugstr_dmguid(rguidType), dwGroupBits, dwIndex, mtTime, pParam);
	return S_OK;
}

static HRESULT WINAPI performance_GetGlobalParam(IDirectMusicPerformance8 *iface, REFGUID rguidType,
        void *pParam, DWORD dwSize)
{
        struct performance *This = impl_from_IDirectMusicPerformance8(iface);

	TRACE("(%p, %s, %p, %ld): stub\n", This, debugstr_dmguid(rguidType), pParam, dwSize);

	if (IsEqualGUID (rguidType, &GUID_PerfAutoDownload))
		memcpy(pParam, &This->fAutoDownload, sizeof(This->fAutoDownload));
	if (IsEqualGUID (rguidType, &GUID_PerfMasterGrooveLevel))
		memcpy(pParam, &This->cMasterGrooveLevel, sizeof(This->cMasterGrooveLevel));
	if (IsEqualGUID (rguidType, &GUID_PerfMasterTempo))
		memcpy(pParam, &This->fMasterTempo, sizeof(This->fMasterTempo));
	if (IsEqualGUID (rguidType, &GUID_PerfMasterVolume))
		memcpy(pParam, &This->lMasterVolume, sizeof(This->lMasterVolume));

	return S_OK;
}

static HRESULT WINAPI performance_SetGlobalParam(IDirectMusicPerformance8 *iface, REFGUID rguidType,
        void *pParam, DWORD dwSize)
{
        struct performance *This = impl_from_IDirectMusicPerformance8(iface);
        struct channel_block *block;
        int i;

	TRACE("(%p, %s, %p, %ld)\n", This, debugstr_dmguid(rguidType), pParam, dwSize);

	if (IsEqualGUID (rguidType, &GUID_PerfAutoDownload)) {
		memcpy(&This->fAutoDownload, pParam, dwSize);
		TRACE("=> AutoDownload set to %d\n", This->fAutoDownload);
	}
	if (IsEqualGUID (rguidType, &GUID_PerfMasterGrooveLevel)) {
		memcpy(&This->cMasterGrooveLevel, pParam, dwSize);
		TRACE("=> MasterGrooveLevel set to %i\n", This->cMasterGrooveLevel);
	}
	if (IsEqualGUID (rguidType, &GUID_PerfMasterTempo)) {
		/* WINESKIN: see performance_set_master_tempo() */
		float scale;

		if (!pParam) return E_POINTER;
		if (dwSize != sizeof(scale)) return E_INVALIDARG;
		memcpy(&scale, pParam, sizeof(scale));
		return performance_set_master_tempo(This, scale);
	}
	if (IsEqualGUID (rguidType, &GUID_PerfMasterVolume)) {
		memcpy(&This->lMasterVolume, pParam, dwSize);
		RB_FOR_EACH_ENTRY(block, &This->channel_blocks, struct channel_block, entry)
		{
			for (i = 0; i < ARRAYSIZE(block->channels); ++i)
				set_port_volume(block->channels[i].port, This->lMasterVolume);
		}
		TRACE("=> MasterVolume set to %li\n", This->lMasterVolume);
	}

	return S_OK;
}

static HRESULT WINAPI performance_GetLatencyTime(IDirectMusicPerformance8 *iface, REFERENCE_TIME *ret_time)
{
    struct performance *This = impl_from_IDirectMusicPerformance8(iface);
    REFERENCE_TIME current_time;
    HRESULT hr;

    TRACE("(%p, %p)\n", This, ret_time);

    if (SUCCEEDED(hr = IDirectMusicPerformance8_GetTime(iface, &current_time, NULL)))
        *ret_time = current_time + This->latency_offset;

    return hr;
}

static HRESULT WINAPI performance_GetQueueTime(IDirectMusicPerformance8 *iface, REFERENCE_TIME *prtTime)

{
        struct performance *This = impl_from_IDirectMusicPerformance8(iface);

	TRACE("(%p, %p)\n", This, prtTime);

        /* WINESKIN */
        if (!prtTime) return E_POINTER;
        return performance_get_queue_time(This, prtTime);
}

static HRESULT WINAPI performance_AdjustTime(IDirectMusicPerformance8 *iface, REFERENCE_TIME rtAmount)
{
        struct performance *This = impl_from_IDirectMusicPerformance8(iface);

	FIXME("(%p, 0x%s): stub\n", This, wine_dbgstr_longlong(rtAmount));
	return S_OK;
}

static HRESULT WINAPI performance_CloseDown(IDirectMusicPerformance8 *iface)
{
    struct performance *This = impl_from_IDirectMusicPerformance8(iface);
    struct list states = LIST_INIT(states);
    struct state_entry *entry, *next;
    DMUS_PMSG msg = {.mtTime = -1};
    HANDLE message_thread;
    struct list *ptr; /* WINESKIN */
    HRESULT hr;

    FIXME("(%p): semi-stub\n", This);

    if ((message_thread = This->message_thread))
    {
        EnterCriticalSection(&This->safe);
        This->message_thread = NULL;
        LeaveCriticalSection(&This->safe);
        WakeConditionVariable(&This->cond);

        WaitForSingleObject(message_thread, INFINITE);
        CloseHandle(message_thread);
    }

    This->notification_performance = FALSE;
    This->notification_segment = FALSE;

    enum_segment_states(This, NULL, &states);
    /* performance_flush_messages(This, NULL); */
    performance_flush_messages(This, NULL, FALSE, 0); /* WINESKIN */

    LIST_FOR_EACH_ENTRY_SAFE(entry, next, &states, struct state_entry, entry)
    {
        if (FAILED(hr = segment_state_end_play(entry->state, iface)))
            ERR("Failed to stop segment state, hr %#lx\n", hr);

        IDirectMusicSegmentState_Release(entry->state);
        list_remove(&entry->entry);
        free(entry);
    }

    if (FAILED(hr = performance_send_midi_pmsg(This, &msg, DMUS_PMSGF_MUSICTIME | DMUS_PMSGF_TOOL_IMMEDIATE,
            MIDI_SYSTEM_RESET, 0, 0)))
        ERR("Failed to send MIDI_SYSTEM_RESET message, hr %#lx\n", hr);

    performance_set_primary_segment(This, NULL);
    performance_set_control_segment(This, NULL);

    /* WINESKIN: a closed performance's audio paths have no PChannels, and their buffers are fed no more */
    EnterCriticalSection(&This->safe);
    while ((ptr = list_head(&This->audio_paths)))
    {
        struct path_channels *path = LIST_ENTRY(ptr, struct path_channels, entry);
        UINT i;

        for (i = 0; i < path->buffer_count; i++)
        {
            performance_attach_path_buffer(This, path->buffers[i], FALSE);
            path->buffers[i]->owned = FALSE;
        }
        list_remove(ptr);
        list_init(ptr);
    }
    while ((ptr = list_head(&This->shared_buffers)))
    {
        struct path_buffer *buffer = LIST_ENTRY(ptr, struct path_buffer, entry);

        performance_attach_path_buffer(This, buffer, FALSE);
        list_remove(ptr);
        list_init(ptr);
        path_buffer_release(buffer);
    }
    memset(This->dynamic_buses, 0, sizeof(This->dynamic_buses));
    LeaveCriticalSection(&This->safe);

    wine_rb_destroy(&This->channel_blocks, channel_block_free, NULL);
    if (This->path_port) IDirectMusicPort_Release(This->path_port); /* WINESKIN */
    This->path_port = NULL;
    if (This->pDefaultPath) IDirectMusicAudioPath_Release(This->pDefaultPath);
    This->pDefaultPath = NULL;
    This->queue_time = 0;

    if (This->master_clock)
    {
        IReferenceClock_Release(This->master_clock);
        This->master_clock = NULL;
    }
    if (This->dsound) {
        IDirectSound_Release(This->dsound);
        This->dsound = NULL;
    }
    if (This->dmusic) {
        IDirectMusic_SetDirectSound(This->dmusic, NULL, NULL);
        IDirectMusic_Release(This->dmusic);
        This->dmusic = NULL;
    }
    This->audio_paths_enabled = FALSE;

    return S_OK;
}

static HRESULT WINAPI performance_GetResolvedTime(IDirectMusicPerformance8 *iface,
        REFERENCE_TIME rtTime, REFERENCE_TIME *prtResolved, DWORD dwTimeResolveFlags)
{
        struct performance *This = impl_from_IDirectMusicPerformance8(iface);

	FIXME("(%p, 0x%s, %p, %ld): stub\n", This, wine_dbgstr_longlong(rtTime),
	    prtResolved, dwTimeResolveFlags);
	return S_OK;
}

static HRESULT WINAPI performance_MIDIToMusic(IDirectMusicPerformance8 *iface, BYTE bMIDIValue,
        DMUS_CHORD_KEY *pChord, BYTE bPlayMode, BYTE bChordLevel, WORD *pwMusicValue)
{
        struct performance *This = impl_from_IDirectMusicPerformance8(iface);

	FIXME("(%p, %d, %p, %d, %d, %p): stub\n", This, bMIDIValue, pChord, bPlayMode, bChordLevel, pwMusicValue);
	return S_OK;
}

static HRESULT WINAPI performance_MusicToMIDI(IDirectMusicPerformance8 *iface, WORD wMusicValue,
        DMUS_CHORD_KEY *pChord, BYTE bPlayMode, BYTE bChordLevel, BYTE *pbMIDIValue)
{
        struct performance *This = impl_from_IDirectMusicPerformance8(iface);

	FIXME("(%p, %d, %p, %d, %d, %p): stub\n", This, wMusicValue, pChord, bPlayMode, bChordLevel, pbMIDIValue);
	return S_OK;
}

static HRESULT WINAPI performance_TimeToRhythm(IDirectMusicPerformance8 *iface, MUSIC_TIME mtTime,
        DMUS_TIMESIGNATURE *pTimeSig, WORD *pwMeasure, BYTE *pbBeat, BYTE *pbGrid, short *pnOffset)
{
        struct performance *This = impl_from_IDirectMusicPerformance8(iface);

	FIXME("(%p, %ld, %p, %p, %p, %p, %p): stub\n", This, mtTime, pTimeSig, pwMeasure, pbBeat, pbGrid, pnOffset);
	return S_OK;
}

static HRESULT WINAPI performance_RhythmToTime(IDirectMusicPerformance8 *iface, WORD wMeasure,
        BYTE bBeat, BYTE bGrid, short nOffset, DMUS_TIMESIGNATURE *pTimeSig, MUSIC_TIME *pmtTime)
{
        struct performance *This = impl_from_IDirectMusicPerformance8(iface);

	FIXME("(%p, %d, %d, %d, %i, %p, %p): stub\n", This, wMeasure, bBeat, bGrid, nOffset, pTimeSig, pmtTime);
	return S_OK;
}

/* IDirectMusicPerformance8 Interface part follow: */
static HRESULT WINAPI performance_InitAudio(IDirectMusicPerformance8 *iface, IDirectMusic **dmusic,
        IDirectSound **dsound, HWND hwnd, DWORD default_path_type, DWORD num_channels, DWORD flags,
        DMUS_AUDIOPARAMS *params)
{
    struct performance *This = impl_from_IDirectMusicPerformance8(iface);
    HRESULT hr = S_OK;

    TRACE("(%p, %p, %p, %p, %lx, %lu, %lx, %p)\n", This, dmusic, dsound, hwnd, default_path_type,
            num_channels, flags, params);

    if (flags) FIXME("flags parameter not used\n");
    if (params) FIXME("params parameter not used\n");

    if (FAILED(hr = IDirectMusicPerformance8_Init(iface, dmusic && *dmusic ? dmusic : NULL,
            dsound ? *dsound : NULL, hwnd)))
        return hr;

    This->audio_paths_enabled = TRUE;
    if (default_path_type)
    {
        hr = IDirectMusicPerformance8_CreateStandardAudioPath(iface, default_path_type,
                num_channels, TRUE, &This->pDefaultPath); /* WINESKIN: plays from the start */
        if (FAILED(hr))
        {
            IDirectMusicPerformance8_CloseDown(iface);
            return hr;
        }
    }

    if (dsound && !*dsound) {
        *dsound = This->dsound;
        IDirectSound_AddRef(*dsound);
    }
    if (dmusic && !*dmusic) {
        *dmusic = This->dmusic;
        IDirectMusic_AddRef(*dmusic);
    }

    return S_OK;
}

/* WINESKIN: the PChannels of the audio path a primary segment plays on (or all, without audio paths) start the segment with
 * their controllers reset (sustain pedal up, then Reset All Controllers: modulation, expression, pitch bend...) and the
 * master volume up, sent to the ports just before the segment's start: a piece stopped with its sustain pedal down (one
 * of Kirby's) or a pitch bend held would leave it on the notes of the next piece on the path. */
static void performance_reset_controllers(struct performance *This, struct path_channels *path, MUSIC_TIME music_time)
{
    static BYTE master_volume[] = {MIDI_SYSEX1, 0x7f, 0x7f, 0x04, 0x01, 0x7f, 0x7f, MIDI_SYSEX2};
    DMUS_BUFFERDESC desc =
    {
        .dwSize = sizeof(desc),
        .cbBuffer = 2 * DMUS_EVENT_SIZE(sizeof(DWORD)) + DMUS_EVENT_SIZE(sizeof(master_volume)),
    };
    struct channel_block *block;
    REFERENCE_TIME time;
    UINT i;

    if (!This->dmusic || FAILED(IDirectMusicPerformance8_MusicToReferenceTime(&This->IDirectMusicPerformance8_iface,
            music_time, &time)))
        return;
    time -= 1;

    WINE_RB_FOR_EACH_ENTRY(block, &This->channel_blocks, struct channel_block, entry)
    {
        if (block->path != path || (path && !block->used)) continue;

        for (i = 0; i < ARRAY_SIZE(block->channels); i++)
        {
            struct channel *channel = &block->channels[i];
            IDirectMusicBuffer *buffer;

            if (!channel->port) continue;
            if (FAILED(IDirectMusic_CreateMusicBuffer(This->dmusic, &desc, &buffer, NULL))) return;
            if (!i || channel->port != channel[-1].port || channel->midi_group != channel[-1].midi_group)
                IDirectMusicBuffer_PackUnstructured(buffer, time, channel->midi_group, sizeof(master_volume), master_volume);
            if (SUCCEEDED(IDirectMusicBuffer_PackStructured(buffer, time, channel->midi_group,
                    MIDI_CONTROL_CHANGE | channel->midi_channel | (MIDI_CC_SUSTAIN << 8)))
                    && SUCCEEDED(IDirectMusicBuffer_PackStructured(buffer, time, channel->midi_group,
                    MIDI_CONTROL_CHANGE | channel->midi_channel | (MIDI_CC_RESET_ALL << 8))))
                IDirectMusicPort_PlayBuffer(channel->port, buffer);
            IDirectMusicBuffer_Release(buffer);
        }
    }
}

static HRESULT WINAPI performance_PlaySegmentEx(IDirectMusicPerformance8 *iface, IUnknown *source,
        WCHAR *segment_name, IUnknown *transition, DWORD segment_flags, INT64 start_time,
        IDirectMusicSegmentState **segment_state, IUnknown *from, IUnknown *audio_path)
{
    BOOL primary = !(segment_flags & DMUS_SEGF_SECONDARY), control = (segment_flags & DMUS_SEGF_CONTROL);
    struct performance *This = impl_from_IDirectMusicPerformance8(iface);
    IDirectMusicAudioPath *path = NULL; /* WINESKIN */
    IDirectMusicSegmentState *state;
    IDirectMusicSegment *segment;
    MUSIC_TIME music_time;
    HRESULT hr;

    FIXME("(%p, %p, %s, %p, %#lx, %I64d, %p, %p, %p): stub\n", This, source, debugstr_w(segment_name),
            transition, segment_flags, start_time, segment_state, from, audio_path);

    /* WINESKIN: NOTE: The time is in music time unless the DMUS_SEGF_REFTIME flag is set. */
    if (start_time && (segment_flags & DMUS_SEGF_REFTIME))
    {
        if (FAILED(hr = IDirectMusicPerformance8_ReferenceToMusicTime(iface, start_time, &music_time))) return hr;
        start_time = music_time;
    }
    segment_flags &= ~DMUS_SEGF_REFTIME;

    if (segment_flags) FIXME("flags %#lx not implemented\n", segment_flags);
    if (start_time) FIXME("start_time %I64d not implemented\n", start_time);

    if (FAILED(hr = IUnknown_QueryInterface(source, &IID_IDirectMusicSegment, (void **)&segment)))
        return hr;

    /* WINESKIN: the path the segment plays on is the one given, or the default one */
    if (audio_path && FAILED(hr = IUnknown_QueryInterface(audio_path, &IID_IDirectMusicAudioPath, (void **)&path)))
    {
        WARN("%p is no audio path, hr %#lx\n", audio_path, hr);
        path = NULL;
    }

    EnterCriticalSection(&This->safe);

    if (!path && This->audio_paths_enabled && (path = This->pDefaultPath)) IDirectMusicAudioPath_AddRef(path);

    /* WINESKIN: a primary segment takes the place of the one playing, which stops (unless the new one
       is queued after it): Game Maker 8 starts a room's music as a primary segment and relies on the
       previous room's music stopping */
    if (primary && !(segment_flags & DMUS_SEGF_QUEUE) && This->primary_segment)
    {
        struct list states = LIST_INIT(states);
        struct state_entry *entry, *next;

        enum_segment_states(This, This->primary_segment, &states);
        LIST_FOR_EACH_ENTRY_SAFE(entry, next, &states, struct state_entry, entry)
        {
            if (segment_state_is_playing(entry->state)
                    && FAILED(hr = IDirectMusicPerformance8_Stop(iface, NULL, entry->state, 0, 0)))
                WARN("Failed to stop primary segment state %p, hr %#lx\n", entry->state, hr);
            state_entry_destroy(entry);
        }
    }

    if (primary) performance_set_primary_segment(This, segment);
    if (control) performance_set_control_segment(This, segment);

    /* WINESKIN */
    if (SUCCEEDED(hr = segment_state_create(segment, start_time, iface, path, &state))
            && primary && !(segment_flags & DMUS_SEGF_QUEUE)
            && SUCCEEDED(IDirectMusicSegmentState_GetStartTime(state, &music_time)))
        performance_reset_controllers(This, audiopath_get_channels(path), music_time);
    if (path) IDirectMusicAudioPath_Release(path);
    if (FAILED(hr))
    {
        if (primary) performance_set_primary_segment(This, NULL);
        if (control) performance_set_control_segment(This, NULL);
        LeaveCriticalSection(&This->safe);

        IDirectMusicSegment_Release(segment);
        return hr;
    }

    if (FAILED(hr = segment_state_play(state, iface)))
    {
        ERR("Failed to play segment state, hr %#lx\n", hr);
        if (primary) performance_set_primary_segment(This, NULL);
        if (control) performance_set_control_segment(This, NULL);
    }
    else if (segment_state)
    {
        *segment_state = state;
        IDirectMusicSegmentState_AddRef(state);
    }

    LeaveCriticalSection(&This->safe);

    IDirectMusicSegmentState_Release(state);
    IDirectMusicSegment_Release(segment);
    return hr;
}

static HRESULT WINAPI performance_StopEx(IDirectMusicPerformance8 *iface, IUnknown *pObjectToStop,
        __int64 i64StopTime, DWORD dwFlags)
{
        struct performance *This = impl_from_IDirectMusicPerformance8(iface);
        /* WINESKIN: a segment state, a segment, or everything (no object) is stopped as Stop()
           stops it; Game Maker 8 stops its music and sounds by segment */
        IDirectMusicSegmentState *state;
        IDirectMusicSegment *segment;
        IDirectMusicAudioPath *path;
        MUSIC_TIME music_time = i64StopTime;
        HRESULT hr;

	/* FIXME("(%p, %p, 0x%s, %ld): stub\n", This, pObjectToStop, */
	TRACE("(%p, %p, 0x%s, %ld)\n", This, pObjectToStop, /* WINESKIN */
	    wine_dbgstr_longlong(i64StopTime), dwFlags);
	/* return S_OK; */

        /* WINESKIN: see above */
        if (i64StopTime && (dwFlags & DMUS_SEGF_REFTIME)
                && FAILED(hr = IDirectMusicPerformance8_ReferenceToMusicTime(iface, i64StopTime, &music_time)))
            return hr;
        dwFlags &= ~DMUS_SEGF_REFTIME;

        if (!pObjectToStop)
            return IDirectMusicPerformance8_Stop(iface, NULL, NULL, music_time, dwFlags);
        if (SUCCEEDED(IUnknown_QueryInterface(pObjectToStop, &IID_IDirectMusicSegmentState, (void **)&state)))
        {
            hr = IDirectMusicPerformance8_Stop(iface, NULL, state, music_time, dwFlags);
            IDirectMusicSegmentState_Release(state);
            return hr;
        }
        if (SUCCEEDED(IUnknown_QueryInterface(pObjectToStop, &IID_IDirectMusicSegment, (void **)&segment)))
        {
            hr = IDirectMusicPerformance8_Stop(iface, segment, NULL, music_time, dwFlags);
            IDirectMusicSegment_Release(segment);
            return hr;
        }
        if (SUCCEEDED(IUnknown_QueryInterface(pObjectToStop, &IID_IDirectMusicAudioPath, (void **)&path)))
        {
            /* WINESKIN: everything that plays on the path */
            struct list states = LIST_INIT(states);
            struct state_entry *entry, *next;

            EnterCriticalSection(&This->safe);
            enum_segment_states(This, NULL, &states);
            LIST_FOR_EACH_ENTRY_SAFE(entry, next, &states, struct state_entry, entry)
            {
                if (segment_state_get_audio_path(entry->state) == path && !segment_state_was_stopped(entry->state)
                        && FAILED(hr = IDirectMusicPerformance8_Stop(iface, NULL, entry->state, music_time, dwFlags)))
                    WARN("Failed to stop segment state %p, hr %#lx\n", entry->state, hr);
                state_entry_destroy(entry);
            }
            LeaveCriticalSection(&This->safe);

            IDirectMusicAudioPath_Release(path);
            return S_OK;
        }
        return E_INVALIDARG;
}

static HRESULT WINAPI performance_ClonePMsg(IDirectMusicPerformance8 *iface, DMUS_PMSG *msg, DMUS_PMSG **clone)
{
    struct performance *This = impl_from_IDirectMusicPerformance8(iface);
    HRESULT hr;

    TRACE("(%p, %p, %p)\n", This, msg, clone);

    if (!msg || !clone) return E_POINTER;
    if (FAILED(hr = IDirectMusicPerformance8_AllocPMsg(iface, msg->dwSize, clone))) return hr;

    memcpy(*clone, msg, msg->dwSize);
    if (msg->pTool) IDirectMusicTool_AddRef(msg->pTool);
    if (msg->pGraph) IDirectMusicGraph_AddRef(msg->pGraph);
    if (msg->punkUser) IUnknown_AddRef(msg->punkUser);

    return S_OK;
}

/* WINESKIN: makes an audio path of pchannel_count PChannels (see performance_add_path()) with the buffers and ranges
 * of PChannels of path_desc, active or not (see struct path_channels). The first path makes the paths' port with params. */
static HRESULT performance_create_path(struct performance *This, const struct path_desc *path_desc,
        DWORD pchannel_count, DMUS_PORTPARAMS *params, BOOL activate, IDirectMusicAudioPath **ret_iface)
{
    IDirectMusicPerformance8 *iface = &This->IDirectMusicPerformance8_iface;
    DSBUFFERDESC desc = {.dwSize = sizeof(desc), .dwFlags = DSBCAPS_PRIMARYBUFFER | DSBCAPS_CTRLVOLUME | DSBCAPS_GLOBALFOCUS};
    IDirectSoundBuffer *primary_buffer;
    struct path_channels *path;
    IDirectMusicAudioPath *audio_path;
    HRESULT hr = S_OK;
    BOOL *created = NULL;
    UINT i, j, k, n;

    /* the primary buffer has the 3D or pan and the frequency controls of the path's buffers (3D excludes pan) */
    for (i = 0; i < path_desc->buffer_count; i++)
        desc.dwFlags |= path_desc->buffers[i].flags & (DSBCAPS_CTRL3D | DSBCAPS_CTRLFREQUENCY
                | DSBCAPS_MUTE3DATMAXDISTANCE | DSBCAPS_CTRLPAN);
    if (desc.dwFlags & DSBCAPS_CTRL3D) desc.dwFlags &= ~DSBCAPS_CTRLPAN;
    if (FAILED(hr = IDirectSound_CreateSoundBuffer(This->dsound, &desc, &primary_buffer, NULL)))
        return DSERR_BUFFERLOST;

    if (FAILED(hr = create_dmaudiopath(&IID_IDirectMusicAudioPath, (void **)&audio_path)))
    {
        IDirectSoundBuffer_Release(primary_buffer);
        return hr;
    }
    set_audiopath_perf_pointer(audio_path, iface);
    set_audiopath_primary_dsound_buffer(audio_path, primary_buffer);
    path = audiopath_get_channels(audio_path);

    if (FAILED(hr = performance_add_path(This, path, pchannel_count, params)))
    {
        IDirectMusicAudioPath_Release(audio_path);
        return hr;
    }

    EnterCriticalSection(&This->safe);
    if (!(path->buffers = calloc(max(path_desc->buffer_count, 1), sizeof(*path->buffers)))
            || !(path->ranges = calloc(max(path_desc->range_count, 1), sizeof(*path->ranges))))
        hr = E_OUTOFMEMORY;
    if (SUCCEEDED(hr) && !(created = calloc(max(path_desc->buffer_count, 1), sizeof(*created)))) hr = E_OUTOFMEMORY;
    for (i = 0; SUCCEEDED(hr) && i < path_desc->buffer_count; i++)
    {
        struct path_buffer *buffer;

        if (FAILED(hr = performance_get_path_buffer(This, &path_desc->buffers[i], &buffer, &created[i]))) break;
        path->buffers[path->buffer_count++] = buffer;
    }
    /* the mix-in buffers before the buffers that send to them: a send starts with its mix-in buffer's sound */
    for (n = 0; SUCCEEDED(hr) && n < 2; n++)
        for (i = 0; i < path->buffer_count; i++)
            if (created[i] && path->buffers[i]->mixin == !n)
                performance_start_path_buffer(This, path->buffers[i], &path_desc->buffers[i], path->buffers, path->buffer_count);
    free(created);
    for (i = 0; SUCCEEDED(hr) && i < path_desc->range_count; i++)
    {
        const struct path_range_desc *range_desc = &path_desc->ranges[i];
        struct path_range *range = &path->ranges[i];

        range->base = range_desc->base;
        range->count = range_desc->count;
        if (!(range->buffers = calloc(max(range_desc->buffer_count, 1), sizeof(*range->buffers))))
        {
            hr = E_OUTOFMEMORY;
            break;
        }
        path->range_count++;

        for (n = 0; n < range_desc->buffer_count; n++)
        {
            const struct path_buffer *buffer = path->buffers[range_desc->buffers[n]];

            range->buffers[range->buffer_count++] = range_desc->buffers[n];
            for (j = 0; j < buffer->desc.bus_count; j++)
            {
                for (k = 0; k < range->bus_count; k++) if (range->buses[k] == buffer->desc.buses[j]) break;
                if (k < range->bus_count) continue;
                if (k < ARRAY_SIZE(range->buses)) range->buses[range->bus_count++] = buffer->desc.buses[j];
                else WARN("PChannels %lu-%lu have no room for bus %#lx\n", range->base,
                        range->base + range->count - 1, buffer->desc.buses[j]);
            }
        }
        /* a mix-in buffer takes nothing from the synthesizer: PChannels that name one and no other buffer with buses
           are heard nowhere */
        if (!range->bus_count && range_desc->mixin)
        {
            range->bus_count = 1;
            range->buses[0] = DSBUSID_NULL;
        }
    }
    if (SUCCEEDED(hr)) performance_activate_path(iface, path, FALSE);
    LeaveCriticalSection(&This->safe);

    if (FAILED(hr))
    {
        IDirectMusicAudioPath_Release(audio_path);
        return hr;
    }

    *ret_iface = audio_path;
    return IDirectMusicAudioPath_Activate(audio_path, activate);
}

static HRESULT WINAPI performance_CreateAudioPath(IDirectMusicPerformance8 *iface,
        IUnknown *pSourceConfig, BOOL fActivate, IDirectMusicAudioPath **ret_iface)
{
    struct performance *This = impl_from_IDirectMusicPerformance8(iface);
    struct path_desc path_desc;
    IDirectMusicObject *dmo;
    DMUS_OBJECTDESC objDesc;
    DMUS_PORTPARAMS8 port_params;
    HRESULT hr;

    TRACE("(%p, %p, %d, %p)\n", This, pSourceConfig, fActivate, ret_iface);

    if (!ret_iface || !pSourceConfig) return E_POINTER;
    if (!This->audio_paths_enabled) return DMUS_E_AUDIOPATH_INACTIVE;

    hr = IUnknown_QueryInterface(pSourceConfig, &IID_IDirectMusicObject, (void **)&dmo);
    if (FAILED(hr))
        return hr;

    hr = IDirectMusicObject_GetDescriptor(dmo, &objDesc);
    IDirectMusicObject_Release(dmo);
    if (FAILED(hr))
        return hr;

    if (!IsEqualCLSID(&objDesc.guidClass, &CLSID_DirectMusicAudioPathConfig))
    {
        ERR("Unexpected object class %s for source config.\n", debugstr_dmguid(&objDesc.guidClass));
        return E_INVALIDARG;
    }

    /* WINESKIN: see performance_create_path() */
    hr = path_config_get_audio_path_params(pSourceConfig, &path_desc, &port_params);
    if (FAILED(hr))
        return hr;

    hr = performance_create_path(This, &path_desc, port_params.dwChannelGroups * 16, &port_params,
            fActivate, ret_iface);
    path_desc_free(&path_desc);
    return hr;
}

/* WINESKIN: the standard paths' buffers: shared stereo and reverb ones for music, or one of the path's own; all the
 * path's PChannels render to them */
static HRESULT WINAPI performance_CreateStandardAudioPath(IDirectMusicPerformance8 *iface,
        DWORD dwType, DWORD pchannel_count, BOOL fActivate, IDirectMusicAudioPath **ret_iface)
{
    struct performance *This = impl_from_IDirectMusicPerformance8(iface);
    struct path_buffer_desc buffers[2];
    UINT indexes[2] = {0, 1};
    struct path_range_desc range = {.base = 0, .count = ~0u, .buffers = indexes};
    struct path_desc path_desc = {.buffers = buffers, .ranges = &range, .range_count = 1};
    DMUS_PORTPARAMS params = {0};

    TRACE("(%p)->(%ld, %ld, %d, %p)\n", This, dwType, pchannel_count, fActivate, ret_iface);

    if (!ret_iface) return E_POINTER;
    if (!This->audio_paths_enabled) return DMUS_E_AUDIOPATH_INACTIVE;

    *ret_iface = NULL;

    /* The port the audio paths share, when this is the first */
    params.dwSize = sizeof(params);
    params.dwValidParams = DMUS_PORTPARAMS_CHANNELGROUPS | DMUS_PORTPARAMS_AUDIOCHANNELS;
    params.dwChannelGroups = (pchannel_count + 15) / 16;
    params.dwAudioChannels = 2;

    switch (dwType)
    {
    case DMUS_APATH_SHARED_STEREOPLUSREVERB:
        path_buffer_desc_standard(&GUID_Buffer_Stereo, TRUE, &buffers[0]);
        path_buffer_desc_standard(&GUID_Buffer_Reverb, TRUE, &buffers[1]);
        path_desc.buffer_count = 2;
        break;
    case DMUS_APATH_DYNAMIC_3D:
        path_buffer_desc_standard(&GUID_Buffer_3D_Dry, FALSE, &buffers[0]);
        path_desc.buffer_count = 1;
        break;
    case DMUS_APATH_DYNAMIC_MONO:
        path_buffer_desc_standard(&GUID_Buffer_Mono, FALSE, &buffers[0]);
        path_desc.buffer_count = 1;
        break;
    case DMUS_APATH_DYNAMIC_STEREO:
        path_buffer_desc_standard(&GUID_Buffer_Stereo, FALSE, &buffers[0]);
        path_desc.buffer_count = 1;
        break;
    default:
        return E_INVALIDARG;
    }
    range.buffer_count = path_desc.buffer_count;

    return performance_create_path(This, &path_desc, pchannel_count, &params, fActivate, ret_iface);
}

static HRESULT WINAPI performance_SetDefaultAudioPath(IDirectMusicPerformance8 *iface, IDirectMusicAudioPath *audio_path)
{
    struct performance *This = impl_from_IDirectMusicPerformance8(iface);

    FIXME("(%p, %p): semi-stub\n", This, audio_path);

    if (!This->audio_paths_enabled) return DMUS_E_AUDIOPATH_INACTIVE;

    if (This->pDefaultPath) IDirectMusicAudioPath_Release(This->pDefaultPath);
    if ((This->pDefaultPath = audio_path))
    {
        IDirectMusicAudioPath_AddRef(This->pDefaultPath);
        set_audiopath_perf_pointer(This->pDefaultPath, iface);
    }

    return S_OK;
}

static HRESULT WINAPI performance_GetDefaultAudioPath(IDirectMusicPerformance8 *iface,
        IDirectMusicAudioPath **ret_iface)
{
    struct performance *This = impl_from_IDirectMusicPerformance8(iface);

    FIXME("(%p, %p): semi-stub (%p)\n", This, ret_iface, This->pDefaultPath);

    if (!ret_iface) return E_POINTER;
    if (!This->audio_paths_enabled) return DMUS_E_AUDIOPATH_INACTIVE;

    if ((*ret_iface = This->pDefaultPath)) IDirectMusicAudioPath_AddRef(*ret_iface);

    return S_OK;
}

static HRESULT WINAPI performance_GetParamEx(IDirectMusicPerformance8 *iface, REFGUID rguidType, DWORD dwTrackID,
        DWORD dwGroupBits, DWORD dwIndex, MUSIC_TIME mtTime, MUSIC_TIME *pmtNext, void *pParam)
{
        struct performance *This = impl_from_IDirectMusicPerformance8(iface);

	FIXME("(%p, %s, %ld, %ld, %ld, %ld, %p, %p): stub\n", This, debugstr_dmguid(rguidType), dwTrackID, dwGroupBits, dwIndex, mtTime, pmtNext, pParam);

	return S_OK;
}

static const IDirectMusicPerformance8Vtbl performance_vtbl =
{
    performance_QueryInterface,
    performance_AddRef,
    performance_Release,
    performance_Init,
    performance_PlaySegment,
    performance_Stop,
    performance_GetSegmentState,
    performance_SetPrepareTime,
    performance_GetPrepareTime,
    performance_SetBumperLength,
    performance_GetBumperLength,
    performance_SendPMsg,
    performance_MusicToReferenceTime,
    performance_ReferenceToMusicTime,
    performance_IsPlaying,
    performance_GetTime,
    performance_AllocPMsg,
    performance_FreePMsg,
    performance_GetGraph,
    performance_SetGraph,
    performance_SetNotificationHandle,
    performance_GetNotificationPMsg,
    performance_AddNotificationType,
    performance_RemoveNotificationType,
    performance_AddPort,
    performance_RemovePort,
    performance_AssignPChannelBlock,
    performance_AssignPChannel,
    performance_PChannelInfo,
    performance_DownloadInstrument,
    performance_Invalidate,
    performance_GetParam,
    performance_SetParam,
    performance_GetGlobalParam,
    performance_SetGlobalParam,
    performance_GetLatencyTime,
    performance_GetQueueTime,
    performance_AdjustTime,
    performance_CloseDown,
    performance_GetResolvedTime,
    performance_MIDIToMusic,
    performance_MusicToMIDI,
    performance_TimeToRhythm,
    performance_RhythmToTime,
    performance_InitAudio,
    performance_PlaySegmentEx,
    performance_StopEx,
    performance_ClonePMsg,
    performance_CreateAudioPath,
    performance_CreateStandardAudioPath,
    performance_SetDefaultAudioPath,
    performance_GetDefaultAudioPath,
    performance_GetParamEx,
};

static inline struct performance *impl_from_IDirectMusicGraph(IDirectMusicGraph *iface)
{
    return CONTAINING_RECORD(iface, struct performance, IDirectMusicGraph_iface);
}

static HRESULT WINAPI performance_graph_QueryInterface(IDirectMusicGraph *iface, REFIID riid, void **ret_iface)
{
    struct performance *This = impl_from_IDirectMusicGraph(iface);
    return IDirectMusicPerformance8_QueryInterface(&This->IDirectMusicPerformance8_iface, riid, ret_iface);
}

static ULONG WINAPI performance_graph_AddRef(IDirectMusicGraph *iface)
{
    struct performance *This = impl_from_IDirectMusicGraph(iface);
    return IDirectMusicPerformance8_AddRef(&This->IDirectMusicPerformance8_iface);
}

static ULONG WINAPI performance_graph_Release(IDirectMusicGraph *iface)
{
    struct performance *This = impl_from_IDirectMusicGraph(iface);
    return IDirectMusicPerformance8_Release(&This->IDirectMusicPerformance8_iface);
}

static HRESULT WINAPI performance_graph_StampPMsg(IDirectMusicGraph *iface, DMUS_PMSG *msg)
{
    struct performance *This = impl_from_IDirectMusicGraph(iface);
    HRESULT hr;

    TRACE("(%p, %p)\n", This, msg);

    if (!msg) return E_POINTER;

    /* FIXME: Implement segment and audio path graphs support */
    if (!This->pToolGraph) hr = DMUS_S_LAST_TOOL;
    else if (FAILED(hr = IDirectMusicGraph_StampPMsg(This->pToolGraph, msg))) return hr;

    if (msg->pGraph)
    {
        IDirectMusicGraph_Release(msg->pGraph);
        msg->pGraph = NULL;
    }

    if (hr == DMUS_S_LAST_TOOL)
    {
        const DWORD delivery_flags = DMUS_PMSGF_TOOL_IMMEDIATE | DMUS_PMSGF_TOOL_QUEUE | DMUS_PMSGF_TOOL_ATTIME;
        msg->dwFlags &= ~delivery_flags;
        msg->dwFlags |= DMUS_PMSGF_TOOL_QUEUE;

        if (msg->pTool) IDirectMusicTool_Release(msg->pTool);
        msg->pTool = &This->IDirectMusicTool_iface;
        IDirectMusicTool_AddRef(msg->pTool);
        return S_OK;
    }

    if (SUCCEEDED(hr))
    {
        msg->pGraph = &This->IDirectMusicGraph_iface;
        IDirectMusicGraph_AddRef(msg->pGraph);
    }

    return hr;
}

static HRESULT WINAPI performance_graph_InsertTool(IDirectMusicGraph *iface, IDirectMusicTool *tool,
        DWORD *channels, DWORD channels_count, LONG index)
{
    struct performance *This = impl_from_IDirectMusicGraph(iface);
    TRACE("(%p, %p, %p, %lu, %ld)\n", This, tool, channels, channels_count, index);
    return E_NOTIMPL;
}

static HRESULT WINAPI performance_graph_GetTool(IDirectMusicGraph *iface, DWORD index, IDirectMusicTool **tool)
{
    struct performance *This = impl_from_IDirectMusicGraph(iface);
    TRACE("(%p, %lu, %p)\n", This, index, tool);
    return E_NOTIMPL;
}

static HRESULT WINAPI performance_graph_RemoveTool(IDirectMusicGraph *iface, IDirectMusicTool *tool)
{
    struct performance *This = impl_from_IDirectMusicGraph(iface);
    TRACE("(%p, %p)\n", This, tool);
    return E_NOTIMPL;
}

static const IDirectMusicGraphVtbl performance_graph_vtbl =
{
    performance_graph_QueryInterface,
    performance_graph_AddRef,
    performance_graph_Release,
    performance_graph_StampPMsg,
    performance_graph_InsertTool,
    performance_graph_GetTool,
    performance_graph_RemoveTool,
};

static inline struct performance *impl_from_IDirectMusicTool(IDirectMusicTool *iface)
{
    return CONTAINING_RECORD(iface, struct performance, IDirectMusicTool_iface);
}

static HRESULT WINAPI performance_tool_QueryInterface(IDirectMusicTool *iface, REFIID riid, void **ret_iface)
{
    struct performance *This = impl_from_IDirectMusicTool(iface);
    return IDirectMusicPerformance8_QueryInterface(&This->IDirectMusicPerformance8_iface, riid, ret_iface);
}

static ULONG WINAPI performance_tool_AddRef(IDirectMusicTool *iface)
{
    struct performance *This = impl_from_IDirectMusicTool(iface);
    return IDirectMusicPerformance8_AddRef(&This->IDirectMusicPerformance8_iface);
}

static ULONG WINAPI performance_tool_Release(IDirectMusicTool *iface)
{
    struct performance *This = impl_from_IDirectMusicTool(iface);
    return IDirectMusicPerformance8_Release(&This->IDirectMusicPerformance8_iface);
}

static HRESULT WINAPI performance_tool_Init(IDirectMusicTool *iface, IDirectMusicGraph *graph)
{
    struct performance *This = impl_from_IDirectMusicTool(iface);
    TRACE("(%p, %p)\n", This, graph);
    return E_NOTIMPL;
}

static HRESULT WINAPI performance_tool_GetMsgDeliveryType(IDirectMusicTool *iface, DWORD *type)
{
    struct performance *This = impl_from_IDirectMusicTool(iface);
    TRACE("(%p, %p)\n", This, type);
    *type = DMUS_PMSGF_TOOL_IMMEDIATE;
    return S_OK;
}

static HRESULT WINAPI performance_tool_GetMediaTypeArraySize(IDirectMusicTool *iface, DWORD *size)
{
    struct performance *This = impl_from_IDirectMusicTool(iface);
    TRACE("(%p, %p)\n", This, size);
    *size = 0;
    return S_OK;
}

static HRESULT WINAPI performance_tool_GetMediaTypes(IDirectMusicTool *iface, DWORD **types, DWORD size)
{
    struct performance *This = impl_from_IDirectMusicTool(iface);
    TRACE("(%p, %p, %lu)\n", This, types, size);
    return E_NOTIMPL;
}

static HRESULT WINAPI performance_tool_ProcessPMsg(IDirectMusicTool *iface,
        IDirectMusicPerformance *performance, DMUS_PMSG *msg)
{
    struct performance *This = impl_from_IDirectMusicTool(iface);
    struct message *message = message_from_DMUS_PMSG(msg);
    HRESULT hr;

    TRACE("(%p, %p, %p)\n", This, performance, msg);

    switch (msg->dwType)
    {
    case DMUS_PMSGT_MIDI:
    {
        DMUS_BUFFERDESC desc = {.dwSize = sizeof(desc), .cbBuffer = 2 * DMUS_EVENT_SIZE(sizeof(DWORD))};
        DWORD block_num = msg->dwPChannel / 16; /* WINESKIN */
        struct channel_block *block;
        struct wine_rb_entry *entry;
        DMUS_MIDI_PMSG *midi = (DMUS_MIDI_PMSG *)msg;
        REFERENCE_TIME latency_time;
        IDirectMusicBuffer *buffer;
        IDirectMusicPort *port;
        DWORD group, channel;
        UINT value = 0, i;

        if (FAILED(hr = IDirectMusicPerformance_PChannelInfo(performance, msg->dwPChannel,
                &port, &group, &channel)))
        {
            WARN("Failed to get message port, hr %#lx\n", hr);
            return DMUS_S_FREE;
        }
        performance_update_latency_time(This, port, &latency_time);

        value |= channel;
        value |= (UINT)midi->bStatus;
        value |= (UINT)midi->bByte1 << 8;
        value |= (UINT)midi->bByte2 << 16;

        if (SUCCEEDED(hr = IDirectMusic_CreateMusicBuffer(This->dmusic, &desc, &buffer, NULL)))
        {
            if (msg->rtTime == -1) msg->rtTime = latency_time;

            /* WINESKIN: the volume controller with the audio path's volume, see performance_set_path_volume() */
            entry = wine_rb_get(&This->channel_blocks, &block_num);
            block = WINE_RB_ENTRY_VALUE(entry, struct channel_block, entry);
            block->used = TRUE;
            if (midi->bStatus == MIDI_SYSTEM_RESET)
            {
                WINE_RB_FOR_EACH_ENTRY(block, &This->channel_blocks, struct channel_block, entry)
                    for (i = 0; i < ARRAY_SIZE(block->channels); i++)
                        block->channels[i].volume = block->channels[i].port_volume = MIDI_DEFAULT_VOLUME;
            }
            else
            {
                struct channel *pchannel = &block->channels[msg->dwPChannel % 16];
                BOOL set = (midi->bStatus & 0xf0) == MIDI_CONTROL_CHANGE && midi->bByte1 == MIDI_CC_VOLUME;

                if (set) pchannel->volume = midi->bByte2;
                if (block->path)
                {
                    BYTE volume = path_channel_volume(block->path, pchannel, msg->rtTime);

                    if (set) value = (value & 0xffff) | (volume << 16);
                    else if (volume != pchannel->port_volume) IDirectMusicBuffer_PackStructured(buffer, msg->rtTime, group,
                            MIDI_CONTROL_CHANGE | channel | (MIDI_CC_VOLUME << 8) | (volume << 16));
                    pchannel->port_volume = volume;
                }
            }
            This->queue_time = max(This->queue_time, msg->rtTime);

            hr = IDirectMusicBuffer_PackStructured(buffer, msg->rtTime, group, value);
            if (SUCCEEDED(hr)) hr = IDirectMusicPort_PlayBuffer(port, buffer);
            IDirectMusicBuffer_Release(buffer);
        }

        IDirectMusicPort_Release(port);
        break;
    }

    case DMUS_PMSGT_SYSEX: /* WINESKIN */
    {
        DMUS_SYSEX_PMSG *sysex = (DMUS_SYSEX_PMSG *)msg;
        DMUS_BUFFERDESC desc = {.dwSize = sizeof(desc), .cbBuffer = DMUS_EVENT_SIZE(sysex->dwLen)};
        DWORD block_num = msg->dwPChannel / 16, group, channel;
        REFERENCE_TIME latency_time;
        struct wine_rb_entry *entry;
        IDirectMusicBuffer *buffer;
        IDirectMusicPort *port;

        if (FAILED(hr = IDirectMusicPerformance_PChannelInfo(performance, msg->dwPChannel,
                &port, &group, &channel)))
        {
            WARN("Failed to get message port, hr %#lx\n", hr);
            return DMUS_S_FREE;
        }
        performance_update_latency_time(This, port, &latency_time);

        if (SUCCEEDED(hr = IDirectMusic_CreateMusicBuffer(This->dmusic, &desc, &buffer, NULL)))
        {
            if (msg->rtTime == -1) msg->rtTime = latency_time;
            entry = wine_rb_get(&This->channel_blocks, &block_num);
            WINE_RB_ENTRY_VALUE(entry, struct channel_block, entry)->used = TRUE;
            This->queue_time = max(This->queue_time, msg->rtTime);
            hr = IDirectMusicBuffer_PackUnstructured(buffer, msg->rtTime, group, sysex->dwLen, sysex->abData);
            if (SUCCEEDED(hr)) hr = IDirectMusicPort_PlayBuffer(port, buffer);
            IDirectMusicBuffer_Release(buffer);
        }
        if (FAILED(hr)) WARN("Failed to send a system exclusive message, hr %#lx\n", hr);

        IDirectMusicPort_Release(port);
        break;
    }

    case DMUS_PMSGT_NOTE:
    {
        DMUS_NOTE_PMSG *note = (DMUS_NOTE_PMSG *)msg;

        msg->mtTime += note->nOffset;

        if (note->bFlags & DMUS_NOTEF_NOTEON)
        {
            struct message *message = message_from_DMUS_PMSG(msg); /* WINESKIN */

            if (FAILED(hr = performance_send_midi_pmsg(This, msg, DMUS_PMSGF_MUSICTIME | DMUS_PMSGF_TOOL_IMMEDIATE,
                    MIDI_NOTE_ON, note->bMidiValue, note->bVelocity)))
                WARN("Failed to translate message to MIDI, hr %#lx\n", hr);
            else if (SUCCEEDED(IDirectMusicPerformance_MusicToReferenceTime(performance, msg->mtTime,
                    &message->note_on_time))) /* WINESKIN: the time it went to the port with */
            {
                message->note_on_sent = TRUE;
                message->note_on_music_time = msg->mtTime;
            }

            if (note->mtDuration)
            {
                msg->mtTime -= note->nOffset;
                msg->mtTime += max(1, note->mtDuration - 1);
                if (FAILED(hr = IDirectMusicPerformance_MusicToReferenceTime(performance, msg->mtTime, &msg->rtTime)))
                    return hr;
                note->bFlags &= ~DMUS_NOTEF_NOTEON;
                return DMUS_S_REQUEUE;
            }
        }

        /* WINESKIN: a tempo change after the note-on went to the port moves the note's end but not its start: a
           note that the new tempo starts earlier than it was sent for keeps its length from when it starts, so that
           it never ends before it begins */
        {
            struct message *message = message_from_DMUS_PMSG(msg);
            REFERENCE_TIME on_time;
            UINT flags = DMUS_PMSGF_MUSICTIME | DMUS_PMSGF_TOOL_IMMEDIATE;

            if (message->note_on_sent
                    && SUCCEEDED(IDirectMusicPerformance_MusicToReferenceTime(performance, msg->mtTime, &msg->rtTime))
                    && SUCCEEDED(IDirectMusicPerformance_MusicToReferenceTime(performance, message->note_on_music_time,
                    &on_time)))
            {
                if (message->note_on_time > on_time) msg->rtTime += message->note_on_time - on_time;
                flags |= DMUS_PMSGF_REFTIME;
            }

            if (FAILED(hr = performance_send_midi_pmsg(This, msg, flags, MIDI_NOTE_OFF, note->bMidiValue, 0)))
                WARN("Failed to translate message to MIDI, hr %#lx\n", hr);
        }

        break;
    }

    case DMUS_PMSGT_CURVE:
    {
        DMUS_CURVE_PMSG *curve = (DMUS_CURVE_PMSG *)msg;

        msg->mtTime += curve->nOffset;
        switch (curve->bType)
        {
        case DMUS_CURVET_CCCURVE:
            if (FAILED(hr = performance_send_midi_pmsg(This, msg, DMUS_PMSGF_MUSICTIME | DMUS_PMSGF_TOOL_IMMEDIATE,
                    MIDI_CONTROL_CHANGE, curve->bCCData, curve->nStartValue)))
                WARN("Failed to translate message to MIDI, hr %#lx\n", hr);
            break;
        case DMUS_CURVET_RPNCURVE:
        case DMUS_CURVET_NRPNCURVE:
        case DMUS_CURVET_MATCURVE:
        case DMUS_CURVET_PATCURVE:
        case DMUS_CURVET_PBCURVE:
            FIXME("Unhandled curve type %#x\n", curve->bType);
            break;
        default:
            WARN("Invalid curve type %#x\n", curve->bType);
            break;
        }

        break;
    }

    case DMUS_PMSGT_PATCH:
    {
        DMUS_PATCH_PMSG *patch = (DMUS_PATCH_PMSG *)msg;

        if (FAILED(hr = performance_send_midi_pmsg(This, msg, DMUS_PMSGF_REFTIME | DMUS_PMSGF_MUSICTIME | DMUS_PMSGF_TOOL_IMMEDIATE,
                MIDI_CONTROL_CHANGE, MIDI_CC_BANK_MSB, patch->byMSB)))
            WARN("Failed to translate message to MIDI, hr %#lx\n", hr);

        if (FAILED(hr = performance_send_midi_pmsg(This, msg, DMUS_PMSGF_REFTIME | DMUS_PMSGF_MUSICTIME | DMUS_PMSGF_TOOL_IMMEDIATE,
                MIDI_CONTROL_CHANGE, MIDI_CC_BANK_LSB, patch->byLSB)))
            WARN("Failed to translate message to MIDI, hr %#lx\n", hr);

        if (FAILED(hr = performance_send_midi_pmsg(This, msg, DMUS_PMSGF_REFTIME | DMUS_PMSGF_MUSICTIME | DMUS_PMSGF_TOOL_IMMEDIATE,
                MIDI_PROGRAM_CHANGE, patch->byInstrument, 0)))
            WARN("Failed to translate message to MIDI, hr %#lx\n", hr);

        break;
    }

    case DMUS_PMSGT_NOTIFICATION:
    {
        DMUS_NOTIFICATION_PMSG *notif = (DMUS_NOTIFICATION_PMSG *)msg;
        struct message *previous;
        BOOL enabled = FALSE;

        if (IsEqualGUID(&notif->guidNotificationType, &GUID_NOTIFICATION_PERFORMANCE))
            enabled = This->notification_performance;
        if (IsEqualGUID(&notif->guidNotificationType, &GUID_NOTIFICATION_SEGMENT))
            enabled = This->notification_segment;
        if (!enabled) return DMUS_S_FREE;

        if (msg->dwFlags & DMUS_PMSGF_TOOL_IMMEDIATE)
        {
            /* re-send the message for queueing at the expected time */
            msg->dwFlags &= ~DMUS_PMSGF_TOOL_IMMEDIATE;
            msg->dwFlags |= DMUS_PMSGF_TOOL_ATTIME;

            if (FAILED(hr = IDirectMusicPerformance_SendPMsg(performance, msg)))
            {
                ERR("Failed to send notification message, hr %#lx\n", hr);
                return DMUS_S_FREE;
            }

            return S_OK;
        }

        list_add_tail(&This->notifications, &message->entry);

        /* discard old notification messages */
        do
        {
            previous = LIST_ENTRY(list_head(&This->notifications), struct message, entry);
            if (This->notification_timeout <= 0) break; /* negative values may be used to keep everything */
            if (message->msg.rtTime - previous->msg.rtTime <= This->notification_timeout) break;
            list_remove(&previous->entry);
            list_init(&previous->entry);
        } while (SUCCEEDED(hr = IDirectMusicPerformance_FreePMsg(performance, &previous->msg)));

        SetEvent(This->notification_event);
        return S_OK;
    }

    case DMUS_PMSGT_WAVE: /* WINESKIN: see struct wave_voice_info */
    {
        DMUS_BUFFERDESC desc = {.dwSize = sizeof(desc), .cbBuffer = DMUS_EVENT_SIZE(sizeof(DWORD))};
        DMUS_WAVE_PMSG *wave = (DMUS_WAVE_PMSG *)msg;
        DWORD block_num = msg->dwPChannel / 16;
        struct wine_dmus_voice voice = {0};
        struct channel_block *block = NULL;
        struct wave_voice_info info;
        REFERENCE_TIME latency_time;
        struct wine_rb_entry *entry;
        IDirectMusicBuffer *buffer;
        IDirectMusicPort *port;

        if (!wave_track_get_voice_info(msg->punkUser, &info))
        {
            WARN("Message %p has no wave of a wave track\n", msg);
            break;
        }
        if (FAILED(hr = IDirectMusicPerformance_PChannelInfo(performance, msg->dwPChannel,
                &port, &voice.group, &voice.channel)))
        {
            WARN("Failed to get message port, hr %#lx\n", hr);
            break;
        }
        if (port != info.port)
        {
            WARN("The wave isn't downloaded to the port of PChannel %lu\n", msg->dwPChannel);
            IDirectMusicPort_Release(port);
            break;
        }

        /* the voice that played stops */
        if (wave->bFlags & DMUS_WAVEF_OFF)
        {
            voice.time = msg->rtTime;
            voice.voice_id = msg->dwVoiceID;
            if (FAILED(hr = port_set_property(port, &GUID_WINE_DMUS_PROP_Voice, 1, &voice, sizeof(voice))))
                WARN("Failed to stop voice %lu, hr %#lx\n", voice.voice_id, hr);
            IDirectMusicPort_Release(port);
            break;
        }

        performance_update_latency_time(This, port, &latency_time);
        if (msg->rtTime == -1) msg->rtTime = latency_time;

        /* the voice is of the PChannel, whose volume controller has the audio path's volume as for a MIDI message
           (see performance_set_path_volume()) */
        if ((entry = wine_rb_get(&This->channel_blocks, &block_num)))
            block = WINE_RB_ENTRY_VALUE(entry, struct channel_block, entry);
        if (block)
        {
            struct channel *pchannel = &block->channels[msg->dwPChannel % 16];

            block->used = TRUE;
            if (block->path && path_channel_volume(block->path, pchannel, msg->rtTime) != pchannel->port_volume
                    && SUCCEEDED(IDirectMusic_CreateMusicBuffer(This->dmusic, &desc, &buffer, NULL)))
            {
                pchannel->port_volume = path_channel_volume(block->path, pchannel, msg->rtTime);
                if (SUCCEEDED(IDirectMusicBuffer_PackStructured(buffer, msg->rtTime, voice.group, MIDI_CONTROL_CHANGE
                        | voice.channel | (MIDI_CC_VOLUME << 8) | (pchannel->port_volume << 16))))
                    IDirectMusicPort_PlayBuffer(port, buffer);
                IDirectMusicBuffer_Release(buffer);
            }
        }

        voice.time = msg->rtTime;
        voice.download_id = info.download_id;
        voice.pitch = wave->lPitch;
        voice.volume = wave->lVolume;
        voice.start = wave->rtStartOffset > 0 ? wave->rtStartOffset * info.sample_rate / 10000000 : 0;
        voice.loop_start = info.loop_start;
        voice.loop_end = info.loop_end;
        hr = port_set_property(port, &GUID_WINE_DMUS_PROP_Voice, 0, &voice, sizeof(voice));
        IDirectMusicPort_Release(port);
        if (FAILED(hr))
        {
            WARN("Failed to play wave %lu, hr %#lx\n", info.download_id, hr);
            break;
        }
        This->queue_time = max(This->queue_time, msg->rtTime);

        /* and stops after the wave's duration, a reference time in a message locked to it, else a music time; a wave
           without one plays to its end. The message comes back to stop it, its duration a reference time. */
        if (wave->rtDuration <= 0)
        {
            double length = (double)(info.length - min(voice.start, info.length)) / info.sample_rate;
            wave->rtDuration = length * pow(2, wave->lPitch / -1200.) * 10000000;
        }
        else if (!(msg->dwFlags & DMUS_PMSGF_LOCKTOREFTIME))
        {
            REFERENCE_TIME end_time;

            if (FAILED(IDirectMusicPerformance_MusicToReferenceTime(performance, msg->mtTime + wave->rtDuration,
                    &end_time)))
                end_time = msg->rtTime;
            wave->rtDuration = max(0, end_time - msg->rtTime);
        }

        msg->dwVoiceID = voice.voice_id;
        msg->dwFlags |= DMUS_PMSGF_LOCKTOREFTIME;
        msg->rtTime += wave->rtDuration;
        IDirectMusicPerformance_ReferenceToMusicTime(performance, msg->rtTime, &msg->mtTime);
        wave->bFlags |= DMUS_WAVEF_OFF;
        return DMUS_S_REQUEUE;
    }

    case DMUS_PMSGT_INTERNAL_PATH_VOLUME: /* WINESKIN: see performance_set_path_volume() */
    {
        struct path_channels *path = audiopath_get_channels((IDirectMusicAudioPath *)msg->punkUser);

        if (list_empty(&path->entry) || msg->dwVoiceID != path->serial) return DMUS_S_FREE;
        performance_send_path_volume(This, (IDirectMusicAudioPath *)msg->punkUser, msg->rtTime,
                msg->rtTime >= path->settle_time);
        if (msg->rtTime >= path->settle_time) return DMUS_S_FREE;
        if (msg->rtTime >= path->end_time) msg->rtTime = path->settle_time;
        else msg->rtTime = min(msg->rtTime + 200000, path->end_time);
        return DMUS_S_REQUEUE;
    }

    case DMUS_PMSGT_INTERNAL_SEGMENT_TICK:
        msg->rtTime += 10000000;
        msg->dwFlags &= ~DMUS_PMSGF_MUSICTIME;

        /* re-send the tick message until segment_state_tick returns S_FALSE */
        if (FAILED(hr = segment_state_tick((IDirectMusicSegmentState *)msg->punkUser,
                (IDirectMusicPerformance8 *)performance)))
            ERR("Failed to tick segment state %p, hr %#lx\n", msg->punkUser, hr);
        else if (hr == S_FALSE)
            return DMUS_S_FREE; /* done ticking */
        else if (FAILED(hr = IDirectMusicPerformance_SendPMsg(performance, msg)))
            ERR("Failed to queue tick for segment state %p, hr %#lx\n", msg->punkUser, hr);

        return S_OK;

    case DMUS_PMSGT_INTERNAL_SEGMENT_END:
        /* WINESKIN: a primary segment that plays to its end leaves the PChannels with their controllers reset,
           as a stopped one does (performance_Stop()): a piece that ends with its sustain pedal down */
        if (This->primary_segment && !segment_state_was_stopped((IDirectMusicSegmentState *)msg->punkUser)
                && segment_state_has_segment((IDirectMusicSegmentState *)msg->punkUser, This->primary_segment))
            performance_reset_controllers(This, audiopath_get_channels(segment_state_get_audio_path(
                    (IDirectMusicSegmentState *)msg->punkUser)), msg->mtTime);
        if (FAILED(hr = segment_state_end_play((IDirectMusicSegmentState *)msg->punkUser,
                (IDirectMusicPerformance8 *)performance)))
            WARN("Failed to end segment state %p, hr %#lx\n", msg->punkUser, hr);
        break;

    default:
        FIXME("Unhandled message type %#lx\n", msg->dwType);
        break;
    }

    return DMUS_S_FREE;
}

static HRESULT WINAPI performance_tool_Flush(IDirectMusicTool *iface,
        IDirectMusicPerformance *performance, DMUS_PMSG *msg, REFERENCE_TIME time)
{
    struct performance *This = impl_from_IDirectMusicTool(iface);
    FIXME("(%p, %p, %p, %I64d): stub\n", This, performance, msg, time);
    return E_NOTIMPL;
}

static const IDirectMusicToolVtbl performance_tool_vtbl =
{
    performance_tool_QueryInterface,
    performance_tool_AddRef,
    performance_tool_Release,
    performance_tool_Init,
    performance_tool_GetMsgDeliveryType,
    performance_tool_GetMediaTypeArraySize,
    performance_tool_GetMediaTypes,
    performance_tool_ProcessPMsg,
    performance_tool_Flush,
};

/* for ClassFactory */
HRESULT create_dmperformance(REFIID iid, void **ret_iface)
{
    struct performance *obj;
    HRESULT hr;

    TRACE("(%s, %p)\n", debugstr_guid(iid), ret_iface);

    *ret_iface = NULL;
    if (!(obj = calloc(1, sizeof(*obj)))) return E_OUTOFMEMORY;
    obj->IDirectMusicPerformance8_iface.lpVtbl = &performance_vtbl;
    obj->IDirectMusicGraph_iface.lpVtbl = &performance_graph_vtbl;
    obj->IDirectMusicTool_iface.lpVtbl = &performance_tool_vtbl;
    obj->ref = 1;
    obj->fMasterTempo = 1.0f;
    obj->tempo_changes[0].base = obj->tempo_changes[0].tempo = 120.0; /* WINESKIN: see performance_set_tempo() */
    obj->tempo_change_count = 1;

    obj->pDefaultPath = NULL;
    InitializeCriticalSectionEx(&obj->safe, 0, RTL_CRITICAL_SECTION_FLAG_FORCE_DEBUG_INFO);
    obj->safe.DebugInfo->Spare[0] = (DWORD_PTR)(__FILE__ ": performance->safe");
    wine_rb_init(&obj->channel_blocks, channel_block_compare);

    list_init(&obj->messages);
    list_init(&obj->notifications);
    list_init(&obj->audio_paths); /* WINESKIN */
    list_init(&obj->shared_buffers); /* WINESKIN */

    obj->latency_offset = 50;
    obj->dwBumperLength =   50; /* 50 ms default */
    obj->dwPrepareTime  = 1000; /* 1000 ms default */

    hr = IDirectMusicPerformance8_QueryInterface(&obj->IDirectMusicPerformance8_iface, iid, ret_iface);
    IDirectMusicPerformance8_Release(&obj->IDirectMusicPerformance8_iface);
    return hr;
}

static inline struct performance *unsafe_impl_from_IDirectMusicPerformance8(IDirectMusicPerformance8 *iface)
{
    if (iface->lpVtbl != &performance_vtbl) return NULL;
    return CONTAINING_RECORD(iface, struct performance, IDirectMusicPerformance8_iface);
}

HRESULT performance_get_dsound(IDirectMusicPerformance8 *iface, IDirectSound **dsound)
{
    struct performance *This = unsafe_impl_from_IDirectMusicPerformance8(iface);
    if (!This || !(*dsound = This->dsound)) return E_FAIL;
    IDirectSound_AddRef(*dsound);
    return S_OK;
}
