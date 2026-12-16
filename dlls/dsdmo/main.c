/*
 * Copyright 2019 Alistair Leslie-Hughes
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

#define COBJMACROS
#include <math.h>
#include "dmo.h"
#include "mmreg.h"
#include "mmsystem.h"
#include "uuids.h"
#include "strmif.h"
#include "initguid.h"
#include "medparam.h"
#include "dsound.h"
#include "rpcproxy.h"

#include "wine/debug.h"

WINE_DEFAULT_DEBUG_CHANNEL(dsdmo);

#define MAX_PARAMS 12
#define MAX_LINES 8
#define CHUNK_FRAMES 512
/* while a parameter follows an envelope, its value is updated every ENVELOPE_FRAMES frames */
#define ENVELOPE_FRAMES 32
#define PI 3.14159265358979323846

/* A value of an effect's parameter structure: every member of the DSFX structures is four bytes, a FLOAT
 * (MPT_FLOAT) or a LONG or DWORD (the other types). */
union param_value
{
    float f;
    LONG l;
};

struct param_desc
{
    const WCHAR *label;
    const WCHAR *unit;
    MP_TYPE type;
    float min, max, def;
    const WCHAR *names;             /* of an MPT_ENUM parameter's values from min on, each ended by a null */
};

/* An envelope segment of a parameter (IMediaParams::AddEnvelope()), and the value the curve starts from once the
 * segment has begun. */
struct segment
{
    MP_ENVELOPE_SEGMENT desc;
    float start;
    BOOL begun;
};

/* The segments of a parameter's envelope, in the order they were added (a later one takes precedence over an earlier
 * one where they overlap); followed: the parameter follows an envelope, and gets its neutral value at a flush. */
struct envelope
{
    struct segment *segments;
    UINT count, size;
    BOOL followed;
};

struct delay_line
{
    float *data;
    UINT size, pos;
};

struct effect;

struct effect_class
{
    const GUID *clsid;
    const GUID *iid;                /* the IDirectSoundFX interface of the effect */
    const char *name;
    UINT param_count;
    const struct param_desc *params;
    UINT state_size;
    BOOL no_8bit;
    BOOL (*prepare)(struct effect *effect);     /* allocates the delay lines for the format */
    void (*update)(struct effect *effect);      /* the coefficients of the parameters and the format */
    void (*process)(struct effect *effect, float *frames, UINT count);
    UINT tail_lines;                /* the first tail_lines delay lines hold sound that comes out after the input */
    UINT tail_frames;               /* frames of silence in and out after which the recursive filters are empty */
};

/* The vtable of every IDirectSoundFX interface: the first five entries have the same shape in all of them
 * (the parameter structure is passed by pointer), the last four are IDirectSoundFXI3DL2Reverb's. */
struct fx_iface;
struct fx_vtbl
{
    HRESULT (WINAPI *QueryInterface)(struct fx_iface *iface, REFIID iid, void **out);
    ULONG (WINAPI *AddRef)(struct fx_iface *iface);
    ULONG (WINAPI *Release)(struct fx_iface *iface);
    HRESULT (WINAPI *SetAllParameters)(struct fx_iface *iface, const void *params);
    HRESULT (WINAPI *GetAllParameters)(struct fx_iface *iface, void *params);
    HRESULT (WINAPI *SetPreset)(struct fx_iface *iface, DWORD preset);
    HRESULT (WINAPI *GetPreset)(struct fx_iface *iface, DWORD *preset);
    HRESULT (WINAPI *SetQuality)(struct fx_iface *iface, LONG quality);
    HRESULT (WINAPI *GetQuality)(struct fx_iface *iface, LONG *quality);
};
struct fx_iface
{
    const struct fx_vtbl *lpVtbl;
};

struct effect
{
    IMediaObject IMediaObject_iface;
    IMediaObjectInPlace IMediaObjectInPlace_iface;
    IMediaParams IMediaParams_iface;
    IMediaParamInfo IMediaParamInfo_iface;
    IPersistStream IPersistStream_iface;
    struct fx_iface fx_iface;
    IUnknown IUnknown_inner;
    IUnknown *outer_unk;
    LONG refcount;

    const struct effect_class *class;

    CRITICAL_SECTION cs;
    WAVEFORMATEX format;            /* wFormatTag 0: no type is set */
    BOOL is_float;
    UINT channels, rate;

    union param_value params[MAX_PARAMS];
    DWORD preset;
    LONG quality;
    BOOL dirty;

    /* IMediaParams: the parameters' envelopes, the time they were last followed to (if followed is set), and the time
     * format, which is always reference time (GUID_TIME_REFERENCE): the times of the envelopes and of the processed
     * data are in 100 ns units */
    struct envelope envelopes[MAX_PARAMS];
    REFERENCE_TIME followed_time;
    BOOL followed;
    MP_TIMEDATA time_data;
    REFERENCE_TIME next_time;       /* of the frame after the last one IMediaObject::ProcessOutput() processed */

    /* the state of the processing: the delay lines, and the class's own structure (coefficients, which update()
     * writes, and running values, which are zero after a reset) */
    struct delay_line lines[MAX_LINES];
    void *state;
    UINT tail, quiet;               /* frames the tail lasts at most, and frames of silence in and out so far */

    /* the buffer of IMediaObject::ProcessInput() */
    IMediaBuffer *input;
    DWORD input_offset, input_flags;
    REFERENCE_TIME input_time, input_length;
};

static BOOL line_alloc(struct delay_line *line, UINT size)
{
    free(line->data);
    line->pos = 0;
    line->size = 0;
    if (!(line->data = calloc(size, sizeof(float)))) return FALSE;
    line->size = size;
    return TRUE;
}

/* the value written delay writes ago; 1 <= delay <= size */
static inline float line_read(const struct delay_line *line, UINT delay)
{
    UINT i = line->pos + line->size - delay;
    if (i >= line->size) i -= line->size;
    return line->data[i];
}

/* between the values written delay and delay + 1 writes ago; 1 <= delay < size - 1 */
static inline float line_read_frac(const struct delay_line *line, float delay)
{
    UINT whole = (UINT)delay;
    float a = line_read(line, whole), b = line_read(line, whole + 1);
    return a + (b - a) * (delay - whole);
}

static inline void line_write(struct delay_line *line, float value)
{
    line->data[line->pos] = value;
    if (++line->pos == line->size) line->pos = 0;
}

/* A value that goes round a feedback path ends as exact zero: a decaying one would otherwise stay in the
 * denormals, and silence in would never be silence out. */
static inline float snap(float value)
{
    return fabsf(value) < 1e-18f ? 0.0f : value;
}

static inline float db_to_gain(float db)
{
    return powf(10.0f, db / 20.0f);
}

/* The coefficient a of the lowpass y = (1 - a) * x + a * y1 whose power gain at the angular frequency w is r. */
static float lowpass_coef(float r, float w)
{
    float c = cosf(w), p;

    if (r >= 1.0f) return 0.0f;
    if (r < 1e-9f) r = 1e-9f;
    p = 1.0f - r * c;
    return (p - sqrtf(p * p - (1.0f - r) * (1.0f - r))) / (1.0f - r);
}

struct biquad
{
    float b0, b1, b2, a1, a2;
};

struct biquad_state
{
    float x1, x2, y1, y2;
};

static inline float biquad_run(const struct biquad *c, struct biquad_state *s, float x)
{
    float y = c->b0 * x + c->b1 * s->x1 + c->b2 * s->x2 - c->a1 * s->y1 - c->a2 * s->y2;

    y = snap(y);
    s->x2 = s->x1;
    s->x1 = x;
    s->y2 = s->y1;
    s->y1 = y;
    return y;
}

/* The state as of a new stream: empty delay lines and filters. */
static void effect_reset(struct effect *effect)
{
    UINT i;

    for (i = 0; i < MAX_LINES; i++)
    {
        if (effect->lines[i].data) memset(effect->lines[i].data, 0, effect->lines[i].size * sizeof(float));
        effect->lines[i].pos = 0;
    }
    memset(effect->state, 0, effect->class->state_size);
    effect->quiet = ~0u;
    if (effect->format.wFormatTag) effect->class->update(effect);
}

/* Takes a format: the delay lines are those of its rate and channels. */
static HRESULT effect_set_format(struct effect *effect, const WAVEFORMATEX *format, BOOL is_float)
{
    UINT i;

    effect->format = *format;
    effect->is_float = is_float;
    effect->channels = format->nChannels;
    effect->rate = format->nSamplesPerSec;
    for (i = 0; i < MAX_LINES; i++)
    {
        free(effect->lines[i].data);
        memset(&effect->lines[i], 0, sizeof(effect->lines[i]));
    }
    if (effect->class->prepare && !effect->class->prepare(effect))
    {
        memset(&effect->format, 0, sizeof(effect->format));
        return E_OUTOFMEMORY;
    }
    effect->tail = effect->class->tail_frames;
    for (i = 0; i < effect->class->tail_lines; i++) effect->tail += effect->lines[i].size;
    effect_reset(effect);
    return S_OK;
}

static void effect_clear_format(struct effect *effect)
{
    memset(&effect->format, 0, sizeof(effect->format));
}

static void effect_release_input(struct effect *effect)
{
    if (effect->input) IMediaBuffer_Release(effect->input);
    effect->input = NULL;
    effect->input_offset = 0;
}

static float param_get(const struct effect *effect, UINT index)
{
    return effect->class->params[index].type == MPT_FLOAT ? effect->params[index].f : (float)effect->params[index].l;
}

/* Sets a parameter to a value in its range; whether it changed. */
static BOOL param_put(struct effect *effect, UINT index, float value)
{
    union param_value old = effect->params[index];

    if (effect->class->params[index].type == MPT_FLOAT) effect->params[index].f = value;
    else effect->params[index].l = lrintf(value);
    return effect->params[index].l != old.l;
}

/* A value in the parameter's range (its minimum for a NaN). */
static float param_clamp(const struct param_desc *desc, float value)
{
    return value >= desc->min ? (value <= desc->max ? value : desc->max) : desc->min;
}

/* The time that a number of frames of the format last. */
static inline REFERENCE_TIME frames_to_time(const struct effect *effect, ULONGLONG frames)
{
    return frames * 10000000 / effect->rate;
}

static BOOL effect_has_envelopes(const struct effect *effect)
{
    UINT i;

    for (i = 0; i < effect->class->param_count; i++) if (effect->envelopes[i].count) return TRUE;
    return FALSE;
}

/* The value of a segment's curve at a time it holds: start + f(x) * (end - start), x the part of the segment that
 * has passed, f the curve's function. A Boolean or enumerated parameter jumps, as MP_CURVE_JUMP does: the end value
 * from the segment's start on. */
static float segment_value(const struct param_desc *desc, const struct segment *segment, REFERENCE_TIME time)
{
    const MP_ENVELOPE_SEGMENT *s = &segment->desc;
    double x;

    if (desc->type == MPT_BOOL || desc->type == MPT_ENUM || s->rtEnd <= s->rtStart) return s->valEnd;
    x = (double)(time - s->rtStart) / (double)(s->rtEnd - s->rtStart);
    x = min(max(x, 0.0), 1.0);
    switch (s->iCurve)
    {
    case MP_CURVE_LINEAR: break;
    case MP_CURVE_SQUARE: x = x * x; break;
    case MP_CURVE_INVSQUARE: x = sqrt(x); break;
    case MP_CURVE_SINE: x = (sin(PI * x - PI / 2.0) + 1.0) / 2.0; break;
    default: return s->valEnd;
    }
    return param_clamp(desc, segment->start + x * (s->valEnd - segment->start));
}

/* The parameters that follow envelopes take their values at a time. Segments that ended since the time the
 * envelopes were last followed to give the end value of the one that ended last; then a segment that holds the time
 * (of those that do, the one added last) gives its curve's value there, from the value it starts from: its start
 * value, the parameter's neutral value, or the value the parameter has when the segment begins. Otherwise a
 * parameter keeps its value: before its first segment, in the gaps (the last end value, or one SetParam() gave) and
 * after its last segment. Segments that have ended go. Whether a value changed. */
static BOOL effect_follow_envelopes(struct effect *effect, REFERENCE_TIME time)
{
    const struct effect_class *class = effect->class;
    BOOL changed = FALSE;
    UINT i, j, n;

    for (i = 0; i < class->param_count; i++)
    {
        const struct param_desc *desc = &class->params[i];
        struct envelope *envelope = &effect->envelopes[i];
        struct segment *current = NULL, *ended = NULL;

        if (!envelope->count) continue;

        for (j = 0; j < envelope->count; j++)
        {
            struct segment *segment = &envelope->segments[j];

            if (segment->desc.rtEnd <= time)
            {
                if ((!effect->followed || segment->desc.rtEnd > effect->followed_time)
                        && (!ended || segment->desc.rtEnd >= ended->desc.rtEnd))
                    ended = segment;
            }
            else if (segment->desc.rtStart <= time) current = segment;
        }

        if (ended) changed |= param_put(effect, i, ended->desc.valEnd);
        if (current)
        {
            if (!current->begun)
            {
                if (current->desc.flags & MPF_ENVLP_BEGIN_CURRENTVAL) current->start = param_get(effect, i);
                else if (current->desc.flags & MPF_ENVLP_BEGIN_NEUTRALVAL) current->start = desc->def;
                else current->start = current->desc.valStart;
                current->begun = TRUE;
            }
            changed |= param_put(effect, i, segment_value(desc, current, time));
        }

        for (j = n = 0; j < envelope->count; j++)
            if (envelope->segments[j].desc.rtEnd > time) envelope->segments[n++] = envelope->segments[j];
        envelope->count = n;
    }

    effect->followed_time = time;
    effect->followed = TRUE;
    return changed;
}

/* Runs the effect over a block of the format's frames in place, the first of which has the time given; with zero,
 * the input is silence whatever the block holds. */
