/* IDirectMusicAudioPath Implementation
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

struct IDirectMusicAudioPathImpl {
    IDirectMusicAudioPath IDirectMusicAudioPath_iface;
    LONG ref;
    IDirectMusicPerformance8* pPerf;
    IDirectMusicGraph*        pToolGraph;
    IDirectSoundBuffer*       pPrimary;
    struct path_channels channels; /* WINESKIN */

    BOOL fActive;
};

struct audio_path_pchannel_to_buffer
{
    struct list entry;
    DMUS_IO_PCHANNELTOBUFFER_HEADER header;
    GUID guids[];
};

C_ASSERT(sizeof(struct audio_path_pchannel_to_buffer) == offsetof(struct audio_path_pchannel_to_buffer, guids[0]));

/* WINESKIN: an effect of a buffer descriptor (a DSFX form): its header and the data its object loads, laid out as
 * struct path_effect_desc */
struct audio_path_effect
{
    DSOUND_IO_DXDMO_HEADER header;
    DWORD data_size;
    BYTE *data;
};

C_ASSERT(sizeof(struct path_effect_desc) == sizeof(struct audio_path_effect));
C_ASSERT(offsetof(struct path_effect_desc, data) == offsetof(struct audio_path_effect, data));

/* WINESKIN: a buffer descriptor (a dbfl list): the name and kind of a buffer, and for one that isn't a standard
 * buffer its DirectSound buffer configuration (a DSBC form) */
struct audio_path_buffer
{
    struct list entry;
    DMUS_IO_BUFFER_ATTRIBUTES_HEADER header;
    BOOL has_desc;
    DSOUND_IO_DSBUFFERDESC desc;
    DWORD bus_count;
    DWORD buses[WINE_DMUS_MAX_BUFFER_BUSES];
    BOOL has_3d;
    DSOUND_IO_3D params_3d;
    UINT effect_count;
    struct audio_path_effect *effects;
};

struct audio_path_port_config
{
    struct list entry;
    DMUS_IO_PORTCONFIG_HEADER header;
    DMUS_PORTPARAMS8 params;

    struct list pchannel_to_buffer_entries;
    struct list buffers; /* WINESKIN: struct audio_path_buffer */
};

struct audio_path_config
{
    IUnknown IUnknown_iface;
    struct dmobject dmobj;
    LONG ref;

    struct list port_config_entries;
    struct list buffers; /* WINESKIN: struct audio_path_buffer, those outside the port configurations */
};

static inline struct IDirectMusicAudioPathImpl *impl_from_IDirectMusicAudioPath(IDirectMusicAudioPath *iface)
{
    return CONTAINING_RECORD(iface, struct IDirectMusicAudioPathImpl, IDirectMusicAudioPath_iface);
}

/* WINESKIN: NULL for an audio path that isn't of this module */
static const IDirectMusicAudioPathVtbl DirectMusicAudioPathVtbl;
struct path_channels *audiopath_get_channels(IDirectMusicAudioPath *iface)
{
    if (!iface || iface->lpVtbl != &DirectMusicAudioPathVtbl) return NULL;
    return &impl_from_IDirectMusicAudioPath(iface)->channels;
}

static inline struct audio_path_config *impl_from_IPersistStream(IPersistStream *iface)
{
    return CONTAINING_RECORD(iface, struct audio_path_config, dmobj.IPersistStream_iface);
}

void set_audiopath_perf_pointer(IDirectMusicAudioPath *iface, IDirectMusicPerformance8 *performance)
{
    struct IDirectMusicAudioPathImpl *This = impl_from_IDirectMusicAudioPath(iface);
    This->pPerf = performance;
}

void set_audiopath_primary_dsound_buffer(IDirectMusicAudioPath *iface, IDirectSoundBuffer *buffer)
{
    struct IDirectMusicAudioPathImpl *This = impl_from_IDirectMusicAudioPath(iface);
    This->pPrimary = buffer;
}

/*****************************************************************************
 * IDirectMusicAudioPathImpl implementation
 */
static HRESULT WINAPI IDirectMusicAudioPathImpl_QueryInterface (IDirectMusicAudioPath *iface, REFIID riid, void **ppobj)
{
    struct IDirectMusicAudioPathImpl *This = impl_from_IDirectMusicAudioPath(iface);

    TRACE("(%p, %s, %p)\n", This, debugstr_dmguid(riid), ppobj);

    *ppobj = NULL;

    if (IsEqualIID (riid, &IID_IDirectMusicAudioPath) || IsEqualIID (riid, &IID_IUnknown))
        *ppobj = &This->IDirectMusicAudioPath_iface;

    if (*ppobj) {
        IUnknown_AddRef((IUnknown*)*ppobj);
        return S_OK;
    }

    WARN("(%p, %s, %p): not found\n", This, debugstr_dmguid(riid), ppobj);
    return E_NOINTERFACE;
}

static ULONG WINAPI IDirectMusicAudioPathImpl_AddRef (IDirectMusicAudioPath *iface)
{
    struct IDirectMusicAudioPathImpl *This = impl_from_IDirectMusicAudioPath(iface);
    ULONG ref = InterlockedIncrement(&This->ref);

    TRACE("(%p): ref=%ld\n", This, ref);

    return ref;
}

static ULONG WINAPI IDirectMusicAudioPathImpl_Release (IDirectMusicAudioPath *iface)
{
    struct IDirectMusicAudioPathImpl *This = impl_from_IDirectMusicAudioPath(iface);
    ULONG ref = InterlockedDecrement(&This->ref);

    TRACE("(%p): ref=%ld\n", This, ref);

    if (ref == 0) {
        /* WINESKIN: the performance takes back the buffers of a path it has; a closed one's are only released */
        if (!list_empty(&This->channels.entry)) performance_remove_path(This->pPerf, &This->channels);
        while (This->channels.buffer_count) path_buffer_release(This->channels.buffers[--This->channels.buffer_count]);
        path_channels_free(&This->channels);
        if (This->pToolGraph)
            IDirectMusicGraph_Release(This->pToolGraph);
        if (This->pPrimary)
            IDirectSoundBuffer_Release(This->pPrimary);
        This->pPerf = NULL;
        free(This);
    }

    return ref;
}

