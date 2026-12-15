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

#include <math.h>
#include "dmime_private.h"
#include "dmusic_wave.h"

WINE_DEFAULT_DEBUG_CHANNEL(dmime);

struct wave_item {
    struct list entry;
    DMUS_IO_WAVE_ITEM_HEADER header;
    IDirectMusicObject *object;
};

struct wave_part {
    struct list entry;
    DMUS_IO_WAVE_PART_HEADER header;
    struct list items;
    /* WINESKIN: the variation the part played last (-1 before its first), and those played since the row began
     * (DMUS_VARIATIONT_RANDOM_ROW); see wave_track_InitPlay() */
    int last_variation;
    DWORD row;
};

/* WINESKIN: a play of the track: the variation each part plays, in the order of the parts; -1 plays every item */
struct wave_track_state
{
    unsigned int count;
    int variations[];
};

/* WINESKIN: a wave of the track downloaded to a port, counted once for each download of the track that has it there */
struct wave_download
{
    struct list entry;
    IDirectMusicObject *wave;
    IDirectMusicPort *port;
    DWORD id;
    UINT count;
    UINT serial; /* of the last download or unload that counted it */
};

struct wave_track
{
    IDirectMusicTrack8 IDirectMusicTrack8_iface;
    struct dmobject dmobj;  /* IPersistStream only */
    LONG ref;
    DMUS_IO_WAVE_TRACK_HEADER header;
    struct list parts;
    /* WINESKIN: the waves downloaded to ports, see wave_track_download() */
    CRITICAL_SECTION cs;
    struct list downloads;
    UINT serial;
};

/* WINESKIN: what a wave message plays, its punkUser: a wave downloaded to a port, see struct wave_voice_info */
struct wave_voice
{
    IUnknown IUnknown_iface;
    LONG ref;
    struct wave_voice_info info;
};

static inline struct wave_voice *impl_from_IUnknown(IUnknown *iface)
{
    return CONTAINING_RECORD(iface, struct wave_voice, IUnknown_iface);
}

static HRESULT WINAPI wave_voice_QueryInterface(IUnknown *iface, REFIID riid, void **ret_iface)
{
    TRACE("(%p, %s, %p)\n", iface, debugstr_dmguid(riid), ret_iface);

    if (IsEqualIID(riid, &IID_IUnknown))
    {
        IUnknown_AddRef(iface);
        *ret_iface = iface;
        return S_OK;
    }

    *ret_iface = NULL;
    return E_NOINTERFACE;
}

static ULONG WINAPI wave_voice_AddRef(IUnknown *iface)
{
    struct wave_voice *This = impl_from_IUnknown(iface);
    return InterlockedIncrement(&This->ref);
}

static ULONG WINAPI wave_voice_Release(IUnknown *iface)
{
    struct wave_voice *This = impl_from_IUnknown(iface);
    ULONG ref = InterlockedDecrement(&This->ref);

    if (!ref)
    {
        IDirectMusicPort_Release(This->info.port);
        free(This);
    }

    return ref;
}

static const IUnknownVtbl wave_voice_vtbl =
{
    wave_voice_QueryInterface,
    wave_voice_AddRef,
    wave_voice_Release,
};

/* WINESKIN: see struct wave_voice_info */
BOOL wave_track_get_voice_info(IUnknown *iface, struct wave_voice_info *info)
{
    if (!iface || iface->lpVtbl != &wave_voice_vtbl) return FALSE;
    *info = impl_from_IUnknown(iface)->info;
    return TRUE;
}

/* struct wave_track IDirectMusicTrack8 part: */
static inline struct wave_track *impl_from_IDirectMusicTrack8(IDirectMusicTrack8 *iface)
{
    return CONTAINING_RECORD(iface, struct wave_track, IDirectMusicTrack8_iface);
}

static inline struct wave_track *impl_from_IPersistStream(IPersistStream *iface)
{
    return CONTAINING_RECORD(iface, struct wave_track, dmobj.IPersistStream_iface);
}

static HRESULT WINAPI wave_track_QueryInterface(IDirectMusicTrack8 *iface, REFIID riid,
        void **ret_iface)
{
    struct wave_track *This = impl_from_IDirectMusicTrack8(iface);

    TRACE("(%p, %s, %p)\n", This, debugstr_dmguid(riid), ret_iface);

    *ret_iface = NULL;

    if (IsEqualIID(riid, &IID_IUnknown) || IsEqualIID(riid, &IID_IDirectMusicTrack) ||
            IsEqualIID(riid, &IID_IDirectMusicTrack8))
        *ret_iface = iface;
    else if (IsEqualIID(riid, &IID_IPersistStream))
        *ret_iface = &This->dmobj.IPersistStream_iface;
    else {
        WARN("(%p, %s, %p): not found\n", This, debugstr_dmguid(riid), ret_iface);
        return E_NOINTERFACE;
    }

    IUnknown_AddRef((IUnknown*)*ret_iface);
    return S_OK;
}

