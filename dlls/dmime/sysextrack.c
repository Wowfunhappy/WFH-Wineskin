/* IDirectMusicSysExTrack Implementation
 *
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

/* WINESKIN: a system exclusive message, with its 0xf0 and 0xf7 bytes */
struct sysex_item
{
    struct list entry;
    DMUS_IO_SYSEX_ITEM item;
    BYTE data[];
};

/*****************************************************************************
 * IDirectMusicSysExTrack implementation
 */
typedef struct IDirectMusicSysExTrack {
    IDirectMusicTrack8 IDirectMusicTrack8_iface;
    struct dmobject dmobj;  /* IPersistStream only */
    LONG ref;
    struct list items; /* WINESKIN: sorted by time */
} IDirectMusicSysExTrack;

/* IDirectMusicSysExTrack IDirectMusicTrack8 part: */
static inline IDirectMusicSysExTrack *impl_from_IDirectMusicTrack8(IDirectMusicTrack8 *iface)
{
    return CONTAINING_RECORD(iface, IDirectMusicSysExTrack, IDirectMusicTrack8_iface);
}

static HRESULT WINAPI sysex_track_QueryInterface(IDirectMusicTrack8 *iface, REFIID riid,
        void **ret_iface)
{
    IDirectMusicSysExTrack *This = impl_from_IDirectMusicTrack8(iface);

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

static ULONG WINAPI sysex_track_AddRef(IDirectMusicTrack8 *iface)
{
    IDirectMusicSysExTrack *This = impl_from_IDirectMusicTrack8(iface);
    LONG ref = InterlockedIncrement(&This->ref);

    TRACE("(%p) ref=%ld\n", This, ref);

    return ref;
}

static ULONG WINAPI sysex_track_Release(IDirectMusicTrack8 *iface)
{
    IDirectMusicSysExTrack *This = impl_from_IDirectMusicTrack8(iface);
    LONG ref = InterlockedDecrement(&This->ref);

    TRACE("(%p) ref=%ld\n", This, ref);

    if (!ref) {
        struct sysex_item *item, *next;

        LIST_FOR_EACH_ENTRY_SAFE(item, next, &This->items, struct sysex_item, entry) /* WINESKIN */
            free(item);
        free(This);
    }

    return ref;
}

static HRESULT WINAPI sysex_track_Init(IDirectMusicTrack8 *iface, IDirectMusicSegment *pSegment)
{
        IDirectMusicSysExTrack *This = impl_from_IDirectMusicTrack8(iface);
	FIXME("(%p, %p): stub\n", This, pSegment);
	return S_OK;
}

static HRESULT WINAPI sysex_track_InitPlay(IDirectMusicTrack8 *iface,
        IDirectMusicSegmentState *pSegmentState, IDirectMusicPerformance *pPerformance,
        void **ppStateData, DWORD dwVirtualTrack8ID, DWORD dwFlags)
{
        IDirectMusicSysExTrack *This = impl_from_IDirectMusicTrack8(iface);
	FIXME("(%p, %p, %p, %p, %ld, %ld): stub\n", This, pSegmentState, pPerformance, ppStateData, dwVirtualTrack8ID, dwFlags);
	return S_OK;
}

static HRESULT WINAPI sysex_track_EndPlay(IDirectMusicTrack8 *iface, void *pStateData)
{
        IDirectMusicSysExTrack *This = impl_from_IDirectMusicTrack8(iface);
	FIXME("(%p, %p): stub\n", This, pStateData);
	return S_OK;
}

static HRESULT WINAPI sysex_track_Play(IDirectMusicTrack8 *iface, void *state_data,
        MUSIC_TIME start_time, MUSIC_TIME end_time, MUSIC_TIME time_offset, DWORD track_flags,
        IDirectMusicPerformance *performance, IDirectMusicSegmentState *segment_state, DWORD track_id)
{
    IDirectMusicSysExTrack *This = impl_from_IDirectMusicTrack8(iface);
    struct sysex_item *item;
    IDirectMusicGraph *graph;
    HRESULT hr;

    TRACE("(%p, %p, %ld, %ld, %ld, %#lx, %p, %p, %ld)\n", This, state_data, start_time, end_time,
            time_offset, track_flags, performance, segment_state, track_id);

    /* WINESKIN */
    if (FAILED(hr = IDirectMusicPerformance_QueryInterface(performance, &IID_IDirectMusicGraph, (void **)&graph)))
        return hr;

    LIST_FOR_EACH_ENTRY(item, &This->items, struct sysex_item, entry)
    {
        DMUS_SYSEX_PMSG *msg;

        if (item->item.mtTime < start_time) continue;
        if (item->item.mtTime >= end_time) break;

        if (FAILED(hr = IDirectMusicPerformance_AllocPMsg(performance,
                offsetof(DMUS_SYSEX_PMSG, abData[item->item.dwSysExLength]), (DMUS_PMSG **)&msg)))
            break;

        msg->mtTime = item->item.mtTime + time_offset;
        msg->dwFlags = DMUS_PMSGF_MUSICTIME;
        msg->dwPChannel = item->item.dwPChannel;
        msg->dwVirtualTrackID = track_id;
        msg->dwType = DMUS_PMSGT_SYSEX;
        msg->dwGroupID = 1;
        msg->dwLen = item->item.dwSysExLength;
        memcpy(msg->abData, item->data, item->item.dwSysExLength);

        if (FAILED(hr = IDirectMusicGraph_StampPMsg(graph, (DMUS_PMSG *)msg))
                || FAILED(hr = IDirectMusicPerformance_SendPMsg(performance, (DMUS_PMSG *)msg)))
        {
            IDirectMusicPerformance_FreePMsg(performance, (DMUS_PMSG *)msg);
            break;
        }
    }

    IDirectMusicGraph_Release(graph);
    return hr;
}

static HRESULT WINAPI sysex_track_GetParam(IDirectMusicTrack8 *iface, REFGUID type, MUSIC_TIME time,
        MUSIC_TIME *next, void *param)
{
    IDirectMusicSysExTrack *This = impl_from_IDirectMusicTrack8(iface);

    TRACE("(%p, %s, %ld, %p, %p): method not implemented\n", This, debugstr_dmguid(type), time,
            next, param);
    return E_NOTIMPL;
}

static HRESULT WINAPI sysex_track_SetParam(IDirectMusicTrack8 *iface, REFGUID type, MUSIC_TIME time,
        void *param)
{
    IDirectMusicSysExTrack *This = impl_from_IDirectMusicTrack8(iface);

    TRACE("(%p, %s, %ld, %p): method not implemented\n", This, debugstr_dmguid(type), time, param);
    return E_NOTIMPL;
}

static HRESULT WINAPI sysex_track_IsParamSupported(IDirectMusicTrack8 *iface, REFGUID type)
{
    IDirectMusicSysExTrack *This = impl_from_IDirectMusicTrack8(iface);

    TRACE("(%p, %s): method not implemented\n", This, debugstr_dmguid(type));
    return E_NOTIMPL;
}

static HRESULT WINAPI sysex_track_AddNotificationType(IDirectMusicTrack8 *iface, REFGUID notiftype)
{
    IDirectMusicSysExTrack *This = impl_from_IDirectMusicTrack8(iface);

    TRACE("(%p, %s): method not implemented\n", This, debugstr_dmguid(notiftype));
    return E_NOTIMPL;
}

static HRESULT WINAPI sysex_track_RemoveNotificationType(IDirectMusicTrack8 *iface,
        REFGUID notiftype)
{
    IDirectMusicSysExTrack *This = impl_from_IDirectMusicTrack8(iface);

    TRACE("(%p, %s): method not implemented\n", This, debugstr_dmguid(notiftype));
    return E_NOTIMPL;
}

static HRESULT WINAPI sysex_track_Clone(IDirectMusicTrack8 *iface, MUSIC_TIME mtStart,
        MUSIC_TIME mtEnd, IDirectMusicTrack **ppTrack)
{
        IDirectMusicSysExTrack *This = impl_from_IDirectMusicTrack8(iface);
	FIXME("(%p, %ld, %ld, %p): stub\n", This, mtStart, mtEnd, ppTrack);
	return S_OK;
}

static HRESULT WINAPI sysex_track_PlayEx(IDirectMusicTrack8 *iface, void *pStateData,
        REFERENCE_TIME rtStart, REFERENCE_TIME rtEnd, REFERENCE_TIME rtOffset, DWORD dwFlags,
        IDirectMusicPerformance *pPerf, IDirectMusicSegmentState *pSegSt, DWORD dwVirtualID)
{
        IDirectMusicSysExTrack *This = impl_from_IDirectMusicTrack8(iface);
	FIXME("(%p, %p, 0x%s, 0x%s, 0x%s, %ld, %p, %p, %ld): stub\n", This, pStateData, wine_dbgstr_longlong(rtStart),
	    wine_dbgstr_longlong(rtEnd), wine_dbgstr_longlong(rtOffset), dwFlags, pPerf, pSegSt, dwVirtualID);
	/* WINESKIN: the caller plays the track in music time */
	if (dwFlags & DMUS_TRACKF_CLOCK) return E_NOTIMPL;
	return S_OK;
}

static HRESULT WINAPI sysex_track_GetParamEx(IDirectMusicTrack8 *iface, REFGUID type,
        REFERENCE_TIME time, REFERENCE_TIME *next, void *param, void *state, DWORD flags)
{
    IDirectMusicSysExTrack *This = impl_from_IDirectMusicTrack8(iface);

    TRACE("(%p, %s, %s, %p, %p, %p, %lx): method not implemented\n", This, debugstr_dmguid(type),
            wine_dbgstr_longlong(time), next, param, state, flags);
    return E_NOTIMPL;
}

static HRESULT WINAPI sysex_track_SetParamEx(IDirectMusicTrack8 *iface, REFGUID type,
        REFERENCE_TIME time, void *param, void *state, DWORD flags)
{
    IDirectMusicSysExTrack *This = impl_from_IDirectMusicTrack8(iface);

    TRACE("(%p, %s, %s, %p, %p, %lx): method not implemented\n", This, debugstr_dmguid(type),
            wine_dbgstr_longlong(time), param, state, flags);
    return E_NOTIMPL;
}

static HRESULT WINAPI sysex_track_Compose(IDirectMusicTrack8 *iface, IUnknown *context,
        DWORD trackgroup, IDirectMusicTrack **track)
{
    IDirectMusicSysExTrack *This = impl_from_IDirectMusicTrack8(iface);

    TRACE("(%p, %p, %ld, %p): method not implemented\n", This, context, trackgroup, track);
    return E_NOTIMPL;
}

static HRESULT WINAPI sysex_track_Join(IDirectMusicTrack8 *iface, IDirectMusicTrack *newtrack,
        MUSIC_TIME join, IUnknown *context, DWORD trackgroup, IDirectMusicTrack **resulttrack)
{
    IDirectMusicSysExTrack *This = impl_from_IDirectMusicTrack8(iface);
    TRACE("(%p, %p, %ld, %p, %ld, %p): method not implemented\n", This, newtrack, join, context,
            trackgroup, resulttrack);
    return E_NOTIMPL;
}

static const IDirectMusicTrack8Vtbl dmtrack8_vtbl = {
    sysex_track_QueryInterface,
    sysex_track_AddRef,
    sysex_track_Release,
    sysex_track_Init,
    sysex_track_InitPlay,
    sysex_track_EndPlay,
    sysex_track_Play,
    sysex_track_GetParam,
    sysex_track_SetParam,
    sysex_track_IsParamSupported,
    sysex_track_AddNotificationType,
    sysex_track_RemoveNotificationType,
    sysex_track_Clone,
    sysex_track_PlayEx,
    sysex_track_GetParamEx,
    sysex_track_SetParamEx,
    sysex_track_Compose,
    sysex_track_Join
};

/* WINESKIN */
static HRESULT sysex_track_insert_item(IDirectMusicSysExTrack *This, struct sysex_item *item)
{
    struct sysex_item *prev;

    LIST_FOR_EACH_ENTRY_REV(prev, &This->items, struct sysex_item, entry)
        if (prev->item.mtTime <= item->item.mtTime) break;
    list_add_after(&prev->entry, &item->entry);

    return S_OK;
}

/* WINESKIN: adds a system exclusive message, with its 0xf0 and 0xf7 bytes */
HRESULT sysex_track_add_item(IDirectMusicTrack *iface, MUSIC_TIME time, DWORD pchannel, const BYTE *data, UINT size)
{
    IDirectMusicSysExTrack *This = impl_from_IDirectMusicTrack8((IDirectMusicTrack8 *)iface);
    struct sysex_item *item;

    if (!(item = malloc(offsetof(struct sysex_item, data[size])))) return E_OUTOFMEMORY;
    item->item.mtTime = time;
    item->item.dwPChannel = pchannel;
    item->item.dwSysExLength = size;
    memcpy(item->data, data, size);

    return sysex_track_insert_item(This, item);
}

static HRESULT WINAPI sys_IPersistStream_Load(IPersistStream *iface, IStream *stream)
{
    IDirectMusicSysExTrack *This = CONTAINING_RECORD(iface, IDirectMusicSysExTrack, dmobj.IPersistStream_iface);
    struct chunk_entry chunk = {0};
    DMUS_IO_SYSEX_ITEM header;
    struct sysex_item *item;
    DWORD left;
    HRESULT hr;

    TRACE("(%p, %p)\n", This, stream);

    /* WINESKIN: the chunk is the messages one after the other, each a DMUS_IO_SYSEX_ITEM and its bytes */
    if ((hr = stream_get_chunk(stream, &chunk)) != S_OK) return FAILED(hr) ? hr : DMUS_E_UNSUPPORTED_STREAM;
    if (chunk.id != DMUS_FOURCC_SYSEX_TRACK)
    {
        WARN("Invalid sysex track chunk %s\n", debugstr_chunk(&chunk));
        stream_skip_chunk(stream, &chunk);
        return DMUS_E_UNSUPPORTED_STREAM;
    }

    for (left = chunk.size; left >= sizeof(header); left -= header.dwSysExLength)
    {
        if (FAILED(hr = stream_read(stream, &header, sizeof(header)))) break;
        left -= sizeof(header);
        if (header.dwSysExLength > left)
        {
            hr = DMUS_E_UNSUPPORTED_STREAM;
            break;
        }

        if (!(item = malloc(offsetof(struct sysex_item, data[header.dwSysExLength]))))
        {
            hr = E_OUTOFMEMORY;
            break;
        }
        item->item = header;
        if (FAILED(hr = stream_read(stream, item->data, header.dwSysExLength)))
        {
            free(item);
            break;
        }
        sysex_track_insert_item(This, item);
    }

    stream_skip_chunk(stream, &chunk);
    return FAILED(hr) ? hr : S_OK;
}

static const IPersistStreamVtbl persiststream_vtbl = {
    dmobj_IPersistStream_QueryInterface,
    dmobj_IPersistStream_AddRef,
    dmobj_IPersistStream_Release,
    dmobj_IPersistStream_GetClassID,
    unimpl_IPersistStream_IsDirty,
    sys_IPersistStream_Load,
    unimpl_IPersistStream_Save,
    unimpl_IPersistStream_GetSizeMax
};

/* for ClassFactory */
HRESULT create_dmsysextrack(REFIID lpcGUID, void **ppobj)
{
    IDirectMusicSysExTrack *track;
    HRESULT hr;

    *ppobj = NULL;
    if (!(track = calloc(1, sizeof(*track)))) return E_OUTOFMEMORY;
    track->IDirectMusicTrack8_iface.lpVtbl = &dmtrack8_vtbl;
    track->ref = 1;
    list_init(&track->items); /* WINESKIN */
    dmobject_init(&track->dmobj, &CLSID_DirectMusicSysExTrack,
                  (IUnknown *)&track->IDirectMusicTrack8_iface);
    track->dmobj.IPersistStream_iface.lpVtbl = &persiststream_vtbl;

    hr = IDirectMusicTrack8_QueryInterface(&track->IDirectMusicTrack8_iface, lpcGUID, ppobj);
    IDirectMusicTrack8_Release(&track->IDirectMusicTrack8_iface);

    return hr;
}
