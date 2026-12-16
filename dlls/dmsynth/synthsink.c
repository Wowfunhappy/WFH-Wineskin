/*
 * IDirectMusicSynthSink Implementation
 *
 * Copyright (C) 2003-2004 Rok Mandeljc
 * Copyright (C) 2012 Christian Costa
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

#include "dmsynth_private.h"
#include "initguid.h"
#include "uuids.h"
#include "mmreg.h" /* WINESKIN */
#include "ksmedia.h" /* WINESKIN */

#include <math.h> /* WINESKIN */

WINE_DEFAULT_DEBUG_CHANNEL(dmsynth);

#define BUFFER_SUBDIVISIONS 10
#define WRITE_PERIOD 20
#define JITTER_BUFFER 10

/* WINESKIN: a DirectSound buffer the sink feeds with the sound of buses (GUID_WINE_DMUS_PROP_BusBuffer), which the
 * render thread starts so that it plays in step with the sink's own buffer */
struct bus_buffer
{
    struct list entry;
    struct wine_dmus_bus_buffer desc;
    WAVEFORMATEX format;
    DWORD size; /* in bytes */
    BOOL playing;
    ULONGLONG written; /* the sink's write position of the last data written */
    DWORD offset; /* where that data went, in bytes */
};

struct synth_sink
{
    IDirectMusicSynthSink IDirectMusicSynthSink_iface;
    IKsControl IKsControl_iface;
    IReferenceClock IReferenceClock_iface;
    LONG ref;

    IReferenceClock *master_clock;
    IDirectMusicSynth *synth;   /* No reference hold! */
    IDirectSound *dsound;
    IDirectSoundBuffer *dsound_buffer;

    BOOL active;
    REFERENCE_TIME activate_time;

    CRITICAL_SECTION cs;
    REFERENCE_TIME latency_time;
    REFERENCE_TIME latency;

    DWORD play_pos;
    DWORD write_pos;
    REFERENCE_TIME play_pos_time;
    HANDLE timing_stop_event;
    HANDLE timing_thread;

    ULONGLONG written; /* number of bytes written out, WINESKIN: in 64 bits, which don't wrap */
    HANDLE render_stop_event;
    HANDLE render_thread;

    /* WINESKIN: the buffers fed with the sound of buses, and the buses of the last render with their sound (left and
       right of each, bus_length floats each) */
    struct list bus_buffers;
    UINT bus_count;
    DWORD buses[WINE_DMUS_MAX_SINK_BUSES];
    float *bus_data;
    DWORD bus_length;
};

static inline struct synth_sink *impl_from_IDirectMusicSynthSink(IDirectMusicSynthSink *iface)
{
    return CONTAINING_RECORD(iface, struct synth_sink, IDirectMusicSynthSink_iface);
}

static void synth_sink_get_format(struct synth_sink *This, WAVEFORMATEX *format)
{
    DWORD size = sizeof(*format);
    HRESULT hr;

    format->wFormatTag = WAVE_FORMAT_PCM;
    format->nChannels = 2;
    format->wBitsPerSample = 16;
    format->nSamplesPerSec = 22050;
    format->nBlockAlign = format->nChannels * format->wBitsPerSample / 8;
    format->nAvgBytesPerSec = format->nSamplesPerSec * format->nBlockAlign;

    if (This->synth)
    {
        if (FAILED(hr = IDirectMusicSynth_GetFormat(This->synth, format, &size)))
            WARN("Failed to get synth buffer format, hr %#lx\n", hr);
    }
}

static HRESULT synth_sink_wait_write(struct synth_sink *sink, IDirectSoundBuffer *buffer,
        DSBCAPS *caps, WAVEFORMATEX *format)
{
    REFERENCE_TIME master_time;
    DWORD estimated_play_pos;
    DWORD current_offset;
    DWORD write_latency;
    DWORD timeout;
    HRESULT hr;
    DWORD ret;

    if (FAILED(hr = IReferenceClock_GetTime(sink->master_clock, &master_time)))
    {
        ERR("Failed to get master clock time, hr %#lx\n", hr);
        return hr;
    }

    EnterCriticalSection(&sink->cs);
    estimated_play_pos = (sink->play_pos + (master_time - sink->play_pos_time)
            * format->nSamplesPerSec / 10000000ll * format->nBlockAlign) % caps->dwBufferBytes;
    write_latency = (sink->write_pos - sink->play_pos + caps->dwBufferBytes) % caps->dwBufferBytes
            + JITTER_BUFFER * format->nSamplesPerSec / 1000 * format->nBlockAlign;
    current_offset = (sink->written - estimated_play_pos + caps->dwBufferBytes) % caps->dwBufferBytes;
    LeaveCriticalSection(&sink->cs);

    if (current_offset > write_latency)
        timeout = (current_offset - write_latency) * 1000 / format->nAvgBytesPerSec;
    else
        timeout = 0;

    /* WINESKIN: current_offset is how far the written data is ahead of the play position, in the circular buffer: more than half
     * of it means that the data is behind, an underrun. A smaller one, however large the timeout (playback stalled, or
     * the play position is an old one), is data that is still to be played, and the sink waits for it. */
    if (!sink->written || current_offset > caps->dwBufferBytes / 2)
    {
        if (sink->written)
            ERR("Underrun detected, sink %p, estimated play pos %#lx, current pos %#lx!\n",
                    sink, estimated_play_pos, (DWORD)(sink->written % caps->dwBufferBytes));
        sink->written += (write_latency - current_offset + caps->dwBufferBytes) % caps->dwBufferBytes;
        timeout = 0;
    }

    ret = WaitForSingleObject(sink->render_stop_event, timeout);
    if (ret == WAIT_FAILED)
    {
        ERR("WaitForSingleObject failed with %lu\n", GetLastError());
        return HRESULT_FROM_WIN32(GetLastError());
    }
    if (ret == WAIT_OBJECT_0)
        return S_FALSE;

    return S_OK;
}

/* WINESKIN: starts a bus buffer playing from its offset 0, which then plays what the sink's buffer plays at the
 * time, while the data at the sink's write position, which is as far ahead of the sink's buffer's play position, goes
 * as far ahead in it. The bus buffer starts when DirectSound next mixes, after the play position: it plays a little
 * later than the sink's buffer, never before the data written to it. */