static HRESULT WINAPI IDirectMusicAudioPathImpl_GetObjectInPath (IDirectMusicAudioPath *iface, DWORD dwPChannel, DWORD dwStage, DWORD dwBuffer,
    REFGUID guidObject, DWORD dwIndex, REFGUID iidInterface, void** ppObject)
{
	struct IDirectMusicAudioPathImpl *This = impl_from_IDirectMusicAudioPath(iface);
	HRESULT hr;

	FIXME("(%p, %ld, %ld, %ld, %s, %ld, %s, %p): stub\n", This, dwPChannel, dwStage, dwBuffer, debugstr_dmguid(guidObject),
            dwIndex, debugstr_dmguid(iidInterface), ppObject);
	    
	switch (dwStage) {
        case DMUS_PATH_BUFFER:
        case DMUS_PATH_BUFFER_DMO:
        case DMUS_PATH_MIXIN_BUFFER:
        case DMUS_PATH_MIXIN_BUFFER_DMO:
        {
          /* WINESKIN: the buffers of the PChannel's range, or of the whole path (DMUS_PCHANNEL_ALL), by index: a
           * buffer of the kind asked for, or an effect of the buffer's, by class and index. The path's mix-in
           * buffers, which are no PChannel's, are counted by themselves. */
          struct path_buffer *path_buffer = NULL;
          IDirectSoundBuffer8 *buffer8;
          BOOL mixin = dwStage == DMUS_PATH_MIXIN_BUFFER || dwStage == DMUS_PATH_MIXIN_BUFFER_DMO;
          UINT i, n;

          if (mixin || dwPChannel == DMUS_PCHANNEL_ALL)
          {
              for (i = 0, n = 0; i < This->channels.buffer_count && !path_buffer; i++)
                  if (This->channels.buffers[i]->mixin == mixin && n++ == dwBuffer) path_buffer = This->channels.buffers[i];
          }
          else for (i = 0; i < This->channels.range_count; i++)
          {
              const struct path_range *range = &This->channels.ranges[i];

              if (dwPChannel < range->base || dwPChannel - range->base >= range->count) continue;
              if (dwBuffer < range->buffer_count && range->buffers[dwBuffer] < This->channels.buffer_count)
                  path_buffer = This->channels.buffers[range->buffers[dwBuffer]];
              break;
          }
          if (!path_buffer) break;

          if (dwStage == DMUS_PATH_BUFFER_DMO || dwStage == DMUS_PATH_MIXIN_BUFFER_DMO)
          {
              if (FAILED(hr = IDirectSoundBuffer_QueryInterface(path_buffer->desc.buffer, &IID_IDirectSoundBuffer8,
                      (void **)&buffer8)))
                  return hr;
              hr = IDirectSoundBuffer8_GetObjectInPath(buffer8, guidObject, dwIndex, iidInterface, ppObject);
              IDirectSoundBuffer8_Release(buffer8);
              return hr;
          }

          if (IsEqualGUID(guidObject, &GUID_NULL) || IsEqualGUID(guidObject, &GUID_All_Objects)
                  || IsEqualGUID(guidObject, &path_buffer->guid))
              return IDirectSoundBuffer_QueryInterface(path_buffer->desc.buffer, iidInterface, ppObject);
          break;
        }

	case DMUS_PATH_PRIMARY_BUFFER: {
	  if (IsEqualIID (iidInterface, &IID_IDirectSound3DListener)) {
            IDirectSoundBuffer_QueryInterface(This->pPrimary, &IID_IDirectSound3DListener, ppObject);
	    return S_OK;
	  } else {
	    FIXME("bad iid...\n");
	  }
	}
	break;

	case DMUS_PATH_AUDIOPATH_GRAPH:
	  {
	    if (IsEqualIID (iidInterface, &IID_IDirectMusicGraph)) {
	      if (NULL == This->pToolGraph) {
		IDirectMusicGraph* pGraph;
		hr = create_dmgraph(&IID_IDirectMusicGraph, (void**)&pGraph);
		if (FAILED(hr))
		  return hr;
		This->pToolGraph = pGraph;
	      }
	      *ppObject = This->pToolGraph;
	      IDirectMusicGraph_AddRef((LPDIRECTMUSICGRAPH) *ppObject);
	      return S_OK;
	    }
	  }
	  break;

	case DMUS_PATH_AUDIOPATH_TOOL:
	  {
	    /* TODO */
	  }
	  break;

	case DMUS_PATH_PERFORMANCE:
	  {
	    /* TODO check wanted GUID */
	    *ppObject = This->pPerf;
	    IUnknown_AddRef((LPUNKNOWN) *ppObject);
	    return S_OK;
	  }
	  break;

	case DMUS_PATH_PERFORMANCE_GRAPH:
	  {
	    IDirectMusicGraph* pPerfoGraph = NULL; 
	    IDirectMusicPerformance8_GetGraph(This->pPerf, &pPerfoGraph);
	    if (NULL == pPerfoGraph) {
	      IDirectMusicGraph* pGraph = NULL;
	      hr = create_dmgraph(&IID_IDirectMusicGraph, (void**)&pGraph);
	      if (FAILED(hr))
		return hr;
	      IDirectMusicPerformance8_SetGraph(This->pPerf, pGraph);
	      pPerfoGraph = pGraph;
	    }
	    *ppObject = pPerfoGraph;
	    return S_OK;
	  }
	  break;

	case DMUS_PATH_PERFORMANCE_TOOL:
	default:
	  break;
	}

	*ppObject = NULL;
	return E_INVALIDARG;
}

static HRESULT WINAPI IDirectMusicAudioPathImpl_Activate(IDirectMusicAudioPath *iface, BOOL activate)
{
    struct IDirectMusicAudioPathImpl *This = impl_from_IDirectMusicAudioPath(iface);

    FIXME("(%p, %d): semi-stub\n", This, activate);

    if (!!activate == This->fActive)
        return S_FALSE;

    /* WINESKIN: see struct path_channels; a path of a closed performance has no PChannels */
    if (!list_empty(&This->channels.entry)) performance_activate_path(This->pPerf, &This->channels, !!activate);
    else This->channels.active = !!activate;

    This->fActive = !!activate;

    return S_OK;
}

static HRESULT WINAPI IDirectMusicAudioPathImpl_SetVolume (IDirectMusicAudioPath *iface, LONG lVolume, DWORD dwDuration)
{
  struct IDirectMusicAudioPathImpl *This = impl_from_IDirectMusicAudioPath(iface);
  TRACE("(%p, %li, %ld)\n", This, lVolume, dwDuration);
  /* WINESKIN: a path of a performance that is closed down has no PChannels */
  if (list_empty(&This->channels.entry)) return DMUS_E_AUDIOPATH_INACTIVE;
  performance_set_path_volume(This->pPerf, iface, max(-9600, min(0, lVolume)), dwDuration);
  return S_OK;
}