static void effect_process(struct effect *effect, BYTE *data, UINT frames, REFERENCE_TIME time, BOOL zero)
{
    UINT channels = effect->channels, bits = effect->format.wBitsPerSample, count, samples, i;
    float buffer[CHUNK_FRAMES * 2];
    ULONGLONG done = 0;
    BOOL silent;

    while (frames)
    {
        count = min(frames, CHUNK_FRAMES);
        if (effect_has_envelopes(effect))
        {
            count = min(count, ENVELOPE_FRAMES);
            if (effect_follow_envelopes(effect, time + frames_to_time(effect, done)))
                effect->class->update(effect);
        }
        samples = count * channels;

        if (zero)
            memset(buffer, 0, samples * sizeof(float));
        else if (effect->is_float)
            memcpy(buffer, data, samples * sizeof(float));
        else if (bits == 16)
            for (i = 0; i < samples; i++) buffer[i] = ((const short *)data)[i] / 32768.0f;
        else
            for (i = 0; i < samples; i++) buffer[i] = (data[i] - 128) / 128.0f;

        for (i = 0, silent = TRUE; i < samples && silent; i++) if (buffer[i] != 0.0f) silent = FALSE;

        effect->class->process(effect, buffer, count);

        for (i = 0; i < samples && silent; i++) if (buffer[i] != 0.0f) silent = FALSE;
        if (!silent) effect->quiet = 0;
        else if (effect->quiet < ~0u - count) effect->quiet += count;

        if (effect->is_float)
            memcpy(data, buffer, samples * sizeof(float));
        else if (bits == 16)
        {
            for (i = 0; i < samples; i++)
            {
                float v = buffer[i] * 32768.0f;
                ((short *)data)[i] = v >= 32767.0f ? 32767 : v <= -32768.0f ? -32768 : lrintf(v);
            }
        }
        else
        {
            for (i = 0; i < samples; i++)
            {
                float v = buffer[i] * 128.0f + 128.0f;
                data[i] = v >= 255.0f ? 255 : v <= 0.0f ? 0 : lrintf(v);
            }
        }

        data += count * effect->format.nBlockAlign;
        frames -= count;
        done += count;
    }
}

/* Whether the effect still has sound to give when its input is silence from now on. */
static BOOL effect_has_tail(const struct effect *effect)
{
    return effect->tail && effect->quiet < effect->tail;
}

static BOOL param_valid(const struct param_desc *desc, union param_value value)
{
    if (desc->type == MPT_FLOAT) return value.f >= desc->min && value.f <= desc->max;  /* false for a NaN */
    return value.l >= (LONG)desc->min && value.l <= (LONG)desc->max;
}

static HRESULT effect_set_params(struct effect *effect, const union param_value *values)
{
    const struct effect_class *class = effect->class;
    UINT i;

    for (i = 0; i < class->param_count; i++)
    {
        if (!param_valid(&class->params[i], values[i]))
        {
            WARN("%s: parameter %u (%s) is out of range.\n", class->name, i, debugstr_w(class->params[i].label));
            return E_INVALIDARG;
        }
    }

    EnterCriticalSection(&effect->cs);
    memcpy(effect->params, values, class->param_count * sizeof(*values));
    effect->dirty = TRUE;
    if (effect->format.wFormatTag) class->update(effect);
    LeaveCriticalSection(&effect->cs);
    return S_OK;
}

static struct effect *impl_from_IUnknown(IUnknown *iface)
{
    return CONTAINING_RECORD(iface, struct effect, IUnknown_inner);
}

static HRESULT WINAPI effect_inner_QueryInterface(IUnknown *iface, REFIID iid, void **out)
{
    struct effect *effect = impl_from_IUnknown(iface);

    TRACE("effect %p, iid %s, out %p.\n", effect, debugstr_guid(iid), out);

    if (IsEqualGUID(iid, &IID_IUnknown))
        *out = iface;
    else if (IsEqualGUID(iid, &IID_IMediaObject))
        *out = &effect->IMediaObject_iface;
    else if (IsEqualGUID(iid, &IID_IMediaObjectInPlace))
        *out = &effect->IMediaObjectInPlace_iface;
    else if (IsEqualGUID(iid, &IID_IMediaParams))
        *out = &effect->IMediaParams_iface;
    else if (IsEqualGUID(iid, &IID_IMediaParamInfo))
        *out = &effect->IMediaParamInfo_iface;
    else if (IsEqualGUID(iid, &IID_IPersist) || IsEqualGUID(iid, &IID_IPersistStream))
        *out = &effect->IPersistStream_iface;
    else if (IsEqualGUID(iid, effect->class->iid))
        *out = &effect->fx_iface;
    else
    {
        WARN("%s not implemented; returning E_NOINTERFACE.\n", debugstr_guid(iid));
        *out = NULL;
        return E_NOINTERFACE;
    }

    IUnknown_AddRef((IUnknown *)*out);
    return S_OK;
}

static ULONG WINAPI effect_inner_AddRef(IUnknown *iface)
{
    struct effect *effect = impl_from_IUnknown(iface);
    ULONG refcount = InterlockedIncrement(&effect->refcount);

    TRACE("%p increasing refcount to %lu.\n", effect, refcount);
    return refcount;
}

static ULONG WINAPI effect_inner_Release(IUnknown *iface)
{
    struct effect *effect = impl_from_IUnknown(iface);
    ULONG refcount = InterlockedDecrement(&effect->refcount);
    UINT i;

    TRACE("%p decreasing refcount to %lu.\n", effect, refcount);

    if (!refcount)
    {
        effect_release_input(effect);
        effect->cs.DebugInfo->Spare[0] = 0;
        DeleteCriticalSection(&effect->cs);
        for (i = 0; i < MAX_LINES; i++) free(effect->lines[i].data);
        for (i = 0; i < MAX_PARAMS; i++) free(effect->envelopes[i].segments);
        free(effect->state);
        free(effect);
    }
    return refcount;
}

static const IUnknownVtbl effect_inner_vtbl =
{
    effect_inner_QueryInterface,
    effect_inner_AddRef,
    effect_inner_Release,
};

static struct effect *impl_from_IMediaObject(IMediaObject *iface)
{
    return CONTAINING_RECORD(iface, struct effect, IMediaObject_iface);
}

static HRESULT WINAPI effect_QueryInterface(IMediaObject *iface, REFIID iid, void **out)
{
    struct effect *effect = impl_from_IMediaObject(iface);
    return IUnknown_QueryInterface(effect->outer_unk, iid, out);
}

static ULONG WINAPI effect_AddRef(IMediaObject *iface)
{
    struct effect *effect = impl_from_IMediaObject(iface);
    return IUnknown_AddRef(effect->outer_unk);
}

static ULONG WINAPI effect_Release(IMediaObject *iface)
{
    struct effect *effect = impl_from_IMediaObject(iface);
    return IUnknown_Release(effect->outer_unk);
}

static HRESULT WINAPI effect_GetStreamCount(IMediaObject *iface, DWORD *input, DWORD *output)
{
    TRACE("iface %p, input %p, output %p.\n", iface, input, output);

    if (!input || !output) return E_POINTER;
    *input = *output = 1;
    return S_OK;
}

static HRESULT WINAPI effect_GetInputStreamInfo(IMediaObject *iface, DWORD index, DWORD *flags)
{
    TRACE("iface %p, index %lu, flags %p.\n", iface, index, flags);

    if (index) return DMO_E_INVALIDSTREAMINDEX;
    if (!flags) return E_POINTER;
    *flags = 0;
    return S_OK;
}

static HRESULT WINAPI effect_GetOutputStreamInfo(IMediaObject *iface, DWORD index, DWORD *flags)
{
    TRACE("iface %p, index %lu, flags %p.\n", iface, index, flags);

    if (index) return DMO_E_INVALIDSTREAMINDEX;
    if (!flags) return E_POINTER;
    *flags = 0;
    return S_OK;
}

/* The type of the stream: the one that was set, which is the type of the input and of the output. */
static HRESULT effect_get_type(struct effect *effect, DMO_MEDIA_TYPE *type)
{
    HRESULT hr = S_OK;

    EnterCriticalSection(&effect->cs);
    if (!effect->format.wFormatTag)
        hr = DMO_E_TYPE_NOT_SET;
    else
    {
        memset(type, 0, sizeof(*type));
        type->majortype = MEDIATYPE_Audio;
        type->subtype = effect->is_float ? MEDIASUBTYPE_IEEE_FLOAT : MEDIASUBTYPE_PCM;
        type->bFixedSizeSamples = TRUE;
        type->lSampleSize = effect->format.nBlockAlign;
        type->formattype = FORMAT_WaveFormatEx;
        type->cbFormat = sizeof(WAVEFORMATEX);
        if (!(type->pbFormat = CoTaskMemAlloc(sizeof(WAVEFORMATEX))))
            hr = E_OUTOFMEMORY;
        else
            memcpy(type->pbFormat, &effect->format, sizeof(WAVEFORMATEX));
    }
    LeaveCriticalSection(&effect->cs);
    return hr;
}

static HRESULT WINAPI effect_GetInputType(IMediaObject *iface, DWORD index, DWORD type_index, DMO_MEDIA_TYPE *type)
{
    struct effect *effect = impl_from_IMediaObject(iface);
    HRESULT hr;

    TRACE("iface %p, index %lu, type_index %lu, type %p.\n", iface, index, type_index, type);

    if (index) return DMO_E_INVALIDSTREAMINDEX;
    if (type_index) return DMO_E_NO_MORE_ITEMS;
    if (!type) return effect->format.wFormatTag ? S_OK : DMO_E_NO_MORE_ITEMS;
    hr = effect_get_type(effect, type);
    return hr == DMO_E_TYPE_NOT_SET ? DMO_E_NO_MORE_ITEMS : hr;
}

static HRESULT WINAPI effect_GetOutputType(IMediaObject *iface, DWORD index, DWORD type_index, DMO_MEDIA_TYPE *type)
{
    TRACE("iface %p, index %lu, type_index %lu, type %p.\n", iface, index, type_index, type);

    return effect_GetInputType(iface, index, type_index, type);
}

/* The format block of a media type as a WAVEFORMATEX; one without the cbSize member (PCMWAVEFORMAT) has none
 * following it. */
static const WAVEFORMATEX *media_type_format(const DMO_MEDIA_TYPE *type, WAVEFORMATEX *copy)
{
    if (!type->pbFormat || type->cbFormat < sizeof(PCMWAVEFORMAT)) return NULL;
    memset(copy, 0, sizeof(*copy));
    memcpy(copy, type->pbFormat, min(type->cbFormat, sizeof(*copy)));
    return copy;
}

static HRESULT WINAPI effect_SetInputType(IMediaObject *iface, DWORD index, const DMO_MEDIA_TYPE *type, DWORD flags)
{
    struct effect *effect = impl_from_IMediaObject(iface);
    const WAVEFORMATEX *format;
    WAVEFORMATEX format_copy;
    BOOL is_float;
    HRESULT hr = S_OK;

    TRACE("iface %p, index %lu, type %p, flags %#lx.\n", iface, index, type, flags);

    if (flags & DMO_SET_TYPEF_CLEAR)
    {
        EnterCriticalSection(&effect->cs);
        effect_clear_format(effect);
        LeaveCriticalSection(&effect->cs);
        return S_OK;
    }

    if (!type)
        return E_POINTER;

    if (!IsEqualGUID(&type->majortype, &MEDIATYPE_Audio))
        return DMO_E_TYPE_NOT_ACCEPTED;

    if (!IsEqualGUID(&type->subtype, &MEDIASUBTYPE_PCM)
            && !IsEqualGUID(&type->subtype, &MEDIASUBTYPE_IEEE_FLOAT))
        return DMO_E_TYPE_NOT_ACCEPTED;

    if (!IsEqualGUID(&type->formattype, &FORMAT_WaveFormatEx))
        return DMO_E_TYPE_NOT_ACCEPTED;

    if (!(format = media_type_format(type, &format_copy)))
        return DMO_E_TYPE_NOT_ACCEPTED;

    if (format->wFormatTag == WAVE_FORMAT_PCM)
    {
        if (format->wBitsPerSample != 8 && format->wBitsPerSample != 16)
        {
            WARN("Rejecting %u-bit integer PCM.\n", format->wBitsPerSample);
            return DMO_E_TYPE_NOT_ACCEPTED;
        }
        if (format->wBitsPerSample == 8 && effect->class->no_8bit)
        {
            WARN("%s takes no 8-bit PCM.\n", effect->class->name);
            return DMO_E_TYPE_NOT_ACCEPTED;
        }
        is_float = FALSE;
    }
    else if (format->wFormatTag == WAVE_FORMAT_IEEE_FLOAT)
    {
        if (format->wBitsPerSample != 32)
        {
            WARN("Rejecting %u-bit float PCM.\n", format->wBitsPerSample);
            return DMO_E_TYPE_NOT_ACCEPTED;
        }
        is_float = TRUE;
    }
    else
    {
        WARN("Rejecting tag %#x.\n", format->wFormatTag);
        return DMO_E_TYPE_NOT_ACCEPTED;
    }

    if (format->nChannels != 1 && format->nChannels != 2)
    {
        WARN("Rejecting %u channels.\n", format->nChannels);
        return DMO_E_TYPE_NOT_ACCEPTED;
    }

    if (!format->nSamplesPerSec || format->nBlockAlign != format->nChannels * format->wBitsPerSample / 8)
    {
        WARN("Rejecting rate %lu, block size %u.\n", format->nSamplesPerSec, format->nBlockAlign);
        return DMO_E_TYPE_NOT_ACCEPTED;
    }

    if (flags & DMO_SET_TYPEF_TEST_ONLY)
        return S_OK;

    EnterCriticalSection(&effect->cs);
    effect_release_input(effect);
    hr = effect_set_format(effect, format, is_float);
    LeaveCriticalSection(&effect->cs);

    return hr;
}