static void synth_sink_start_bus_buffer(struct synth_sink *sink, IDirectSoundBuffer *sink_buffer,
        struct bus_buffer *buffer, DSBCAPS *caps, WAVEFORMATEX *format)
{
    DWORD play_pos, write_pos, ahead, size1, size2;
    void *data1, *data2;
    HRESULT hr;

    if (FAILED(hr = IDirectSoundBuffer_GetCurrentPosition(sink_buffer, &play_pos, &write_pos))) return;

    ahead = (sink->written - play_pos + caps->dwBufferBytes) % caps->dwBufferBytes;
    ahead = ahead > caps->dwBufferBytes / 2 ? 0 : ahead / format->nBlockAlign;
    ahead = min(ahead, buffer->size / buffer->format.nBlockAlign / 2);

    if (SUCCEEDED(hr = IDirectSoundBuffer_Lock(buffer->desc.buffer, 0, 0, &data1, &size1, &data2, &size2,
            DSBLOCK_ENTIREBUFFER)))
    {
        memset(data1, buffer->format.wBitsPerSample == 8 ? 128 : 0, size1);
        hr = IDirectSoundBuffer_Unlock(buffer->desc.buffer, data1, size1, data2, size2);
    }
    if (SUCCEEDED(hr)) hr = IDirectSoundBuffer_SetCurrentPosition(buffer->desc.buffer, 0);
    if (SUCCEEDED(hr)) hr = IDirectSoundBuffer_Play(buffer->desc.buffer, 0, 0, DSBPLAY_LOOPING);
    if (FAILED(hr))
    {
        ERR("Failed to start buffer %p, hr %#lx\n", buffer->desc.buffer, hr);
        return;
    }

    TRACE("sink %p started buffer %p, %lu samples ahead, written %#I64x play %#lx write %#lx\n", sink,
            buffer->desc.buffer, ahead, sink->written, play_pos, write_pos);
    buffer->written = sink->written;
    buffer->offset = ahead * buffer->format.nBlockAlign;
    buffer->playing = TRUE;
}

/* WINESKIN: writes the sound of the buses of the last render, length samples from the sink's write position, to a
 * buffer that plays, as far from the last data written to it as the sink's write position has moved since: a stereo
 * buffer with one bus takes its left and right, otherwise each channel takes its own bus, if it has one: a bus that
 * carries the left or right of stereo sound gives that, any other bus its mono sound. */
static void synth_sink_write_bus_buffer(struct synth_sink *sink, struct bus_buffer *buffer, WAVEFORMATEX *format,
        DWORD length)
{
    enum { TAKE_NONE, TAKE_LEFT, TAKE_RIGHT, TAKE_MONO } take[WINE_DMUS_MAX_BUFFER_BUSES] = {TAKE_NONE};
    UINT channels = buffer->format.nChannels, align = buffer->format.nBlockAlign, c, i, k;
    const float *left[WINE_DMUS_MAX_BUFFER_BUSES] = {0}, *right[WINE_DMUS_MAX_BUFFER_BUSES] = {0};
    BOOL stereo_bus = buffer->desc.bus_count == 1 && channels == 2;
    DWORD offset, size1, size2, bytes;
    BYTE *data1, *data2, *dst;
    HRESULT hr;

    length = min(length, buffer->size / align);
    offset = (buffer->offset + (sink->written - buffer->written) / format->nBlockAlign * align) % buffer->size;
    buffer->written = sink->written;
    buffer->offset = offset;

    for (c = 0; c < channels; c++)
    {
        UINT bus = stereo_bus ? 0 : c;
        DWORD function;

        if (bus >= buffer->desc.bus_count) continue;
        function = buffer->desc.functions[bus];
        for (k = 0; k < sink->bus_count; k++) if (sink->buses[k] == buffer->desc.buses[bus]) break;
        if (k == sink->bus_count) continue;
        left[c] = sink->bus_data + 2 * k * sink->bus_length;
        right[c] = left[c] + sink->bus_length;

        if (stereo_bus) take[c] = c ? TAKE_RIGHT : TAKE_LEFT;
        else if (function == DSBUSID_LEFT) take[c] = TAKE_LEFT;
        else if (function == DSBUSID_RIGHT) take[c] = TAKE_RIGHT;
        else take[c] = TAKE_MONO;
    }

    if (FAILED(hr = IDirectSoundBuffer_Lock(buffer->desc.buffer, offset, length * align, (void **)&data1, &size1,
            (void **)&data2, &size2, 0)))
    {
        ERR("Failed to lock buffer %p, hr %#lx\n", buffer->desc.buffer, hr);
        return;
    }

    for (i = 0; i < length; i++)
    {
        bytes = i * align;
        dst = bytes < size1 ? data1 + bytes : data2 + bytes - size1;
        for (c = 0; c < channels; c++)
        {
            float value;

            switch (take[c])
            {
            case TAKE_LEFT: value = left[c][i]; break;
            case TAKE_RIGHT: value = right[c][i]; break;
            case TAKE_MONO: value = (left[c][i] + right[c][i]) * 0.70710678f; break;
            default: value = 0; break;
            }

            if (buffer->format.wBitsPerSample == 8)
                *dst++ = floorf(max(-128.f, min(127.f, value * 127.f)) + 0.5f) + 128;
            else
            {
                *(short *)dst = floorf(max(-32768.f, min(32767.f, value * 32766.f)) + 0.5f);
                dst += 2;
            }
        }
    }

    if (FAILED(hr = IDirectSoundBuffer_Unlock(buffer->desc.buffer, data1, size1, data2, size2)))
        ERR("Failed to unlock buffer %p, hr %#lx\n", buffer->desc.buffer, hr);
}

/* WINESKIN: writes the sound of the buses of the last render, length samples from the sink's write position, to the
 * bus buffers, starting those that don't play yet */
static void synth_sink_write_buses(struct synth_sink *sink, IDirectSoundBuffer *sink_buffer, DSBCAPS *caps,
        WAVEFORMATEX *format, DWORD length)
{
    struct bus_buffer *buffer;

    EnterCriticalSection(&sink->cs);
    LIST_FOR_EACH_ENTRY(buffer, &sink->bus_buffers, struct bus_buffer, entry)
    {
        if (!buffer->playing) synth_sink_start_bus_buffer(sink, sink_buffer, buffer, caps, format);
        if (buffer->playing) synth_sink_write_bus_buffer(sink, buffer, format, min(length, sink->bus_length));
    }
    LeaveCriticalSection(&sink->cs);
}