/* WINESKIN: see struct path_channels */
static HRESULT WINAPI IDirectMusicAudioPathImpl_ConvertPChannel (IDirectMusicAudioPath *iface, DWORD dwPChannelIn, DWORD* pdwPChannelOut)
{
  struct IDirectMusicAudioPathImpl *This = impl_from_IDirectMusicAudioPath(iface);
  TRACE("(%p, %ld, %p)\n", This, dwPChannelIn, pdwPChannelOut);
  if (!pdwPChannelOut) return E_POINTER;
  if (list_empty(&This->channels.entry)) return DMUS_E_AUDIOPATH_INACTIVE;
  if (dwPChannelIn >= This->channels.count) return DMUS_E_NOT_FOUND;
  *pdwPChannelOut = This->channels.base + dwPChannelIn;
  return S_OK;
}

static const IDirectMusicAudioPathVtbl DirectMusicAudioPathVtbl = {
  IDirectMusicAudioPathImpl_QueryInterface,
  IDirectMusicAudioPathImpl_AddRef,
  IDirectMusicAudioPathImpl_Release,
  IDirectMusicAudioPathImpl_GetObjectInPath,
  IDirectMusicAudioPathImpl_Activate,
  IDirectMusicAudioPathImpl_SetVolume,
  IDirectMusicAudioPathImpl_ConvertPChannel
};

/* IDirectMusicObject */
static HRESULT WINAPI path_config_IDirectMusicObject_ParseDescriptor(IDirectMusicObject *iface,
        IStream *stream, DMUS_OBJECTDESC *desc)
{
    struct chunk_entry riff = {0};
    HRESULT hr;

    TRACE("(%p, %p, %p)\n", iface, stream, desc);

    if (!stream)
        return E_POINTER;
    if (!desc || desc->dwSize != sizeof(*desc))
        return E_INVALIDARG;

    if ((hr = stream_get_chunk(stream, &riff)) != S_OK)
        return hr;
    if (riff.id != FOURCC_RIFF || riff.type != DMUS_FOURCC_AUDIOPATH_FORM) {
        TRACE("loading failed: unexpected %s\n", debugstr_chunk(&riff));
        stream_skip_chunk(stream, &riff);
        return DMUS_E_CHUNKNOTFOUND;
    }

    hr = dmobj_parsedescriptor(stream, &riff, desc,
            DMUS_OBJ_OBJECT|DMUS_OBJ_NAME|DMUS_OBJ_CATEGORY|DMUS_OBJ_VERSION);
    if (FAILED(hr))
        return hr;

    desc->guidClass = CLSID_DirectMusicAudioPathConfig;
    desc->dwValidData |= DMUS_OBJ_CLASS;

    dump_DMUS_OBJECTDESC(desc);
    return S_OK;
}

static const IDirectMusicObjectVtbl dmobject_vtbl = {
    dmobj_IDirectMusicObject_QueryInterface,
    dmobj_IDirectMusicObject_AddRef,
    dmobj_IDirectMusicObject_Release,
    dmobj_IDirectMusicObject_GetDescriptor,
    dmobj_IDirectMusicObject_SetDescriptor,
    path_config_IDirectMusicObject_ParseDescriptor
};

static HRESULT parse_pchannel_to_buffers_list(struct audio_path_port_config *This, IStream *stream, const struct chunk_entry *pchl)
{
    struct chunk_entry chunk = { .parent = pchl };
    struct audio_path_pchannel_to_buffer *pchannel_to_buffer = NULL;
    DMUS_IO_PCHANNELTOBUFFER_HEADER header;
    SIZE_T bytes;
    ULONG i;
    HRESULT hr;

    while ((hr = stream_next_chunk(stream, &chunk)) == S_OK)
    {
        switch (chunk.id)
        {
        case DMUS_FOURCC_PCHANNELS_ITEM:
            hr = stream_read(stream, &header, sizeof(header));
            if (FAILED(hr))
                break;

            TRACE("Got PChannelToBuffer header:\n");
            TRACE("\tdwPChannelCount: %lu\n", header.dwPChannelCount);
            TRACE("\tdwPChannelBase: %lu\n", header.dwPChannelBase);
            TRACE("\tdwBufferCount: %lu\n", header.dwBufferCount);
            TRACE("\tdwFlags: %lx\n", header.dwFlags);

            bytes = chunk.size - sizeof(header);

            if (bytes != sizeof(GUID) * header.dwBufferCount)
            {
                WARN("Invalid size of GUIDs array\n");
                hr = E_FAIL;
                break;
            }

            pchannel_to_buffer = calloc(1, sizeof(*pchannel_to_buffer) + bytes);
            if (!pchannel_to_buffer)
            {
                hr = E_OUTOFMEMORY;
                break;
            }

            pchannel_to_buffer->header = header;
            TRACE("number of GUIDs: %lu\n", pchannel_to_buffer->header.dwBufferCount);

            hr = stream_read(stream, pchannel_to_buffer->guids, bytes);
            if (FAILED(hr))
                break;

            for (i = 0; i < pchannel_to_buffer->header.dwBufferCount; i++)
                TRACE("\tguids[%lu]: %s\n", i, debugstr_dmguid(&pchannel_to_buffer->guids[i]));

            list_add_tail(&This->pchannel_to_buffer_entries, &pchannel_to_buffer->entry);
            pchannel_to_buffer = NULL;
            break;
        case FOURCC_LIST:
            if (chunk.type == DMUS_FOURCC_UNFO_LIST)
                TRACE("Unfo list in PChannelToBuffer is ignored\n");
            else
                WARN("Unknown %s\n", debugstr_chunk(&chunk));
            break;
        case MAKEFOURCC('p','b','g','d'):
            FIXME("Undocumented %s\n", debugstr_chunk(&chunk));
            break;
        default:
            WARN("Unknown %s\n", debugstr_chunk(&chunk));
            break;
        }

        if (FAILED(hr))
            break;
    }

    if (FAILED(hr) && pchannel_to_buffer)
        free(pchannel_to_buffer);
    return hr;
}