static HRESULT WINAPI effect_SetOutputType(IMediaObject *iface, DWORD index, const DMO_MEDIA_TYPE *type, DWORD flags)
{
    struct effect *effect = impl_from_IMediaObject(iface);
    const WAVEFORMATEX *format;
    WAVEFORMATEX format_copy;
    HRESULT hr;

    TRACE("iface %p, index %lu, type %p, flags %#lx.\n", iface, index, type, flags);

    if (flags & DMO_SET_TYPEF_CLEAR)
        return S_OK;

    if (!type)
        return E_POINTER;

    if (!IsEqualGUID(&type->majortype, &MEDIATYPE_Audio))
        return DMO_E_TYPE_NOT_ACCEPTED;

    if (!IsEqualGUID(&type->subtype, &MEDIASUBTYPE_PCM)
            && !IsEqualGUID(&type->subtype, &MEDIASUBTYPE_IEEE_FLOAT))
        return DMO_E_TYPE_NOT_ACCEPTED;

    if (!IsEqualGUID(&type->formattype, &FORMAT_WaveFormatEx))
        return DMO_E_TYPE_NOT_ACCEPTED;

    if (!(format = media_type_format(type, &format_copy)))
        return DMO_E_TYPE_NOT_ACCEPTED;

    EnterCriticalSection(&effect->cs);
    hr = memcmp(format, &effect->format, sizeof(WAVEFORMATEX)) ? DMO_E_TYPE_NOT_ACCEPTED : S_OK;
    LeaveCriticalSection(&effect->cs);

    return hr;
}

static HRESULT WINAPI effect_GetInputCurrentType(IMediaObject *iface, DWORD index, DMO_MEDIA_TYPE *type)
{
    struct effect *effect = impl_from_IMediaObject(iface);

    TRACE("iface %p, index %lu, type %p.\n", iface, index, type);

    if (index) return DMO_E_INVALIDSTREAMINDEX;
    if (!type) return E_POINTER;
    return effect_get_type(effect, type);
}

static HRESULT WINAPI effect_GetOutputCurrentType(IMediaObject *iface, DWORD index, DMO_MEDIA_TYPE *type)
{
    TRACE("iface %p, index %lu, type %p.\n", iface, index, type);

    return effect_GetInputCurrentType(iface, index, type);
}

static HRESULT WINAPI effect_GetInputSizeInfo(IMediaObject *iface, DWORD index,
        DWORD *size, DWORD *lookahead, DWORD *alignment)
{
    struct effect *effect = impl_from_IMediaObject(iface);

    TRACE("iface %p, index %lu, size %p, lookahead %p, alignment %p.\n", iface, index, size, lookahead, alignment);

    if (index) return DMO_E_INVALIDSTREAMINDEX;
    if (!size || !lookahead || !alignment) return E_POINTER;
    if (!effect->format.wFormatTag) return DMO_E_TYPE_NOT_SET;
    *size = effect->format.nBlockAlign;
    *lookahead = 0;
    *alignment = 1;
    return S_OK;
}

static HRESULT WINAPI effect_GetOutputSizeInfo(IMediaObject *iface, DWORD index, DWORD *size, DWORD *alignment)
{
    struct effect *effect = impl_from_IMediaObject(iface);

    TRACE("iface %p, index %lu, size %p, alignment %p.\n", iface, index, size, alignment);

    if (index) return DMO_E_INVALIDSTREAMINDEX;
    if (!size || !alignment) return E_POINTER;
    if (!effect->format.wFormatTag) return DMO_E_TYPE_NOT_SET;
    *size = effect->format.nBlockAlign;
    *alignment = 1;
    return S_OK;
}

static HRESULT WINAPI effect_GetInputMaxLatency(IMediaObject *iface, DWORD index, REFERENCE_TIME *latency)
{
    TRACE("iface %p, index %lu, latency %p.\n", iface, index, latency);
    return E_NOTIMPL;
}

static HRESULT WINAPI effect_SetInputMaxLatency(IMediaObject *iface, DWORD index, REFERENCE_TIME latency)
{
    TRACE("iface %p, index %lu, latency %s.\n", iface, index, wine_dbgstr_longlong(latency));
    return E_NOTIMPL;
}

static HRESULT WINAPI effect_Flush(IMediaObject *iface)
{
    struct effect *effect = impl_from_IMediaObject(iface);
    UINT i, j;

    TRACE("iface %p.\n", iface);

    /* a stream starts again: the parameters that follow envelopes are at their neutral values until their segments
     * give them others, and the segments begin again */
    EnterCriticalSection(&effect->cs);
    effect_release_input(effect);
    for (i = 0; i < effect->class->param_count; i++)
    {
        struct envelope *envelope = &effect->envelopes[i];

        if (envelope->followed) param_put(effect, i, effect->class->params[i].def);
        for (j = 0; j < envelope->count; j++) envelope->segments[j].begun = FALSE;
    }
    effect->followed = FALSE;
    effect_reset(effect);
    LeaveCriticalSection(&effect->cs);
    return S_OK;
}

static HRESULT WINAPI effect_Discontinuity(IMediaObject *iface, DWORD index)
{
    struct effect *effect = impl_from_IMediaObject(iface);

    TRACE("iface %p, index %lu.\n", iface, index);

    if (index) return DMO_E_INVALIDSTREAMINDEX;

    /* what follows is not the continuation of what came before: nothing of the old sound goes into it */
    EnterCriticalSection(&effect->cs);
    effect_reset(effect);
    LeaveCriticalSection(&effect->cs);
    return S_OK;
}

static HRESULT WINAPI effect_AllocateStreamingResources(IMediaObject *iface)
{
    TRACE("iface %p.\n", iface);
    return S_OK;
}

static HRESULT WINAPI effect_FreeStreamingResources(IMediaObject *iface)
{
    TRACE("iface %p.\n", iface);
    return S_OK;
}

static HRESULT WINAPI effect_GetInputStatus(IMediaObject *iface, DWORD index, DWORD *flags)
{
    struct effect *effect = impl_from_IMediaObject(iface);

    TRACE("iface %p, index %lu, flags %p.\n", iface, index, flags);

    if (index) return DMO_E_INVALIDSTREAMINDEX;
    if (!flags) return E_POINTER;
    EnterCriticalSection(&effect->cs);
    *flags = effect->input ? 0 : DMO_INPUT_STATUSF_ACCEPT_DATA;
    LeaveCriticalSection(&effect->cs);
    return S_OK;
}

static HRESULT WINAPI effect_ProcessInput(IMediaObject *iface, DWORD index,
    IMediaBuffer *buffer, DWORD flags, REFERENCE_TIME timestamp, REFERENCE_TIME timelength)
{
    struct effect *effect = impl_from_IMediaObject(iface);
    HRESULT hr = S_OK;
    DWORD size;
    BYTE *data;

    TRACE("iface %p, index %lu, buffer %p, flags %#lx, timestamp %s, timelength %s.\n",
            iface, index, buffer, flags, wine_dbgstr_longlong(timestamp), wine_dbgstr_longlong(timelength));

    if (index) return DMO_E_INVALIDSTREAMINDEX;
    if (!buffer) return E_POINTER;

    EnterCriticalSection(&effect->cs);
    if (!effect->format.wFormatTag)
        hr = DMO_E_TYPE_NOT_SET;
    else if (effect->input)
        hr = DMO_E_NOTACCEPTING;
    else if (SUCCEEDED(hr = IMediaBuffer_GetBufferAndLength(buffer, &data, &size)))
    {
        if (!size || size % effect->format.nBlockAlign)
            hr = E_INVALIDARG;
        else
        {
            IMediaBuffer_AddRef(buffer);
            effect->input = buffer;
            effect->input_offset = 0;
            effect->input_flags = flags;
            effect->input_time = timestamp;
            effect->input_length = timelength;
        }
    }
    LeaveCriticalSection(&effect->cs);
    return hr;
}

static HRESULT WINAPI effect_ProcessOutput(IMediaObject *iface, DWORD flags,
        DWORD count, DMO_OUTPUT_DATA_BUFFER *buffers, DWORD *status)
{
    struct effect *effect = impl_from_IMediaObject(iface);
    DWORD in_size, out_size, out_max, size, block;
    BYTE *in_data, *out_data;
    HRESULT hr;

    TRACE("iface %p, flags %#lx, count %lu, buffers %p, status %p.\n", iface, flags, count, buffers, status);

    if (count != 1 || !buffers || !status) return E_INVALIDARG;
    *status = 0;
    buffers[0].dwStatus = 0;

    EnterCriticalSection(&effect->cs);
    if (!effect->format.wFormatTag)
        hr = DMO_E_TYPE_NOT_SET;
    else if (!effect->input)
        hr = S_FALSE;
    else if (!buffers[0].pBuffer)
    {
        /* without an output buffer the input is consumed and nothing is produced; with the flag it is discarded
         * unprocessed */
        if (!(flags & DMO_PROCESS_OUTPUT_DISCARD_WHEN_NO_BUFFER))
            buffers[0].dwStatus = DMO_OUTPUT_DATA_BUFFERF_INCOMPLETE;
        else
            effect_release_input(effect);
        hr = S_OK;
    }
    else if (SUCCEEDED(hr = IMediaBuffer_GetBufferAndLength(effect->input, &in_data, &in_size))
            && SUCCEEDED(hr = IMediaBuffer_GetBufferAndLength(buffers[0].pBuffer, &out_data, &out_size))
            && SUCCEEDED(hr = IMediaBuffer_GetMaxLength(buffers[0].pBuffer, &out_max)))
    {
        block = effect->format.nBlockAlign;
        size = min(in_size - effect->input_offset, out_max - min(out_size, out_max));
        size -= size % block;
        if (!size)
            hr = E_INVALIDARG;
        else
        {
            /* the time of the input's first frame is its time stamp; without one, the data follows what came
             * before */
            REFERENCE_TIME time = effect->next_time;

            if (effect->input_flags & DMO_INPUT_DATA_BUFFERF_TIME)
                time = effect->input_time + frames_to_time(effect, effect->input_offset / block);
            memcpy(out_data + out_size, in_data + effect->input_offset, size);
            effect_process(effect, out_data + out_size, size / block, time, FALSE);
            effect->next_time = time + frames_to_time(effect, size / block);
            IMediaBuffer_SetLength(buffers[0].pBuffer, out_size + size);

            if (!effect->input_offset)
            {
                if (effect->input_flags & DMO_INPUT_DATA_BUFFERF_SYNCPOINT)
                    buffers[0].dwStatus |= DMO_OUTPUT_DATA_BUFFERF_SYNCPOINT;
                if (effect->input_flags & DMO_INPUT_DATA_BUFFERF_TIME)
                {
                    buffers[0].dwStatus |= DMO_OUTPUT_DATA_BUFFERF_TIME;
                    buffers[0].rtTimestamp = effect->input_time;
                }
                if ((effect->input_flags & DMO_INPUT_DATA_BUFFERF_TIMELENGTH) && size == in_size)
                {
                    buffers[0].dwStatus |= DMO_OUTPUT_DATA_BUFFERF_TIMELENGTH;
                    buffers[0].rtTimelength = effect->input_length;
                }
            }

            effect->input_offset += size;
            if (effect->input_offset < in_size)
                buffers[0].dwStatus |= DMO_OUTPUT_DATA_BUFFERF_INCOMPLETE;
            else
                effect_release_input(effect);
        }
    }
    LeaveCriticalSection(&effect->cs);
    return hr;
}

static HRESULT WINAPI effect_Lock(IMediaObject *iface, LONG lock)
{
    struct effect *effect = impl_from_IMediaObject(iface);

    TRACE("iface %p, lock %ld.\n", iface, lock);

    if (lock) EnterCriticalSection(&effect->cs);
    else LeaveCriticalSection(&effect->cs);
    return S_OK;
}

static const IMediaObjectVtbl effect_vtbl =
{
    effect_QueryInterface,
    effect_AddRef,
    effect_Release,
    effect_GetStreamCount,
    effect_GetInputStreamInfo,
    effect_GetOutputStreamInfo,
    effect_GetInputType,
    effect_GetOutputType,
    effect_SetInputType,
    effect_SetOutputType,
    effect_GetInputCurrentType,
    effect_GetOutputCurrentType,
    effect_GetInputSizeInfo,
    effect_GetOutputSizeInfo,
    effect_GetInputMaxLatency,
    effect_SetInputMaxLatency,
    effect_Flush,
    effect_Discontinuity,
    effect_AllocateStreamingResources,
    effect_FreeStreamingResources,
    effect_GetInputStatus,
    effect_ProcessInput,
    effect_ProcessOutput,
    effect_Lock,
};

static struct effect *impl_from_IMediaObjectInPlace(IMediaObjectInPlace *iface)
{
    return CONTAINING_RECORD(iface, struct effect, IMediaObjectInPlace_iface);
}

static HRESULT WINAPI effect_inplace_QueryInterface(IMediaObjectInPlace *iface, REFIID iid, void **out)
{
    struct effect *effect = impl_from_IMediaObjectInPlace(iface);
    return IUnknown_QueryInterface(effect->outer_unk, iid, out);
}

static ULONG WINAPI effect_inplace_AddRef(IMediaObjectInPlace *iface)
{
    struct effect *effect = impl_from_IMediaObjectInPlace(iface);
    return IUnknown_AddRef(effect->outer_unk);
}

static ULONG WINAPI effect_inplace_Release(IMediaObjectInPlace *iface)
{
    struct effect *effect = impl_from_IMediaObjectInPlace(iface);
    return IUnknown_Release(effect->outer_unk);
}

static HRESULT WINAPI effect_inplace_Process(IMediaObjectInPlace *iface, ULONG size,
        BYTE *data, REFERENCE_TIME start, DWORD flags)
{
    struct effect *effect = impl_from_IMediaObjectInPlace(iface);
    HRESULT hr;

    TRACE("iface %p, size %lu, data %p, start %s, flags %#lx.\n",
            iface, size, data, wine_dbgstr_longlong(start), flags);

    if (!data) return E_POINTER;

    EnterCriticalSection(&effect->cs);
    if (!effect->format.wFormatTag)
        hr = DMO_E_TYPE_NOT_SET;
    else if (size % effect->format.nBlockAlign)
        hr = E_INVALIDARG;
    else
    {
        effect_process(effect, data, size / effect->format.nBlockAlign, start, !!(flags & DMO_INPLACE_ZERO));
        effect->next_time = start + frames_to_time(effect, size / effect->format.nBlockAlign);
        hr = effect_has_tail(effect) ? S_FALSE : S_OK;
    }
    LeaveCriticalSection(&effect->cs);
    return hr;
}

static HRESULT effect_create(const struct effect_class *class, IUnknown *outer, IUnknown **out);

