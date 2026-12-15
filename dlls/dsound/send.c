/*
 * DirectSound send effects and mix-in buffers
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

/* A send effect is an entry of a buffer's effect chain (IDirectSoundBuffer8::SetFX()) of class GUID_DSFX_SEND,
 * whose DSEFFECTDESC.dwReserved1 is the IDirectSoundBuffer of a mix-in buffer of the same device. It is no DMO: what
 * the effects before it in the chain made of the buffer's sound is also added, at the send's attenuation, to the
 * mix-in buffer. GetObjectInPath() gives its IDirectSoundFXSend and its IPersistStream, whose stream is a DSFXSend.
 *
 * A mix-in buffer is a secondary buffer created with DSBCAPS_MIXIN. It has no sound of its own and no memory
 * (dwBufferBytes is not used; Lock(), SetCurrentPosition() and DuplicateSoundBuffer() say DSERR_INVALIDCALL): the
 * mixer takes what the sends gave it, runs the buffer's own effect chain over it and plays it with the buffer's
 * volume and pan, always as looping, until it is stopped.
 *
 * The sends write into the mix-in buffer's ring, in frames of the mix-in buffer's rate and channels, each at a
 * place of its own a few frames ahead of where the mixer reads: the two buffers take whole frames of their own
 * rates for each mixing period, so what one gives and the other takes in a period differ by a frame or more.
 * Different rates are brought together by linear interpolation. */

#define COBJMACROS

#include <stdarg.h>
#include <math.h>

#include "windef.h"
#include "winbase.h"
#include "winuser.h"
#include "mmsystem.h"
#include "wine/debug.h"
#include "dsound.h"
#include "dsound_private.h"

WINE_DEFAULT_DEBUG_CHANNEL(dsound);

struct ds_send
{
    IDirectSoundFXSend IDirectSoundFXSend_iface;
    IPersistStream IPersistStream_iface;
    LONG ref;

    LONG attenuation;
    BOOL dirty;

    /* the mix-in buffer; set to NULL, with the device's buffer list locked, when that buffer is destroyed */
    IDirectSoundBufferImpl *dest;

    /* the mixer's: where in the mix-in buffer's stream the send writes next, the place of that frame between
     * the source's frames (in source frames after the last frame of the block before), and that last frame */
    BOOL restart;
    DWORD epoch;
    ULONGLONG written;
    double pos;
    float last[DS_MAX_CHANNELS];
    float *scratch;
    DWORD scratch_len;
};

static inline struct ds_send *impl_from_IDirectSoundFXSend(IDirectSoundFXSend *iface)
{
    return CONTAINING_RECORD(iface, struct ds_send, IDirectSoundFXSend_iface);
}

static inline struct ds_send *impl_from_IPersistStream(IPersistStream *iface)
{
    return CONTAINING_RECORD(iface, struct ds_send, IPersistStream_iface);
}

HRESULT ds_send_query_interface(struct ds_send *send, REFIID iid, void **out)
{
    if (IsEqualGUID(iid, &IID_IUnknown) || IsEqualGUID(iid, &IID_IDirectSoundFXSend))
        *out = &send->IDirectSoundFXSend_iface;
    else if (IsEqualGUID(iid, &IID_IPersist) || IsEqualGUID(iid, &IID_IPersistStream))
        *out = &send->IPersistStream_iface;
    else
    {
        *out = NULL;
        return E_NOINTERFACE;
    }
    InterlockedIncrement(&send->ref);
    return S_OK;
}

static ULONG send_release(struct ds_send *send)
{
    ULONG ref = InterlockedDecrement(&send->ref);

    if (!ref)
    {
        free(send->scratch);
        free(send);
    }
    return ref;
}

void ds_send_release(struct ds_send *send)
{
    send_release(send);
}

static HRESULT WINAPI send_QueryInterface(IDirectSoundFXSend *iface, REFIID iid, void **out)
{
    struct ds_send *send = impl_from_IDirectSoundFXSend(iface);

    TRACE("(%p,%s,%p)\n", send, debugstr_guid(iid), out);

    if (!out) return E_POINTER;
    return ds_send_query_interface(send, iid, out);
}