/* WINESKIN: see struct audio_path_buffer */
static void audio_path_buffer_destroy(struct audio_path_buffer *buffer)
{
    UINT i;

    for (i = 0; i < buffer->effect_count; i++) free(buffer->effects[i].data);
    free(buffer->effects);
    free(buffer);
}

/* WINESKIN: an effect of a buffer: RIFF 'DSFX' with its header ('fxhr') and the data of its object ('data') */
static HRESULT parse_effect_form(struct audio_path_buffer *buffer, IStream *stream, const struct chunk_entry *form)
{
    struct chunk_entry chunk = { .parent = form };
    struct audio_path_effect effect = {0}, *effects;
    BOOL has_header = FALSE;
    HRESULT hr;

    while ((hr = stream_next_chunk(stream, &chunk)) == S_OK)
    {
        switch (chunk.id)
        {
        case DMUS_FOURCC_DSFX_CHUNK:
            if (FAILED(hr = stream_chunk_get_data(stream, &chunk, &effect.header, sizeof(effect.header)))) break;
            has_header = TRUE;
            TRACE("effect %s flags %#lx send buffer %s\n", debugstr_dmguid(&effect.header.guidDSFXClass),
                    effect.header.dwEffectFlags, debugstr_dmguid(&effect.header.guidSendBuffer));
            break;
        case DMUS_FOURCC_DSFX_DATA:
            free(effect.data);
            effect.data_size = 0;
            if (!(effect.data = malloc(max(chunk.size, 1)))) hr = E_OUTOFMEMORY;
            else if (SUCCEEDED(hr = stream_read(stream, effect.data, chunk.size))) effect.data_size = chunk.size;
            break;
        default:
            WARN("Unknown %s\n", debugstr_chunk(&chunk));
            break;
        }

        if (FAILED(hr)) break;
    }

    if (SUCCEEDED(hr) && !has_header)
    {
        WARN("Effect without a header\n");
        hr = DMUS_E_CHUNKNOTFOUND;
    }
    if (SUCCEEDED(hr) && !(effects = realloc(buffer->effects, (buffer->effect_count + 1) * sizeof(*effects))))
        hr = E_OUTOFMEMORY;
    if (FAILED(hr))
    {
        free(effect.data);
        return hr;
    }

    buffer->effects = effects;
    buffer->effects[buffer->effect_count++] = effect;
    return S_OK;
}

/* WINESKIN: a DirectSound buffer configuration: RIFF 'DSBC' with the buffer's description ('dsbd'), the buses its
 * channels take ('bsid'), its 3D parameters ('ds3d') and the list of its effects ('fxls') */
static HRESULT parse_buffer_config_form(struct audio_path_buffer *buffer, IStream *stream, const struct chunk_entry *form)
{
    struct chunk_entry chunk = { .parent = form }, child;
    HRESULT hr;

    while ((hr = stream_next_chunk(stream, &chunk)) == S_OK)
    {
        switch (MAKE_IDTYPE(chunk.id, chunk.type))
        {
        case DMUS_FOURCC_DSBD_CHUNK:
            if (FAILED(hr = stream_chunk_get_data(stream, &chunk, &buffer->desc, sizeof(buffer->desc)))) break;
            buffer->has_desc = TRUE;
            TRACE("flags %#lx channels %u volume %ld pan %ld\n", buffer->desc.dwFlags, buffer->desc.nChannels,
                    buffer->desc.lVolume, buffer->desc.lPan);
            break;
        case DMUS_FOURCC_BSID_CHUNK:
            buffer->bus_count = min(chunk.size / sizeof(DWORD), ARRAY_SIZE(buffer->buses));
            if (chunk.size / sizeof(DWORD) > ARRAY_SIZE(buffer->buses))
                WARN("Only %u of %lu buses are taken\n", (UINT)ARRAY_SIZE(buffer->buses), chunk.size / (DWORD)sizeof(DWORD));
            hr = stream_read(stream, buffer->buses, buffer->bus_count * sizeof(DWORD));
            break;
        case DMUS_FOURCC_DS3D_CHUNK:
            if (FAILED(hr = stream_chunk_get_data(stream, &chunk, &buffer->params_3d, sizeof(buffer->params_3d)))) break;
            buffer->has_3d = TRUE;
            break;
        case MAKE_IDTYPE(FOURCC_LIST, DMUS_FOURCC_DSBC_LIST):
            memset(&child, 0, sizeof(child));
            child.parent = &chunk;
            while ((hr = stream_next_chunk(stream, &child)) == S_OK)
            {
                if ((child.id == FOURCC_RIFF || child.id == FOURCC_LIST) && child.type == DMUS_FOURCC_DSFX_FORM)
                    hr = parse_effect_form(buffer, stream, &child);
                else
                    WARN("Unknown %s\n", debugstr_chunk(&child));
                if (FAILED(hr)) break;
            }
            break;
        case DMUS_FOURCC_GUID_CHUNK:
        case DMUS_FOURCC_VERSION_CHUNK:
        case MAKE_IDTYPE(FOURCC_LIST, DMUS_FOURCC_UNFO_LIST):
            break;
        default:
            WARN("Unknown %s\n", debugstr_chunk(&chunk));
            break;
        }

        if (FAILED(hr)) break;
    }

    if (SUCCEEDED(hr) && !buffer->has_desc)
    {
        WARN("Buffer configuration without a description\n");
        return DMUS_E_CHUNKNOTFOUND;
    }
    return SUCCEEDED(hr) ? S_OK : hr;
}

/* WINESKIN: a buffer descriptor: LIST 'dbfl' with the buffer's name and kind ('ddah') and, unless it is one of the
 * standard buffers, its DirectSound buffer configuration */