/* WINESKIN: unloads a wave from its port */
static void wave_download_destroy(struct wave_download *download)
{
    IDirectMusicPortDownload *port_download;
    IDirectMusicDownload *buffer;
    HRESULT hr;

    TRACE("wave %p port %p id %lu\n", download->wave, download->port, download->id);

    if (FAILED(hr = IDirectMusicPort_QueryInterface(download->port, &IID_IDirectMusicPortDownload,
            (void **)&port_download)))
        WARN("Failed to get the download interface of port %p, hr %#lx\n", download->port, hr);
    else
    {
        if (FAILED(hr = IDirectMusicPortDownload_GetBuffer(port_download, download->id, &buffer)))
            WARN("Failed to get the download of wave %lu, hr %#lx\n", download->id, hr);
        else
        {
            if (FAILED(hr = IDirectMusicPortDownload_Unload(port_download, buffer)))
                WARN("Failed to unload wave %lu, hr %#lx\n", download->id, hr);
            IDirectMusicDownload_Release(buffer);
        }
        IDirectMusicPortDownload_Release(port_download);
    }

    list_remove(&download->entry);
    IDirectMusicPort_Release(download->port);
    IDirectMusicObject_Release(download->wave);
    free(download);
}

static struct wave_download *wave_track_find_download(struct wave_track *This, IDirectMusicObject *wave,
        IDirectMusicPort *port)
{
    struct wave_download *download;

    LIST_FOR_EACH_ENTRY(download, &This->downloads, struct wave_download, entry)
        if (download->wave == wave && download->port == port) return download;
    return NULL;
}

/* WINESKIN: the port of a PChannel of an audio path, or of the performance if audio_path is NULL (as
 * segment_states_convert_pchannel() converts the PChannels of a track's messages) */
static HRESULT get_pchannel_port(IDirectMusicPerformance *performance, IDirectMusicAudioPath *audio_path,
        DWORD pchannel, IDirectMusicPort **port)
{
    struct path_channels *path = audiopath_get_channels(audio_path);

    if (path && !list_empty(&path->entry) && pchannel < path->count) pchannel += path->base;
    return IDirectMusicPerformance_PChannelInfo(performance, pchannel, port, NULL, NULL);
}

static ULONG WINAPI wave_track_AddRef(IDirectMusicTrack8 *iface)
{
    struct wave_track *This = impl_from_IDirectMusicTrack8(iface);
    LONG ref = InterlockedIncrement(&This->ref);

    TRACE("(%p) ref=%ld\n", This, ref);

    return ref;
}

static ULONG WINAPI wave_track_Release(IDirectMusicTrack8 *iface)
{
    struct wave_track *This = impl_from_IDirectMusicTrack8(iface);
    LONG ref = InterlockedDecrement(&This->ref);

    TRACE("(%p) ref=%ld\n", This, ref);

    if (!ref) {
        struct wave_item *item, *item2;
        struct wave_part *part, *part2;

        LIST_FOR_EACH_ENTRY_SAFE(part, part2, &This->parts, struct wave_part, entry)
        {
            list_remove(&part->entry);

            LIST_FOR_EACH_ENTRY_SAFE(item, item2, &part->items, struct wave_item, entry)
            {
                list_remove(&item->entry);
                if (item->object) IDirectMusicObject_Release(item->object);
                free(item);
            }

            free(part);
        }

        /* WINESKIN: the waves still downloaded are unloaded */
        while (!list_empty(&This->downloads))
            wave_download_destroy(LIST_ENTRY(list_head(&This->downloads), struct wave_download, entry));
        This->cs.DebugInfo->Spare[0] = 0;
        DeleteCriticalSection(&This->cs);

        free(This);
    }

    return ref;
}

static HRESULT WINAPI wave_track_Init(IDirectMusicTrack8 *iface, IDirectMusicSegment *pSegment)
{
    struct wave_track *This = impl_from_IDirectMusicTrack8(iface);
    FIXME("(%p, %p): stub\n", This, pSegment);
    return S_OK;
}

/* WINESKIN: the variation a part plays next, of those its mask enables (bits 0-31), by its variation mode
 * (the DMUS_VARIATIONT_TYPES of its flags) and what it played before. */
static int wave_part_next_variation(struct wave_part *part)
{
    DWORD enabled = part->header.dwVariations, choices;
    unsigned int count = 0, i, pick;
    int last = part->last_variation, v;

    for (i = 0; i < 32; ++i)
        if (enabled & (1u << i)) ++count;
    if (!count) return -1;

    switch (part->header.dwFlags & 0xf)
    {
        case DMUS_VARIATIONT_RANDOM_START:
            if (last < 0) break; /* the first is random */
            /* fall through */
        case DMUS_VARIATIONT_SEQUENTIAL:
            for (i = 1; i <= 32; ++i)
            {
                v = (last + i) & 31;
                if (enabled & (1u << v)) return part->last_variation = v;
            }
            return -1;
        case DMUS_VARIATIONT_NO_REPEAT:
            if (count > 1 && last >= 0) enabled &= ~(1u << last);
            break;
        case DMUS_VARIATIONT_RANDOM_ROW:
            if (!(enabled & ~part->row)) part->row = 0;
            enabled &= ~part->row;
            break;
        default: /* DMUS_VARIATIONT_RANDOM */
            break;
    }

    choices = enabled;
    for (count = 0, i = 0; i < 32; ++i)
        if (choices & (1u << i)) ++count;
    pick = rand() % count;
    for (i = 0; i < 32; ++i)
    {
        if (!(choices & (1u << i))) continue;
        if (!pick--) break;
    }
    part->row |= 1u << i;
    return part->last_variation = i;
}