static HRESULT synth_sink_write_data(struct synth_sink *sink, IDirectSoundBuffer *buffer,
        DSBCAPS *caps, WAVEFORMATEX *format, const void *data, DWORD size)
{
    DWORD size1, size2, current_pos;
    void *data1, *data2;
    HRESULT hr;

    TRACE("sink %p, data %p, size %#lx\n", sink, data, size);

    current_pos = sink->written % caps->dwBufferBytes;

    if (FAILED(hr = IDirectSoundBuffer_Lock(buffer, current_pos, size,
            &data1, &size1, &data2, &size2, 0)))
    {
        ERR("IDirectSoundBuffer_Lock failed, hr %#lx\n", hr);
        return hr;
    }

    if (!data)
    {
        memset(data1, format->wBitsPerSample == 8 ? 128 : 0, size1);
        memset(data2, format->wBitsPerSample == 8 ? 128 : 0, size2);
    }
    else
    {
        memcpy(data1, data, size1);
        data = (char *)data + size1;
        memcpy(data2, data, size2);
    }

    if (FAILED(hr = IDirectSoundBuffer_Unlock(buffer, data1, size1, data2, size2)))
    {
        ERR("IDirectSoundBuffer_Unlock failed, hr %#lx\n", hr);
        return hr;
    }

    if (data) synth_sink_write_buses(sink, buffer, caps, format, size / format->nBlockAlign); /* WINESKIN */
    sink->written += size;
    TRACE("Written size %#lx, total %#I64x\n", size, sink->written);
    return S_OK;
}

static HRESULT synth_sink_wait_play_end(struct synth_sink *sink, IDirectSoundBuffer *buffer,
        DSBCAPS *caps, WAVEFORMATEX *format, DWORD samples_size)
{
    ULONGLONG written; /* WINESKIN */
    DWORD write_latency;
    HRESULT hr;

    written = sink->written;

    for (;;)
    {
        if (FAILED(hr = synth_sink_wait_write(sink, buffer, caps, format)))
            return hr;

        if (FAILED(hr = synth_sink_write_data(sink, buffer, caps, format, NULL, samples_size)))
            return hr;

        EnterCriticalSection(&sink->cs);
        write_latency = (sink->write_pos - sink->play_pos + caps->dwBufferBytes) % caps->dwBufferBytes
                + JITTER_BUFFER * format->nSamplesPerSec / 1000 * format->nBlockAlign;
        LeaveCriticalSection(&sink->cs);

        if (sink->written >= written + write_latency)
            break;
    }

    return S_OK;
}

/* WINESKIN: the first data goes as far ahead of the play position as later data does (synth_sink_wait_write()) */
static void synth_sink_start_position(struct synth_sink *sink, DSBCAPS *caps, WAVEFORMATEX *format)
{
    REFERENCE_TIME time;

    if (FAILED(IReferenceClock_GetTime(sink->master_clock, &time))) return;

    EnterCriticalSection(&sink->cs);
    sink->written = sink->play_pos + (time - sink->play_pos_time) * format->nSamplesPerSec / 10000000 * format->nBlockAlign
            + (sink->write_pos - sink->play_pos + caps->dwBufferBytes) % caps->dwBufferBytes
            + JITTER_BUFFER * format->nSamplesPerSec / 1000 * format->nBlockAlign;
    LeaveCriticalSection(&sink->cs);
}

static HRESULT synth_sink_render_data(struct synth_sink *sink, IDirectMusicSynth *synth,
        IDirectSoundBuffer *buffer, WAVEFORMATEX *format, short *samples, DWORD samples_size)
{
    DWORD length = samples_size / format->nBlockAlign; /* WINESKIN */
    float *data[2 * WINE_DMUS_MAX_SINK_BUSES]; /* WINESKIN */
    struct bus_buffer *bus_buffer; /* WINESKIN */
    REFERENCE_TIME master_time;
    REFERENCE_TIME sample_time;
    UINT i, j; /* WINESKIN */
    HRESULT hr;

    if (FAILED(hr = IReferenceClock_GetTime(sink->master_clock, &master_time)))
        ERR("Failed to get master clock time, hr %#lx\n", hr);

    /* WINESKIN: the sound of the buses the bus buffers take */
    EnterCriticalSection(&sink->cs);
    sink->bus_count = 0;
    LIST_FOR_EACH_ENTRY(bus_buffer, &sink->bus_buffers, struct bus_buffer, entry)
    {
        for (i = 0; sink->bus_data && i < bus_buffer->desc.bus_count; i++)
        {
            for (j = 0; j < sink->bus_count; j++) if (sink->buses[j] == bus_buffer->desc.buses[i]) break;
            if (j == sink->bus_count && j < ARRAY_SIZE(sink->buses)) sink->buses[sink->bus_count++] = bus_buffer->desc.buses[i];
        }
    }
    LeaveCriticalSection(&sink->cs);
    for (i = 0; i < 2 * sink->bus_count; i++) data[i] = sink->bus_data + i * sink->bus_length;

    if (!sink->bus_count || (hr = synth_render_buses(synth, samples, length, sink->written / format->nBlockAlign,
            sink->bus_count, sink->buses, data)) == E_NOTIMPL)
    {
        for (i = 0; i < 2 * sink->bus_count; i++) memset(data[i], 0, length * sizeof(float));
        hr = IDirectMusicSynth_Render(synth, samples, length, sink->written / format->nBlockAlign);
    }
    if (FAILED(hr))
        ERR("Failed to render synthesizer samples, hr %#lx\n", hr);

    if (FAILED(hr = IDirectMusicSynthSink_SampleToRefTime(&sink->IDirectMusicSynthSink_iface,
            (sink->written + samples_size) / format->nBlockAlign, &sample_time)))
        ERR("Failed to convert sample position to time, hr %#lx\n", hr);

    EnterCriticalSection(&sink->cs);
    sink->latency = sample_time - master_time;
    LeaveCriticalSection(&sink->cs);

    return hr;
}

struct timing_thread_params
{
    struct synth_sink *sink;
    IDirectSoundBuffer *buffer;
    HANDLE started_event;
};