static HRESULT parse_buffer_list(struct list *buffers, IStream *stream, const struct chunk_entry *dbfl)
{
    struct chunk_entry chunk = { .parent = dbfl };
    struct audio_path_buffer *buffer;
    BOOL has_header = FALSE;
    HRESULT hr;

    if (!(buffer = calloc(1, sizeof(*buffer)))) return E_OUTOFMEMORY;

    while ((hr = stream_next_chunk(stream, &chunk)) == S_OK)
    {
        if (chunk.id == DMUS_FOURCC_DSBUFFATTR_ITEM)
        {
            if (FAILED(hr = stream_chunk_get_data(stream, &chunk, &buffer->header, sizeof(buffer->header)))) break;
            has_header = TRUE;
            TRACE("buffer %s flags %#lx\n", debugstr_dmguid(&buffer->header.guidBufferID), buffer->header.dwFlags);
        }
        else if ((chunk.id == FOURCC_RIFF || chunk.id == FOURCC_LIST) && chunk.type == DMUS_FOURCC_DSBC_FORM)
        {
            if (FAILED(hr = parse_buffer_config_form(buffer, stream, &chunk))) break;
        }
        else WARN("Unknown %s\n", debugstr_chunk(&chunk));
    }

    if (SUCCEEDED(hr) && !has_header)
    {
        WARN("Buffer descriptor without a header\n");
        hr = DMUS_E_CHUNKNOTFOUND;
    }
    if (FAILED(hr))
    {
        audio_path_buffer_destroy(buffer);
        return hr;
    }

    list_add_tail(buffers, &buffer->entry);
    return S_OK;
}

static void port_config_destroy(struct audio_path_port_config *port_config)
{
    struct audio_path_pchannel_to_buffer *pchannel_to_buffer, *next_pchannel_to_buffer;
    struct audio_path_buffer *buffer, *next_buffer;

    LIST_FOR_EACH_ENTRY_SAFE(buffer, next_buffer, &port_config->buffers, struct audio_path_buffer, entry)
    {
        list_remove(&buffer->entry);
        audio_path_buffer_destroy(buffer);
    }
    LIST_FOR_EACH_ENTRY_SAFE(pchannel_to_buffer, next_pchannel_to_buffer, &port_config->pchannel_to_buffer_entries,
        struct audio_path_pchannel_to_buffer, entry)
    {
        list_remove(&pchannel_to_buffer->entry);
        free(pchannel_to_buffer);
    }
    free(port_config);
}

static HRESULT parse_port_config_list(struct audio_path_config *This, IStream *stream, const struct chunk_entry *pcfl)
{
    struct chunk_entry chunk = { .parent = pcfl };
    struct audio_path_port_config *port_config = calloc(1, sizeof(*port_config));
    HRESULT hr;

    if (!port_config)
        return E_OUTOFMEMORY;

    list_init(&port_config->pchannel_to_buffer_entries);
    list_init(&port_config->buffers);

    while ((hr = stream_next_chunk(stream, &chunk)) == S_OK)
    {
        switch (chunk.id)
        {
        case DMUS_FOURCC_PORTCONFIG_ITEM:
            hr = stream_chunk_get_data(stream, &chunk, &port_config->header, sizeof(port_config->header));
            if (FAILED(hr))
                break;
            TRACE("Got PortConfig header:\n");
            TRACE("\tdwPChannelBase: %lu\n", port_config->header.dwPChannelBase);
            TRACE("\tdwPChannelCount: %lu\n", port_config->header.dwPChannelCount);
            TRACE("\tdwFlags: %lx\n", port_config->header.dwFlags);
            TRACE("\tguidPort: %s\n", debugstr_dmguid(&port_config->header.guidPort));
            break;
        case DMUS_FOURCC_PORTPARAMS_ITEM:
            hr = stream_chunk_get_data(stream, &chunk, &port_config->params, sizeof(port_config->params));
            if (FAILED(hr))
                break;
            TRACE("Got PortConfig params:\n");
            TRACE("\tdwSize: %lu\n", port_config->params.dwSize);
            TRACE("\tdwValidParams: %lx\n", port_config->params.dwValidParams);
            if (port_config->params.dwValidParams & DMUS_PORTPARAMS_VOICES)
                TRACE("\tvoices: %lu\n", port_config->params.dwVoices);
            if (port_config->params.dwValidParams & DMUS_PORTPARAMS_CHANNELGROUPS)
                TRACE("\tchannel groups: %lu\n", port_config->params.dwChannelGroups);
            if (port_config->params.dwValidParams & DMUS_PORTPARAMS_AUDIOCHANNELS)
                TRACE("\taudio channels: %lu\n", port_config->params.dwAudioChannels);
            if (port_config->params.dwValidParams & DMUS_PORTPARAMS_SAMPLERATE)
                TRACE("\tsample rate: %lu\n", port_config->params.dwSampleRate);
            if (port_config->params.dwValidParams & DMUS_PORTPARAMS_EFFECTS)
                TRACE("\teffects: %lx\n", port_config->params.dwEffectFlags);
            if (port_config->params.dwValidParams & DMUS_PORTPARAMS_SHARE)
                TRACE("\tshare: %d\n", port_config->params.fShare);
            if (port_config->params.dwValidParams & DMUS_PORTPARAMS_FEATURES)
                TRACE("\tfeatures: %lx\n", port_config->params.dwFeatures);
            break;
        case FOURCC_LIST:
            if (chunk.type == DMUS_FOURCC_DSBUFFER_LIST)
                hr = parse_buffer_list(&port_config->buffers, stream, &chunk); /* WINESKIN */
            else if (chunk.type == DMUS_FOURCC_PCHANNELS_LIST)
                hr = parse_pchannel_to_buffers_list(port_config, stream, &chunk);
            else if (chunk.type == DMUS_FOURCC_UNFO_LIST)
                TRACE("Unfo list in PortConfig is ignored\n");
            else
                WARN("Unknown %s\n", debugstr_chunk(&chunk));
            break;
        default:
            WARN("Unknown %s\n", debugstr_chunk(&chunk));
        }

        if (FAILED(hr))
            break;
    }

    if (FAILED(hr))
        port_config_destroy(port_config);
    else
        list_add_tail(&This->port_config_entries, &port_config->entry);
    return hr;
}

static HRESULT parse_port_configs_list(struct audio_path_config *This, IStream *stream, const struct chunk_entry *pcsl)
{
    struct chunk_entry chunk = { .parent = pcsl };
    HRESULT hr;

    while ((hr = stream_next_chunk(stream, &chunk)) == S_OK)
    {
        switch (MAKE_IDTYPE(chunk.id, chunk.type))
        {
        case MAKE_IDTYPE(FOURCC_LIST, DMUS_FOURCC_PORTCONFIG_LIST):
            hr = parse_port_config_list(This, stream, &chunk);
            if (FAILED(hr))
                return hr;
            break;
        default:
            WARN("Unknown %s\n", debugstr_chunk(&chunk));
            break;
        }
    }
    return SUCCEEDED(hr) ? S_OK : hr;
}