/* WINESKIN: each play chooses a variation for every part; parts locked to the same part (dwLockToPart, not 0)
 * play the variation the first of them chose. */
static HRESULT WINAPI wave_track_InitPlay(IDirectMusicTrack8 *iface,
        IDirectMusicSegmentState *pSegmentState, IDirectMusicPerformance *pPerformance,
        void **ppStateData, DWORD dwVirtualTrack8ID, DWORD dwFlags)
{
    struct wave_track *This = impl_from_IDirectMusicTrack8(iface);
    struct wave_part *part, *other;
    struct wave_track_state *state;
    unsigned int count = 0, i, j;

    TRACE("(%p, %p, %p, %p, %ld, %ld)\n", This, pSegmentState, pPerformance, ppStateData,
            dwVirtualTrack8ID, dwFlags);

    if (This->header.dwFlags & DMUS_WAVETRACKF_SYNC_VAR)
        FIXME("Variations synchronised with a pattern track are chosen on their own.\n");

    LIST_FOR_EACH_ENTRY(part, &This->parts, struct wave_part, entry) ++count;
    if (!(state = calloc(1, offsetof(struct wave_track_state, variations[count])))) return E_OUTOFMEMORY;
    state->count = count;

    EnterCriticalSection(&This->cs);
    i = 0;
    LIST_FOR_EACH_ENTRY(part, &This->parts, struct wave_part, entry)
    {
        state->variations[i] = -2;
        if (part->header.dwLockToPart)
        {
            j = 0;
            LIST_FOR_EACH_ENTRY(other, &This->parts, struct wave_part, entry)
            {
                if (j == i) break;
                if (other->header.dwLockToPart == part->header.dwLockToPart)
                {
                    state->variations[i] = state->variations[j];
                    break;
                }
                ++j;
            }
        }
        if (state->variations[i] == -2) state->variations[i] = wave_part_next_variation(part);
        TRACE("part %u (PChannel %lu) plays variation %d\n", i, part->header.dwPChannel, state->variations[i]);
        ++i;
    }
    LeaveCriticalSection(&This->cs);

    *ppStateData = state;
    return S_OK;
}

static HRESULT WINAPI wave_track_EndPlay(IDirectMusicTrack8 *iface, void *pStateData)
{
    struct wave_track *This = impl_from_IDirectMusicTrack8(iface);

    TRACE("(%p, %p)\n", This, pStateData);
    free(pStateData); /* WINESKIN: see wave_track_InitPlay() */
    return S_OK;
}

/* WINESKIN: a random offset in a range that has the value in its middle (the item's volume and pitch ranges) */
static LONG wave_item_random(WORD range)
{
    return range ? ((rand() << 15) | rand()) % (range + 1) - range / 2 : 0;
}

/* WINESKIN: sends the wave messages of the items of a stretch of the segment. The times (of the stretch, the offset
 * and the items' times and durations) are music times, or with DMUS_TRACKF_CLOCK reference times: the messages of a
 * track that plays in clock time are locked to their reference times. */