static DWORD CALLBACK synth_sink_timing_thread(void *args)
{
    struct timing_thread_params *params = args;
    DSBCAPS caps = {.dwSize = sizeof(DSBCAPS)};
    IDirectSoundBuffer *buffer = params->buffer;
    struct synth_sink *sink = params->sink;
    IDirectSoundNotify *notify;
    BOOL started = FALSE;
    WAVEFORMATEX format;
    HANDLE buffer_event;
    HRESULT hr;

    TRACE("Starting timing thread, args %p\n", args);
    SetThreadDescription(GetCurrentThread(), L"wine_dmsynth_sink_timing");

    if (FAILED(hr = IDirectSoundBuffer_Stop(buffer)))
        ERR("Failed to stop sound buffer, hr %#lx.\n", hr);

    if (!(buffer_event = CreateEventW(NULL, FALSE, FALSE, NULL)))
        ERR("Failed to create buffer event, error %lu\n", GetLastError());
    else if (FAILED(hr = IDirectSoundBuffer_GetCaps(buffer, &caps)))
        ERR("Failed to query sound buffer caps, hr %#lx.\n", hr);
    else if (FAILED(hr = IDirectSoundBuffer_GetFormat(buffer, &format, sizeof(format), NULL)))
        ERR("Failed to query sound buffer format, hr %#lx.\n", hr);
    else if (FAILED(hr = IDirectSoundBuffer_QueryInterface(buffer, &IID_IDirectSoundNotify,
                (void **)&notify)))
        ERR("Failed to query IDirectSoundNotify iface, hr %#lx.\n", hr);
    else
    {
        DSBPOSITIONNOTIFY positions[BUFFER_SUBDIVISIONS] = {{.dwOffset = 0, .hEventNotify = buffer_event}};
        int i;

        for (i = 1; i < ARRAY_SIZE(positions); ++i)
        {
            positions[i] = positions[i - 1];
            positions[i].dwOffset += caps.dwBufferBytes / ARRAY_SIZE(positions);
        }

        if (FAILED(hr = IDirectSoundNotify_SetNotificationPositions(notify,
                ARRAY_SIZE(positions), positions)))
            ERR("Failed to set notification positions, hr %#lx\n", hr);

        IDirectSoundNotify_Release(notify);
    }

    if (!buffer_event || FAILED(hr))
    {
        SetEvent(params->started_event);
        goto done;
    }

    if (FAILED(hr = IDirectSoundBuffer_Play(buffer, 0, 0, DSBPLAY_LOOPING)))
    {
        SetEvent(params->started_event);
        ERR("Failed to start sound buffer, hr %#lx.\n", hr);
        goto done;
    }

    for (;;)
    {
        HANDLE handles[] = {sink->timing_stop_event, buffer_event};
        REFERENCE_TIME play_pos_time;
        DWORD write_pos;
        DWORD play_pos;
        DWORD ret;

        ret = WaitForMultipleObjects(ARRAY_SIZE(handles), handles, FALSE, INFINITE);
        if (ret == WAIT_FAILED)
        {
            ERR("WaitForMultipleObjects failed with %lu\n", GetLastError());
            hr = HRESULT_FROM_WIN32(GetLastError());
            break;
        }
        if (ret == WAIT_OBJECT_0)
            break;

        if (FAILED(hr = IDirectSoundBuffer_GetCurrentPosition(buffer, &play_pos, &write_pos)))
        {
            ERR("IDirectSoundBuffer_GetCurrentPosition failed, hr %#lx\n", hr);
            break;
        }

        if (FAILED(hr = IReferenceClock_GetTime(sink->master_clock, &play_pos_time)))
        {
            ERR("Failed to get master clock time, hr %#lx\n", hr);
            break;
        }

        EnterCriticalSection(&sink->cs);
        sink->play_pos = play_pos;
        sink->write_pos = write_pos;
        sink->play_pos_time = play_pos_time;
        /* WINESKIN: sample 0 is the buffer's offset 0, which it played play_pos bytes ago; playback can start well
           after activation began */
        if (!started)
            sink->activate_time = min(play_pos_time, max(sink->activate_time,
                    play_pos_time - (REFERENCE_TIME)play_pos * 10000000 / format.nAvgBytesPerSec));
        LeaveCriticalSection(&sink->cs);

        if (!started)
        {
            SetEvent(params->started_event);
            started = TRUE;
        }
    }

    if (!started)
        SetEvent(params->started_event);

    if (FAILED(hr))
    {
        ERR("Thread unexpected termination, hr %#lx\n", hr);
        return hr;
    }

done:
    if (FAILED(hr = IDirectSoundBuffer_Stop(buffer)))
        ERR("Failed to stop sound buffer, hr %#lx.\n", hr);

    if (FAILED(hr = IDirectSoundBuffer_QueryInterface(buffer, &IID_IDirectSoundNotify,
                (void **)&notify)))
        ERR("Failed to query IDirectSoundNotify iface, hr %#lx.\n", hr);
    else
    {
        if (FAILED(hr = IDirectSoundNotify_SetNotificationPositions(notify, 0, NULL)))
            ERR("Failed to set notification positions, hr %#lx\n", hr);

        IDirectSoundNotify_Release(notify);
    }

    IDirectSoundBuffer_Release(buffer);
    CloseHandle(buffer_event);

    return 0;
}

struct render_thread_params
{
    struct synth_sink *sink;
    IDirectMusicSynth *synth;
    IDirectSoundBuffer *buffer;
    HANDLE started_event;
};