static ULONG WINAPI send_AddRef(IDirectSoundFXSend *iface)
{
    struct ds_send *send = impl_from_IDirectSoundFXSend(iface);
    return InterlockedIncrement(&send->ref);
}

static ULONG WINAPI send_Release(IDirectSoundFXSend *iface)
{
    struct ds_send *send = impl_from_IDirectSoundFXSend(iface);
    return send_release(send);
}

static HRESULT send_set_attenuation(struct ds_send *send, LONG attenuation)
{
    if (attenuation < DSBVOLUME_MIN || attenuation > DSBVOLUME_MAX)
    {
        WARN("attenuation %ld is out of range\n", attenuation);
        return DSERR_INVALIDPARAM;
    }
    InterlockedExchange(&send->attenuation, attenuation);
    send->dirty = TRUE;
    return DS_OK;
}

static HRESULT WINAPI send_SetAllParameters(IDirectSoundFXSend *iface, const DSFXSend *params)
{
    struct ds_send *send = impl_from_IDirectSoundFXSend(iface);

    TRACE("(%p,%p)\n", send, params);

    if (!params) return DSERR_INVALIDPARAM;
    return send_set_attenuation(send, params->lAttenuation);
}

static HRESULT WINAPI send_GetAllParameters(IDirectSoundFXSend *iface, DSFXSend *params)
{
    struct ds_send *send = impl_from_IDirectSoundFXSend(iface);

    TRACE("(%p,%p)\n", send, params);

    if (!params) return DSERR_INVALIDPARAM;
    params->lAttenuation = send->attenuation;
    return DS_OK;
}

static const IDirectSoundFXSendVtbl send_vtbl =
{
    send_QueryInterface,
    send_AddRef,
    send_Release,
    send_SetAllParameters,
    send_GetAllParameters,
};

static HRESULT WINAPI send_persist_QueryInterface(IPersistStream *iface, REFIID iid, void **out)
{
    struct ds_send *send = impl_from_IPersistStream(iface);
    return send_QueryInterface(&send->IDirectSoundFXSend_iface, iid, out);
}

static ULONG WINAPI send_persist_AddRef(IPersistStream *iface)
{
    struct ds_send *send = impl_from_IPersistStream(iface);
    return send_AddRef(&send->IDirectSoundFXSend_iface);
}

static ULONG WINAPI send_persist_Release(IPersistStream *iface)
{
    struct ds_send *send = impl_from_IPersistStream(iface);
    return send_Release(&send->IDirectSoundFXSend_iface);
}

static HRESULT WINAPI send_persist_GetClassID(IPersistStream *iface, CLSID *clsid)
{
    if (!clsid) return E_POINTER;
    *clsid = GUID_DSFX_SEND;
    return S_OK;
}

static HRESULT WINAPI send_persist_IsDirty(IPersistStream *iface)
{
    struct ds_send *send = impl_from_IPersistStream(iface);
    return send->dirty ? S_OK : S_FALSE;
}

/* The stream holds a DSFXSend. A longer stream (8 bytes, say) loads too: Load reads the DSFXSend and leaves what
 * follows it in the stream; a shorter one is E_FAIL. */
static HRESULT WINAPI send_persist_Load(IPersistStream *iface, IStream *stream)
{
    struct ds_send *send = impl_from_IPersistStream(iface);
    DSFXSend params = {0};
    ULONG read = 0;
    HRESULT hr;

    TRACE("(%p,%p)\n", send, stream);

    if (!stream) return E_POINTER;
    if (FAILED(hr = IStream_Read(stream, &params, sizeof(params), &read))) return hr;
    if (read < sizeof(params)) return E_FAIL;
    if (FAILED(hr = send_set_attenuation(send, params.lAttenuation))) return hr;
    send->dirty = FALSE;
    return S_OK;
}