static HRESULT WINAPI effect_inplace_Clone(IMediaObjectInPlace *iface, IMediaObjectInPlace **out)
{
    struct effect *effect = impl_from_IMediaObjectInPlace(iface), *clone;
    HRESULT hr = S_OK;
    IUnknown *unk;
    UINT i;

    TRACE("iface %p, out %p.\n", iface, out);

    if (!out) return E_POINTER;
    *out = NULL;
    if (FAILED(hr = effect_create(effect->class, NULL, &unk))) return hr;
    clone = impl_from_IUnknown(unk);

    /* the copy goes on from where this object is: the same type, parameters, envelopes and state */
    EnterCriticalSection(&effect->cs);
    memcpy(clone->params, effect->params, sizeof(clone->params));
    clone->preset = effect->preset;
    clone->quality = effect->quality;
    clone->dirty = effect->dirty;
    for (i = 0; i < effect->class->param_count && SUCCEEDED(hr); i++)
    {
        const struct envelope *envelope = &effect->envelopes[i];

        clone->envelopes[i].followed = envelope->followed;
        if (!envelope->count) continue;
        if (!(clone->envelopes[i].segments = malloc(envelope->count * sizeof(*envelope->segments))))
            hr = E_OUTOFMEMORY;
        else
        {
            memcpy(clone->envelopes[i].segments, envelope->segments, envelope->count * sizeof(*envelope->segments));
            clone->envelopes[i].count = clone->envelopes[i].size = envelope->count;
        }
    }
    clone->followed_time = effect->followed_time;
    clone->followed = effect->followed;
    clone->time_data = effect->time_data;
    clone->next_time = effect->next_time;
    if (SUCCEEDED(hr) && effect->format.wFormatTag
            && SUCCEEDED(hr = effect_set_format(clone, &effect->format, effect->is_float)))
    {
        for (i = 0; i < MAX_LINES; i++)
        {
            if (!effect->lines[i].data) continue;
            memcpy(clone->lines[i].data, effect->lines[i].data, effect->lines[i].size * sizeof(float));
            clone->lines[i].pos = effect->lines[i].pos;
        }
        memcpy(clone->state, effect->state, effect->class->state_size);
        clone->quiet = effect->quiet;
    }
    LeaveCriticalSection(&effect->cs);

    if (SUCCEEDED(hr))
    {
        *out = &clone->IMediaObjectInPlace_iface;
        IMediaObjectInPlace_AddRef(*out);
    }
    IUnknown_Release(unk);
    return hr;
}

static HRESULT WINAPI effect_inplace_GetLatency(IMediaObjectInPlace *iface, REFERENCE_TIME *latency)
{
    TRACE("iface %p, latency %p.\n", iface, latency);

    if (!latency) return E_POINTER;
    *latency = 0;
    return S_OK;
}

static const IMediaObjectInPlaceVtbl effect_inplace_vtbl =
{
    effect_inplace_QueryInterface,
    effect_inplace_AddRef,
    effect_inplace_Release,
    effect_inplace_Process,
    effect_inplace_Clone,
    effect_inplace_GetLatency,
};

static struct effect *impl_from_IMediaParams(IMediaParams *iface)
{
    return CONTAINING_RECORD(iface, struct effect, IMediaParams_iface);
}

static HRESULT WINAPI effect_media_params_QueryInterface(IMediaParams *iface, REFIID iid, void **out)
{
    struct effect *effect = impl_from_IMediaParams(iface);
    return IUnknown_QueryInterface(effect->outer_unk, iid, out);
}

static ULONG WINAPI effect_media_params_AddRef(IMediaParams *iface)
{
    struct effect *effect = impl_from_IMediaParams(iface);
    return IUnknown_AddRef(effect->outer_unk);
}

static ULONG WINAPI effect_media_params_Release(IMediaParams *iface)
{
    struct effect *effect = impl_from_IMediaParams(iface);
    return IUnknown_Release(effect->outer_unk);
}

static HRESULT WINAPI effect_media_params_GetParam(IMediaParams *iface, DWORD index, MP_DATA *data)
{
    struct effect *effect = impl_from_IMediaParams(iface);

    TRACE("iface %p, index %lu, data %p.\n", iface, index, data);

    if (!data) return E_POINTER;
    if (index >= effect->class->param_count) return E_INVALIDARG;

    EnterCriticalSection(&effect->cs);
    *data = param_get(effect, index);
    LeaveCriticalSection(&effect->cs);
    return S_OK;
}

/* A value of SetParam() for a member of the parameter structure: an integer type's is rounded, a NaN is out of
 * range. */
static union param_value param_from_data(const struct param_desc *desc, MP_DATA data)
{
    union param_value value;

    if (desc->type == MPT_FLOAT) value.f = data;
    else if (data != data) value.l = MINLONG;
    else value.l = lrintf(data);
    return value;
}

static HRESULT WINAPI effect_media_params_SetParam(IMediaParams *iface, DWORD index, MP_DATA data)
{
    struct effect *effect = impl_from_IMediaParams(iface);
    const struct effect_class *class = effect->class;
    union param_value values[MAX_PARAMS];
    HRESULT hr;
    UINT i;

    TRACE("iface %p, index %lu, data %f.\n", iface, index, data);

    if (index != DWORD_ALLPARAMS && index >= class->param_count) return E_INVALIDARG;

    EnterCriticalSection(&effect->cs);
    memcpy(values, effect->params, sizeof(values));
    for (i = 0; i < class->param_count; i++)
        if (index == DWORD_ALLPARAMS || index == i) values[i] = param_from_data(&class->params[i], data);
    hr = effect_set_params(effect, values);
    LeaveCriticalSection(&effect->cs);
    return hr;
}

/* Adds segments to the envelope of a parameter, their values in its range. */
static HRESULT envelope_add(struct envelope *envelope, const struct param_desc *desc,
        const MP_ENVELOPE_SEGMENT *segments, DWORD count)
{
    struct segment *ptr;
    UINT size, i;

    if (count > UINT_MAX / sizeof(*ptr) / 2 - envelope->count) return E_OUTOFMEMORY;
    if (envelope->count + count > envelope->size)
    {
        size = max(envelope->count + count, envelope->size * 2);
        if (!(ptr = realloc(envelope->segments, size * sizeof(*ptr)))) return E_OUTOFMEMORY;
        envelope->segments = ptr;
        envelope->size = size;
    }

    for (i = 0; i < count; i++)
    {
        struct segment *segment = &envelope->segments[envelope->count++];

        segment->desc = segments[i];
        segment->desc.valStart = param_clamp(desc, segments[i].valStart);
        segment->desc.valEnd = param_clamp(desc, segments[i].valEnd);
        segment->start = segment->desc.valStart;
        segment->begun = FALSE;
    }
    envelope->followed = TRUE;
    return S_OK;
}

static HRESULT WINAPI effect_media_params_AddEnvelope(IMediaParams *iface, DWORD index, DWORD count,
                                                      MP_ENVELOPE_SEGMENT *segments)
{
    struct effect *effect = impl_from_IMediaParams(iface);
    const struct effect_class *class = effect->class;
    HRESULT hr = S_OK;
    UINT i;

    TRACE("iface %p, index %lu, count %lu, segments %p.\n", iface, index, count, segments);

    if (index != DWORD_ALLPARAMS && index >= class->param_count) return E_INVALIDARG;
    if (!count) return S_OK;
    if (!segments) return E_POINTER;

    if (TRACE_ON(dsdmo))
    {
        for (i = 0; i < count; i++)
            TRACE("segment %u: %s to %s, %f to %f, curve %#x, flags %#lx.\n", i,
                    wine_dbgstr_longlong(segments[i].rtStart), wine_dbgstr_longlong(segments[i].rtEnd),
                    segments[i].valStart, segments[i].valEnd, segments[i].iCurve, segments[i].flags);
    }

    EnterCriticalSection(&effect->cs);
    for (i = 0; i < class->param_count && SUCCEEDED(hr); i++)
        if (index == DWORD_ALLPARAMS || index == i)
            hr = envelope_add(&effect->envelopes[i], &class->params[i], segments, count);
    LeaveCriticalSection(&effect->cs);
    return hr;
}

/* Every segment that overlaps the time span goes; one that only touches it, ending at its start or starting at its
 * end, stays. A parameter left without segments no longer follows an envelope and keeps its value. */
static HRESULT WINAPI effect_media_params_FlushEnvelope(IMediaParams *iface, DWORD index,
                                                        REFERENCE_TIME start, REFERENCE_TIME end)
{
    struct effect *effect = impl_from_IMediaParams(iface);
    const struct effect_class *class = effect->class;
    UINT i, j, n;

    TRACE("iface %p, index %lu, start %s, end %s.\n", iface, index,
          wine_dbgstr_longlong(start), wine_dbgstr_longlong(end));

    if (index != DWORD_ALLPARAMS && index >= class->param_count) return E_INVALIDARG;
    if (start > end) return E_INVALIDARG;

    EnterCriticalSection(&effect->cs);
    for (i = 0; i < class->param_count; i++)
    {
        struct envelope *envelope = &effect->envelopes[i];

        if (index != DWORD_ALLPARAMS && index != i) continue;
        for (j = n = 0; j < envelope->count; j++)
        {
            const MP_ENVELOPE_SEGMENT *s = &envelope->segments[j].desc;
            if (!(s->rtStart < end && s->rtEnd > start)) envelope->segments[n++] = envelope->segments[j];
        }
        envelope->count = n;
        if (!n) envelope->followed = FALSE;
    }
    LeaveCriticalSection(&effect->cs);
    return S_OK;
}

/* Reference time is the one time format (it is the one every object has); its time data means nothing. */
static HRESULT WINAPI effect_media_params_SetTimeFormat(IMediaParams *iface, GUID guid,
                                                        MP_TIMEDATA time_data)
{
    struct effect *effect = impl_from_IMediaParams(iface);

    TRACE("iface %p, guid %s, time_data %#lx.\n", iface, wine_dbgstr_guid(&guid), time_data);

    if (!IsEqualGUID(&guid, &GUID_TIME_REFERENCE))
    {
        WARN("Time format %s is not supported.\n", wine_dbgstr_guid(&guid));
        return E_INVALIDARG;
    }

    EnterCriticalSection(&effect->cs);
    effect->time_data = time_data;
    LeaveCriticalSection(&effect->cs);
    return S_OK;
}

static const IMediaParamsVtbl effect_media_params_vtbl =
{
    effect_media_params_QueryInterface,
    effect_media_params_AddRef,
    effect_media_params_Release,
    effect_media_params_GetParam,
    effect_media_params_SetParam,
    effect_media_params_AddEnvelope,
    effect_media_params_FlushEnvelope,
    effect_media_params_SetTimeFormat,
};

static struct effect *impl_from_IMediaParamInfo(IMediaParamInfo *iface)
{
    return CONTAINING_RECORD(iface, struct effect, IMediaParamInfo_iface);
}

static HRESULT WINAPI effect_media_param_info_QueryInterface(IMediaParamInfo *iface, REFIID iid, void **out)
{
    struct effect *effect = impl_from_IMediaParamInfo(iface);
    return IUnknown_QueryInterface(effect->outer_unk, iid, out);
}

static ULONG WINAPI effect_media_param_info_AddRef(IMediaParamInfo *iface)
{
    struct effect *effect = impl_from_IMediaParamInfo(iface);
    return IUnknown_AddRef(effect->outer_unk);
}

static ULONG WINAPI effect_media_param_info_Release(IMediaParamInfo *iface)
{
    struct effect *effect = impl_from_IMediaParamInfo(iface);
    return IUnknown_Release(effect->outer_unk);
}

static HRESULT WINAPI effect_media_param_info_GetParamCount(IMediaParamInfo *iface, DWORD *count)
{
    struct effect *effect = impl_from_IMediaParamInfo(iface);

    TRACE("iface %p, count %p.\n", iface, count);

    if (!count) return E_POINTER;
    *count = effect->class->param_count;
    return S_OK;
}

static HRESULT WINAPI effect_media_param_info_GetParamInfo(IMediaParamInfo *iface, DWORD index, MP_PARAMINFO *info)
{
    struct effect *effect = impl_from_IMediaParamInfo(iface);
    const struct param_desc *desc;

    TRACE("iface %p, index %lu, info %p.\n", iface, index, info);

    if (!info) return E_POINTER;
    if (index >= effect->class->param_count) return E_INVALIDARG;

    desc = &effect->class->params[index];
    memset(info, 0, sizeof(*info));
    info->mpType = desc->type;
    /* a Boolean or enumerated parameter can only jump */
    if (desc->type == MPT_BOOL || desc->type == MPT_ENUM)
        info->mopCaps = MP_CAPS_CURVE_JUMP;
    else
        info->mopCaps = MP_CAPS_CURVE_JUMP | MP_CAPS_CURVE_LINEAR | MP_CAPS_CURVE_SQUARE
                | MP_CAPS_CURVE_INVSQUARE | MP_CAPS_CURVE_SINE;
    info->mpdMinValue = desc->min;
    info->mpdMaxValue = desc->max;
    info->mpdNeutralValue = desc->def;
    lstrcpynW(info->szUnitText, desc->unit, ARRAY_SIZE(info->szUnitText));
    lstrcpynW(info->szLabel, desc->label, ARRAY_SIZE(info->szLabel));
    return S_OK;
}

/* The name, the unit and an enumerated parameter's names of its values, each ended by a null, and a null after
 * them, in memory of CoTaskMemAlloc(). */
static HRESULT WINAPI effect_media_param_info_GetParamText(IMediaParamInfo *iface, DWORD index, WCHAR **text)
{
    struct effect *effect = impl_from_IMediaParamInfo(iface);
    const struct param_desc *desc;
    SIZE_T label, unit, names = 0;
    const WCHAR *name;
    WCHAR *ptr;

    TRACE("iface %p, index %lu, text %p.\n", iface, index, text);

    if (!text) return E_POINTER;
    if (index >= effect->class->param_count) return E_INVALIDARG;

    desc = &effect->class->params[index];
    label = wcslen(desc->label) + 1;
    unit = wcslen(desc->unit) + 1;
    if (desc->names) for (name = desc->names; *name; name += wcslen(name) + 1) names += wcslen(name) + 1;

    if (!(ptr = CoTaskMemAlloc((label + unit + names + 1) * sizeof(WCHAR)))) return E_OUTOFMEMORY;
    *text = ptr;
    memcpy(ptr, desc->label, label * sizeof(WCHAR));
    ptr += label;
    memcpy(ptr, desc->unit, unit * sizeof(WCHAR));
    ptr += unit;
    if (names) memcpy(ptr, desc->names, names * sizeof(WCHAR));
    ptr[names] = 0;
    return S_OK;
}