static DWORD CALLBACK synth_sink_render_thread(void *args)
{
    struct render_thread_params *params = args;
    DSBCAPS caps = {.dwSize = sizeof(DSBCAPS)};
    IDirectSoundBuffer *buffer = params->buffer;
    IDirectMusicSynth *synth = params->synth;
    struct synth_sink *sink = params->sink;
    WAVEFORMATEX format;
    DWORD samples_size;
    short *samples;
    HRESULT hr;

    TRACE("Starting thread, args %p\n", args);
    SetThreadDescription(GetCurrentThread(), L"wine_dmsynth_sink_render");

    if (FAILED(hr = IDirectSoundBuffer_GetCaps(buffer, &caps)))
        ERR("Failed to query sound buffer caps, hr %#lx.\n", hr);
    else if (FAILED(hr = IDirectSoundBuffer_GetFormat(buffer, &format, sizeof(format), NULL)))
        ERR("Failed to query sound buffer format, hr %#lx.\n", hr);

    if (FAILED(hr))
    {
        SetEvent(params->started_event);
        goto done;
    }

    samples_size = WRITE_PERIOD * format.nSamplesPerSec / 1000 * format.nBlockAlign;
    if (!(samples = malloc(samples_size)))
    {
        ERR("Failed to allocate memory for samples\n");
        SetEvent(params->started_event);
        goto done;
    }

    /* WINESKIN */
    sink->bus_length = samples_size / format.nBlockAlign;
    if (!(sink->bus_data = malloc(2 * WINE_DMUS_MAX_SINK_BUSES * sink->bus_length * sizeof(float))))
        ERR("Failed to allocate memory for the buses\n");
    synth_sink_start_position(sink, &caps, &format);

    if (FAILED(hr = synth_sink_render_data(sink, synth, buffer, &format, samples, samples_size)))
        ERR("Failed to render initial buffer data, hr %#lx.\n", hr);
    SetEvent(params->started_event);

    while (SUCCEEDED(hr) && SUCCEEDED(hr = synth_sink_write_data(sink, buffer,
            &caps, &format, samples, samples_size)))
    {
        HRESULT wait_hr;

        if (hr == S_OK) /* if successfully written, render more data */
            hr = synth_sink_render_data(sink, synth, buffer, &format, samples, samples_size);

        if (S_OK != (wait_hr = synth_sink_wait_write(sink, buffer, &caps, &format)))
        {
            hr = wait_hr;
            break;
        }
    }

    if (FAILED(hr))
    {
        ERR("Thread unexpected termination, hr %#lx\n", hr);
        return hr;
    }

    synth_sink_wait_play_end(sink, buffer, &caps, &format, samples_size);
    free(samples);
    /* WINESKIN */
    EnterCriticalSection(&sink->cs);
    free(sink->bus_data);
    sink->bus_data = NULL;
    sink->bus_count = 0;
    LeaveCriticalSection(&sink->cs);

done:
    IDirectSoundBuffer_Release(buffer);
    IDirectMusicSynth_Release(synth);

    return 0;
}

static HRESULT synth_sink_activate(struct synth_sink *This)
{
    IDirectMusicSynthSink *iface = &This->IDirectMusicSynthSink_iface;
    DSBUFFERDESC desc = {.dwSize = sizeof(DSBUFFERDESC)};
    struct timing_thread_params timing_params;
    struct render_thread_params render_params;
    WAVEFORMATEX format;
    HRESULT hr;

    if (!This->synth) return DMUS_E_SYNTHNOTCONFIGURED;
    if (!This->dsound) return DMUS_E_DSOUND_NOT_SET;
    if (!This->master_clock) return DMUS_E_NO_MASTER_CLOCK;
    if (This->active) return DMUS_E_SYNTHACTIVE;

    if (FAILED(hr = IReferenceClock_GetTime(This->master_clock, &This->activate_time))) return hr;
    This->latency_time = This->activate_time;

    if ((render_params.buffer = This->dsound_buffer))
        IDirectSoundBuffer_AddRef(render_params.buffer);
    else
    {
        synth_sink_get_format(This, &format);
        desc.lpwfxFormat = &format;
        desc.dwBufferBytes = format.nAvgBytesPerSec;
        if (FAILED(hr = IDirectMusicSynthSink_GetDesiredBufferSize(iface, &desc.dwBufferBytes)))
            ERR("Failed to get desired buffer size, hr %#lx\n", hr);

        desc.dwFlags = DSBCAPS_GLOBALFOCUS | DSBCAPS_GETCURRENTPOSITION2 | DSBCAPS_CTRLPOSITIONNOTIFY;
        if (FAILED(hr = IDirectSound8_CreateSoundBuffer(This->dsound, &desc, &render_params.buffer, NULL)))
        {
            ERR("Failed to create sound buffer, hr %#lx.\n", hr);
            return hr;
        }
    }

    timing_params.sink = This;
    timing_params.buffer = render_params.buffer;
    IDirectSoundBuffer_AddRef(render_params.buffer);

    if (!(timing_params.started_event = CreateEventW(NULL, FALSE, FALSE, NULL))
            || !(This->timing_thread = CreateThread(NULL, 0, synth_sink_timing_thread, &timing_params, 0, NULL)))
    {
        ERR("Failed to create timing thread, error %lu\n", GetLastError());
        hr = HRESULT_FROM_WIN32(GetLastError());
        IDirectSoundBuffer_Release(timing_params.buffer);
        CloseHandle(timing_params.started_event);
        IDirectSoundBuffer_Release(render_params.buffer);
        return hr;
    }

    WaitForSingleObject(timing_params.started_event, INFINITE);
    CloseHandle(timing_params.started_event);

    render_params.sink = This;
    render_params.synth = This->synth;
    IDirectMusicSynth_AddRef(This->synth);

    if (!(render_params.started_event = CreateEventW(NULL, FALSE, FALSE, NULL))
            || !(This->render_thread = CreateThread(NULL, 0, synth_sink_render_thread, &render_params, 0, NULL)))
    {
        ERR("Failed to create render thread, error %lu\n", GetLastError());
        hr = HRESULT_FROM_WIN32(GetLastError());
        SetEvent(This->timing_stop_event);
        WaitForSingleObject(This->timing_thread, INFINITE);
        IDirectSoundBuffer_Release(render_params.buffer);
        IDirectMusicSynth_Release(render_params.synth);
        CloseHandle(render_params.started_event);
        return hr;
    }

    WaitForSingleObject(render_params.started_event, INFINITE);
    CloseHandle(render_params.started_event);
    This->active = TRUE;
    return S_OK;
}

static HRESULT synth_sink_deactivate(struct synth_sink *This)
{
    struct bus_buffer *buffer; /* WINESKIN */

    if (!This->active) return S_OK;

    SetEvent(This->render_stop_event);
    WaitForSingleObject(This->render_thread, INFINITE);
    This->render_thread = NULL;
    SetEvent(This->timing_stop_event);
    WaitForSingleObject(This->timing_thread, INFINITE);
    This->timing_thread = NULL;
    This->active = FALSE;

    /* WINESKIN: the bus buffers start again with the next activation */
    EnterCriticalSection(&This->cs);
    LIST_FOR_EACH_ENTRY(buffer, &This->bus_buffers, struct bus_buffer, entry)
    {
        IDirectSoundBuffer_Stop(buffer->desc.buffer);
        buffer->playing = FALSE;
    }
    LeaveCriticalSection(&This->cs);

    return S_OK;
}