static HRESULT wave_track_play(IDirectMusicTrack8 *iface, void *state_data,
        REFERENCE_TIME start_time, REFERENCE_TIME end_time, REFERENCE_TIME time_offset, DWORD track_flags,
        IDirectMusicPerformance *performance, IDirectMusicSegmentState *segment_state, DWORD track_id)
{
    static const DWORD handled_track_flags = DMUS_TRACKF_START | DMUS_TRACKF_SEEK | DMUS_TRACKF_DIRTY | DMUS_TRACKF_LOOP
            | DMUS_TRACKF_CLOCK;
    struct wave_track *This = impl_from_IDirectMusicTrack8(iface);
    BOOL clock_time = !!(track_flags & DMUS_TRACKF_CLOCK);
    const struct wave_track_state *state = state_data; /* WINESKIN: see wave_track_InitPlay() */
    unsigned int part_index = 0; /* WINESKIN */
    IDirectMusicAudioPath *audio_path; /* WINESKIN */
    LONG volume = This->header.lVolume;
    IDirectMusicGraph *graph;
    struct wave_part *part;
    struct wave_item *item;
    HRESULT hr;

    TRACE("(%p, %p, %I64d, %I64d, %I64d, %#lx, %p, %p, %ld)\n", This, state_data, start_time, end_time,
            time_offset, track_flags, performance, segment_state, track_id);

    if (track_flags & ~handled_track_flags)
        FIXME("track_flags %#lx not implemented\n", track_flags & ~handled_track_flags);
    /* WINESKIN: every stretch of the segment that plays sends the waves of its times, whatever the flags */
    /* if (!(track_flags & (DMUS_TRACKF_START | DMUS_TRACKF_LOOP))) return S_OK; */

    if (FAILED(hr = IDirectMusicSegmentState_QueryInterface(segment_state,
            &IID_IDirectMusicGraph, (void **)&graph)) &&
        FAILED(hr = IDirectMusicPerformance_QueryInterface(performance,
            &IID_IDirectMusicGraph, (void **)&graph)))
        return hr;

    audio_path = segment_state_get_audio_path(segment_state); /* WINESKIN */

    LIST_FOR_EACH_ENTRY(part, &This->parts, struct wave_part, entry)
    {
        IDirectMusicPort *port = NULL; /* WINESKIN */
        /* WINESKIN: the part's variation in this play; an item plays in the variations its mask has */
        int variation = state && part_index < state->count ? state->variations[part_index] : -1;

        ++part_index;
        volume += part->header.lVolume;

        LIST_FOR_EACH_ENTRY(item, &part->items, struct wave_item, entry)
        {
            struct wave_download *download;
            struct wave_voice *voice;
            DMUS_WAVE_PMSG *msg;
            DWORD id = 0;

            REFERENCE_TIME elapsed = 0; /* WINESKIN: of a wave that started before the segment's start */

            if (item->header.rtTime >= end_time) continue;
            if (variation >= 0 && item->header.dwVariations && !(item->header.dwVariations & (1u << variation)))
                continue; /* WINESKIN */
            /* WINESKIN: a segment that starts in the middle of a wave (its start point, or a seek to its start)
               plays the rest of it */
            if (item->header.rtTime < start_time)
            {
                if (!(track_flags & DMUS_TRACKF_START)) continue;
                if (item->header.rtDuration > 0 && start_time - item->header.rtTime >= item->header.rtDuration) continue;
                if (clock_time)
                    elapsed = start_time - item->header.rtTime;
                else
                {
                    REFERENCE_TIME begin, now;

                    if (FAILED(IDirectMusicPerformance_MusicToReferenceTime(performance,
                            item->header.rtTime + time_offset, &begin))
                            || FAILED(IDirectMusicPerformance_MusicToReferenceTime(performance,
                            start_time + time_offset, &now)))
                        continue;
                    elapsed = now - begin;
                }
                if (elapsed <= 0) continue;
            }

            /* WINESKIN: a wave plays from the port of its part's PChannel, if it is downloaded there (see
               wave_track_download()), as a voice of the port's synthesizer (struct wave_voice) */
            if (!port && FAILED(get_pchannel_port(performance, audio_path, part->header.dwPChannel, &port)))
            {
                WARN("No port for PChannel %lu\n", part->header.dwPChannel);
                break;
            }
            EnterCriticalSection(&This->cs);
            if ((download = wave_track_find_download(This, item->object, port))) id = download->id;
            LeaveCriticalSection(&This->cs);
            if (!download) continue;

            if (!(voice = calloc(1, sizeof(*voice))))
            {
                hr = E_OUTOFMEMORY;
                break;
            }
            voice->IUnknown_iface.lpVtbl = &wave_voice_vtbl;
            voice->ref = 1;
            voice->info.port = port;
            IDirectMusicPort_AddRef(port);
            voice->info.download_id = id;
            voice->info.loop_start = item->header.dwLoopStart;
            voice->info.loop_end = item->header.dwLoopEnd;
            if (FAILED(hr = wave_get_pcm_info(item->object, &voice->info.sample_rate, &voice->info.length)))
            {
                WARN("Wave %p has no format, hr %#lx\n", item->object, hr);
                IUnknown_Release(&voice->IUnknown_iface);
                hr = S_OK;
                continue;
            }
            if (FAILED(hr = IDirectMusicPerformance_AllocPMsg(performance, sizeof(*msg), (DMUS_PMSG **)&msg)))
            {
                IUnknown_Release(&voice->IUnknown_iface);
                break;
            }

            /* WINESKIN: a message in clock time is locked to its reference time, as its duration is one */
            if (clock_time)
            {
                msg->rtTime = (elapsed ? start_time : item->header.rtTime) + time_offset;
                msg->dwFlags = DMUS_PMSGF_REFTIME | DMUS_PMSGF_LOCKTOREFTIME;
            }
            else
            {
                msg->mtTime = (elapsed ? start_time : item->header.rtTime) + time_offset;
                msg->dwFlags = DMUS_PMSGF_MUSICTIME;
            }
            msg->dwPChannel = part->header.dwPChannel;
            msg->dwVirtualTrackID = track_id;
            msg->dwType = DMUS_PMSGT_WAVE;
            msg->punkUser = &voice->IUnknown_iface;

            msg->rtStartOffset = item->header.rtStartOffset;
            msg->rtDuration = item->header.rtDuration;
            if (elapsed) /* WINESKIN: the wave's own time passes at its pitch */
            {
                msg->rtStartOffset += elapsed * pow(2, item->header.lPitch / 1200.);
                if (msg->rtDuration > 0)
                    msg->rtDuration -= start_time - item->header.rtTime;
            }
            /* WINESKIN: each play of an item takes a volume and a pitch from its ranges */
            msg->lVolume = volume + item->header.lVolume + wave_item_random(item->header.wVolumeRange);
            msg->lPitch = item->header.lPitch + wave_item_random(item->header.wPitchRange);

            if (FAILED(hr = IDirectMusicGraph_StampPMsg(graph, (DMUS_PMSG *)msg))
                    || FAILED(hr = IDirectMusicPerformance_SendPMsg(performance, (DMUS_PMSG *)msg)))
            {
                IDirectMusicPerformance_FreePMsg(performance, (DMUS_PMSG *)msg);
                break;
            }
        }

        if (port) IDirectMusicPort_Release(port);
        volume -= part->header.lVolume;
    }

    IDirectMusicGraph_Release(graph);
    return hr;
}