static HRESULT WINAPI send_persist_Save(IPersistStream *iface, IStream *stream, BOOL clear_dirty)
{
    struct ds_send *send = impl_from_IPersistStream(iface);
    DSFXSend params = {send->attenuation};
    HRESULT hr;

    TRACE("(%p,%p,%d)\n", send, stream, clear_dirty);

    if (!stream) return E_POINTER;
    if (SUCCEEDED(hr = IStream_Write(stream, &params, sizeof(params), NULL)) && clear_dirty) send->dirty = FALSE;
    return hr;
}

static HRESULT WINAPI send_persist_GetSizeMax(IPersistStream *iface, ULARGE_INTEGER *size)
{
    if (!size) return E_POINTER;
    size->QuadPart = sizeof(DSFXSend);
    return S_OK;
}

static const IPersistStreamVtbl send_persist_vtbl =
{
    send_persist_QueryInterface,
    send_persist_AddRef,
    send_persist_Release,
    send_persist_GetClassID,
    send_persist_IsDirty,
    send_persist_Load,
    send_persist_Save,
    send_persist_GetSizeMax,
};

HRESULT ds_send_create(IDirectSoundBufferImpl *dest, struct ds_send **out)
{
    struct ds_send *send;

    if (!(send = calloc(1, sizeof(*send)))) return DSERR_OUTOFMEMORY;
    send->IDirectSoundFXSend_iface.lpVtbl = &send_vtbl;
    send->IPersistStream_iface.lpVtbl = &send_persist_vtbl;
    send->ref = 1;
    send->dest = dest;
    send->restart = TRUE;
    *out = send;
    return DS_OK;
}

/* with the device's buffer list locked */
IDirectSoundBufferImpl *ds_send_get_dest(const struct ds_send *send)
{
    return send->dest;
}

/* with the device's buffer list locked for writing */
void ds_send_clear_dest(struct ds_send *send, const IDirectSoundBufferImpl *dest)
{
    if (send->dest == dest) send->dest = NULL;
}

/* The source's stream starts anew: nothing of the block before goes into the next one. */
void ds_send_restart(struct ds_send *send)
{
    send->restart = TRUE;
}

/* The mixer: the mix-in buffer starts playing. */
void ds_mixin_restart(IDirectSoundBufferImpl *dsb)
{
    if (!dsb->mixin_ring) return;
    memset(dsb->mixin_ring, 0, dsb->mixin_ring_frames * dsb->pwfx->nChannels * sizeof(float));
    dsb->mixin_read = 0;
    dsb->mixin_epoch++;
}

/* The mixer, with the device's buffer list locked: frames of the source's format, as the effects before the send
 * left them, go to the mix-in buffer. */