static HRESULT WINAPI synth_sink_QueryInterface(IDirectMusicSynthSink *iface,
        REFIID riid, void **ret_iface)
{
    struct synth_sink *This = impl_from_IDirectMusicSynthSink(iface);

    TRACE("(%p)->(%s, %p)\n", iface, debugstr_dmguid(riid), ret_iface);

    if (IsEqualIID (riid, &IID_IUnknown) ||
        IsEqualIID (riid, &IID_IDirectMusicSynthSink))
    {
        IUnknown_AddRef(iface);
        *ret_iface = iface;
        return S_OK;
    }
    else if (IsEqualIID(riid, &IID_IKsControl))
    {
        IUnknown_AddRef(iface);
        *ret_iface = &This->IKsControl_iface;
        return S_OK;
    }

    *ret_iface = NULL;

    WARN("(%p)->(%s, %p): not found\n", iface, debugstr_dmguid(riid), ret_iface);

    return E_NOINTERFACE;
}

static ULONG WINAPI synth_sink_AddRef(IDirectMusicSynthSink *iface)
{
    struct synth_sink *This = impl_from_IDirectMusicSynthSink(iface);
    ULONG ref = InterlockedIncrement(&This->ref);

    TRACE("(%p): new ref = %lu\n", This, ref);

    return ref;
}

static ULONG WINAPI synth_sink_Release(IDirectMusicSynthSink *iface)
{
    struct synth_sink *This = impl_from_IDirectMusicSynthSink(iface);
    ULONG ref = InterlockedDecrement(&This->ref);
    struct list *ptr; /* WINESKIN */

    TRACE("(%p): new ref = %lu\n", This, ref);

    if (!ref) {
        if (This->active)
            IDirectMusicSynthSink_Activate(iface, FALSE);
        if (This->master_clock)
            IReferenceClock_Release(This->master_clock);
        if (This->dsound)
            IDirectSound_Release(This->dsound);
        if (This->dsound_buffer)
            IDirectSoundBuffer_Release(This->dsound_buffer);
        /* WINESKIN */
        while ((ptr = list_head(&This->bus_buffers)))
        {
            struct bus_buffer *buffer = LIST_ENTRY(ptr, struct bus_buffer, entry);
            list_remove(&buffer->entry);
            IDirectSoundBuffer_Release(buffer->desc.buffer);
            free(buffer);
        }

        This->cs.DebugInfo->Spare[0] = 0;
        DeleteCriticalSection(&This->cs);
        CloseHandle(This->render_stop_event);
        CloseHandle(This->timing_stop_event);

        free(This);
    }

    return ref;
}

static HRESULT WINAPI synth_sink_Init(IDirectMusicSynthSink *iface,
        IDirectMusicSynth *synth)
{
    struct synth_sink *This = impl_from_IDirectMusicSynthSink(iface);

    TRACE("(%p)->(%p)\n", This, synth);

    /* Not holding a reference to avoid circular dependencies.
       The synth will release the sink during the synth's destruction. */
    This->synth = synth;

    return S_OK;
}

static HRESULT WINAPI synth_sink_SetMasterClock(IDirectMusicSynthSink *iface,
        IReferenceClock *clock)
{
    struct synth_sink *This = impl_from_IDirectMusicSynthSink(iface);

    TRACE("(%p)->(%p)\n", This, clock);

    if (!clock)
        return E_POINTER;

    if (This->master_clock) IReferenceClock_Release(This->master_clock);
    IReferenceClock_AddRef(clock);
    This->master_clock = clock;

    return S_OK;
}

static HRESULT WINAPI synth_sink_GetLatencyClock(IDirectMusicSynthSink *iface,
        IReferenceClock **clock)
{
    struct synth_sink *This = impl_from_IDirectMusicSynthSink(iface);

    TRACE("(%p)->(%p)\n", iface, clock);

    if (!clock)
        return E_POINTER;

    *clock = &This->IReferenceClock_iface;
    IReferenceClock_AddRef(*clock);

    return S_OK;
}

static HRESULT WINAPI synth_sink_Activate(IDirectMusicSynthSink *iface,
        BOOL enable)
{
    struct synth_sink *This = impl_from_IDirectMusicSynthSink(iface);

    FIXME("(%p)->(%d): semi-stub\n", This, enable);

    return enable ? synth_sink_activate(This) : synth_sink_deactivate(This);
}

static HRESULT WINAPI synth_sink_SampleToRefTime(IDirectMusicSynthSink *iface,
        LONGLONG sample_time, REFERENCE_TIME *ref_time)
{
    struct synth_sink *This = impl_from_IDirectMusicSynthSink(iface);
    WAVEFORMATEX format;

    TRACE("(%p)->(%I64d, %p)\n", This, sample_time, ref_time);

    if (!ref_time) return E_POINTER;

    synth_sink_get_format(This, &format);
    *ref_time = This->activate_time + ((sample_time * 10000) / format.nSamplesPerSec) * 1000;

    return S_OK;
}

static HRESULT WINAPI synth_sink_RefTimeToSample(IDirectMusicSynthSink *iface,
        REFERENCE_TIME ref_time, LONGLONG *sample_time)
{
    struct synth_sink *This = impl_from_IDirectMusicSynthSink(iface);
    WAVEFORMATEX format;

    TRACE("(%p)->(%I64d, %p)\n", This, ref_time, sample_time);

    if (!sample_time) return E_POINTER;

    synth_sink_get_format(This, &format);
    ref_time -= This->activate_time;
    *sample_time = ((ref_time / 1000) * format.nSamplesPerSec) / 10000;

    return S_OK;
}

static HRESULT WINAPI synth_sink_SetDirectSound(IDirectMusicSynthSink *iface,
        IDirectSound *dsound, IDirectSoundBuffer *dsound_buffer)
{
    struct synth_sink *This = impl_from_IDirectMusicSynthSink(iface);

    TRACE("(%p)->(%p, %p)\n", This, dsound, dsound_buffer);

    if (This->active) return DMUS_E_SYNTHACTIVE;

    if (This->dsound) IDirectSound_Release(This->dsound);
    This->dsound = NULL;
    if (This->dsound_buffer) IDirectSoundBuffer_Release(This->dsound_buffer);
    This->dsound_buffer = NULL;
    if (!dsound) return S_OK;

    if (!This->synth) return DMUS_E_SYNTHNOTCONFIGURED;
    if ((This->dsound = dsound)) IDirectSound_AddRef(This->dsound);
    if ((This->dsound_buffer = dsound_buffer)) IDirectSoundBuffer_AddRef(This->dsound_buffer);

    return S_OK;
}