/* IPersistStream */
static HRESULT WINAPI path_config_IPersistStream_Load(IPersistStream *iface, IStream *stream)
{
    struct audio_path_config *This = impl_from_IPersistStream(iface);
    struct chunk_entry riff = {0}, chunk = {0};
    HRESULT hr = S_OK;

    FIXME("(%p, %p): Loading\n", This, stream);

    if (!stream)
        return E_POINTER;

    hr = stream_get_chunk(stream, &riff);
    if (FAILED(hr))
    {
        WARN("Failed to get chunk %#lx.\n", hr);
        return hr;
    }

    if (MAKE_IDTYPE(riff.id, riff.type) != MAKE_IDTYPE(FOURCC_RIFF, DMUS_FOURCC_AUDIOPATH_FORM))
    {
        WARN("loading failed: unexpected %s\n", debugstr_chunk(&riff));
        return E_UNEXPECTED;
    }

    if (FAILED(hr = dmobj_parsedescriptor(stream, &riff, &This->dmobj.desc,
            DMUS_OBJ_OBJECT | DMUS_OBJ_VERSION | DMUS_OBJ_NAME | DMUS_OBJ_CATEGORY))
                || FAILED(hr = stream_reset_chunk_data(stream, &riff)))
    {
        WARN("Failed to parse descriptor %#lx.\n", hr);
        return hr;
    }
    This->dmobj.desc.guidClass = CLSID_DirectMusicAudioPathConfig;
    This->dmobj.desc.dwValidData |= DMUS_OBJ_CLASS;

    chunk.parent = &riff;
    while ((hr = stream_next_chunk(stream, &chunk)) == S_OK)
    {
        switch (MAKE_IDTYPE(chunk.id, chunk.type))
        {
        case MAKE_IDTYPE(FOURCC_LIST,  DMUS_FOURCC_PORTCONFIGS_LIST):
            hr = parse_port_configs_list(This, stream, &chunk);
            if (FAILED(hr))
                return hr;
            break;
        case MAKE_IDTYPE(FOURCC_LIST, DMUS_FOURCC_DSBUFFER_LIST):
            if (FAILED(hr = parse_buffer_list(&This->buffers, stream, &chunk))) /* WINESKIN */
                return hr;
            break;
        case MAKE_IDTYPE(FOURCC_LIST, MAKEFOURCC('p','a','p','d')):
            FIXME("Undocumented %s\n", debugstr_chunk(&chunk));
            break;
        case MAKE_IDTYPE(FOURCC_LIST, DMUS_FOURCC_UNFO_LIST):
            WARN("Unknown %s\n", debugstr_chunk(&chunk));
            break;
        case DMUS_FOURCC_GUID_CHUNK:
        case DMUS_FOURCC_VERSION_CHUNK:
            /* Already parsed in dmobj_parsedescriptor. */
            break;
        default:
            WARN("Unknown %s\n", debugstr_chunk(&chunk));
            break;
        }
    }
    TRACE("Finished parsing %#lx\n", hr);
    return SUCCEEDED(hr) ? S_OK : hr;
}

static const IPersistStreamVtbl persiststream_vtbl = {
    dmobj_IPersistStream_QueryInterface,
    dmobj_IPersistStream_AddRef,
    dmobj_IPersistStream_Release,
    dmobj_IPersistStream_GetClassID,
    unimpl_IPersistStream_IsDirty,
    path_config_IPersistStream_Load,
    unimpl_IPersistStream_Save,
    unimpl_IPersistStream_GetSizeMax
};

static inline struct audio_path_config *impl_from_IUnknown(IUnknown *iface)
{
    return CONTAINING_RECORD(iface, struct audio_path_config, IUnknown_iface);
}

static HRESULT WINAPI path_config_IUnknown_QueryInterface(IUnknown *iface, REFIID riid, void **ppobj)
{
    struct audio_path_config *This = impl_from_IUnknown(iface);

    TRACE("(%p, %s, %p)\n", This, debugstr_dmguid(riid), ppobj);

    *ppobj = NULL;

    if (IsEqualIID (riid, &IID_IUnknown))
        *ppobj = &This->IUnknown_iface;
    else if (IsEqualIID (riid, &IID_IDirectMusicObject))
        *ppobj = &This->dmobj.IDirectMusicObject_iface;
    else if (IsEqualIID (riid, &IID_IPersistStream))
        *ppobj = &This->dmobj.IPersistStream_iface;

    if (*ppobj)
    {
        IUnknown_AddRef((IUnknown*)*ppobj);
        return S_OK;
    }

    WARN("(%p, %s, %p): not found\n", This, debugstr_dmguid(riid), ppobj);
    return E_NOINTERFACE;
}

static ULONG WINAPI path_config_IUnknown_AddRef(IUnknown *unk)
{
    struct audio_path_config *This = impl_from_IUnknown(unk);
    ULONG ref = InterlockedIncrement(&This->ref);

    TRACE("(%p): ref=%ld\n", This, ref);

    return ref;
}

static ULONG WINAPI path_config_IUnknown_Release(IUnknown *unk)
{
    struct audio_path_config *This = impl_from_IUnknown(unk);
    ULONG ref = InterlockedDecrement(&This->ref);

    TRACE("(%p): ref=%ld\n", This, ref);

    if (!ref)
    {
        struct audio_path_port_config *config, *next_config;
        struct audio_path_buffer *buffer, *next_buffer;
        LIST_FOR_EACH_ENTRY_SAFE(config, next_config, &This->port_config_entries, struct audio_path_port_config, entry)
        {
            list_remove(&config->entry);
            port_config_destroy(config);
        }
        LIST_FOR_EACH_ENTRY_SAFE(buffer, next_buffer, &This->buffers, struct audio_path_buffer, entry)
        {
            list_remove(&buffer->entry);
            audio_path_buffer_destroy(buffer);
        }
        free(This);
    }
    return ref;
}

static const IUnknownVtbl path_config_unk_vtbl =
{
    path_config_IUnknown_QueryInterface,
    path_config_IUnknown_AddRef,
    path_config_IUnknown_Release,
};

/* WINESKIN: the DirectSound capabilities a buffer descriptor can ask for */
#define PATH_BUFFER_CAPS (DSBCAPS_LOCSOFTWARE | DSBCAPS_CTRL3D | DSBCAPS_CTRLFREQUENCY | DSBCAPS_CTRLPAN \
        | DSBCAPS_CTRLVOLUME | DSBCAPS_CTRLPOSITIONNOTIFY | DSBCAPS_CTRLFX | DSBCAPS_STICKYFOCUS | DSBCAPS_GLOBALFOCUS \
        | DSBCAPS_GETCURRENTPOSITION2 | DSBCAPS_MUTE3DATMAXDISTANCE | DSBCAPS_LOCDEFER)