static HRESULT WINAPI wave_track_Play(IDirectMusicTrack8 *iface, void *state_data,
        MUSIC_TIME start_time, MUSIC_TIME end_time, MUSIC_TIME time_offset, DWORD track_flags,
        IDirectMusicPerformance *performance, IDirectMusicSegmentState *segment_state, DWORD track_id)
{
    return wave_track_play(iface, state_data, start_time, end_time, time_offset, track_flags & ~DMUS_TRACKF_CLOCK,
            performance, segment_state, track_id);
}

static HRESULT WINAPI wave_track_GetParam(IDirectMusicTrack8 *iface, REFGUID type, MUSIC_TIME time,
        MUSIC_TIME *next, void *param)
{
    struct wave_track *This = impl_from_IDirectMusicTrack8(iface);

    TRACE("(%p, %s, %ld, %p, %p): not supported\n", This, debugstr_dmguid(type), time, next, param);
    return DMUS_E_GET_UNSUPPORTED;
}

/* WINESKIN: the waves of the track download to the ports of their parts' PChannels, of an audio path or of the
 * performance (object is either), and play as voices of the ports' synthesizers (DMUS_PMSGT_WAVE in performance.c).
 * A download counts once for each wave and port, and an unload takes a count back: a wave is unloaded from a port no
 * download has it in any more. A part whose PChannel has no port leaves its waves out. */
static HRESULT wave_track_download(struct wave_track *This, IUnknown *object, BOOL download)
{
    IDirectMusicAudioPath *audio_path = NULL;
    IDirectMusicPerformance8 *performance;
    struct wave_download *entry;
    struct wave_part *part;
    struct wave_item *item;
    UINT serial;
    HRESULT hr;

    if (!object) return E_POINTER;
    if (FAILED(hr = IUnknown_QueryInterface(object, &IID_IDirectMusicPerformance8, (void **)&performance)))
    {
        if (FAILED(hr = IUnknown_QueryInterface(object, &IID_IDirectMusicAudioPath, (void **)&audio_path)))
        {
            WARN("%p is no performance or audio path, hr %#lx\n", object, hr);
            return hr;
        }
        if (FAILED(hr = IDirectMusicAudioPath_GetObjectInPath(audio_path, DMUS_PCHANNEL_ALL, DMUS_PATH_PERFORMANCE, 0,
                &GUID_All_Objects, 0, &IID_IDirectMusicPerformance8, (void **)&performance)))
        {
            WARN("Failed to get the performance of audio path %p, hr %#lx\n", audio_path, hr);
            IDirectMusicAudioPath_Release(audio_path);
            return hr;
        }
    }

    EnterCriticalSection(&This->cs);
    serial = ++This->serial;

    LIST_FOR_EACH_ENTRY(part, &This->parts, struct wave_part, entry)
    {
        IDirectMusicPortDownload *port_download;
        IDirectMusicPort *port;

        if (FAILED(hr = get_pchannel_port((IDirectMusicPerformance *)performance, audio_path,
                part->header.dwPChannel, &port)))
        {
            WARN("No port for PChannel %lu, hr %#lx\n", part->header.dwPChannel, hr);
            continue;
        }

        LIST_FOR_EACH_ENTRY(item, &part->items, struct wave_item, entry)
        {
            if (!item->object) continue;

            if ((entry = wave_track_find_download(This, item->object, port)))
            {
                if (entry->serial == serial) continue;
                entry->serial = serial;
                if (download) entry->count++;
                else if (!--entry->count) wave_download_destroy(entry);
                continue;
            }
            if (!download) continue;

            if (!(entry = calloc(1, sizeof(*entry)))) break;
            if (FAILED(hr = IDirectMusicPort_QueryInterface(port, &IID_IDirectMusicPortDownload, (void **)&port_download)))
                WARN("Port %p can't download, hr %#lx\n", port, hr);
            else
            {
                if (FAILED(hr = wave_download_to_port(item->object, port_download, &entry->id)))
                    WARN("Failed to download wave %p to port %p, hr %#lx\n", item->object, port, hr);
                IDirectMusicPortDownload_Release(port_download);
            }
            if (FAILED(hr))
            {
                free(entry);
                continue;
            }

            TRACE("wave %p port %p id %lu\n", item->object, port, entry->id);
            entry->wave = item->object;
            IDirectMusicObject_AddRef(entry->wave);
            entry->port = port;
            IDirectMusicPort_AddRef(entry->port);
            entry->count = 1;
            entry->serial = serial;
            list_add_tail(&This->downloads, &entry->entry);
        }

        IDirectMusicPort_Release(port);
    }

    LeaveCriticalSection(&This->cs);

    if (audio_path) IDirectMusicAudioPath_Release(audio_path);
    IDirectMusicPerformance8_Release(performance);
    return S_OK;
}

