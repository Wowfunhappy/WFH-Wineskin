/*
 * Copyright (C) 2003-2004 Rok Mandeljc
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

WINE_DEFAULT_DEBUG_CHANNEL(dmime);

static DWORD next_track_id;

/* WINESKIN: the segment states of performances, for the audio path that a message of a track plays on */
static struct list segment_states = LIST_INIT(segment_states);
static CRITICAL_SECTION segment_states_cs;
static CRITICAL_SECTION_DEBUG segment_states_cs_debug =
{
    0, 0, &segment_states_cs,
    { &segment_states_cs_debug.ProcessLocksList, &segment_states_cs_debug.ProcessLocksList },
      0, 0, { (DWORD_PTR)(__FILE__ ": segment_states_cs") }
};
static CRITICAL_SECTION segment_states_cs = { &segment_states_cs_debug, -1, 0, 0, 0, 0 };

struct track_entry
{
    struct list entry;

    IDirectMusicTrack *track;
    void *state_data;
    DWORD track_id;
    DWORD config; /* WINESKIN: the track's configuration flags in the segment (DMUS_TRACKCONFIG_*) */
};

static void track_entry_destroy(struct track_entry *entry)
{
    HRESULT hr;

    if (FAILED(hr = IDirectMusicTrack_EndPlay(entry->track, entry->state_data)))
        WARN("track %p EndPlay failed, hr %#lx\n", entry->track, hr);

    IDirectMusicTrack_Release(entry->track);
    free(entry);
}

struct segment_state
{
    IDirectMusicSegmentState8 IDirectMusicSegmentState8_iface;
    IDirectMusicGraph IDirectMusicGraph_iface;
    LONG ref;

    IDirectMusicGraph *parent_graph;
    IDirectMusicSegment *segment;
    MUSIC_TIME start_time;
    MUSIC_TIME start_point;
    MUSIC_TIME length;
    MUSIC_TIME loop_start;
    MUSIC_TIME loop_end;
    MUSIC_TIME actual_start_time;
    MUSIC_TIME end_point;
    MUSIC_TIME played;
    BOOL stopped; /* WINESKIN: see segment_state_is_playing() */
    MUSIC_TIME tempo_played; /* WINESKIN: see segment_state_play_tempo() */

    BOOL auto_download;
    DWORD repeats, actual_repeats;
    DWORD track_flags;

    struct list tracks;

    struct list entry; /* WINESKIN: in segment_states */
    IDirectMusicAudioPath *audio_path; /* WINESKIN: the path the segment plays on, or NULL */
};

static inline struct segment_state *impl_from_IDirectMusicSegmentState8(IDirectMusicSegmentState8 *iface)
{
    return CONTAINING_RECORD(iface, struct segment_state, IDirectMusicSegmentState8_iface);
}

static HRESULT WINAPI segment_state_QueryInterface(IDirectMusicSegmentState8 *iface, REFIID riid, void **ppobj)
{
    struct segment_state *This = impl_from_IDirectMusicSegmentState8(iface);

    TRACE("(%p, %s, %p)\n", This, debugstr_dmguid(riid), ppobj);

    if (!ppobj)
        return E_POINTER;

    *ppobj = NULL;

    if (IsEqualIID(riid, &IID_IUnknown) ||
        IsEqualIID(riid, &IID_IDirectMusicSegmentState) ||
        IsEqualIID(riid, &IID_IDirectMusicSegmentState8))
    {
        IDirectMusicSegmentState8_AddRef(iface);
        *ppobj = &This->IDirectMusicSegmentState8_iface;
        return S_OK;
    }
    if (IsEqualIID(riid, &IID_IDirectMusicGraph))
    {
        IDirectMusicSegmentState8_AddRef(iface);
        *ppobj = &This->IDirectMusicGraph_iface;
        return S_OK;
    }
    WARN("(%p, %s, %p): not found\n", This, debugstr_dmguid(riid), ppobj);
    return E_NOINTERFACE;
}

static ULONG WINAPI segment_state_AddRef(IDirectMusicSegmentState8 *iface)
{
    struct segment_state *This = impl_from_IDirectMusicSegmentState8(iface);
    ULONG ref = InterlockedIncrement(&This->ref);

    TRACE("(%p): %ld\n", This, ref);

    return ref;
}