static HRESULT WINAPI effect_media_param_info_GetNumTimeFormats(IMediaParamInfo *iface, DWORD *count)
{
    TRACE("iface %p, count %p.\n", iface, count);

    if (!count) return E_POINTER;
    *count = 1;
    return S_OK;
}

static HRESULT WINAPI effect_media_param_info_GetSupportedTimeFormat(IMediaParamInfo *iface, DWORD index, GUID *guid)
{
    TRACE("iface %p, index %lu, guid %p.\n", iface, index, guid);

    if (!guid) return E_POINTER;
    if (index) return E_INVALIDARG;
    *guid = GUID_TIME_REFERENCE;
    return S_OK;
}

static HRESULT WINAPI effect_media_param_info_GetCurrentTimeFormat(IMediaParamInfo *iface, GUID *guid, MP_TIMEDATA *time_data)
{
    struct effect *effect = impl_from_IMediaParamInfo(iface);

    TRACE("iface %p, guid %p, time_data %p.\n", iface, guid, time_data);

    if (!guid || !time_data) return E_POINTER;
    EnterCriticalSection(&effect->cs);
    *guid = GUID_TIME_REFERENCE;
    *time_data = effect->time_data;
    LeaveCriticalSection(&effect->cs);
    return S_OK;
}

static const IMediaParamInfoVtbl effect_media_param_info_vtbl =
{
    effect_media_param_info_QueryInterface,
    effect_media_param_info_AddRef,
    effect_media_param_info_Release,
    effect_media_param_info_GetParamCount,
    effect_media_param_info_GetParamInfo,
    effect_media_param_info_GetParamText,
    effect_media_param_info_GetNumTimeFormats,
    effect_media_param_info_GetSupportedTimeFormat,
    effect_media_param_info_GetCurrentTimeFormat,
};

static struct effect *impl_from_IPersistStream(IPersistStream *iface)
{
    return CONTAINING_RECORD(iface, struct effect, IPersistStream_iface);
}

static HRESULT WINAPI effect_persist_QueryInterface(IPersistStream *iface, REFIID iid, void **out)
{
    struct effect *effect = impl_from_IPersistStream(iface);
    return IUnknown_QueryInterface(effect->outer_unk, iid, out);
}

static ULONG WINAPI effect_persist_AddRef(IPersistStream *iface)
{
    struct effect *effect = impl_from_IPersistStream(iface);
    return IUnknown_AddRef(effect->outer_unk);
}

static ULONG WINAPI effect_persist_Release(IPersistStream *iface)
{
    struct effect *effect = impl_from_IPersistStream(iface);
    return IUnknown_Release(effect->outer_unk);
}

static HRESULT WINAPI effect_persist_GetClassID(IPersistStream *iface, CLSID *clsid)
{
    struct effect *effect = impl_from_IPersistStream(iface);

    TRACE("iface %p, clsid %p.\n", iface, clsid);

    if (!clsid) return E_POINTER;
    *clsid = *effect->class->clsid;
    return S_OK;
}

static HRESULT WINAPI effect_persist_IsDirty(IPersistStream *iface)
{
    struct effect *effect = impl_from_IPersistStream(iface);

    TRACE("iface %p.\n", iface);

    return effect->dirty ? S_OK : S_FALSE;
}

/* The stream holds the effect's parameter structure (DSFXEcho, ...) as it is in memory. */
static HRESULT WINAPI effect_persist_Load(IPersistStream *iface, IStream *stream)
{
    struct effect *effect = impl_from_IPersistStream(iface);
    ULONG size = effect->class->param_count * sizeof(union param_value), read = 0;
    union param_value values[MAX_PARAMS];
    HRESULT hr;

    TRACE("iface %p, stream %p.\n", iface, stream);

    if (!stream) return E_POINTER;
    if (FAILED(hr = IStream_Read(stream, values, size, &read))) return hr;
    if (read != size)
    {
        WARN("%s: %lu bytes of %lu.\n", effect->class->name, read, size);
        return E_FAIL;
    }
    if (FAILED(hr = effect_set_params(effect, values))) return hr;
    effect->dirty = FALSE;
    return S_OK;
}

static HRESULT WINAPI effect_persist_Save(IPersistStream *iface, IStream *stream, BOOL clear_dirty)
{
    struct effect *effect = impl_from_IPersistStream(iface);
    ULONG size = effect->class->param_count * sizeof(union param_value);
    union param_value values[MAX_PARAMS];
    HRESULT hr;

    TRACE("iface %p, stream %p, clear_dirty %d.\n", iface, stream, clear_dirty);

    if (!stream) return E_POINTER;
    EnterCriticalSection(&effect->cs);
    memcpy(values, effect->params, size);
    LeaveCriticalSection(&effect->cs);
    if (SUCCEEDED(hr = IStream_Write(stream, values, size, NULL)) && clear_dirty) effect->dirty = FALSE;
    return hr;
}

static HRESULT WINAPI effect_persist_GetSizeMax(IPersistStream *iface, ULARGE_INTEGER *size)
{
    struct effect *effect = impl_from_IPersistStream(iface);

    TRACE("iface %p, size %p.\n", iface, size);

    if (!size) return E_POINTER;
    size->QuadPart = effect->class->param_count * sizeof(union param_value);
    return S_OK;
}

static const IPersistStreamVtbl effect_persist_vtbl =
{
    effect_persist_QueryInterface,
    effect_persist_AddRef,
    effect_persist_Release,
    effect_persist_GetClassID,
    effect_persist_IsDirty,
    effect_persist_Load,
    effect_persist_Save,
    effect_persist_GetSizeMax,
};

static struct effect *impl_from_fx_iface(struct fx_iface *iface)
{
    return CONTAINING_RECORD(iface, struct effect, fx_iface);
}

static HRESULT WINAPI effect_fx_QueryInterface(struct fx_iface *iface, REFIID iid, void **out)
{
    struct effect *effect = impl_from_fx_iface(iface);
    return IUnknown_QueryInterface(effect->outer_unk, iid, out);
}

static ULONG WINAPI effect_fx_AddRef(struct fx_iface *iface)
{
    struct effect *effect = impl_from_fx_iface(iface);
    return IUnknown_AddRef(effect->outer_unk);
}

static ULONG WINAPI effect_fx_Release(struct fx_iface *iface)
{
    struct effect *effect = impl_from_fx_iface(iface);
    return IUnknown_Release(effect->outer_unk);
}

static HRESULT WINAPI effect_fx_SetAllParameters(struct fx_iface *iface, const void *params)
{
    struct effect *effect = impl_from_fx_iface(iface);
    HRESULT hr;

    TRACE("effect %p (%s), params %p.\n", effect, effect->class->name, params);

    if (!params) return E_POINTER;
    if (SUCCEEDED(hr = effect_set_params(effect, params)))
        effect->preset = DSFX_I3DL2_ENVIRONMENT_PRESET_DEFAULT;
    return hr;
}

static HRESULT WINAPI effect_fx_GetAllParameters(struct fx_iface *iface, void *params)
{
    struct effect *effect = impl_from_fx_iface(iface);

    TRACE("effect %p (%s), params %p.\n", effect, effect->class->name, params);

    if (!params) return E_POINTER;
    EnterCriticalSection(&effect->cs);
    memcpy(params, effect->params, effect->class->param_count * sizeof(union param_value));
    LeaveCriticalSection(&effect->cs);
    return S_OK;
}

static const DSFXI3DL2Reverb reverb_presets[] =
{
    {I3DL2_ENVIRONMENT_PRESET_DEFAULT},
    {I3DL2_ENVIRONMENT_PRESET_GENERIC},
    {I3DL2_ENVIRONMENT_PRESET_PADDEDCELL},
    {I3DL2_ENVIRONMENT_PRESET_ROOM},
    {I3DL2_ENVIRONMENT_PRESET_BATHROOM},
    {I3DL2_ENVIRONMENT_PRESET_LIVINGROOM},
    {I3DL2_ENVIRONMENT_PRESET_STONEROOM},
    {I3DL2_ENVIRONMENT_PRESET_AUDITORIUM},
    {I3DL2_ENVIRONMENT_PRESET_CONCERTHALL},
    {I3DL2_ENVIRONMENT_PRESET_CAVE},
    {I3DL2_ENVIRONMENT_PRESET_ARENA},
    {I3DL2_ENVIRONMENT_PRESET_HANGAR},
    {I3DL2_ENVIRONMENT_PRESET_CARPETEDHALLWAY},
    {I3DL2_ENVIRONMENT_PRESET_HALLWAY},
    {I3DL2_ENVIRONMENT_PRESET_STONECORRIDOR},
    {I3DL2_ENVIRONMENT_PRESET_ALLEY},
    {I3DL2_ENVIRONMENT_PRESET_FOREST},
    {I3DL2_ENVIRONMENT_PRESET_CITY},
    {I3DL2_ENVIRONMENT_PRESET_MOUNTAINS},
    {I3DL2_ENVIRONMENT_PRESET_QUARRY},
    {I3DL2_ENVIRONMENT_PRESET_PLAIN},
    {I3DL2_ENVIRONMENT_PRESET_PARKINGLOT},
    {I3DL2_ENVIRONMENT_PRESET_SEWERPIPE},
    {I3DL2_ENVIRONMENT_PRESET_UNDERWATER},
    {I3DL2_ENVIRONMENT_PRESET_SMALLROOM},
    {I3DL2_ENVIRONMENT_PRESET_MEDIUMROOM},
    {I3DL2_ENVIRONMENT_PRESET_LARGEROOM},
    {I3DL2_ENVIRONMENT_PRESET_MEDIUMHALL},
    {I3DL2_ENVIRONMENT_PRESET_LARGEHALL},
    {I3DL2_ENVIRONMENT_PRESET_PLATE},
};

static HRESULT WINAPI effect_fx_SetPreset(struct fx_iface *iface, DWORD preset)
{
    struct effect *effect = impl_from_fx_iface(iface);
    HRESULT hr;

    TRACE("effect %p, preset %lu.\n", effect, preset);

    if (preset >= ARRAY_SIZE(reverb_presets)) return E_INVALIDARG;
    if (SUCCEEDED(hr = effect_set_params(effect, (const union param_value *)&reverb_presets[preset])))
        effect->preset = preset;
    return hr;
}

/* The preset of the last SetPreset(); parameters set one by one since then make it the default one. */
static HRESULT WINAPI effect_fx_GetPreset(struct fx_iface *iface, DWORD *preset)
{
    struct effect *effect = impl_from_fx_iface(iface);

    TRACE("effect %p, preset %p.\n", effect, preset);

    if (!preset) return E_POINTER;
    *preset = effect->preset;
    return S_OK;
}

static HRESULT WINAPI effect_fx_SetQuality(struct fx_iface *iface, LONG quality)
{
    struct effect *effect = impl_from_fx_iface(iface);

    TRACE("effect %p, quality %ld.\n", effect, quality);

    if (quality < DSFX_I3DL2REVERB_QUALITY_MIN || quality > DSFX_I3DL2REVERB_QUALITY_MAX) return E_INVALIDARG;
    effect->quality = quality;
    return S_OK;
}

static HRESULT WINAPI effect_fx_GetQuality(struct fx_iface *iface, LONG *quality)
{
    struct effect *effect = impl_from_fx_iface(iface);

    TRACE("effect %p, quality %p.\n", effect, quality);

    if (!quality) return E_POINTER;
    *quality = effect->quality;
    return S_OK;
}

static const struct fx_vtbl effect_fx_vtbl =
{
    effect_fx_QueryInterface,
    effect_fx_AddRef,
    effect_fx_Release,
    effect_fx_SetAllParameters,
    effect_fx_GetAllParameters,
    effect_fx_SetPreset,
    effect_fx_GetPreset,
    effect_fx_SetQuality,
    effect_fx_GetQuality,
};

static HRESULT effect_create(const struct effect_class *class, IUnknown *outer, IUnknown **out)
{
    struct effect *effect;
    UINT i;

    if (!(effect = calloc(1, sizeof(*effect))))
        return E_OUTOFMEMORY;
    if (!(effect->state = calloc(1, class->state_size)))
    {
        free(effect);
        return E_OUTOFMEMORY;
    }

    effect->class = class;
    effect->outer_unk = outer ? outer : &effect->IUnknown_inner;
    effect->refcount = 1;
    effect->IUnknown_inner.lpVtbl = &effect_inner_vtbl;
    effect->IMediaObject_iface.lpVtbl = &effect_vtbl;
    effect->IMediaObjectInPlace_iface.lpVtbl = &effect_inplace_vtbl;
    effect->IMediaParams_iface.lpVtbl = &effect_media_params_vtbl;
    effect->IMediaParamInfo_iface.lpVtbl = &effect_media_param_info_vtbl;
    effect->IPersistStream_iface.lpVtbl = &effect_persist_vtbl;
    effect->fx_iface.lpVtbl = &effect_fx_vtbl;

    InitializeCriticalSectionEx(&effect->cs, 0, RTL_CRITICAL_SECTION_FLAG_FORCE_DEBUG_INFO);
    effect->cs.DebugInfo->Spare[0] = (DWORD_PTR)(__FILE__ ": effect.cs");

    for (i = 0; i < class->param_count; i++)
    {
        if (class->params[i].type == MPT_FLOAT) effect->params[i].f = class->params[i].def;
        else effect->params[i].l = (LONG)class->params[i].def;
    }
    effect->quality = DSFX_I3DL2REVERB_QUALITY_DEFAULT;
    effect->quiet = ~0u;

    TRACE("Created %s effect %p.\n", class->name, effect);
    *out = &effect->IUnknown_inner;
    return S_OK;
}