static HRESULT WINAPI wave_track_SetParam(IDirectMusicTrack8 *iface, REFGUID type, MUSIC_TIME time,
        void *param)
{
    struct wave_track *This = impl_from_IDirectMusicTrack8(iface);

    TRACE("(%p, %s, %ld, %p)\n", This, debugstr_dmguid(type), time, param);

    if (IsEqualGUID(type, &GUID_Disable_Auto_Download)) {
        FIXME("GUID_Disable_Auto_Download not handled yet\n");
        return S_OK;
    }
    /* WINESKIN: see wave_track_download() */
    if (IsEqualGUID(type, &GUID_Download) || IsEqualGUID(type, &GUID_DownloadToAudioPath))
        return wave_track_download(This, param, TRUE);
    if (IsEqualGUID(type, &GUID_Enable_Auto_Download)) {
        FIXME("GUID_Enable_Auto_Download not handled yet\n");
        return S_OK;
    }
    /* WINESKIN: see wave_track_download() */
    if (IsEqualGUID(type, &GUID_Unload) || IsEqualGUID(type, &GUID_UnloadFromAudioPath))
        return wave_track_download(This, param, FALSE);

    return DMUS_E_TYPE_UNSUPPORTED;
}

static HRESULT WINAPI wave_track_IsParamSupported(IDirectMusicTrack8 *iface, REFGUID type)
{
    struct wave_track *This = impl_from_IDirectMusicTrack8(iface);
    static const GUID *valid[] = {
        &GUID_Disable_Auto_Download,
        &GUID_Download,
        &GUID_DownloadToAudioPath,
        &GUID_Enable_Auto_Download,
        &GUID_Unload,
        &GUID_UnloadFromAudioPath
    };
    unsigned int i;

    TRACE("(%p, %s)\n", This, debugstr_dmguid(type));

    for (i = 0; i < ARRAY_SIZE(valid); i++)
        if (IsEqualGUID(type, valid[i]))
            return S_OK;

    TRACE("param unsupported\n");
    return DMUS_E_TYPE_UNSUPPORTED;
}

static HRESULT WINAPI wave_track_AddNotificationType(IDirectMusicTrack8 *iface, REFGUID notiftype)
{
    struct wave_track *This = impl_from_IDirectMusicTrack8(iface);

    TRACE("(%p, %s): method not implemented\n", This, debugstr_dmguid(notiftype));
    return E_NOTIMPL;
}

static HRESULT WINAPI wave_track_RemoveNotificationType(IDirectMusicTrack8 *iface,
        REFGUID notiftype)
{
    struct wave_track *This = impl_from_IDirectMusicTrack8(iface);

    TRACE("(%p, %s): method not implemented\n", This, debugstr_dmguid(notiftype));
    return E_NOTIMPL;
}

static HRESULT WINAPI wave_track_Clone(IDirectMusicTrack8 *iface, MUSIC_TIME mtStart,
        MUSIC_TIME mtEnd, IDirectMusicTrack **ppTrack)
{
    struct wave_track *This = impl_from_IDirectMusicTrack8(iface);
    FIXME("(%p, %ld, %ld, %p): stub\n", This, mtStart, mtEnd, ppTrack);
    return S_OK;
}

/* WINESKIN: see wave_track_play() */
static HRESULT WINAPI wave_track_PlayEx(IDirectMusicTrack8 *iface, void *pStateData,
        REFERENCE_TIME rtStart, REFERENCE_TIME rtEnd, REFERENCE_TIME rtOffset, DWORD dwFlags,
        IDirectMusicPerformance *pPerf, IDirectMusicSegmentState *pSegSt, DWORD dwVirtualID)
{
    if (!pPerf || !pSegSt) return E_POINTER;
    return wave_track_play(iface, pStateData, rtStart, rtEnd, rtOffset, dwFlags, pPerf, pSegSt, dwVirtualID);
}

static HRESULT WINAPI wave_track_GetParamEx(IDirectMusicTrack8 *iface, REFGUID rguidType,
        REFERENCE_TIME rtTime, REFERENCE_TIME *prtNext, void *pParam, void *pStateData,
        DWORD dwFlags)
{
    struct wave_track *This = impl_from_IDirectMusicTrack8(iface);
    FIXME("(%p, %s, 0x%s, %p, %p, %p, %ld): stub\n", This, debugstr_dmguid(rguidType),
            wine_dbgstr_longlong(rtTime), prtNext, pParam, pStateData, dwFlags);
    return S_OK;
}

static HRESULT WINAPI wave_track_SetParamEx(IDirectMusicTrack8 *iface, REFGUID rguidType,
        REFERENCE_TIME rtTime, void *pParam, void *pStateData, DWORD dwFlags)
{
    struct wave_track *This = impl_from_IDirectMusicTrack8(iface);
    FIXME("(%p, %s, 0x%s, %p, %p, %ld): stub\n", This, debugstr_dmguid(rguidType),
            wine_dbgstr_longlong(rtTime), pParam, pStateData, dwFlags);
    return S_OK;
}

static HRESULT WINAPI wave_track_Compose(IDirectMusicTrack8 *iface, IUnknown *context,
        DWORD trackgroup, IDirectMusicTrack **track)
{
    struct wave_track *This = impl_from_IDirectMusicTrack8(iface);

    TRACE("(%p, %p, %ld, %p): method not implemented\n", This, context, trackgroup, track);
    return E_NOTIMPL;
}

static HRESULT WINAPI wave_track_Join(IDirectMusicTrack8 *iface, IDirectMusicTrack *newtrack,
        MUSIC_TIME join, IUnknown *context, DWORD trackgroup, IDirectMusicTrack **resulttrack)
{
    struct wave_track *This = impl_from_IDirectMusicTrack8(iface);
    TRACE("(%p, %p, %ld, %p, %ld, %p): method not implemented\n", This, newtrack, join, context,
            trackgroup, resulttrack);
    return E_NOTIMPL;
}