static ULONG WINAPI segment_state_Release(IDirectMusicSegmentState8 *iface)
{
    struct segment_state *This = impl_from_IDirectMusicSegmentState8(iface);
    ULONG ref = InterlockedDecrement(&This->ref);

    TRACE("(%p): %ld\n", This, ref);

    if (!ref)
    {
        EnterCriticalSection(&segment_states_cs); /* WINESKIN */
        list_remove(&This->entry);
        LeaveCriticalSection(&segment_states_cs);

        segment_state_end_play((IDirectMusicSegmentState *)iface, NULL);
        if (This->audio_path) IDirectMusicAudioPath_Release(This->audio_path); /* WINESKIN */
        if (This->segment) IDirectMusicSegment_Release(This->segment);
        if (This->parent_graph) IDirectMusicGraph_Release(This->parent_graph);
        free(This);
    }

    return ref;
}

static HRESULT WINAPI segment_state_GetRepeats(IDirectMusicSegmentState8 *iface, DWORD *repeats)
{
    struct segment_state *This = impl_from_IDirectMusicSegmentState8(iface);
    TRACE("(%p, %p)\n", This, repeats);
    *repeats = This->repeats;
    return S_OK;
}

static HRESULT WINAPI segment_state_GetSegment(IDirectMusicSegmentState8 *iface, IDirectMusicSegment **segment)
{
    struct segment_state *This = impl_from_IDirectMusicSegmentState8(iface);

    TRACE("(%p, %p)\n", This, segment);

    if (!(*segment = This->segment)) return DMUS_E_NOT_FOUND;

    IDirectMusicSegment_AddRef(This->segment);
    return S_OK;
}

static HRESULT WINAPI segment_state_GetStartTime(IDirectMusicSegmentState8 *iface, MUSIC_TIME *start_time)
{
    struct segment_state *This = impl_from_IDirectMusicSegmentState8(iface);

    TRACE("(%p, %p)\n", This, start_time);

    *start_time = This->start_time;
    return S_OK;
}

static HRESULT WINAPI segment_state_GetSeek(IDirectMusicSegmentState8 *iface, MUSIC_TIME *seek_time)
{
    struct segment_state *This = impl_from_IDirectMusicSegmentState8(iface);
    FIXME("(%p, %p): semi-stub\n", This, seek_time);
    *seek_time = 0;
    return S_OK;
}

static HRESULT WINAPI segment_state_GetStartPoint(IDirectMusicSegmentState8 *iface, MUSIC_TIME *start_point)
{
    struct segment_state *This = impl_from_IDirectMusicSegmentState8(iface);

    TRACE("(%p, %p)\n", This, start_point);

    *start_point = This->start_point;
    return S_OK;
}

static HRESULT WINAPI segment_state_SetTrackConfig(IDirectMusicSegmentState8 *iface,
        REFGUID rguidTrackClassID, DWORD dwGroupBits, DWORD dwIndex, DWORD dwFlagsOn, DWORD dwFlagsOff)
{
    struct segment_state *This = impl_from_IDirectMusicSegmentState8(iface);
    FIXME("(%p, %s, %ld, %ld, %ld, %ld): stub\n", This, debugstr_dmguid(rguidTrackClassID), dwGroupBits, dwIndex, dwFlagsOn, dwFlagsOff);
    return S_OK;
}

static HRESULT WINAPI segment_state_GetObjectInPath(IDirectMusicSegmentState8 *iface, DWORD dwPChannel,
        DWORD dwStage, DWORD dwBuffer, REFGUID guidObject, DWORD dwIndex, REFGUID iidInterface, void **ppObject)
{
    struct segment_state *This = impl_from_IDirectMusicSegmentState8(iface);
    TRACE("(%p, %ld, %ld, %ld, %s, %ld, %s, %p)\n", This, dwPChannel, dwStage, dwBuffer, debugstr_dmguid(guidObject), dwIndex, debugstr_dmguid(iidInterface), ppObject);

    /* WINESKIN: the objects are those of the audio path the segment plays on */
    if (!ppObject) return E_POINTER;
    *ppObject = NULL;
    if (!This->audio_path) return DMUS_E_NOT_FOUND;
    return IDirectMusicAudioPath_GetObjectInPath(This->audio_path, dwPChannel, dwStage, dwBuffer, guidObject,
            dwIndex, iidInterface, ppObject);
}