void ds_send_push(struct ds_send *send, const IDirectSoundBufferImpl *source, BYTE *data, DWORD frames)
{
    IDirectSoundBufferImpl *dest = send->dest;
    DWORD in_channels = source->pwfx->nChannels, out_channels, ring_frames, c, i, index;
    LONG attenuation = send->attenuation;
    float gain, frac, value[DS_MAX_CHANNELS], *in, *ring;
    LONGLONG ahead;
    double step, pos;

    if (!dest || !dest->mixin_ring || dest->state == STATE_STOPPED || !frames) return;
    if (in_channels > DS_MAX_CHANNELS || dest->pwfx->nChannels > DS_MAX_CHANNELS) return;

    out_channels = dest->pwfx->nChannels;
    ring = dest->mixin_ring;
    ring_frames = dest->mixin_ring_frames;

    /* source frames for each frame of the mix-in buffer: the rates at which the mixer takes the two */
    step = ((double)source->freqAdjustNum * dest->freqAdjustDen) / ((double)source->freqAdjustDen * dest->freqAdjustNum);

    ahead = send->written - dest->mixin_read;
    if (send->restart || send->epoch != dest->mixin_epoch || ahead < 0 || ahead > ring_frames / 2)
    {
        /* a source frame is 1 / step frames here, and each buffer is a frame of its own off at times */
        send->written = dest->mixin_read + (DWORD)(1.0 / step) + 4;
        send->epoch = dest->mixin_epoch;
        send->pos = 0.0;
        memset(send->last, 0, sizeof(send->last));
        send->restart = FALSE;
    }

    if (send->scratch_len < frames * in_channels)
    {
        float *scratch = realloc(send->scratch, frames * in_channels * sizeof(float));
        if (!scratch) return;
        send->scratch = scratch;
        send->scratch_len = frames * in_channels;
    }
    in = send->scratch;
    for (c = 0; c < in_channels; c++) source->get(source, data, (BYTE *)(in + c * frames), frames, c);

    gain = attenuation <= DSBVOLUME_MIN ? 0.0f : powf(10.0f, attenuation / 2000.0f);

    for (pos = send->pos; pos < frames; pos += step)
    {
        i = (DWORD)pos;
        frac = pos - i;
        for (c = 0; c < in_channels; c++)
        {
            float a = i ? in[c * frames + i - 1] : send->last[c], b = in[c * frames + i];
            value[c] = (a + (b - a) * frac) * gain;
        }

        index = (send->written++ % ring_frames) * out_channels;
        if (in_channels == out_channels)
            for (c = 0; c < out_channels; c++) ring[index + c] += value[c];
        else if (in_channels == 1)
            for (c = 0; c < out_channels; c++) ring[index + c] += value[0];
        else if (out_channels == 1)
        {
            float sum = 0.0f;
            for (c = 0; c < in_channels; c++) sum += value[c];
            ring[index] += sum / in_channels;
        }
        else
            for (c = 0; c < min(in_channels, out_channels); c++) ring[index + c] += value[c];
    }
    send->pos = pos - frames;
    for (c = 0; c < in_channels; c++) send->last[c] = in[c * frames + frames - 1];
}

/* The mixer: the next frames of a mix-in buffer, in its format; the sound the sends gave for them. */
void ds_mixin_collect(IDirectSoundBufferImpl *dsb, BYTE *dst, DWORD frames)
{
    const WAVEFORMATEXTENSIBLE *format = (const WAVEFORMATEXTENSIBLE *)dsb->pwfx;
    DWORD channels = dsb->pwfx->nChannels, bytes = dsb->pwfx->wBitsPerSample / 8, f, c, index;
    BOOL ieee = format->Format.wFormatTag == WAVE_FORMAT_IEEE_FLOAT || (format->Format.wFormatTag == WAVE_FORMAT_EXTENSIBLE
            && IsEqualGUID(&format->SubFormat, &KSDATAFORMAT_SUBTYPE_IEEE_FLOAT));
    float value;
    LONG sample;

    for (f = 0; f < frames; f++)
    {
        index = ((dsb->mixin_read + f) % dsb->mixin_ring_frames) * channels;
        for (c = 0; c < channels; c++, dst += bytes)
        {
            value = dsb->mixin_ring[index + c];
            dsb->mixin_ring[index + c] = 0.0f;

            if (ieee)
            {
                *(float *)dst = value;
                continue;
            }
            if (bytes == 1)
            {
                value = value * 128.0f + 128.0f;
                *dst = value >= 255.0f ? 255 : value <= 0.0f ? 0 : lrintf(value);
                continue;
            }
            if (bytes == 2)
            {
                value *= 32768.0f;
                *(SHORT *)dst = value >= 32767.0f ? 32767 : value <= -32768.0f ? -32768 : lrintf(value);
                continue;
            }
            value *= 2147483648.0f;
            sample = value >= 2147483520.0f ? 0x7fffffff : value <= -2147483648.0f ? 0x80000000 : lrintf(value);
            if (bytes == 3)
            {
                dst[0] = sample >> 8;
                dst[1] = sample >> 16;
                dst[2] = sample >> 24;
            }
            else *(LONG *)dst = sample;
        }
    }
    dsb->mixin_read += frames;
}