static const IDirectMusicTrack8Vtbl dmtrack8_vtbl = {
    wave_track_QueryInterface,
    wave_track_AddRef,
    wave_track_Release,
    wave_track_Init,
    wave_track_InitPlay,
    wave_track_EndPlay,
    wave_track_Play,
    wave_track_GetParam,
    wave_track_SetParam,
    wave_track_IsParamSupported,
    wave_track_AddNotificationType,
    wave_track_RemoveNotificationType,
    wave_track_Clone,
    wave_track_PlayEx,
    wave_track_GetParamEx,
    wave_track_SetParamEx,
    wave_track_Compose,
    wave_track_Join
};

static HRESULT parse_wave_item(struct wave_part *part, IStream *stream, struct chunk_entry *wavi)
{
    struct chunk_entry wave = {.parent = wavi};
    struct chunk_entry chunk = {.parent = &wave};
    struct wave_item *item;
    HRESULT hr;

    /* Nested list with two chunks */
    if (FAILED(hr = stream_next_chunk(stream, &wave)))
        return hr;
    if (wave.id != FOURCC_LIST || wave.type != DMUS_FOURCC_WAVE_LIST)
        return DMUS_E_UNSUPPORTED_STREAM;

    if (!(item = calloc(1, sizeof(*item)))) return E_OUTOFMEMORY;

    /* Wave item header chunk */
    if (FAILED(hr = stream_next_chunk(stream, &chunk)))
        goto error;
    if (chunk.id != DMUS_FOURCC_WAVEITEM_CHUNK) {
        hr = DMUS_E_UNSUPPORTED_STREAM;
        goto error;
    }

    if (FAILED(hr = stream_chunk_get_data_alt(stream, &chunk, &item->header, sizeof(item->header),
                offsetof(DMUS_IO_WAVE_ITEM_HEADER, wVolumeRange)))) {
        WARN("Failed to read data of %s\n", debugstr_chunk(&chunk));
        goto error;
    }

    TRACE("Found DMUS_IO_WAVE_ITEM_HEADER\n");
    TRACE("\tlVolume %ld\n", item->header.lVolume);
    TRACE("\tdwVariations %ld\n", item->header.dwVariations);
    TRACE("\trtTime %s\n", wine_dbgstr_longlong(item->header.rtTime));
    TRACE("\trtStartOffset %s\n", wine_dbgstr_longlong(item->header.rtStartOffset));
    TRACE("\trtReserved %s\n", wine_dbgstr_longlong(item->header.rtReserved));
    TRACE("\trtDuration %s\n", wine_dbgstr_longlong(item->header.rtDuration));
    TRACE("\tdwLoopStart %ld\n", item->header.dwLoopStart);
    TRACE("\tdwLoopEnd %ld\n", item->header.dwLoopEnd);
    TRACE("\tdwFlags %#08lx\n", item->header.dwFlags);
    TRACE("\twVolumeRange %d\n", item->header.wVolumeRange);
    TRACE("\twPitchRange %d\n", item->header.wPitchRange);

    /* Second chunk is a reference list */
    if (stream_next_chunk(stream, &chunk) != S_OK || chunk.id != FOURCC_LIST ||
            chunk.type != DMUS_FOURCC_REF_LIST) {
        hr = DMUS_E_UNSUPPORTED_STREAM;
        goto error;
    }
    if (FAILED(hr = dmobj_parsereference(stream, &chunk, &item->object)))
        goto error;

    list_add_tail(&part->items, &item->entry);

    return S_OK;

error:
    free(item);
    return hr;
}

static HRESULT parse_wave_part(struct wave_track *This, IStream *stream, struct chunk_entry *wavp)
{
    struct chunk_entry chunk = {.parent = wavp};
    struct wave_part *part;
    HRESULT hr;

    /* Wave part header chunk */
    if (FAILED(hr = stream_next_chunk(stream, &chunk)))
        return hr;
    if (chunk.id != DMUS_FOURCC_WAVEPART_CHUNK)
        return DMUS_E_UNSUPPORTED_STREAM;

    if (!(part = calloc(1, sizeof(*part)))) return E_OUTOFMEMORY;
    list_init(&part->items);
    part->last_variation = -1; /* WINESKIN */

    if (FAILED(hr = stream_chunk_get_data(stream, &chunk, &part->header, sizeof(part->header)))) {
        WARN("Failed to read data of %s\n", debugstr_chunk(&chunk));
        goto error;
    }

    TRACE("Found DMUS_IO_WAVE_PART_HEADER\n");
    TRACE("\tlVolume %ld\n", part->header.lVolume);
    TRACE("\tdwVariations %ld\n", part->header.dwVariations);
    TRACE("\tdwPChannel %ld\n", part->header.dwPChannel);
    TRACE("\tdwLockToPart %ld\n", part->header.dwLockToPart);
    TRACE("\tdwFlags %#08lx\n", part->header.dwFlags);
    TRACE("\tdwIndex %ld\n", part->header.dwIndex);

    /* Array of wave items */
    while ((hr = stream_next_chunk(stream, &chunk)) == S_OK)
        if (chunk.id == FOURCC_LIST && chunk.type == DMUS_FOURCC_WAVEITEM_LIST)
            if (FAILED(hr = parse_wave_item(part, stream, &chunk)))
                break;

    if (FAILED(hr))
        goto error;

    list_add_tail(&This->parts, &part->entry);

    return S_OK;

error:
    free(part);
    return hr;
}