static const IDirectMusicSegmentState8Vtbl segment_state_vtbl =
{
    segment_state_QueryInterface,
    segment_state_AddRef,
    segment_state_Release,
    segment_state_GetRepeats,
    segment_state_GetSegment,
    segment_state_GetStartTime,
    segment_state_GetSeek,
    segment_state_GetStartPoint,
    segment_state_SetTrackConfig,
    segment_state_GetObjectInPath,
};

static inline struct segment_state *impl_from_IDirectMusicGraph(IDirectMusicGraph *iface)
{
    return CONTAINING_RECORD(iface, struct segment_state, IDirectMusicGraph_iface);
}

static HRESULT WINAPI segment_state_graph_QueryInterface(IDirectMusicGraph *iface, REFIID riid, void **ret_iface)
{
    struct segment_state *This = impl_from_IDirectMusicGraph(iface);
    return IDirectMusicSegmentState8_QueryInterface(&This->IDirectMusicSegmentState8_iface, riid, ret_iface);
}

static ULONG WINAPI segment_state_graph_AddRef(IDirectMusicGraph *iface)
{
    struct segment_state *This = impl_from_IDirectMusicGraph(iface);
    return IDirectMusicSegmentState8_AddRef(&This->IDirectMusicSegmentState8_iface);
}

static ULONG WINAPI segment_state_graph_Release(IDirectMusicGraph *iface)
{
    struct segment_state *This = impl_from_IDirectMusicGraph(iface);
    return IDirectMusicSegmentState8_Release(&This->IDirectMusicSegmentState8_iface);
}

static HRESULT WINAPI segment_state_graph_StampPMsg(IDirectMusicGraph *iface, DMUS_PMSG *msg)
{
    struct segment_state *This = impl_from_IDirectMusicGraph(iface);

    TRACE("(%p, %p)\n", This, msg);

    return IDirectMusicGraph_StampPMsg(This->parent_graph, msg);
}

static HRESULT WINAPI segment_state_graph_InsertTool(IDirectMusicGraph *iface, IDirectMusicTool *tool,
        DWORD *channels, DWORD channels_count, LONG index)
{
    struct segment_state *This = impl_from_IDirectMusicGraph(iface);
    TRACE("(%p, %p, %p, %lu, %ld)\n", This, tool, channels, channels_count, index);
    return E_NOTIMPL;
}

static HRESULT WINAPI segment_state_graph_GetTool(IDirectMusicGraph *iface, DWORD index, IDirectMusicTool **tool)
{
    struct segment_state *This = impl_from_IDirectMusicGraph(iface);
    TRACE("(%p, %lu, %p)\n", This, index, tool);
    return E_NOTIMPL;
}

static HRESULT WINAPI segment_state_graph_RemoveTool(IDirectMusicGraph *iface, IDirectMusicTool *tool)
{
    struct segment_state *This = impl_from_IDirectMusicGraph(iface);
    TRACE("(%p, %p)\n", This, tool);
    return E_NOTIMPL;
}

static const IDirectMusicGraphVtbl segment_state_graph_vtbl =
{
    segment_state_graph_QueryInterface,
    segment_state_graph_AddRef,
    segment_state_graph_Release,
    segment_state_graph_StampPMsg,
    segment_state_graph_InsertTool,
    segment_state_graph_GetTool,
    segment_state_graph_RemoveTool,
};

/* for ClassFactory */
HRESULT create_dmsegmentstate(REFIID riid, void **ret_iface)
{
    struct segment_state *obj;
    HRESULT hr;

    *ret_iface = NULL;
    if (!(obj = calloc(1, sizeof(*obj)))) return E_OUTOFMEMORY;
    obj->IDirectMusicSegmentState8_iface.lpVtbl = &segment_state_vtbl;
    obj->IDirectMusicGraph_iface.lpVtbl = &segment_state_graph_vtbl;
    obj->ref = 1;
    obj->start_time = -1;
    obj->tempo_played = INT_MIN; /* WINESKIN */
    list_init(&obj->tracks);
    list_init(&obj->entry); /* WINESKIN */

    TRACE("Created IDirectMusicSegmentState %p\n", obj);
    hr = IDirectMusicSegmentState8_QueryInterface(&obj->IDirectMusicSegmentState8_iface, riid, ret_iface);
    IDirectMusicSegmentState8_Release(&obj->IDirectMusicSegmentState8_iface);
    return hr;
}