static HRESULT WINAPI synth_sink_GetDesiredBufferSize(IDirectMusicSynthSink *iface,
        DWORD *size)
{
    struct synth_sink *This = impl_from_IDirectMusicSynthSink(iface);
    WAVEFORMATEX format;
    DWORD fmtsize = sizeof(format);

    TRACE("(%p, %p)\n", This, size);

    if (!size)
        return E_POINTER;
    if (!This->synth)
        return DMUS_E_SYNTHNOTCONFIGURED;

    if (FAILED(IDirectMusicSynth_GetFormat(This->synth, &format, &fmtsize)))
        return E_UNEXPECTED;
    *size = format.nSamplesPerSec * format.nChannels * 4;

    return S_OK;
}

static const IDirectMusicSynthSinkVtbl synth_sink_vtbl =
{
	synth_sink_QueryInterface,
	synth_sink_AddRef,
	synth_sink_Release,
	synth_sink_Init,
	synth_sink_SetMasterClock,
	synth_sink_GetLatencyClock,
	synth_sink_Activate,
	synth_sink_SampleToRefTime,
	synth_sink_RefTimeToSample,
	synth_sink_SetDirectSound,
	synth_sink_GetDesiredBufferSize,
};

static inline struct synth_sink *impl_from_IKsControl(IKsControl *iface)
{
    return CONTAINING_RECORD(iface, struct synth_sink, IKsControl_iface);
}

/* WINESKIN: see struct bus_buffer */
static HRESULT synth_sink_attach_buffer(struct synth_sink *This, const struct wine_dmus_bus_buffer *desc)
{
    DSBCAPS caps = {.dwSize = sizeof(caps)};
    WAVEFORMATEXTENSIBLE format = {{0}};
    struct bus_buffer *buffer;
    HRESULT hr;

    TRACE("sink %p buffer %p buses %lu: %#lx %#lx\n", This, desc->buffer, desc->bus_count, desc->buses[0], desc->buses[1]);

    if (!desc->buffer || !desc->bus_count || desc->bus_count > ARRAY_SIZE(desc->buses)) return E_INVALIDARG;
    if (!(buffer = calloc(1, sizeof(*buffer)))) return E_OUTOFMEMORY;

    if (FAILED(hr = IDirectSoundBuffer_GetCaps(desc->buffer, &caps))
            || FAILED(hr = IDirectSoundBuffer_GetFormat(desc->buffer, &format.Format, sizeof(format), NULL)))
    {
        free(buffer);
        return hr;
    }
    /* integer PCM, plain or extensible (a buffer of more than two channels) */
    if ((format.Format.wFormatTag != WAVE_FORMAT_PCM && (format.Format.wFormatTag != WAVE_FORMAT_EXTENSIBLE
            || format.Format.cbSize < sizeof(format) - sizeof(format.Format)
            || !IsEqualGUID(&format.SubFormat, &KSDATAFORMAT_SUBTYPE_PCM)))
            || !format.Format.nChannels || format.Format.nChannels > ARRAY_SIZE(desc->buses)
            || (format.Format.wBitsPerSample != 8 && format.Format.wBitsPerSample != 16))
    {
        WARN("Unsupported buffer format\n");
        free(buffer);
        return E_INVALIDARG;
    }

    buffer->format = format.Format;
    buffer->desc = *desc;
    buffer->size = caps.dwBufferBytes;
    IDirectSoundBuffer_AddRef(buffer->desc.buffer);

    EnterCriticalSection(&This->cs);
    list_add_tail(&This->bus_buffers, &buffer->entry);
    LeaveCriticalSection(&This->cs);

    return S_OK;
}

static HRESULT synth_sink_detach_buffer(struct synth_sink *This, const struct wine_dmus_bus_buffer *desc)
{
    struct bus_buffer *buffer;

    TRACE("sink %p buffer %p\n", This, desc->buffer);

    EnterCriticalSection(&This->cs);
    LIST_FOR_EACH_ENTRY(buffer, &This->bus_buffers, struct bus_buffer, entry)
    {
        if (buffer->desc.buffer != desc->buffer) continue;
        list_remove(&buffer->entry);
        LeaveCriticalSection(&This->cs);

        IDirectSoundBuffer_Stop(buffer->desc.buffer);
        IDirectSoundBuffer_Release(buffer->desc.buffer);
        free(buffer);
        return S_OK;
    }
    LeaveCriticalSection(&This->cs);

    return S_FALSE;
}

static HRESULT WINAPI synth_sink_control_QueryInterface(IKsControl* iface, REFIID riid, LPVOID *ppobj)
{
    struct synth_sink *This = impl_from_IKsControl(iface);

    return synth_sink_QueryInterface(&This->IDirectMusicSynthSink_iface, riid, ppobj);
}

static ULONG WINAPI synth_sink_control_AddRef(IKsControl* iface)
{
    struct synth_sink *This = impl_from_IKsControl(iface);

    return synth_sink_AddRef(&This->IDirectMusicSynthSink_iface);
}

static ULONG WINAPI synth_sink_control_Release(IKsControl* iface)
{
    struct synth_sink *This = impl_from_IKsControl(iface);

    return synth_sink_Release(&This->IDirectMusicSynthSink_iface);
}

static HRESULT WINAPI synth_sink_control_KsProperty(IKsControl* iface, PKSPROPERTY Property,
        ULONG PropertyLength, LPVOID PropertyData, ULONG DataLength, ULONG* BytesReturned)
{
    struct synth_sink *This = impl_from_IKsControl(iface); /* WINESKIN */

    TRACE("(%p, %p, %lu, %p, %lu, %p)\n", iface, Property, PropertyLength, PropertyData, DataLength, BytesReturned);

    TRACE("Property = %s - %lu - %lu\n", debugstr_guid(&Property->Set), Property->Id, Property->Flags);

    /* WINESKIN */
    if (Property->Flags == KSPROPERTY_TYPE_SET && IsEqualGUID(&Property->Set, &GUID_WINE_DMUS_PROP_BusBuffer))
    {
        if (DataLength < sizeof(struct wine_dmus_bus_buffer)) return E_NOT_SUFFICIENT_BUFFER;
        if (Property->Id == 0) return synth_sink_attach_buffer(This, PropertyData);
        if (Property->Id == 1) return synth_sink_detach_buffer(This, PropertyData);
        return DMUS_E_UNKNOWN_PROPERTY;
    }

    if (Property->Flags != KSPROPERTY_TYPE_GET)
    {
        FIXME("Property flags %lu not yet supported\n", Property->Flags);
        return S_FALSE;
    }

    if (DataLength <  sizeof(DWORD))
        return E_NOT_SUFFICIENT_BUFFER;

    if (IsEqualGUID(&Property->Set, &GUID_DMUS_PROP_SinkUsesDSound))
    {
        *(DWORD*)PropertyData = TRUE;
        *BytesReturned = sizeof(DWORD);
    }
    else
    {
        FIXME("Unknown property %s\n", debugstr_guid(&Property->Set));
        *(DWORD*)PropertyData = FALSE;
        *BytesReturned = sizeof(DWORD);
    }

    return S_OK;
}