/* WINESKIN: the buffer a GUID of a PChannel-to-buffer entry names: the one of the port configuration's or the
 * path's buffer descriptor of that name, made as the descriptor says, or without a descriptor a standard buffer: stereo
 * and reverb ones are the performance's shared ones of music, as the standard audio path's (a stereo one alone a stereo
 * one of the path's own), 3D and mono ones the path's own. FALSE for a buffer that can't be made. */
static BOOL path_config_get_buffer_desc(struct audio_path_config *This, struct audio_path_port_config *port_config,
        const GUID *guid, BOOL with_reverb, struct path_buffer_desc *desc)
{
    struct audio_path_buffer *buffer, *found = NULL;
    struct audio_path_port_config *other;
    BOOL mixin;
    UINT i;

    LIST_FOR_EACH_ENTRY(buffer, &port_config->buffers, struct audio_path_buffer, entry)
        if (!found && IsEqualGUID(&buffer->header.guidBufferID, guid)) found = buffer;
    LIST_FOR_EACH_ENTRY(buffer, &This->buffers, struct audio_path_buffer, entry)
        if (!found && IsEqualGUID(&buffer->header.guidBufferID, guid)) found = buffer;
    /* a buffer that an effect sends to can be any port configuration's */
    LIST_FOR_EACH_ENTRY(other, &This->port_config_entries, struct audio_path_port_config, entry)
        LIST_FOR_EACH_ENTRY(buffer, &other->buffers, struct audio_path_buffer, entry)
            if (!found && IsEqualGUID(&buffer->header.guidBufferID, guid)) found = buffer;

    if (!found)
    {
        BOOL shared = IsEqualGUID(guid, &GUID_Buffer_Reverb) || IsEqualGUID(guid, &GUID_Buffer_EnvReverb)
                || (with_reverb && IsEqualGUID(guid, &GUID_Buffer_Stereo));

        if (path_buffer_desc_standard(guid, shared, desc)) return TRUE;
        FIXME("Unsupported buffer guid %s\n", debugstr_dmguid(guid));
        return FALSE;
    }

    mixin = !!(found->header.dwFlags & DMUS_BUFFERF_MIXIN);
    if ((found->header.dwFlags & DMUS_BUFFERF_DEFINED) || !found->has_desc)
    {
        if (path_buffer_desc_standard(guid, !!(found->header.dwFlags & DMUS_BUFFERF_SHARED), desc)) return TRUE;
        FIXME("Unsupported standard buffer %s\n", debugstr_dmguid(guid));
        return FALSE;
    }
    /* a channel for each speaker location at most */
    if (!found->desc.nChannels || found->desc.nChannels > WINE_DMUS_MAX_BUFFER_BUSES)
    {
        FIXME("Buffer %s of %u channels is not supported\n", debugstr_dmguid(guid), found->desc.nChannels);
        return FALSE;
    }

    memset(desc, 0, sizeof(*desc));
    desc->guid = *guid;
    desc->shared = !!(found->header.dwFlags & DMUS_BUFFERF_SHARED);
    desc->flags = found->desc.dwFlags & PATH_BUFFER_CAPS;
    if (found->desc.dwFlags & ~PATH_BUFFER_CAPS)
        WARN("Buffer %s: capabilities %#lx are left out\n", debugstr_dmguid(guid), found->desc.dwFlags & ~PATH_BUFFER_CAPS);
    desc->channels = found->desc.nChannels;
    desc->volume = found->desc.lVolume;
    desc->pan = found->desc.lPan;
    desc->effect_count = found->effect_count;
    desc->effects = (const struct path_effect_desc *)found->effects;

    /* a mix-in buffer has effects and no buses: the synthesizer renders nothing to it */
    if (mixin)
    {
        desc->mixin = TRUE;
        desc->flags |= DSBCAPS_CTRLFX;
        desc->flags &= ~(DSBCAPS_CTRL3D | DSBCAPS_MUTE3DATMAXDISTANCE);
        return TRUE;
    }

    /* the bus of each channel from the first on (a stereo buffer with one bus takes its left and right): without bus
       ids a mono buffer has mono sound, a stereo one the left and right, and one of more channels the speaker
       locations from the front left on */
    if (found->bus_count)
    {
        desc->bus_count = min(found->bus_count, desc->channels);
        memcpy(desc->functions, found->buses, desc->bus_count * sizeof(DWORD));
    }
    else if (desc->channels == 1)
    {
        desc->bus_count = 1;
        desc->functions[0] = DSBUSID_DYNAMIC_0;
    }
    else
    {
        desc->bus_count = desc->channels;
        for (i = 0; i < desc->bus_count; i++) desc->functions[i] = DSBUSID_FIRST_SPKR_LOC + i;
    }
    /* a dynamic bus is one of the buffer's own, with mono sound */
    for (i = 0; i < desc->bus_count; i++)
        if (desc->functions[i] >= DSBUSID_DYNAMIC_0 && desc->functions[i] != DSBUSID_NULL)
            desc->functions[i] = DSBUSID_DYNAMIC_0;

    if (found->has_3d) desc->params_3d = &found->params_3d;
    return TRUE;
}

/* WINESKIN: see struct path_desc */
void path_desc_free(struct path_desc *desc)
{
    UINT i;

    for (i = 0; i < desc->range_count; i++) free(desc->ranges[i].buffers);
    free(desc->ranges);
    free(desc->buffers);
    memset(desc, 0, sizeof(*desc));
}

/* WINESKIN: the path a configuration describes: each PChannel-to-buffer entry of its port configurations is a range
 * of the path's PChannels with the buffers its GUIDs name (see path_config_get_buffer_desc()); a name is one buffer
 * in the path however many entries have it. The port configurations are parts of the one port the audio paths share
 * (see performance_add_path()), which has the parameters of the first. desc and what it points to are valid while
 * the configuration is; path_desc_free() frees it. */