/* WINESKIN: sets the music times the segment plays at, start_time or as soon as possible (0) */
static HRESULT segment_state_set_start_time(struct segment_state *This, IDirectMusicPerformance8 *performance,
        MUSIC_TIME start_time)
{
    REFERENCE_TIME rt_length, time;
    HRESULT hr;

    if (!start_time && FAILED(hr = performance_get_start_time(performance, &start_time))) return hr;
    This->start_time = start_time;

    if (FAILED(hr = IDirectMusicSegment_GetStartPoint(This->segment, &This->start_point))) return hr;
    if (FAILED(hr = IDirectMusicSegment_GetLength(This->segment, &This->length))) return hr;
    if (FAILED(hr = IDirectMusicSegment_GetLoopPoints(This->segment, &This->loop_start, &This->loop_end))) return hr;
    if (FAILED(hr = IDirectMusicSegment_GetRepeats(This->segment, &This->repeats))) return hr;

    if (S_OK == segment_get_rt_length(This->segment, &rt_length))
    {
        if (FAILED(hr = IDirectMusicPerformance8_MusicToReferenceTime(performance, start_time, &time))) return hr;
        if (FAILED(hr = IDirectMusicPerformance8_ReferenceToMusicTime(performance, time + rt_length, &This->end_point)))
            return hr;
        This->end_point -= start_time;
    }
    else
    {
        This->end_point = This->repeats && This->loop_end ? This->loop_end : This->length;
        This->played = This->start_point;
    }
    This->actual_start_time = start_time - This->played;
    This->actual_repeats = This->repeats;

    return S_OK;
}

HRESULT segment_state_create(IDirectMusicSegment *segment, MUSIC_TIME start_time,
        IDirectMusicPerformance8 *performance, IDirectMusicAudioPath *audio_path, IDirectMusicSegmentState **ret_iface)
{
    IDirectMusicSegmentState *iface;
    struct segment_state *This;
    IDirectMusicTrack *track;
    HRESULT hr;
    UINT i;

    TRACE("(%p, %lu, %p, %p)\n", segment, start_time, audio_path, ret_iface);

    if (FAILED(hr = create_dmsegmentstate(&IID_IDirectMusicSegmentState, (void **)&iface))) return hr;
    This = impl_from_IDirectMusicSegmentState8((IDirectMusicSegmentState8 *)iface);

    This->segment = segment;
    IDirectMusicSegment_AddRef(This->segment);
    if ((This->audio_path = audio_path)) IDirectMusicAudioPath_AddRef(This->audio_path); /* WINESKIN */

    hr = IDirectMusicPerformance8_QueryInterface(performance, &IID_IDirectMusicGraph, (void **)&This->parent_graph);

    if (SUCCEEDED(hr) &&
        SUCCEEDED(hr = IDirectMusicPerformance8_GetGlobalParam(performance, &GUID_PerfAutoDownload,
            &This->auto_download, sizeof(This->auto_download))) && This->auto_download)
        hr = IDirectMusicSegment_SetParam(segment, &GUID_DownloadToAudioPath, -1,
                    DMUS_SEG_ALLTRACKS, 0, performance);

    for (i = 0; SUCCEEDED(hr); i++)
    {
        DWORD track_id = ++next_track_id;
        struct track_entry *entry;

        if ((hr = IDirectMusicSegment_GetTrack(segment, &GUID_NULL, -1, i, &track)) != S_OK)
        {
            if (hr == DMUS_E_NOT_FOUND) hr = S_OK;
            break;
        }

        if (!(entry = malloc(sizeof(*entry))))
            hr = E_OUTOFMEMORY;
        else if (SUCCEEDED(hr = IDirectMusicTrack_InitPlay(track, iface, (IDirectMusicPerformance *)performance,
                &entry->state_data, track_id, 0)))
        {
            entry->track = track;
            entry->track_id = track_id;
            entry->config = segment_get_track_config(segment, track); /* WINESKIN */
            list_add_tail(&This->tracks, &entry->entry);
        }

        if (FAILED(hr))
        {
            WARN("Failed to initialize track %p, hr %#lx\n", track, hr);
            IDirectMusicTrack_Release(track);
            free(entry);
        }
    }

    /* WINESKIN: the instruments are downloaded by now, which takes a while: "as soon as possible" is from here */
    if (SUCCEEDED(hr)) hr = segment_state_set_start_time(This, performance, start_time);

    if (SUCCEEDED(hr))
    {
        EnterCriticalSection(&segment_states_cs); /* WINESKIN */
        list_add_tail(&segment_states, &This->entry);
        LeaveCriticalSection(&segment_states_cs);

        *ret_iface = iface;
    }
    else
        IDirectMusicSegmentState_Release(iface);

    return hr;
}