/* Gargle: the amplitude follows a wave of the set rate, a triangle from 0 up to 1 and down again or a square
 * of 1 and 0. */

struct gargle_state
{
    UINT period, half;
    BOOL square;
    UINT counter;
};

static const struct param_desc gargle_params[] =
{
    {L"Rate", L"Hz", MPT_INT, DSFXGARGLE_RATEHZ_MIN, DSFXGARGLE_RATEHZ_MAX, 20},
    {L"WaveShape", L"", MPT_ENUM, DSFXGARGLE_WAVE_TRIANGLE, DSFXGARGLE_WAVE_SQUARE, DSFXGARGLE_WAVE_TRIANGLE,
            L"Triangle\0Square\0"},
};

static void gargle_update(struct effect *effect)
{
    struct gargle_state *s = effect->state;

    s->period = max(effect->rate / effect->params[0].l, 2);
    s->half = s->period / 2;
    s->square = effect->params[1].l == DSFXGARGLE_WAVE_SQUARE;
    if (s->counter >= s->period) s->counter = 0;
}

static void gargle_process(struct effect *effect, float *frames, UINT count)
{
    struct gargle_state *s = effect->state;
    UINT channels = effect->channels, i, c;
    float gain;

    for (i = 0; i < count; i++, frames += channels)
    {
        if (s->square) gain = s->counter < s->half ? 1.0f : 0.0f;
        else if (s->counter < s->half) gain = (float)s->counter / s->half;
        else gain = (float)(s->period - s->counter) / (s->period - s->half);
        for (c = 0; c < channels; c++) frames[c] *= gain;
        if (++s->counter >= s->period) s->counter = 0;
    }
}

static const struct effect_class gargle_class =
{
    &GUID_DSFX_STANDARD_GARGLE, &IID_IDirectSoundFXGargle, "gargle",
    ARRAY_SIZE(gargle_params), gargle_params, sizeof(struct gargle_state),
    .update = gargle_update, .process = gargle_process,
};

/* Echo: a delay line for each channel, whose output is fed back into it and mixed with the input; with the pan
 * delay each echo comes from the other channel's line. The input goes in with the gain that keeps the power in
 * the line the same at every feedback. */

struct echo_state
{
    UINT delay[2];
    float feedback, input_gain, wet;
    BOOL swap;
};

static const struct param_desc echo_params[] =
{
    {L"WetDryMix", L"%", MPT_FLOAT, DSFXECHO_WETDRYMIX_MIN, DSFXECHO_WETDRYMIX_MAX, 50.0f},
    {L"Feedback", L"%", MPT_FLOAT, DSFXECHO_FEEDBACK_MIN, DSFXECHO_FEEDBACK_MAX, 50.0f},
    {L"LeftDelay", L"ms", MPT_FLOAT, DSFXECHO_LEFTDELAY_MIN, DSFXECHO_LEFTDELAY_MAX, 500.0f},
    {L"RightDelay", L"ms", MPT_FLOAT, DSFXECHO_RIGHTDELAY_MIN, DSFXECHO_RIGHTDELAY_MAX, 500.0f},
    {L"PanDelay", L"", MPT_BOOL, DSFXECHO_PANDELAY_MIN, DSFXECHO_PANDELAY_MAX, 0},
};

static BOOL echo_prepare(struct effect *effect)
{
    UINT c;

    for (c = 0; c < effect->channels; c++)
        if (!line_alloc(&effect->lines[c], effect->rate * 2 + 2)) return FALSE;
    return TRUE;
}

static void echo_update(struct effect *effect)
{
    struct echo_state *s = effect->state;
    UINT c;

    s->wet = effect->params[0].f / 100.0f;
    s->feedback = effect->params[1].f / 100.0f;
    s->input_gain = sqrtf(1.0f - s->feedback * s->feedback);
    for (c = 0; c < 2; c++)
        s->delay[c] = min(max((UINT)(effect->params[2 + c].f * effect->rate / 1000.0f), 1), effect->rate * 2);
    s->swap = effect->params[4].l && effect->channels == 2;
}

static void echo_process(struct effect *effect, float *frames, UINT count)
{
    struct echo_state *s = effect->state;
    UINT channels = effect->channels, i, c, from;
    float delayed[2];

    for (i = 0; i < count; i++, frames += channels)
    {
        for (c = 0; c < channels; c++)
        {
            from = s->swap ? 1 - c : c;
            delayed[c] = line_read(&effect->lines[from], s->delay[from]);
        }
        for (c = 0; c < channels; c++)
        {
            line_write(&effect->lines[c], snap(frames[c] * s->input_gain + delayed[c] * s->feedback));
            frames[c] = frames[c] * (1.0f - s->wet) + delayed[c] * s->wet;
        }
    }
}

static const struct effect_class echo_class =
{
    &GUID_DSFX_STANDARD_ECHO, &IID_IDirectSoundFXEcho, "echo",
    ARRAY_SIZE(echo_params), echo_params, sizeof(struct echo_state),
    .prepare = echo_prepare, .update = echo_update, .process = echo_process, .tail_lines = 2,
};

/* Chorus and flanger: the input is mixed with a copy whose delay a low-frequency oscillator moves around the
 * set delay, by the depth's share of half of it each way; the right channel's oscillator is ahead of the left
 * one's by the phase. The chorus delays the two channels' sum in one line, the flanger each channel in its
 * own. */

struct chorus_state
{
    float step, center, swing, feedback, wet, offset;
    BOOL sine;
    float phase;
};

/* the phase differences of the two channels' waves, in degrees */
#define PHASE_NAMES L"-180\0-90\0" L"0\0" L"90\0" L"180\0"

static const struct param_desc chorus_params[] =
{
    {L"WetDryMix", L"%", MPT_FLOAT, DSFXCHORUS_WETDRYMIX_MIN, DSFXCHORUS_WETDRYMIX_MAX, 50.0f},
    {L"Depth", L"%", MPT_FLOAT, DSFXCHORUS_DEPTH_MIN, DSFXCHORUS_DEPTH_MAX, 10.0f},
    {L"Feedback", L"%", MPT_FLOAT, DSFXCHORUS_FEEDBACK_MIN, DSFXCHORUS_FEEDBACK_MAX, 25.0f},
    {L"Frequency", L"Hz", MPT_FLOAT, DSFXCHORUS_FREQUENCY_MIN, DSFXCHORUS_FREQUENCY_MAX, 1.1f},
    {L"WaveShape", L"", MPT_ENUM, DSFXCHORUS_WAVE_TRIANGLE, DSFXCHORUS_WAVE_SIN, DSFXCHORUS_WAVE_SIN,
            L"Triangle\0Sine\0"},
    {L"Delay", L"ms", MPT_FLOAT, DSFXCHORUS_DELAY_MIN, DSFXCHORUS_DELAY_MAX, 16.0f},
    {L"Phase", L"", MPT_ENUM, DSFXCHORUS_PHASE_MIN, DSFXCHORUS_PHASE_MAX, DSFXCHORUS_PHASE_90, PHASE_NAMES},
};

static const struct param_desc flanger_params[] =
{
    {L"WetDryMix", L"%", MPT_FLOAT, DSFXFLANGER_WETDRYMIX_MIN, DSFXFLANGER_WETDRYMIX_MAX, 50.0f},
    {L"Depth", L"%", MPT_FLOAT, DSFXFLANGER_DEPTH_MIN, DSFXFLANGER_DEPTH_MAX, 100.0f},
    {L"Feedback", L"%", MPT_FLOAT, DSFXFLANGER_FEEDBACK_MIN, DSFXFLANGER_FEEDBACK_MAX, -50.0f},
    {L"Frequency", L"Hz", MPT_FLOAT, DSFXFLANGER_FREQUENCY_MIN, DSFXFLANGER_FREQUENCY_MAX, 0.25f},
    {L"WaveShape", L"", MPT_ENUM, DSFXFLANGER_WAVE_TRIANGLE, DSFXFLANGER_WAVE_SIN, DSFXFLANGER_WAVE_SIN,
            L"Triangle\0Sine\0"},
    {L"Delay", L"ms", MPT_FLOAT, DSFXFLANGER_DELAY_MIN, DSFXFLANGER_DELAY_MAX, 2.0f},
    {L"Phase", L"", MPT_ENUM, DSFXFLANGER_PHASE_MIN, DSFXFLANGER_PHASE_MAX, DSFXFLANGER_PHASE_ZERO, PHASE_NAMES},
};

static const struct effect_class chorus_class, flanger_class;

static BOOL chorus_prepare(struct effect *effect)
{
    BOOL flanger = effect->class == &flanger_class;
    /* the longest delay of the class and its whole swing */
    UINT size = (UINT)((flanger ? DSFXFLANGER_DELAY_MAX : DSFXCHORUS_DELAY_MAX) * 1.5f * effect->rate / 1000.0f) + 4;
    UINT c;

    for (c = 0; c < (flanger ? effect->channels : 1); c++)
        if (!line_alloc(&effect->lines[c], size)) return FALSE;
    return TRUE;
}

static void chorus_update(struct effect *effect)
{
    struct chorus_state *s = effect->state;

    s->wet = effect->params[0].f / 100.0f;
    s->feedback = effect->params[2].f / 100.0f;
    s->step = effect->params[3].f / effect->rate;
    s->sine = effect->params[4].l == DSFXCHORUS_WAVE_SIN;
    s->center = effect->params[5].f * effect->rate / 1000.0f;
    s->swing = s->center * effect->params[1].f / 100.0f / 2.0f;
    s->offset = (effect->params[6].l - DSFXCHORUS_PHASE_ZERO) * 0.25f;
}

static inline float chorus_wave(const struct chorus_state *s, float phase)
{
    phase -= floorf(phase);
    if (s->sine) return sinf(2.0f * (float)PI * phase);
    if (phase < 0.25f) return 4.0f * phase;
    if (phase < 0.75f) return 2.0f - 4.0f * phase;
    return 4.0f * phase - 4.0f;
}

static void chorus_process(struct effect *effect, float *frames, UINT count)
{
    BOOL flanger = effect->class == &flanger_class;
    struct chorus_state *s = effect->state;
    UINT channels = effect->channels, i, c;
    float delay, tap[2], sum;

    for (i = 0; i < count; i++, frames += channels)
    {
        for (c = 0; c < channels; c++)
        {
            delay = s->center + s->swing * chorus_wave(s, s->phase + (c ? s->offset : 0.0f));
            tap[c] = line_read_frac(&effect->lines[flanger ? c : 0], max(delay, 1.0f));
        }
        if (flanger)
        {
            for (c = 0; c < channels; c++)
                line_write(&effect->lines[c], snap(frames[c] + tap[c] * s->feedback));
        }
        else
        {
            sum = channels == 2 ? (frames[0] + frames[1]) * 0.5f : frames[0];
            line_write(&effect->lines[0], snap(sum + tap[0] * s->feedback));
        }
        for (c = 0; c < channels; c++)
            frames[c] = frames[c] * (1.0f - s->wet) + tap[c] * s->wet;

        s->phase += s->step;
        if (s->phase >= 1.0f) s->phase -= 1.0f;
    }
}

static const struct effect_class chorus_class =
{
    &GUID_DSFX_STANDARD_CHORUS, &IID_IDirectSoundFXChorus, "chorus",
    ARRAY_SIZE(chorus_params), chorus_params, sizeof(struct chorus_state),
    .prepare = chorus_prepare, .update = chorus_update, .process = chorus_process, .tail_lines = 1,
};

static const struct effect_class flanger_class =
{
    &GUID_DSFX_STANDARD_FLANGER, &IID_IDirectSoundFXFlanger, "flanger",
    ARRAY_SIZE(flanger_params), flanger_params, sizeof(struct chorus_state),
    .prepare = chorus_prepare, .update = chorus_update, .process = chorus_process, .tail_lines = 2,
};

/* Compressor: the level of the input (the louder channel) above the threshold, in decibels, is followed with
 * the attack and release times; the input, delayed by the predelay, is turned down by that level's share that
 * the ratio takes away, and up by the gain. */

struct compressor_state
{
    float attack, release, threshold, slope, gain;
    UINT delay;
    float over;
};

static const struct param_desc compressor_params[] =
{
    {L"Gain", L"dB", MPT_FLOAT, DSFXCOMPRESSOR_GAIN_MIN, DSFXCOMPRESSOR_GAIN_MAX, 0.0f},
    {L"Attack", L"ms", MPT_FLOAT, DSFXCOMPRESSOR_ATTACK_MIN, DSFXCOMPRESSOR_ATTACK_MAX, 10.0f},
    {L"Release", L"ms", MPT_FLOAT, DSFXCOMPRESSOR_RELEASE_MIN, DSFXCOMPRESSOR_RELEASE_MAX, 200.0f},
    {L"Threshold", L"dB", MPT_FLOAT, DSFXCOMPRESSOR_THRESHOLD_MIN, DSFXCOMPRESSOR_THRESHOLD_MAX, -20.0f},
    {L"Ratio", L":1", MPT_FLOAT, DSFXCOMPRESSOR_RATIO_MIN, DSFXCOMPRESSOR_RATIO_MAX, 3.0f},
    {L"Predelay", L"ms", MPT_FLOAT, DSFXCOMPRESSOR_PREDELAY_MIN, DSFXCOMPRESSOR_PREDELAY_MAX, 4.0f},
};

static BOOL compressor_prepare(struct effect *effect)
{
    UINT c;

    for (c = 0; c < effect->channels; c++)
        if (!line_alloc(&effect->lines[c], (UINT)(DSFXCOMPRESSOR_PREDELAY_MAX * effect->rate / 1000.0f) + 4))
            return FALSE;
    return TRUE;
}

static void compressor_update(struct effect *effect)
{
    struct compressor_state *s = effect->state;

    s->gain = effect->params[0].f;
    /* nine tenths of the way in the set time */
    s->attack = powf(10.0f, -1.0f / (effect->params[1].f * effect->rate / 1000.0f));
    s->release = powf(10.0f, -1.0f / (effect->params[2].f * effect->rate / 1000.0f));
    s->threshold = effect->params[3].f;
    s->slope = 1.0f - 1.0f / effect->params[4].f;
    s->delay = lrintf(effect->params[5].f * effect->rate / 1000.0f);
}