static HRESULT WINAPI wave_IPersistStream_Load(IPersistStream *iface, IStream *stream)
{
    struct wave_track *This = impl_from_IPersistStream(iface);
    struct chunk_entry wavt = {0};
    struct chunk_entry chunk = {.parent = &wavt};
    HRESULT hr;

    TRACE("%p, %p\n", This, stream);

    if (!stream)
        return E_POINTER;

    if ((hr = stream_get_chunk(stream, &wavt)) != S_OK)
        return hr;
    if (wavt.id != FOURCC_LIST || wavt.type != DMUS_FOURCC_WAVETRACK_LIST)
        return DMUS_E_UNSUPPORTED_STREAM;

    TRACE("Parsing segment form in %p: %s\n", stream, debugstr_chunk(&wavt));

    /* Track header chunk */
    if (FAILED(hr = stream_next_chunk(stream, &chunk)))
        return hr;
    if (chunk.id != DMUS_FOURCC_WAVETRACK_CHUNK)
        return DMUS_E_UNSUPPORTED_STREAM;
    if (FAILED(hr = stream_chunk_get_data(stream, &chunk, &This->header, sizeof(This->header))))
        return hr;

    TRACE("Found DMUS_IO_WAVE_TRACK_HEADER\n");
    TRACE("\tlVolume %ld\n", This->header.lVolume);
    TRACE("\tdwFlags %#08lx\n", This->header.dwFlags);

    /* Array of wave parts */
    while ((hr = stream_next_chunk(stream, &chunk)) == S_OK)
        if (chunk.id == FOURCC_LIST && chunk.type == DMUS_FOURCC_WAVEPART_LIST)
            if (FAILED(hr = parse_wave_part(This, stream, &chunk)))
                break;

    return SUCCEEDED(hr) ? S_OK : hr;
}

static const IPersistStreamVtbl persiststream_vtbl = {
    dmobj_IPersistStream_QueryInterface,
    dmobj_IPersistStream_AddRef,
    dmobj_IPersistStream_Release,
    dmobj_IPersistStream_GetClassID,
    unimpl_IPersistStream_IsDirty,
    wave_IPersistStream_Load,
    unimpl_IPersistStream_Save,
    unimpl_IPersistStream_GetSizeMax
};

/* for ClassFactory */
HRESULT create_dmwavetrack(REFIID lpcGUID, void **ppobj)
{
    struct wave_track *track;
    HRESULT hr;

    *ppobj = NULL;
    if (!(track = calloc(1, sizeof(*track)))) return E_OUTOFMEMORY;
    track->IDirectMusicTrack8_iface.lpVtbl = &dmtrack8_vtbl;
    track->ref = 1;
    dmobject_init(&track->dmobj, &CLSID_DirectMusicWaveTrack,
                  (IUnknown *)&track->IDirectMusicTrack8_iface);
    track->dmobj.IPersistStream_iface.lpVtbl = &persiststream_vtbl;
    list_init(&track->parts);
    /* WINESKIN */
    list_init(&track->downloads);
    InitializeCriticalSectionEx(&track->cs, 0, RTL_CRITICAL_SECTION_FLAG_FORCE_DEBUG_INFO);
    track->cs.DebugInfo->Spare[0] = (DWORD_PTR)(__FILE__ ": wave_track.cs");

    hr = IDirectMusicTrack8_QueryInterface(&track->IDirectMusicTrack8_iface, lpcGUID, ppobj);
    IDirectMusicTrack8_Release(&track->IDirectMusicTrack8_iface);

    return hr;
}

HRESULT wave_track_create_from_chunk(IStream *stream, struct chunk_entry *parent,
        IDirectMusicTrack8 **ret_iface, REFERENCE_TIME *ret_duration)
{
    IDirectMusicTrack8 *iface;
    struct wave_track *This;
    struct wave_item *item;
    struct wave_part *part;
    HRESULT hr;

    if (FAILED(hr = create_dmwavetrack(&IID_IDirectMusicTrack8, (void **)&iface))) return hr;
    This = impl_from_IDirectMusicTrack8(iface);

    if (!(part = calloc(1, sizeof(*part))))
    {
        IDirectMusicTrack8_Release(iface);
        return E_OUTOFMEMORY;
    }
    list_init(&part->items);
    list_add_tail(&This->parts, &part->entry);

    if (!(item = calloc(1, sizeof(*item)))
            || FAILED(hr = wave_create_from_chunk(stream, parent, &item->object)))
    {
        IDirectMusicTrack8_Release(iface);
        free(item);
        return hr;
    }
    if (FAILED(hr = wave_get_duration(item->object, &item->header.rtDuration)))
        WARN("Failed to get wave duration, hr %#lx\n", hr);
    list_add_tail(&part->items, &item->entry);

    *ret_iface = iface;
    *ret_duration = item->header.rtDuration;
    return S_OK;
}