/* WINESKIN: the tempo changes of the segment from music time start to end go to the performance's tempo
 * map at their music times, when the segment is the control or primary segment; a part played gives the
 * changes to the end of the segment, as the conversions of later times follow them before they play (the
 * tempo track test), each once per repeat */
static void segment_state_play_tempo(struct segment_state *This, IDirectMusicPerformance8 *performance,
        MUSIC_TIME start, MUSIC_TIME end)
{
    MUSIC_TIME time = start, next;
    DMUS_TEMPO_PARAM param;

    if (!performance_is_tempo_segment(performance, This->segment)) return;

    while (time <= end)
    {
        if (FAILED(IDirectMusicSegment_GetParam(This->segment, &GUID_TempoParam, -1, DMUS_SEG_ALLTRACKS,
                time, &next, &param)))
            break;
        /* a tempo applies from the time the track gives it at, as the tempo of a later time (mtTime > 0)
           applies when that time comes */
        if (param.mtTime <= 0 && This->actual_start_time + time > This->tempo_played)
        {
            This->tempo_played = This->actual_start_time + time;
            performance_set_tempo(performance, This->tempo_played, param.dblTempo);
        }
        if (!next || time + next >= end) break;
        time += next;
    }
}

static HRESULT segment_state_play_until(struct segment_state *This, IDirectMusicPerformance8 *performance,
        MUSIC_TIME end_time, DWORD track_flags)
{
    IDirectMusicSegmentState *iface = (IDirectMusicSegmentState *)&This->IDirectMusicSegmentState8_iface;
    struct track_entry *entry;
    HRESULT hr = S_OK;
    MUSIC_TIME played;

    played = min(end_time - This->actual_start_time, This->end_point);

    segment_state_play_tempo(This, performance, This->played, This->end_point); /* WINESKIN */

    LIST_FOR_EACH_ENTRY(entry, &This->tracks, struct track_entry, entry)
    {
        IDirectMusicTrack8 *track8;
        REFERENCE_TIME offset, start, end;

        /* WINESKIN: a track that plays in clock time (DMUS_TRACKCONFIG_PLAY_CLOCKTIME) gets the stretch as
           reference times from the start of the segment, whose reference time is its offset; one that can't
           (E_NOTIMPL) plays in music time */
        if ((entry->config & DMUS_TRACKCONFIG_PLAY_CLOCKTIME)
                && SUCCEEDED(IDirectMusicPerformance8_MusicToReferenceTime(performance, This->actual_start_time, &offset))
                && SUCCEEDED(IDirectMusicPerformance8_MusicToReferenceTime(performance,
                        This->actual_start_time + This->played, &start))
                && SUCCEEDED(IDirectMusicPerformance8_MusicToReferenceTime(performance,
                        This->actual_start_time + played, &end))
                && SUCCEEDED(IDirectMusicTrack_QueryInterface(entry->track, &IID_IDirectMusicTrack8, (void **)&track8)))
        {
            hr = IDirectMusicTrack8_PlayEx(track8, entry->state_data, start - offset, end - offset, offset,
                    track_flags | DMUS_TRACKF_CLOCK, (IDirectMusicPerformance *)performance, iface, entry->track_id);
            IDirectMusicTrack8_Release(track8);
            if (SUCCEEDED(hr)) continue;
            if (hr != E_NOTIMPL)
            {
                WARN("Failed to play track %p, hr %#lx\n", entry->track, hr);
                break;
            }
        }

        if (FAILED(hr = IDirectMusicTrack_Play(entry->track, entry->state_data,
                This->played, played,
                This->actual_start_time, track_flags, (IDirectMusicPerformance *)performance,
                iface, entry->track_id)))
        {
            WARN("Failed to play track %p, hr %#lx\n", entry->track, hr);
            break;
        }
    }

    This->played = played;
    This->track_flags &= ~(DMUS_TRACKF_START|DMUS_TRACKF_DIRTY);
    if (This->played >= This->end_point) return S_FALSE;
    return S_OK;
}