static void compressor_process(struct effect *effect, float *frames, UINT count)
{
    struct compressor_state *s = effect->state;
    UINT channels = effect->channels, i, c;
    float level, target, gain;

    for (i = 0; i < count; i++, frames += channels)
    {
        level = fabsf(frames[0]);
        if (channels == 2) level = max(level, fabsf(frames[1]));
        target = level > 1e-6f ? 20.0f * log10f(level) - s->threshold : 0.0f;
        if (target < 0.0f) target = 0.0f;
        s->over = target + (s->over - target) * (target > s->over ? s->attack : s->release);
        if (s->over < 1e-4f && !target) s->over = 0.0f;
        gain = db_to_gain(s->gain - s->over * s->slope);

        for (c = 0; c < channels; c++)
        {
            line_write(&effect->lines[c], frames[c]);
            frames[c] = line_read(&effect->lines[c], s->delay + 1) * gain;
        }
    }
}

static const struct effect_class compressor_class =
{
    &GUID_DSFX_STANDARD_COMPRESSOR, &IID_IDirectSoundFXCompressor, "compressor",
    ARRAY_SIZE(compressor_params), compressor_params, sizeof(struct compressor_state),
    .prepare = compressor_prepare, .update = compressor_update, .process = compressor_process, .tail_lines = 2,
};

/* Distortion: a lowpass at the set cutoff, a logarithmic curve that the edge makes steeper (odd, 0 to 0 and
 * full scale to pi / 4: the level at which a square wave's fundamental is at full scale), a bandpass of the set
 * centre and width around what the curve made, and the gain. */

struct distortion_state
{
    float lowpass, drive, norm, gain;
    struct biquad post;
    float lowpass_state[2];
    struct biquad_state post_state[2];
};

static const struct param_desc distortion_params[] =
{
    {L"Gain", L"dB", MPT_FLOAT, DSFXDISTORTION_GAIN_MIN, DSFXDISTORTION_GAIN_MAX, -18.0f},
    {L"Edge", L"%", MPT_FLOAT, DSFXDISTORTION_EDGE_MIN, DSFXDISTORTION_EDGE_MAX, 15.0f},
    {L"PostEQCenterFreq", L"Hz", MPT_FLOAT, DSFXDISTORTION_POSTEQCENTERFREQUENCY_MIN,
            DSFXDISTORTION_POSTEQCENTERFREQUENCY_MAX, 2400.0f},
    {L"PostEQBandwidth", L"Hz", MPT_FLOAT, DSFXDISTORTION_POSTEQBANDWIDTH_MIN,
            DSFXDISTORTION_POSTEQBANDWIDTH_MAX, 2400.0f},
    {L"PreLowpassCutoff", L"Hz", MPT_FLOAT, DSFXDISTORTION_PRELOWPASSCUTOFF_MIN,
            DSFXDISTORTION_PRELOWPASSCUTOFF_MAX, 8000.0f},
};

static void distortion_update(struct effect *effect)
{
    struct distortion_state *s = effect->state;
    float limit = effect->rate * 0.45f, center, w, alpha, a0;

    s->gain = db_to_gain(effect->params[0].f);
    s->drive = powf(2.0f, 1.0f + 14.0f * effect->params[1].f / 100.0f) - 1.0f;
    s->norm = (float)PI / 4.0f / log1pf(s->drive);
    s->lowpass = expf(-2.0f * (float)PI * min(effect->params[4].f, limit) / effect->rate);

    center = min(effect->params[2].f, limit);
    w = 2.0f * (float)PI * center / effect->rate;
    alpha = sinf(w) * effect->params[3].f / (2.0f * center);
    a0 = 1.0f + alpha;
    s->post.b0 = alpha / a0;
    s->post.b1 = 0.0f;
    s->post.b2 = -alpha / a0;
    s->post.a1 = -2.0f * cosf(w) / a0;
    s->post.a2 = (1.0f - alpha) / a0;
}

static void distortion_process(struct effect *effect, float *frames, UINT count)
{
    struct distortion_state *s = effect->state;
    UINT channels = effect->channels, i, c;
    float v, level;

    for (i = 0; i < count; i++, frames += channels)
    {
        for (c = 0; c < channels; c++)
        {
            v = s->lowpass_state[c] = snap(frames[c] + (s->lowpass_state[c] - frames[c]) * s->lowpass);
            level = min(fabsf(v), 1.0f);
            level = log1pf(s->drive * level) * s->norm;
            v = biquad_run(&s->post, &s->post_state[c], v < 0.0f ? -level : level);
            frames[c] = v * s->gain;
        }
    }
}

static const struct effect_class distortion_class =
{
    &GUID_DSFX_STANDARD_DISTORTION, &IID_IDirectSoundFXDistortion, "distortion",
    ARRAY_SIZE(distortion_params), distortion_params, sizeof(struct distortion_state),
    .update = distortion_update, .process = distortion_process, .tail_frames = 4,
};

/* Parametric equalizer: one peaking filter with the set gain at the centre and the bandwidth in semitones
 * between its half-gain points; the centre is at most a third of the sample rate. */

struct eq_state
{
    struct biquad filter;
    BOOL flat;
    struct biquad_state filter_state[2];
};

static const struct param_desc eq_params[] =
{
    {L"Center", L"Hz", MPT_FLOAT, DSFXPARAMEQ_CENTER_MIN, DSFXPARAMEQ_CENTER_MAX, 8000.0f},
    {L"Bandwidth", L"semitones", MPT_FLOAT, DSFXPARAMEQ_BANDWIDTH_MIN, DSFXPARAMEQ_BANDWIDTH_MAX, 12.0f},
    {L"Gain", L"dB", MPT_FLOAT, DSFXPARAMEQ_GAIN_MIN, DSFXPARAMEQ_GAIN_MAX, 0.0f},
};

static void eq_update(struct effect *effect)
{
    struct eq_state *s = effect->state;
    float w = 2.0f * (float)PI * min(effect->params[0].f, effect->rate / 3.0f) / effect->rate;
    float a = powf(10.0f, effect->params[2].f / 40.0f), sine = sinf(w);
    float alpha = sine * sinhf(effect->params[1].f * 0.69314718f / 24.0f * w / sine);
    float a0 = 1.0f + alpha / a;

    s->filter.b0 = (1.0f + alpha * a) / a0;
    s->filter.b1 = s->filter.a1 = -2.0f * cosf(w) / a0;
    s->filter.b2 = (1.0f - alpha * a) / a0;
    s->filter.a2 = (1.0f - alpha / a) / a0;
    s->flat = effect->params[2].f == 0.0f;
}

static void eq_process(struct effect *effect, float *frames, UINT count)
{
    struct eq_state *s = effect->state;
    UINT channels = effect->channels, i, c;

    for (i = 0; i < count; i++, frames += channels)
    {
        for (c = 0; c < channels; c++)
        {
            float v = biquad_run(&s->filter, &s->filter_state[c], frames[c]);

            /* no gain: the samples themselves, with the filter's memory kept for a gain set later */
            if (s->flat) s->filter_state[c].y1 = frames[c];
            else frames[c] = v;
        }
    }
}

static const struct effect_class eq_class =
{
    &GUID_DSFX_STANDARD_PARAMEQ, &IID_IDirectSoundFXParamEq, "equalizer",
    ARRAY_SIZE(eq_params), eq_params, sizeof(struct eq_state),
    .update = eq_update, .process = eq_process, .tail_frames = 4,
};

/* I3DL2 reverb. The output is the reverberation alone, as the room's share of a sound; the two channels' sum
 * goes in. A lowpass takes the room's high-frequency level off the input at the reference frequency. Early
 * reflections are taps of a delay line from the reflections delay on, other ones for each channel. The late
 * reverberation starts the reverb delay after them: two allpass filters, whose coefficient is the diffusion,
 * and four delay lines, whose lengths the density scales, fed back into each other through a Householder
 * matrix. Each line's gain is the decay of its length at the decay time, and its lowpass the further decay at
 * the reference frequency that the high-frequency ratio asks for (a ratio above 1 is taken as 1). The room
 * rolloff factor and the quality change nothing. */

#define REVERB_EARLY_TAPS 6
#define REVERB_LINES 4

static const float reverb_early_ms[2][REVERB_EARLY_TAPS] =
{
    {0.0f, 4.31f, 11.57f, 19.13f, 28.69f, 41.33f},
    {0.0f, 5.87f, 13.33f, 22.73f, 31.07f, 44.87f},
};
static const float reverb_early_gain[REVERB_EARLY_TAPS] = {0.70f, -0.52f, 0.45f, -0.38f, 0.32f, -0.26f};
static const float reverb_allpass_ms[2] = {4.71f, 7.33f};
static const float reverb_line_ms[REVERB_LINES] = {50.3f, 59.9f, 68.9f, 79.3f};

struct reverb_state
{
    float room_lowpass, early_level, late_level, diffusion;
    UINT early_delay[2][REVERB_EARLY_TAPS], late_delay, allpass_delay[2], line_delay[REVERB_LINES];
    float early_gain[REVERB_EARLY_TAPS], line_gain[REVERB_LINES], line_lowpass[REVERB_LINES];
    float room_state, line_state[REVERB_LINES];
};

static const struct param_desc reverb_params[] =
{
    {L"Room", L"mB", MPT_INT, DSFX_I3DL2REVERB_ROOM_MIN, DSFX_I3DL2REVERB_ROOM_MAX, DSFX_I3DL2REVERB_ROOM_DEFAULT},
    {L"RoomHF", L"mB", MPT_INT, DSFX_I3DL2REVERB_ROOMHF_MIN, DSFX_I3DL2REVERB_ROOMHF_MAX,
            DSFX_I3DL2REVERB_ROOMHF_DEFAULT},
    {L"RoomRolloffFactor", L"", MPT_FLOAT, DSFX_I3DL2REVERB_ROOMROLLOFFFACTOR_MIN,
            DSFX_I3DL2REVERB_ROOMROLLOFFFACTOR_MAX, DSFX_I3DL2REVERB_ROOMROLLOFFFACTOR_DEFAULT},
    {L"DecayTime", L"s", MPT_FLOAT, DSFX_I3DL2REVERB_DECAYTIME_MIN, DSFX_I3DL2REVERB_DECAYTIME_MAX,
            DSFX_I3DL2REVERB_DECAYTIME_DEFAULT},
    {L"DecayHFRatio", L"", MPT_FLOAT, DSFX_I3DL2REVERB_DECAYHFRATIO_MIN, DSFX_I3DL2REVERB_DECAYHFRATIO_MAX,
            DSFX_I3DL2REVERB_DECAYHFRATIO_DEFAULT},
    {L"Reflections", L"mB", MPT_INT, DSFX_I3DL2REVERB_REFLECTIONS_MIN, DSFX_I3DL2REVERB_REFLECTIONS_MAX,
            DSFX_I3DL2REVERB_REFLECTIONS_DEFAULT},
    {L"ReflectionsDelay", L"s", MPT_FLOAT, DSFX_I3DL2REVERB_REFLECTIONSDELAY_MIN,
            DSFX_I3DL2REVERB_REFLECTIONSDELAY_MAX, DSFX_I3DL2REVERB_REFLECTIONSDELAY_DEFAULT},
    {L"Reverb", L"mB", MPT_INT, DSFX_I3DL2REVERB_REVERB_MIN, DSFX_I3DL2REVERB_REVERB_MAX,
            DSFX_I3DL2REVERB_REVERB_DEFAULT},
    {L"ReverbDelay", L"s", MPT_FLOAT, DSFX_I3DL2REVERB_REVERBDELAY_MIN, DSFX_I3DL2REVERB_REVERBDELAY_MAX,
            DSFX_I3DL2REVERB_REVERBDELAY_DEFAULT},
    {L"Diffusion", L"%", MPT_FLOAT, DSFX_I3DL2REVERB_DIFFUSION_MIN, DSFX_I3DL2REVERB_DIFFUSION_MAX,
            DSFX_I3DL2REVERB_DIFFUSION_DEFAULT},
    {L"Density", L"%", MPT_FLOAT, DSFX_I3DL2REVERB_DENSITY_MIN, DSFX_I3DL2REVERB_DENSITY_MAX,
            DSFX_I3DL2REVERB_DENSITY_DEFAULT},
    {L"HFReference", L"Hz", MPT_FLOAT, DSFX_I3DL2REVERB_HFREFERENCE_MIN, DSFX_I3DL2REVERB_HFREFERENCE_MAX,
            DSFX_I3DL2REVERB_HFREFERENCE_DEFAULT},
};

/* lines: 0 the input's delay, 1 and 2 the allpass filters, 3 to 6 the late reverberation's */
static BOOL reverb_prepare(struct effect *effect)
{
    float rate = effect->rate;
    UINT i;

    if (!line_alloc(&effect->lines[0], (UINT)((DSFX_I3DL2REVERB_REFLECTIONSDELAY_MAX + DSFX_I3DL2REVERB_REVERBDELAY_MAX
            + 0.05f) * rate) + 4))
        return FALSE;
    for (i = 0; i < 2; i++)
        if (!line_alloc(&effect->lines[1 + i], (UINT)(reverb_allpass_ms[i] * rate / 1000.0f) + 2)) return FALSE;
    for (i = 0; i < REVERB_LINES; i++)
        if (!line_alloc(&effect->lines[3 + i], (UINT)(reverb_line_ms[i] * rate / 1000.0f) + 2)) return FALSE;
    return TRUE;
}