static HRESULT WINAPI synth_sink_control_KsMethod(IKsControl* iface, PKSMETHOD Method,
        ULONG MethodLength, LPVOID MethodData, ULONG DataLength, ULONG* BytesReturned)
{
    FIXME("(%p, %p, %lu, %p, %lu, %p): stub\n", iface, Method, MethodLength, MethodData, DataLength, BytesReturned);

    return E_NOTIMPL;
}

static HRESULT WINAPI synth_sink_control_KsEvent(IKsControl* iface, PKSEVENT Event,
        ULONG EventLength, LPVOID EventData, ULONG DataLength, ULONG* BytesReturned)
{
    FIXME("(%p, %p, %lu, %p, %lu, %p): stub\n", iface, Event, EventLength, EventData, DataLength, BytesReturned);

    return E_NOTIMPL;
}


static const IKsControlVtbl synth_sink_control =
{
    synth_sink_control_QueryInterface,
    synth_sink_control_AddRef,
    synth_sink_control_Release,
    synth_sink_control_KsProperty,
    synth_sink_control_KsMethod,
    synth_sink_control_KsEvent,
};

static inline struct synth_sink *impl_from_IReferenceClock(IReferenceClock *iface)
{
    return CONTAINING_RECORD(iface, struct synth_sink, IReferenceClock_iface);
}

static HRESULT WINAPI latency_clock_QueryInterface(IReferenceClock *iface, REFIID iid, void **out)
{
    TRACE("(%p, %s, %p)\n", iface, debugstr_dmguid(iid), out);

    if (IsEqualIID(iid, &IID_IUnknown)
            || IsEqualIID(iid, &IID_IReferenceClock))
    {
        IUnknown_AddRef(iface);
        *out = iface;
        return S_OK;
    }

    FIXME("no interface for %s\n", debugstr_dmguid(iid));
    *out = NULL;
    return E_NOINTERFACE;
}

static ULONG WINAPI latency_clock_AddRef(IReferenceClock *iface)
{
    struct synth_sink *This = impl_from_IReferenceClock(iface);
    return IDirectMusicSynthSink_AddRef(&This->IDirectMusicSynthSink_iface);
}

static ULONG WINAPI latency_clock_Release(IReferenceClock *iface)
{
    struct synth_sink *This = impl_from_IReferenceClock(iface);
    return IDirectMusicSynthSink_Release(&This->IDirectMusicSynthSink_iface);
}

static HRESULT WINAPI latency_clock_GetTime(IReferenceClock *iface, REFERENCE_TIME *time)
{
    struct synth_sink *This = impl_from_IReferenceClock(iface);
    REFERENCE_TIME master_time;
    HRESULT hr;

    TRACE("(%p, %p)\n", iface, time);

    if (!time) return E_INVALIDARG;
    if (!This->active) return E_FAIL;

    if (FAILED(hr = IReferenceClock_GetTime(This->master_clock, &master_time)))
        return hr;

    EnterCriticalSection(&This->cs);
    This->latency_time = max(This->latency_time, master_time + This->latency);
    *time = This->latency_time;
    LeaveCriticalSection(&This->cs);

    return S_OK;
}

static HRESULT WINAPI latency_clock_AdviseTime(IReferenceClock *iface, REFERENCE_TIME base,
        REFERENCE_TIME offset, HEVENT event, DWORD_PTR *cookie)
{
    FIXME("(%p, %I64d, %I64d, %#Ix, %p): stub\n", iface, base, offset, event, cookie);
    return E_NOTIMPL;
}

static HRESULT WINAPI latency_clock_AdvisePeriodic(IReferenceClock *iface, REFERENCE_TIME start,
        REFERENCE_TIME period, HSEMAPHORE semaphore, DWORD_PTR *cookie)
{
    FIXME("(%p, %I64d, %I64d, %#Ix, %p): stub\n", iface, start, period, semaphore, cookie);
    return E_NOTIMPL;
}

static HRESULT WINAPI latency_clock_Unadvise(IReferenceClock *iface, DWORD_PTR cookie)
{
    FIXME("(%p, %#Ix): stub\n", iface, cookie);
    return E_NOTIMPL;
}

static const IReferenceClockVtbl latency_clock_vtbl =
{
    latency_clock_QueryInterface,
    latency_clock_AddRef,
    latency_clock_Release,
    latency_clock_GetTime,
    latency_clock_AdviseTime,
    latency_clock_AdvisePeriodic,
    latency_clock_Unadvise,
};

HRESULT synth_sink_create(IUnknown **ret_iface)
{
    struct synth_sink *obj;

    TRACE("(%p)\n", ret_iface);

    *ret_iface = NULL;
    if (!(obj = calloc(1, sizeof(*obj)))) return E_OUTOFMEMORY;
    obj->IDirectMusicSynthSink_iface.lpVtbl = &synth_sink_vtbl;
    obj->IKsControl_iface.lpVtbl = &synth_sink_control;
    obj->IReferenceClock_iface.lpVtbl = &latency_clock_vtbl;
    obj->ref = 1;

    list_init(&obj->bus_buffers); /* WINESKIN */
    obj->timing_stop_event = CreateEventW(NULL, FALSE, FALSE, NULL);
    obj->render_stop_event = CreateEventW(NULL, FALSE, FALSE, NULL);
    InitializeCriticalSectionEx(&obj->cs, 0, RTL_CRITICAL_SECTION_FLAG_FORCE_DEBUG_INFO);
    obj->cs.DebugInfo->Spare[0] = (DWORD_PTR)(__FILE__ ": cs");

    TRACE("Created DirectMusicSynthSink %p\n", obj);
    *ret_iface = (IUnknown *)&obj->IDirectMusicSynthSink_iface;
    return S_OK;
}