static HRESULT segment_state_play_chunk(struct segment_state *This, IDirectMusicPerformance8 *performance,
        REFERENCE_TIME duration)
{
    IDirectMusicSegmentState *iface = (IDirectMusicSegmentState *)&This->IDirectMusicSegmentState8_iface;
    REFERENCE_TIME rt_length;
    MUSIC_TIME next_time;
    REFERENCE_TIME time;
    HRESULT hr;

    if (FAILED(hr = IDirectMusicPerformance8_MusicToReferenceTime(performance,
            This->actual_start_time + This->played, &time)))
        return hr;
    if (FAILED(hr = IDirectMusicPerformance8_ReferenceToMusicTime(performance,
            time + duration, &next_time)))
        return hr;

    while ((hr = segment_state_play_until(This, performance, next_time, This->track_flags)) == S_FALSE)
    {
        if (!This->actual_repeats)
        {
            MUSIC_TIME end_time = This->actual_start_time + This->played;

            if (FAILED(hr = performance_send_segment_end(performance, end_time, iface, FALSE)))
            {
                ERR("Failed to send segment end, hr %#lx\n", hr);
                return hr;
            }

            return S_FALSE;
        }

        This->actual_repeats--;
        This->actual_start_time += This->end_point;
        if (S_OK == segment_get_rt_length(This->segment, &rt_length))
        {
            IDirectMusicPerformance8_MusicToReferenceTime(performance, This->actual_start_time, &time);
            IDirectMusicPerformance8_ReferenceToMusicTime(performance, time + rt_length, &This->end_point);
            This->end_point -= This->actual_start_time;
            This->played = 0;
        }
        else
        {
            This->end_point = This->actual_repeats && This->loop_end ? This->loop_end : This->length;
            This->played = This->loop_start;
        }
        This->actual_start_time -= This->played;
        This->track_flags |= DMUS_TRACKF_LOOP | DMUS_TRACKF_SEEK;

        if (next_time <= This->actual_start_time || This->end_point <= 0) break;
    }

    return S_OK;
}

HRESULT segment_state_play(IDirectMusicSegmentState *iface, IDirectMusicPerformance8 *performance)
{
    struct segment_state *This = impl_from_IDirectMusicSegmentState8((IDirectMusicSegmentState8 *)iface);
    HRESULT hr;

    TRACE("%p %p\n", iface, performance);

    if (FAILED(hr = performance_send_segment_start(performance, This->actual_start_time, iface)))
    {
        ERR("Failed to send segment start, hr %#lx\n", hr);
        return hr;
    }

    This->track_flags = DMUS_TRACKF_START | DMUS_TRACKF_SEEK | DMUS_TRACKF_DIRTY;
    if (FAILED(hr = segment_state_play_chunk(This, performance, 10000000)))
        return hr;

    if (hr == S_FALSE) return S_OK;
    return performance_send_segment_tick(performance, This->actual_start_time, iface);
}

HRESULT segment_state_tick(IDirectMusicSegmentState *iface, IDirectMusicPerformance8 *performance)
{
    struct segment_state *This = impl_from_IDirectMusicSegmentState8((IDirectMusicSegmentState8 *)iface);

    TRACE("%p %p\n", iface, performance);

    return segment_state_play_chunk(This, performance, 10000000);
}