static void reverb_update(struct effect *effect)
{
    const DSFXI3DL2Reverb *p = (const DSFXI3DL2Reverb *)effect->params;
    struct reverb_state *s = effect->state;
    float rate = effect->rate, w, scale, energy = 0.0f, gain, gain_hf, mean = 0.0f;
    UINT i, c;

    w = 2.0f * (float)PI * min(p->flHFReference, rate * 0.45f) / rate;
    s->room_lowpass = lowpass_coef(powf(10.0f, p->lRoomHF / 1000.0f), w);
    s->early_level = min(powf(10.0f, (p->lRoom + p->lReflections) / 2000.0f), 1.0f);
    s->late_level = min(powf(10.0f, (p->lRoom + p->lReverb) / 2000.0f), 1.0f);
    s->diffusion = 0.618034f * p->flDiffusion / 100.0f;

    for (i = 0; i < REVERB_EARLY_TAPS; i++) energy += reverb_early_gain[i] * reverb_early_gain[i];
    for (i = 0; i < REVERB_EARLY_TAPS; i++)
    {
        s->early_gain[i] = reverb_early_gain[i] / sqrtf(energy);
        for (c = 0; c < 2; c++)
            s->early_delay[c][i] = (UINT)((p->flReflectionsDelay + reverb_early_ms[c][i] / 1000.0f) * rate);
    }
    s->late_delay = (UINT)((p->flReflectionsDelay + p->flReverbDelay) * rate);
    for (i = 0; i < 2; i++) s->allpass_delay[i] = max((UINT)(reverb_allpass_ms[i] * rate / 1000.0f), 1);

    scale = (p->flDensity / 100.0f + 0.1f) / 1.1f;
    for (i = 0; i < REVERB_LINES; i++)
    {
        s->line_delay[i] = max((UINT)(reverb_line_ms[i] * scale * rate / 1000.0f), 1);
        gain = powf(10.0f, -3.0f * s->line_delay[i] / (rate * p->flDecayTime));
        gain_hf = powf(10.0f, -3.0f * s->line_delay[i] / (rate * p->flDecayTime * min(p->flDecayHFRatio, 1.0f)));
        s->line_gain[i] = gain;
        s->line_lowpass[i] = lowpass_coef((gain_hf / gain) * (gain_hf / gain), w);
        mean += gain * gain / REVERB_LINES;
    }
    /* the late reverberation of an impulse has the energy of the impulse at every decay time */
    s->late_level *= sqrtf(1.0f - mean);
}

static void reverb_process(struct effect *effect, float *frames, UINT count)
{
    struct reverb_state *s = effect->state;
    struct delay_line *lines = effect->lines;
    UINT channels = effect->channels, i, j, c;
    float in, late, early[2], out[REVERB_LINES], back[REVERB_LINES], sum, delayed;

    for (i = 0; i < count; i++, frames += channels)
    {
        in = channels == 2 ? (frames[0] + frames[1]) * 0.5f : frames[0];
        s->room_state = snap(in + (s->room_state - in) * s->room_lowpass);
        line_write(&lines[0], s->room_state);

        for (c = 0; c < channels; c++)
            for (j = 0, early[c] = 0.0f; j < REVERB_EARLY_TAPS; j++)
                early[c] += line_read(&lines[0], s->early_delay[c][j] + 1) * s->early_gain[j];

        late = line_read(&lines[0], s->late_delay + 1);
        for (j = 0; j < 2; j++)
        {
            delayed = line_read(&lines[1 + j], s->allpass_delay[j]);
            in = snap(late + delayed * s->diffusion);
            line_write(&lines[1 + j], in);
            late = delayed - in * s->diffusion;
        }

        for (j = 0, sum = 0.0f; j < REVERB_LINES; j++)
        {
            out[j] = line_read(&lines[3 + j], s->line_delay[j]);
            s->line_state[j] = snap(out[j] + (s->line_state[j] - out[j]) * s->line_lowpass[j]);
            back[j] = s->line_state[j] * s->line_gain[j];
            sum += back[j];
        }
        for (j = 0; j < REVERB_LINES; j++)
            line_write(&lines[3 + j], snap(late * 0.5f + back[j] - sum * 0.5f));

        frames[0] = early[0] * s->early_level + (out[0] - out[1] + out[2] - out[3]) * s->late_level;
        if (channels == 2)
            frames[1] = early[1] * s->early_level + (out[0] + out[1] - out[2] - out[3]) * s->late_level;
    }
}

static const struct effect_class reverb_class =
{
    &GUID_DSFX_STANDARD_I3DL2REVERB, &IID_IDirectSoundFXI3DL2Reverb, "I3DL2 reverb",
    ARRAY_SIZE(reverb_params), reverb_params, sizeof(struct reverb_state),
    .prepare = reverb_prepare, .update = reverb_update, .process = reverb_process,
    .tail_lines = 7, .tail_frames = 4,
};

/* Waves reverb: four comb filters, two for each channel, whose feedback is the decay of their length at the
 * reverb time and, at the highest frequency, at the reverb time times the high-frequency ratio; each channel's
 * pair goes through an allpass filter; one channel goes into all four and gets the mean of the two pairs. The
 * reverb mix is the reverberation's share of the output's power, the input has the rest. */

#define WAVES_COMBS 4

struct waves_state
{
    UINT comb_delay[WAVES_COMBS], allpass_delay[2];
    float comb_gain[WAVES_COMBS], comb_damp[WAVES_COMBS], dry, wet[2];
    float comb_state[WAVES_COMBS];
};

static const struct param_desc waves_params[] =
{
    {L"InGain", L"dB", MPT_FLOAT, DSFX_WAVESREVERB_INGAIN_MIN, DSFX_WAVESREVERB_INGAIN_MAX,
            DSFX_WAVESREVERB_INGAIN_DEFAULT},
    {L"ReverbMix", L"dB", MPT_FLOAT, DSFX_WAVESREVERB_REVERBMIX_MIN, DSFX_WAVESREVERB_REVERBMIX_MAX,
            DSFX_WAVESREVERB_REVERBMIX_DEFAULT},
    {L"ReverbTime", L"ms", MPT_FLOAT, DSFX_WAVESREVERB_REVERBTIME_MIN, DSFX_WAVESREVERB_REVERBTIME_MAX,
            DSFX_WAVESREVERB_REVERBTIME_DEFAULT},
    {L"HighFreqRTRatio", L"", MPT_FLOAT, DSFX_WAVESREVERB_HIGHFREQRTRATIO_MIN,
            DSFX_WAVESREVERB_HIGHFREQRTRATIO_MAX, DSFX_WAVESREVERB_HIGHFREQRTRATIO_DEFAULT},
};

static void waves_delays(const struct effect *effect, UINT *comb, UINT *allpass)
{
    UINT i;

    for (i = 0; i < WAVES_COMBS; i++) comb[i] = max(lrintf(effect->rate * 0.045f * powf(2.0f, i / 4.0f)), 1);
    allpass[0] = max(lrintf(effect->rate * 0.0125f), 1);
    allpass[1] = max(lrintf(effect->rate * 0.0149f), 1);
}

/* lines: 0 to 3 the comb filters (0 and 2 the left channel's), 4 and 5 the allpass filters */
static BOOL waves_prepare(struct effect *effect)
{
    UINT comb[WAVES_COMBS], allpass[2], i;

    waves_delays(effect, comb, allpass);
    for (i = 0; i < WAVES_COMBS; i++) if (!line_alloc(&effect->lines[i], comb[i] + 1)) return FALSE;
    for (i = 0; i < 2; i++) if (!line_alloc(&effect->lines[WAVES_COMBS + i], allpass[i] + 1)) return FALSE;
    return TRUE;
}

static void waves_update(struct effect *effect)
{
    struct waves_state *s = effect->state;
    float gain = db_to_gain(effect->params[0].f), mix = powf(10.0f, effect->params[1].f / 10.0f);
    float decay = -3.0f / (effect->rate * effect->params[2].f / 1000.0f), ratio = effect->params[3].f;
    float energy[2] = {0.0f, 0.0f};
    UINT i;

    waves_delays(effect, s->comb_delay, s->allpass_delay);
    for (i = 0; i < WAVES_COMBS; i++)
    {
        s->comb_gain[i] = powf(10.0f, s->comb_delay[i] * decay);
        /* the mean of two values, weighted, has the gain 1 - 2 * damp at half the sample rate */
        s->comb_damp[i] = (1.0f - powf(10.0f, s->comb_delay[i] * decay * (1.0f / ratio - 1.0f))) * 0.5f;
        energy[i & 1] += 1.0f / (1.0f - s->comb_gain[i] * s->comb_gain[i]);
    }
    s->dry = sqrtf(1.0f - mix) * gain;
    s->wet[0] = sqrtf(mix / energy[0]) * gain;
    s->wet[1] = sqrtf(mix / energy[1]) * gain;
}

static void waves_process(struct effect *effect, float *frames, UINT count)
{
    struct waves_state *s = effect->state;
    struct delay_line *lines = effect->lines;
    UINT channels = effect->channels, i, j;
    float out, sum[2], delayed, in;

    for (i = 0; i < count; i++, frames += channels)
    {
        sum[0] = sum[1] = 0.0f;
        for (j = 0; j < WAVES_COMBS; j++)
        {
            out = line_read(&lines[j], s->comb_delay[j]);
            sum[j & 1] += out;
            in = out + (s->comb_state[j] - out) * s->comb_damp[j];
            s->comb_state[j] = out;
            line_write(&lines[j], snap(frames[channels == 2 ? j & 1 : 0] + in * s->comb_gain[j]));
        }
        for (j = 0; j < 2; j++)
        {
            delayed = line_read(&lines[WAVES_COMBS + j], s->allpass_delay[j]);
            in = snap(sum[j] + delayed * 0.618034f);
            line_write(&lines[WAVES_COMBS + j], in);
            sum[j] = delayed - in * 0.618034f;
        }
        if (channels == 2)
        {
            frames[0] = frames[0] * s->dry + sum[0] * s->wet[0];
            frames[1] = frames[1] * s->dry + sum[1] * s->wet[1];
        }
        else frames[0] = frames[0] * s->dry + (sum[0] * s->wet[0] + sum[1] * s->wet[1]) * 0.5f;
    }
}

static const struct effect_class waves_class =
{
    &GUID_DSFX_WAVES_REVERB, &IID_IDirectSoundFXWavesReverb, "Waves reverb",
    ARRAY_SIZE(waves_params), waves_params, sizeof(struct waves_state), .no_8bit = TRUE,
    .prepare = waves_prepare, .update = waves_update, .process = waves_process, .tail_lines = 6, .tail_frames = 4,
};

struct class_factory
{
    IClassFactory IClassFactory_iface;
    const struct effect_class *class;
};

static struct class_factory *impl_from_IClassFactory(IClassFactory *iface)
{
    return CONTAINING_RECORD(iface, struct class_factory, IClassFactory_iface);
}

static HRESULT WINAPI class_factory_QueryInterface(IClassFactory *iface, REFIID iid, void **out)
{
    TRACE("iface %p, iid %s, out %p.\n", iface, debugstr_guid(iid), out);

    if (IsEqualGUID(iid, &IID_IUnknown) || IsEqualGUID(iid, &IID_IClassFactory))
    {
        IClassFactory_AddRef(iface);
        *out = iface;
        return S_OK;
    }

    *out = NULL;
    WARN("%s not implemented, returning E_NOINTERFACE\n", debugstr_guid(iid));
    return E_NOINTERFACE;
}

static ULONG WINAPI class_factory_AddRef(IClassFactory *iface)
{
    return 2;
}

static ULONG WINAPI class_factory_Release(IClassFactory *iface)
{
    return 1;
}

static HRESULT WINAPI class_factory_CreateInstance(IClassFactory *iface,
        IUnknown *outer, REFIID iid, void **out)
{
    struct class_factory *factory = impl_from_IClassFactory(iface);
    IUnknown *unk;
    HRESULT hr;

    TRACE("iface %p, outer %p, iid %s, out %p.\n", iface, outer, debugstr_guid(iid), out);

    *out = NULL;

    if (outer && !IsEqualGUID(iid, &IID_IUnknown))
        return E_NOINTERFACE;

    if (SUCCEEDED(hr = effect_create(factory->class, outer, &unk)))
    {
        hr = IUnknown_QueryInterface(unk, iid, out);
        IUnknown_Release(unk);
    }
    return hr;
}

static HRESULT WINAPI class_factory_LockServer(IClassFactory *iface, BOOL lock)
{
    FIXME("lock %d, stub!\n", lock);
    return S_OK;
}

static const IClassFactoryVtbl class_factory_vtbl =
{
    class_factory_QueryInterface,
    class_factory_AddRef,
    class_factory_Release,
    class_factory_CreateInstance,
    class_factory_LockServer,
};

static struct
{
    const GUID *clsid;
    struct class_factory factory;
}
class_factories[] =
{
    {&GUID_DSFX_STANDARD_I3DL2REVERB,   {{&class_factory_vtbl}, &reverb_class}},
    {&GUID_DSFX_STANDARD_PARAMEQ,       {{&class_factory_vtbl}, &eq_class}},
    {&GUID_DSFX_WAVES_REVERB,           {{&class_factory_vtbl}, &waves_class}},
    {&GUID_DSFX_STANDARD_ECHO,          {{&class_factory_vtbl}, &echo_class}},
    {&GUID_DSFX_STANDARD_COMPRESSOR,    {{&class_factory_vtbl}, &compressor_class}},
    {&GUID_DSFX_STANDARD_CHORUS,        {{&class_factory_vtbl}, &chorus_class}},
    {&GUID_DSFX_STANDARD_FLANGER,       {{&class_factory_vtbl}, &flanger_class}},
    {&GUID_DSFX_STANDARD_DISTORTION,    {{&class_factory_vtbl}, &distortion_class}},
    {&GUID_DSFX_STANDARD_GARGLE,        {{&class_factory_vtbl}, &gargle_class}},
};

HRESULT WINAPI DllGetClassObject(REFCLSID clsid, REFIID iid, void **out)
{
    unsigned int i;

    TRACE("clsid %s, iid %s, out %p.\n", debugstr_guid(clsid), debugstr_guid(iid), out);

    for (i = 0; i < ARRAY_SIZE(class_factories); ++i)
    {
        if (IsEqualGUID(clsid, class_factories[i].clsid))
            return IClassFactory_QueryInterface(&class_factories[i].factory.IClassFactory_iface, iid, out);
    }

    FIXME("%s not available, returning CLASS_E_CLASSNOTAVAILABLE.\n", debugstr_guid(clsid));
    return CLASS_E_CLASSNOTAVAILABLE;
}