HRESULT path_config_get_audio_path_params(IUnknown *iface, struct path_desc *desc, DMUS_PORTPARAMS *params)
{
    struct audio_path_config *This = impl_from_IUnknown(iface);
    struct audio_path_port_config *port_config, *first;
    struct audio_path_pchannel_to_buffer *entry;
    struct path_buffer_desc buffer_desc;
    DWORD groups = 0;
    UINT i, j, n;
    void *ptr;

    memset(desc, 0, sizeof(*desc));

    if (list_empty(&This->port_config_entries)) return DMUS_E_NOT_INIT;
    first = LIST_ENTRY(list_head(&This->port_config_entries), struct audio_path_port_config, entry);

    LIST_FOR_EACH_ENTRY(port_config, &This->port_config_entries, struct audio_path_port_config, entry)
    {
        if (port_config != first)
            WARN("The PChannels of port %s are on the port of the first port configuration\n",
                    debugstr_dmguid(&port_config->header.guidPort));
        groups = max(groups, (port_config->header.dwPChannelBase + port_config->header.dwPChannelCount + 15) / 16);

        LIST_FOR_EACH_ENTRY(entry, &port_config->pchannel_to_buffer_entries, struct audio_path_pchannel_to_buffer, entry)
        {
            struct path_range_desc *range;
            BOOL with_reverb = FALSE;

            if (!(ptr = realloc(desc->ranges, (desc->range_count + 1) * sizeof(*desc->ranges)))) goto failed;
            desc->ranges = ptr;
            range = &desc->ranges[desc->range_count];
            memset(range, 0, sizeof(*range));
            range->base = entry->header.dwPChannelBase;
            range->count = entry->header.dwPChannelCount;
            if (!(range->buffers = calloc(max(entry->header.dwBufferCount, 1), sizeof(*range->buffers)))) goto failed;
            desc->range_count++;

            for (i = 0; i < entry->header.dwBufferCount; i++)
                if (IsEqualGUID(&entry->guids[i], &GUID_Buffer_Reverb)) with_reverb = TRUE;

            for (i = 0; i < entry->header.dwBufferCount; i++)
            {
                for (j = 0; j < desc->buffer_count; j++)
                    if (IsEqualGUID(&desc->buffers[j].guid, &entry->guids[i])) break;
                if (j == desc->buffer_count)
                {
                    if (!path_config_get_buffer_desc(This, port_config, &entry->guids[i], with_reverb, &buffer_desc))
                        continue;
                    if (buffer_desc.mixin)
                    {
                        WARN("PChannels %lu-%lu name the mix-in buffer %s\n", range->base, range->base + range->count - 1,
                                debugstr_dmguid(&entry->guids[i]));
                        range->mixin = TRUE;
                        continue;
                    }
                    if (!(ptr = realloc(desc->buffers, (desc->buffer_count + 1) * sizeof(*desc->buffers)))) goto failed;
                    desc->buffers = ptr;
                    desc->buffers[desc->buffer_count++] = buffer_desc;
                }
                range->buffers[range->buffer_count++] = j;
            }
        }
    }

    /* the mix-in buffers that effects of the path's buffers send to, and those that these send to */
    for (i = 0; i < desc->buffer_count; i++)
    {
        UINT count = desc->buffers[i].effect_count;

        for (n = 0; n < count; n++)
        {
            const GUID *guid = &desc->buffers[i].effects[n].header.guidSendBuffer;

            if (IsEqualGUID(guid, &GUID_NULL)) continue;
            for (j = 0; j < desc->buffer_count; j++)
                if (IsEqualGUID(&desc->buffers[j].guid, guid)) break;
            if (j < desc->buffer_count) continue;
            if (!path_config_get_buffer_desc(This, first, guid, FALSE, &buffer_desc) || !buffer_desc.mixin)
            {
                WARN("Send buffer %s is no mix-in buffer\n", debugstr_dmguid(guid));
                continue;
            }
            if (!(ptr = realloc(desc->buffers, (desc->buffer_count + 1) * sizeof(*desc->buffers)))) goto failed;
            desc->buffers = ptr;
            desc->buffers[desc->buffer_count++] = buffer_desc;
        }
    }

    /* the path has the PChannels of all its port configurations */
    *params = first->params;
    if (!(params->dwValidParams & DMUS_PORTPARAMS_CHANNELGROUPS))
    {
        params->dwValidParams |= DMUS_PORTPARAMS_CHANNELGROUPS;
        params->dwChannelGroups = groups;
    }
    else params->dwChannelGroups = max(params->dwChannelGroups, groups);
    if (!(params->dwValidParams & DMUS_PORTPARAMS_AUDIOCHANNELS))
    {
        params->dwValidParams |= DMUS_PORTPARAMS_AUDIOCHANNELS;
        params->dwAudioChannels = 2;
    }
    return S_OK;

failed:
    path_desc_free(desc);
    return E_OUTOFMEMORY;
}

/* for ClassFactory */
HRESULT create_dmaudiopath(REFIID riid, void **ppobj)
{
    IDirectMusicAudioPathImpl* obj;
    HRESULT hr;

    *ppobj = NULL;
    if (!(obj = calloc(1, sizeof(*obj)))) return E_OUTOFMEMORY;
    obj->IDirectMusicAudioPath_iface.lpVtbl = &DirectMusicAudioPathVtbl;
    obj->ref = 1;
    list_init(&obj->channels.entry); /* WINESKIN */

    hr = IDirectMusicAudioPath_QueryInterface(&obj->IDirectMusicAudioPath_iface, riid, ppobj);
    IDirectMusicAudioPath_Release(&obj->IDirectMusicAudioPath_iface);
    return hr;
}

HRESULT create_dmaudiopath_config(REFIID riid, void **ppobj)
{
    struct audio_path_config *obj;
    HRESULT hr;

    *ppobj = NULL;
    if (!(obj = calloc(1, sizeof(*obj)))) return E_OUTOFMEMORY;
    dmobject_init(&obj->dmobj, &CLSID_DirectMusicAudioPathConfig, &obj->IUnknown_iface);
    obj->IUnknown_iface.lpVtbl = &path_config_unk_vtbl;
    obj->dmobj.IDirectMusicObject_iface.lpVtbl = &dmobject_vtbl;
    obj->dmobj.IPersistStream_iface.lpVtbl = &persiststream_vtbl;
    obj->ref = 1;

    list_init(&obj->port_config_entries);
    list_init(&obj->buffers);

    hr = IUnknown_QueryInterface(&obj->IUnknown_iface, riid, ppobj);
    IUnknown_Release(&obj->IUnknown_iface);
    return hr;
}