HRESULT segment_state_stop(IDirectMusicSegmentState *iface, IDirectMusicPerformance8 *performance)
{
    struct segment_state *This = impl_from_IDirectMusicSegmentState8((IDirectMusicSegmentState8 *)iface);

    TRACE("%p %p\n", iface, performance);

    This->played = This->end_point;
    This->stopped = TRUE; /* WINESKIN */
    return performance_send_segment_end(performance, This->actual_start_time + This->played, iface, TRUE);
}

HRESULT segment_state_end_play(IDirectMusicSegmentState *iface, IDirectMusicPerformance8 *performance)
{
    struct segment_state *This = impl_from_IDirectMusicSegmentState8((IDirectMusicSegmentState8 *)iface);
    struct list tracks = LIST_INIT(tracks); /* WINESKIN */
    struct track_entry *entry, *next;
    HRESULT hr;

    EnterCriticalSection(&segment_states_cs); /* WINESKIN */
    list_move_tail(&tracks, &This->tracks);
    LeaveCriticalSection(&segment_states_cs);

    LIST_FOR_EACH_ENTRY_SAFE(entry, next, &tracks, struct track_entry, entry)
    {
        list_remove(&entry->entry);
        track_entry_destroy(entry);
    }

    if (performance && This->auto_download && FAILED(hr = IDirectMusicSegment_SetParam(This->segment,
            &GUID_UnloadFromAudioPath, -1, DMUS_SEG_ALLTRACKS, 0, performance)))
        ERR("Failed to unload segment from performance, hr %#lx\n", hr);

    return S_OK;
}

/* WINESKIN: whether the segment state has more to play: not stopped, with repeats left or a part of the
 * segment not yet queued (a state whose last part is queued counts as done, as native doesn't abort it) */
BOOL segment_state_is_playing(IDirectMusicSegmentState *iface)
{
    struct segment_state *This = impl_from_IDirectMusicSegmentState8((IDirectMusicSegmentState8 *)iface);
    return !This->stopped && (This->actual_repeats || This->played < This->end_point);
}

/* WINESKIN: whether the segment state was stopped (Stop, StopEx) rather than played to its end */
BOOL segment_state_was_stopped(IDirectMusicSegmentState *iface)
{
    struct segment_state *This = impl_from_IDirectMusicSegmentState8((IDirectMusicSegmentState8 *)iface);
    return This->stopped;
}

BOOL segment_state_has_segment(IDirectMusicSegmentState *iface, IDirectMusicSegment *segment)
{
    struct segment_state *This = impl_from_IDirectMusicSegmentState8((IDirectMusicSegmentState8 *)iface);
    return !segment || This->segment == segment;
}

BOOL segment_state_has_track(IDirectMusicSegmentState *iface, DWORD track_id)
{
    struct segment_state *This = impl_from_IDirectMusicSegmentState8((IDirectMusicSegmentState8 *)iface);
    struct track_entry *entry;

    LIST_FOR_EACH_ENTRY(entry, &This->tracks, struct track_entry, entry)
        if (entry->track_id == track_id) return TRUE;

    return FALSE;
}

/* WINESKIN: the audio path the segment plays on, or NULL (also for a segment state that isn't of this module),
 * without a reference */
IDirectMusicAudioPath *segment_state_get_audio_path(IDirectMusicSegmentState *iface)
{
    if (!iface || iface->lpVtbl != (void *)&segment_state_vtbl) return NULL;
    return impl_from_IDirectMusicSegmentState8((IDirectMusicSegmentState8 *)iface)->audio_path;
}

/* WINESKIN: a track's messages name the PChannels of the audio path the track's segment plays on */
void segment_states_convert_pchannel(DWORD track_id, DWORD *pchannel)
{
    struct segment_state *state;

    EnterCriticalSection(&segment_states_cs);
    LIST_FOR_EACH_ENTRY(state, &segment_states, struct segment_state, entry)
    {
        struct path_channels *path = audiopath_get_channels(state->audio_path);

        if (!path || !segment_state_has_track((IDirectMusicSegmentState *)&state->IDirectMusicSegmentState8_iface, track_id))
            continue;
        if (!list_empty(&path->entry) && *pchannel < path->count) *pchannel += path->base;
        break;
    }
    LeaveCriticalSection(&segment_states_cs);
}
