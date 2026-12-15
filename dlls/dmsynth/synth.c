/*
 * IDirectMusicSynth8 Implementation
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

#define COBJMACROS
#include "objbase.h"
#include "initguid.h"
#include "dmksctrl.h"

#include "dmsynth_private.h"
#include "dmusic_midi.h"
#include "dls2.h"

#include <fluidsynth.h>
#include <math.h>

WINE_DEFAULT_DEBUG_CHANNEL(dmsynth);

#define ROUND_ADDR(addr, mask) ((void *)((UINT_PTR)(addr) & ~(UINT_PTR)(mask)))

#define CONN_SRC_CC   0x0080
#define CONN_SRC_CC2  0x0082
#define CONN_SRC_RPN0 0x0100
#define CONN_SRC_RPN1 0x0101
#define CONN_SRC_RPN2 0x0102

#define CONN_TRN_BIPOLAR (1<<4)
#define CONN_TRN_INVERT  (1<<5)

#define CONN_TRANSFORM(src, ctrl, dst) ((((src) & 0x3f) << 10) | (((ctrl) & 0x3f) << 4) | ((dst) & 0xf))

#define BASE_GAIN 60.
#define CENTER_PAN_GAIN -30.10

/* from src/rvoice/fluid_rvoice.h */
#define FLUID_LOOP_DURING_RELEASE 1
#define FLUID_LOOP_UNTIL_RELEASE  3

static const char *debugstr_conn_src(UINT src)
{
    switch (src)
    {
    case CONN_SRC_NONE: return "SRC_NONE";
    case CONN_SRC_LFO: return "SRC_LFO";
    case CONN_SRC_KEYONVELOCITY: return "SRC_KEYONVELOCITY";
    case CONN_SRC_KEYNUMBER: return "SRC_KEYNUMBER";
    case CONN_SRC_EG1: return "SRC_EG1";
    case CONN_SRC_EG2: return "SRC_EG2";
    case CONN_SRC_PITCHWHEEL: return "SRC_PITCHWHEEL";
    case CONN_SRC_CC1: return "SRC_CC1";
    case CONN_SRC_CC7: return "SRC_CC7";
    case CONN_SRC_CC10: return "SRC_CC10";
    case CONN_SRC_CC11: return "SRC_CC11";
    case CONN_SRC_POLYPRESSURE: return "SRC_POLYPRESSURE";
    case CONN_SRC_CHANNELPRESSURE: return "SRC_CHANNELPRESSURE";
    case CONN_SRC_VIBRATO: return "SRC_VIBRATO";
    case CONN_SRC_MONOPRESSURE: return "SRC_MONOPRESSURE";
    case CONN_SRC_CC91: return "SRC_CC91";
    case CONN_SRC_CC93: return "SRC_CC93";

    case CONN_SRC_CC2: return "SRC_CC2";
    case CONN_SRC_RPN0: return "SRC_RPN0";
    case CONN_SRC_RPN2: return "SRC_RPN2";
    }

    return wine_dbg_sprintf("%#x", src);
}

static const char *debugstr_conn_dst(UINT dst)
{
    switch (dst)
    {
    case CONN_DST_NONE: return "DST_NONE";
    /* case CONN_DST_ATTENUATION: return "DST_ATTENUATION"; Same as CONN_DST_GAIN */
    case CONN_DST_PITCH: return "DST_PITCH";
    case CONN_DST_PAN: return "DST_PAN";
    case CONN_DST_LFO_FREQUENCY: return "DST_LFO_FREQUENCY";
    case CONN_DST_LFO_STARTDELAY: return "DST_LFO_STARTDELAY";
    case CONN_DST_EG1_ATTACKTIME: return "DST_EG1_ATTACKTIME";
    case CONN_DST_EG1_DECAYTIME: return "DST_EG1_DECAYTIME";
    case CONN_DST_EG1_RELEASETIME: return "DST_EG1_RELEASETIME";
    case CONN_DST_EG1_SUSTAINLEVEL: return "DST_EG1_SUSTAINLEVEL";
    case CONN_DST_EG2_ATTACKTIME: return "DST_EG2_ATTACKTIME";
    case CONN_DST_EG2_DECAYTIME: return "DST_EG2_DECAYTIME";
    case CONN_DST_EG2_RELEASETIME: return "DST_EG2_RELEASETIME";
    case CONN_DST_EG2_SUSTAINLEVEL: return "DST_EG2_SUSTAINLEVEL";
    case CONN_DST_GAIN: return "DST_GAIN";
    case CONN_DST_KEYNUMBER: return "DST_KEYNUMBER";
    case CONN_DST_LEFT: return "DST_LEFT";
    case CONN_DST_RIGHT: return "DST_RIGHT";
    case CONN_DST_CENTER: return "DST_CENTER";
    case CONN_DST_LEFTREAR: return "DST_LEFTREAR";
    case CONN_DST_RIGHTREAR: return "DST_RIGHTREAR";
    case CONN_DST_LFE_CHANNEL: return "DST_LFE_CHANNEL";
    case CONN_DST_CHORUS: return "DST_CHORUS";
    case CONN_DST_REVERB: return "DST_REVERB";
    case CONN_DST_VIB_FREQUENCY: return "DST_VIB_FREQUENCY";
    case CONN_DST_VIB_STARTDELAY: return "DST_VIB_STARTDELAY";
    case CONN_DST_EG1_DELAYTIME: return "DST_EG1_DELAYTIME";
    case CONN_DST_EG1_HOLDTIME: return "DST_EG1_HOLDTIME";
    case CONN_DST_EG1_SHUTDOWNTIME: return "DST_EG1_SHUTDOWNTIME";
    case CONN_DST_EG2_DELAYTIME: return "DST_EG2_DELAYTIME";
    case CONN_DST_EG2_HOLDTIME: return "DST_EG2_HOLDTIME";
    case CONN_DST_FILTER_CUTOFF: return "DST_FILTER_CUTOFF";
    case CONN_DST_FILTER_Q: return "DST_FILTER_Q";
    }

    return wine_dbg_sprintf("%#x", dst);
}

static const char *debugstr_connection(const CONNECTION *conn)
{
    return wine_dbg_sprintf("%s (%#x) x %s (%#x) -> %s (%#x): %ld", debugstr_conn_src(conn->usSource),
            (conn->usTransform >> 10) & 0x3f, debugstr_conn_src(conn->usControl), (conn->usTransform >> 4) & 0x3f,
            debugstr_conn_dst(conn->usDestination), (conn->usTransform & 0xf), conn->lScale);
}

static void dump_dmus_instrument(DMUS_INSTRUMENT *instrument)
{
    TRACE("DMUS_INSTRUMENT:\n");
    TRACE(" - ulPatch          = %lu\n", instrument->ulPatch);
    TRACE(" - ulFirstRegionIdx = %lu\n", instrument->ulFirstRegionIdx);
    TRACE(" - ulGlobalArtIdx   = %lu\n", instrument->ulGlobalArtIdx);
    TRACE(" - ulFirstExtCkIdx  = %lu\n", instrument->ulFirstExtCkIdx);
    TRACE(" - ulCopyrightIdx   = %lu\n", instrument->ulCopyrightIdx);
    TRACE(" - ulFlags          = %lu\n", instrument->ulFlags);
}

static void dump_dmus_region(DMUS_REGION *region)
{
    UINT i;

    TRACE("DMUS_REGION:\n");
    TRACE(" - RangeKey        = %u - %u\n", region->RangeKey.usLow, region->RangeKey.usHigh);
    TRACE(" - RangeVelocity   = %u - %u\n", region->RangeVelocity.usLow, region->RangeVelocity.usHigh);
    TRACE(" - fusOptions      = %#x\n", region->fusOptions);
    TRACE(" - usKeyGroup      = %u\n", region->usKeyGroup);
    TRACE(" - ulRegionArtIdx  = %lu\n", region->ulRegionArtIdx);
    TRACE(" - ulNextRegionIdx = %lu\n", region->ulNextRegionIdx);
    TRACE(" - ulFirstExtCkIdx = %lu\n", region->ulFirstExtCkIdx);
    TRACE(" - WaveLink:\n");
    TRACE("   - fusOptions    = %#x\n", region->WaveLink.fusOptions);
    TRACE("   - usPhaseGroup  = %u\n", region->WaveLink.usPhaseGroup);
    TRACE("   - ulChannel     = %lu\n", region->WaveLink.ulChannel);
    TRACE("   - ulTableIndex  = %lu\n", region->WaveLink.ulTableIndex);
    TRACE(" - WSMP:\n");
    TRACE("   - cbSize        = %lu\n", region->WSMP.cbSize);
    TRACE("   - usUnityNote   = %u\n", region->WSMP.usUnityNote);
    TRACE("   - sFineTune     = %u\n", region->WSMP.sFineTune);
    TRACE("   - lAttenuation  = %ld\n", region->WSMP.lAttenuation);
    TRACE("   - fulOptions    = %#lx\n", region->WSMP.fulOptions);
    TRACE("   - cSampleLoops  = %lu\n", region->WSMP.cSampleLoops);
    for (i = 0; i < region->WSMP.cSampleLoops; i++)
    {
        TRACE(" - WLOOP[%u]:\n", i);
        TRACE("   - cbSize        = %lu\n", region->WLOOP[i].cbSize);
        TRACE("   - ulType        = %#lx\n", region->WLOOP[i].ulType);
        TRACE("   - ulStart       = %lu\n", region->WLOOP[i].ulStart);
        TRACE("   - ulLength      = %lu\n", region->WLOOP[i].ulLength);
    }
}

static void dump_connectionlist(CONNECTIONLIST *list)
{
    CONNECTION *connections = (CONNECTION *)(list + 1);
    UINT i;

    TRACE("CONNECTIONLIST:\n");
    TRACE(" - cbSize        = %lu\n", list->cbSize);
    TRACE(" - cConnections  = %lu\n", list->cConnections);

    for (i = 0; i < list->cConnections; i++)
        TRACE("- CONNECTION[%u]: %s\n", i, debugstr_connection(connections + i));
}

static void dump_dmus_wave(DMUS_WAVE *wave)
{
    TRACE("DMUS_WAVE:\n");
    TRACE(" - ulFirstExtCkIdx   = %lu\n", wave->ulFirstExtCkIdx);
    TRACE(" - ulCopyrightIdx    = %lu\n", wave->ulCopyrightIdx);
    TRACE(" - ulWaveDataIdx     = %lu\n", wave->ulWaveDataIdx);
    TRACE(" - WaveformatEx:\n");
    TRACE("   - wFormatTag      = %u\n", wave->WaveformatEx.wFormatTag);
    TRACE("   - nChannels       = %u\n", wave->WaveformatEx.nChannels);
    TRACE("   - nSamplesPerSec  = %lu\n", wave->WaveformatEx.nSamplesPerSec);
    TRACE("   - nAvgBytesPerSec = %lu\n", wave->WaveformatEx.nAvgBytesPerSec);
    TRACE("   - nBlockAlign     = %u\n", wave->WaveformatEx.nBlockAlign);
    TRACE("   - wBitsPerSample  = %u\n", wave->WaveformatEx.wBitsPerSample);
    TRACE("   - cbSize          = %u\n", wave->WaveformatEx.cbSize);
}

struct wave
{
    struct list entry;
    LONG ref;
    UINT id;
    UINT sample_count; /* WINESKIN: of each channel */

    HRESULT (CALLBACK *callback)(HANDLE handle, HANDLE user_data);
    HANDLE user_data;

    fluid_sample_t *fluid_sample;
    fluid_sample_t *fluid_sample_right; /* WINESKIN: of a wave of two channels or more, fluid_sample has the left */
    short samples[];
};

C_ASSERT(sizeof(struct wave) == offsetof(struct wave, samples[0]));

static void wave_addref(struct wave *wave)
{
    InterlockedIncrement(&wave->ref);
}

static void wave_release(struct wave *wave)
{
    ULONG ref = InterlockedDecrement(&wave->ref);
    if (!ref)
    {
        if (wave->callback)
            wave->callback(wave, wave->user_data);
        delete_fluid_sample(wave->fluid_sample);
        if (wave->fluid_sample_right) delete_fluid_sample(wave->fluid_sample_right); /* WINESKIN */
        free(wave);
    }
}

struct articulation
{
    struct list entry;
    CONNECTIONLIST list;
    CONNECTION connections[];
};

C_ASSERT(sizeof(struct articulation) == offsetof(struct articulation, connections[0]));

struct region
{
    struct list entry;

    RGNRANGE key_range;
    RGNRANGE vel_range;
    UINT flags;
    UINT group;

    struct list articulations;

    struct wave *wave;
    WAVELINK wave_link;
    WSMPL    wave_sample;
    WLOOP    wave_loops[];
};

static void region_destroy(struct region *region)
{
    struct articulation *articulation;
    void *next;

    LIST_FOR_EACH_ENTRY_SAFE(articulation, next, &region->articulations, struct articulation, entry)
    {
        list_remove(&articulation->entry);
        free(articulation);
    }

    wave_release(region->wave);
    free(region);
}

struct instrument
{
    struct list entry;
    UINT id;

    UINT patch;
    UINT flags;
    struct list regions;
    struct list articulations;

    struct synth *synth;
};

static void instrument_destroy(struct instrument *instrument)
{
    struct articulation *articulation;
    struct region *region;
    void *next;

    LIST_FOR_EACH_ENTRY_SAFE(region, next, &instrument->regions, struct region, entry)
    {
        list_remove(&region->entry);
        region_destroy(region);
    }

    LIST_FOR_EACH_ENTRY_SAFE(articulation, next, &instrument->articulations, struct articulation, entry)
    {
        list_remove(&articulation->entry);
        free(articulation);
    }

    free(instrument);
}

struct preset
{
    struct list entry;
    int bank;
    int patch;

    fluid_preset_t *fluid_preset;

    struct synth *synth;
};

/* WINESKIN: a wave voice (PlayVoice()) is a FluidSynth voice of a mono wave, or two of a stereo one panned left and
 * right, that fluid_synth_start() starts under the voice's id (WAVE_VOICE_ID(), which no note's id reaches) and
 * fluid_synth_stop() stops. The voices are of the voice's channel, as a note's: the channel's volume, expression, pan,
 * pitch bend, effects sends and buses apply, and the synthesizer's gain as for a note at full velocity. Their key is
 * one no MIDI note has (WAVE_VOICE_KEY), so that the channel's notes leave them alone; generators give them the key of
 * their root (WAVE_VOICE_ROOT_KEY), and they sound at the pitch of the wave with the voice's own. */
#define WAVE_VOICE_ID(id) (0x80000000u | (id))
#define WAVE_VOICE_KEY 128
#define WAVE_VOICE_ROOT_KEY 60

/* WINESKIN: a wave voice that PlayVoice() starts, or that StopVoice() stops (wave NULL) */
struct wave_voice
{
    DWORD id;
    DWORD channel;
    struct wave *wave;
    LONG pitch, volume;
    SAMPLE_TIME start, loop_start, loop_end;
};

/* WINESKIN: a structured event (a MIDI message of up to 3 bytes), an unstructured one (a system exclusive
 * message), or the start or stop of a wave voice */
enum event_type
{
    EVENT_MIDI,
    EVENT_SYSEX,
    EVENT_VOICE_PLAY,
    EVENT_VOICE_STOP,
};

struct event
{
    struct list entry;
    REFERENCE_TIME time;
    LONGLONG position;
    DWORD group;
    enum event_type type;
    struct wave_voice voice;
    UINT size;
    BYTE midi[]; /* at least 3 bytes */
};

static void event_destroy(struct event *event)
{
    if (event->voice.wave) wave_release(event->voice.wave);
    free(event);
}

/* WINESKIN: the synthesizer's channels: a channel group is 16 MIDI channels of its own, and a FluidSynth
 * synthesizer has at most 256 channels, so each unit plays 16 channel groups. Unit 0 exists while the synthesizer is
 * open, a later one from the first event to one of its groups. */
#define GROUP_CHANNELS 16
#define UNIT_GROUPS    16
#define UNIT_CHANNELS  (GROUP_CHANNELS * UNIT_GROUPS)
#define MAX_GROUPS     1000
#define MAX_UNITS      ((MAX_GROUPS + UNIT_GROUPS - 1) / UNIT_GROUPS)

/* WINESKIN: FluidSynth renders its voices in blocks of this many samples, and an event acts from the next block on.
 * Events are given to it a block ahead, and a note's voices get the delay that has them sound at the note's sample
 * (fluid_voice_set_start_delay()), as native's do. */
#define BLOCK_SIZE 64

/* WINESKIN: the synthesizer's outputs. A channel renders to the output of the buses it is assigned to
 * (AssignChannelToBuses()), which is an audio channel of each unit's FluidSynth of its own; output 0 is the channels
 * that have no buses, the samples Render() gives. The sound of a bus is that of the outputs that have it, or for a
 * send bus the reverb or chorus of the effects unit of the bus: an output's reverb and chorus sends go to the effects
 * units of the send buses it has, and output 0's to effects unit 0. */
#define MAX_OUTPUTS 64
#define MAX_EFFECTS 4
#define MAX_BUS_FUNCTIONS 64
#define RENDER_CHUNK 256

struct output
{
    UINT channels; /* that are assigned to it */
    UINT bus_count;
    DWORD buses[WINE_DMUS_MAX_CHANNEL_BUSES];
};

/* WINESKIN: the sound of a bus: the outputs (a mask) and effects units it comes from */
struct bus_source
{
    UINT64 outputs;
    int reverb, chorus;
};

struct render_buses
{
    UINT count;
    const DWORD *buses;
    float *data[2 * WINE_DMUS_MAX_SINK_BUSES]; /* where the next samples of each bus go, left and right */
    struct bus_source sources[WINE_DMUS_MAX_SINK_BUSES];
};

/* WINESKIN: the standard of the last reset message to a channel group */
enum midi_mode
{
    MIDI_MODE_NONE,
    MIDI_MODE_GM,
    MIDI_MODE_GS,
    MIDI_MODE_XG,
};

struct synth_unit
{
    fluid_synth_t *fluid_synth;
    double group_attenuation[UNIT_GROUPS]; /* of the MIDI master volume, in centibels */
    UINT idle; /* samples rendered since the last voice ended */
    UINT block_pos; /* samples given out of FluidSynth's current block */
    BYTE group_mode[UNIT_GROUPS]; /* WINESKIN: enum midi_mode */
    BOOL drums[UNIT_CHANNELS]; /* WINESKIN: the channels that play drum instruments */
};

struct voice
{
    struct list entry;
    fluid_voice_t *fluid_voice;
    struct wave *wave;
};

struct synth
{
    IDirectMusicSynth8 IDirectMusicSynth8_iface;
    IKsControl IKsControl_iface;
    LONG ref;

    LONG volume0;
    LONG volume1;
    BOOL volume_changed; /* WINESKIN: the units' channels don't have the volumes yet */
    DMUS_PORTCAPS caps;
    DMUS_PORTPARAMS params;
    BOOL active;
    BOOL open;
    IDirectMusicSynthSink *sink;

    CRITICAL_SECTION cs;
    struct list instruments;
    struct list waves;
    struct list events;
    struct list voices;
    struct list presets;

    fluid_settings_t *fluid_settings;
    fluid_sfont_t *fluid_sfont;
    struct synth_unit *units[MAX_UNITS]; /* WINESKIN */
    int note_delay; /* WINESKIN: of the note being started, in samples from the start of the unit's next block */
    struct synth_unit *note_unit; /* WINESKIN: of the note being started */
    UINT note_output; /* WINESKIN: of the note being started */
    const struct wave_voice *voice; /* WINESKIN: the wave voice being started, see synth_wave_noteon() */
    fluid_preset_t *wave_preset; /* WINESKIN: see synth_wave_noteon() */

    /* WINESKIN: see MAX_OUTPUTS */
    struct output outputs[MAX_OUTPUTS];
    UINT last_output; /* the output last given to new buses */
    BYTE channel_outputs[MAX_GROUPS][GROUP_CHANNELS];
    struct { DWORD bus, function; UINT refs; } bus_functions[MAX_BUS_FUNCTIONS]; /* of the sink's buffers */
    DWORD reverb_buses[MAX_EFFECTS], chorus_buses[MAX_EFFECTS]; /* of the effects units, DSBUSID_NULL for a free one */
    float *render_buffer; /* a chunk of the outputs and of the effects units */
};

static inline struct synth *impl_from_IDirectMusicSynth8(IDirectMusicSynth8 *iface)
{
    return CONTAINING_RECORD(iface, struct synth, IDirectMusicSynth8_iface);
}

static HRESULT WINAPI synth_QueryInterface(IDirectMusicSynth8 *iface, REFIID riid,
        void **ret_iface)
{
    struct synth *This = impl_from_IDirectMusicSynth8(iface);

    TRACE("(%p)->(%s, %p)\n", iface, debugstr_dmguid(riid), ret_iface);

    if (IsEqualIID (riid, &IID_IUnknown) ||
        IsEqualIID (riid, &IID_IDirectMusicSynth) ||
        IsEqualIID (riid, &IID_IDirectMusicSynth8))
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

static ULONG WINAPI synth_AddRef(IDirectMusicSynth8 *iface)
{
    struct synth *This = impl_from_IDirectMusicSynth8(iface);
    ULONG ref = InterlockedIncrement(&This->ref);

    TRACE("(%p): new ref = %lu\n", This, ref);

    return ref;
}

static ULONG WINAPI synth_Release(IDirectMusicSynth8 *iface)
{
    struct synth *This = impl_from_IDirectMusicSynth8(iface);
    ULONG ref = InterlockedDecrement(&This->ref);

    TRACE("(%p): new ref = %lu\n", This, ref);

    if (!ref)
    {
        struct instrument *instrument;
        struct event *event;
        struct wave *wave;
        void *next;

        if (This->sink)
            IDirectMusicSynthSink_Release(This->sink);

        LIST_FOR_EACH_ENTRY_SAFE(instrument, next, &This->instruments, struct instrument, entry)
        {
            list_remove(&instrument->entry);
            instrument_destroy(instrument);
        }

        LIST_FOR_EACH_ENTRY_SAFE(wave, next, &This->waves, struct wave, entry)
        {
            list_remove(&wave->entry);
            wave_release(wave);
        }

        LIST_FOR_EACH_ENTRY_SAFE(event, next, &This->events, struct event, entry)
        {
            list_remove(&event->entry);
            event_destroy(event); /* WINESKIN */
        }

        delete_fluid_preset(This->wave_preset); /* WINESKIN */
        fluid_sfont_set_data(This->fluid_sfont, NULL);
        delete_fluid_sfont(This->fluid_sfont);
        This->fluid_sfont = NULL;
        delete_fluid_settings(This->fluid_settings);

        This->cs.DebugInfo->Spare[0] = 0;
        DeleteCriticalSection(&This->cs);

        free(This->render_buffer); /* WINESKIN */
        free(This);
    }

    return ref;
}

/* WINESKIN: a channel's attenuation: the synthesizer's volumes and its channel group's MIDI master volume. FluidSynth
 * clears it with the channel's other generators on Reset All Controllers. */
static void update_channel_volume(struct synth *This, struct synth_unit *unit, int chan)
{
    double attenuation = (This->volume0 + This->volume1) * -0.1 + unit->group_attenuation[chan / GROUP_CHANNELS];
    fluid_synth_set_gen(unit->fluid_synth, chan, GEN_ATTENUATION, attenuation);
}

/* WINESKIN: whether a channel plays drum instruments */
static void synth_unit_set_drums(struct synth_unit *unit, int chan, BOOL drums)
{
    unit->drums[chan] = drums;
    fluid_synth_set_channel_type(unit->fluid_synth, chan, drums ? CHANNEL_TYPE_DRUM : CHANNEL_TYPE_MELODIC);
}

/* WINESKIN: every channel starts with FluidSynth's defaults: volume 100, center pan, expression 127, no reverb send and
 * a pitch bend range of 2 semitones; the tenth of each channel group plays drums */
static void synth_unit_reset(struct synth *This, struct synth_unit *unit)
{
    int chan;

    fluid_synth_system_reset(unit->fluid_synth);
    fluid_synth_reset_basic_channel(unit->fluid_synth, 0);
    memset(unit->group_attenuation, 0, sizeof(unit->group_attenuation));
    memset(unit->group_mode, 0, sizeof(unit->group_mode));

    for (chan = 0; chan < UNIT_CHANNELS; chan++)
    {
        fluid_synth_set_basic_channel(unit->fluid_synth, chan, FLUID_CHANNEL_MODE_OMNION_POLY, 1);
        synth_unit_set_drums(unit, chan, chan % GROUP_CHANNELS == 9);
        fluid_synth_program_select(unit->fluid_synth, chan, fluid_sfont_get_id(This->fluid_sfont), 0, 0);
        update_channel_volume(This, unit, chan);
    }
}

/* WINESKIN: the reset message of a standard (GM, GM2, GS or XG System On) to a channel group: its channels' sounds stop,
 * their controllers, programs and pitch bend ranges are the defaults, the tenth channel plays drums and the others
 * melodic instruments, and the group's master volume is full. GM2, GS and XG have a reverb send of 40 by default. */
static void synth_unit_reset_group(struct synth *This, struct synth_unit *unit, UINT group, enum midi_mode mode,
        BYTE reverb)
{
    int i, chan;

    TRACE("unit %p group %u mode %u\n", unit, group, mode);

    unit->group_mode[group] = mode;
    unit->group_attenuation[group] = 0;

    for (i = 0; i < GROUP_CHANNELS; i++)
    {
        chan = group * GROUP_CHANNELS + i;
        fluid_synth_reset_channel(unit->fluid_synth, chan);
        synth_unit_set_drums(unit, chan, i == 9);
        fluid_synth_program_select(unit->fluid_synth, chan, fluid_sfont_get_id(This->fluid_sfont), 0, 0);
        if (reverb) fluid_synth_cc(unit->fluid_synth, chan, 0x5b, reverb);
        update_channel_volume(This, unit, chan);
    }
}

/* WINESKIN: makes a unit that no other thread uses yet, with or without the synthesizer's critical section held */
static struct synth_unit *synth_unit_create(struct synth *This)
{
    struct synth_unit *unit;

    if (!(unit = calloc(1, sizeof(*unit)))) return NULL;
    if (!(unit->fluid_synth = new_fluid_synth(This->fluid_settings)))
    {
        free(unit);
        return NULL;
    }
    if (fluid_synth_add_sfont(unit->fluid_synth, This->fluid_sfont) == FLUID_FAILED)
        WARN("Failed to add fluid_sfont to fluid_synth\n");
    synth_unit_reset(This, unit);

    TRACE("Created unit %p of synth %p\n", unit, This);
    return unit;
}

static void synth_unit_destroy(struct synth *This, struct synth_unit *unit)
{
    fluid_synth_remove_sfont(unit->fluid_synth, This->fluid_sfont);
    delete_fluid_synth(unit->fluid_synth);
    free(unit);
}

/* WINESKIN: the unit of a channel group and the group's index in it. Channel groups are numbered from 1; native plays
 * events of group 0 once, whatever the number of groups (the dmsynth tests), as group 1 here. */
static struct synth_unit *synth_get_unit(struct synth *This, DWORD group, UINT *index)
{
    if (group) group--;
    *index = group % UNIT_GROUPS;
    return group < MAX_GROUPS ? This->units[group / UNIT_GROUPS] : NULL;
}

static HRESULT WINAPI synth_Open(IDirectMusicSynth8 *iface, DMUS_PORTPARAMS *params)
{
    struct synth *This = impl_from_IDirectMusicSynth8(iface);
    DMUS_PORTPARAMS actual =
    {
        .dwSize = sizeof(DMUS_PORTPARAMS),
        .dwValidParams = DMUS_PORTPARAMS_VOICES | DMUS_PORTPARAMS_CHANNELGROUPS
                | DMUS_PORTPARAMS_AUDIOCHANNELS | DMUS_PORTPARAMS_SAMPLERATE
                | DMUS_PORTPARAMS_EFFECTS | DMUS_PORTPARAMS_SHARE | DMUS_PORTPARAMS_FEATURES,
        .dwVoices = 32,
        .dwChannelGroups = 2,
        .dwAudioChannels = 2,
        .dwSampleRate = 22050,
        .dwEffectFlags = DMUS_EFFECT_REVERB,
    };
    UINT size = sizeof(DMUS_PORTPARAMS);
    BOOL modified = FALSE;
    double gain;

    TRACE("(%p, %p)\n", This, params);

    EnterCriticalSection(&This->cs);
    if (This->open)
    {
        LeaveCriticalSection(&This->cs);
        return DMUS_E_ALREADYOPEN;
    }

    if (params)
    {
        if (params->dwSize < sizeof(DMUS_PORTPARAMS7))
        {
            LeaveCriticalSection(&This->cs);
            return E_INVALIDARG;
        }

        if (size > params->dwSize) size = params->dwSize;

        if (params->dwValidParams & DMUS_PORTPARAMS_VOICES)
        {
            actual.dwVoices = min(max(params->dwVoices, 1), This->caps.dwMaxVoices);
            modified |= actual.dwVoices != params->dwVoices;
        }

        if (params->dwValidParams & DMUS_PORTPARAMS_CHANNELGROUPS)
        {
            actual.dwChannelGroups = min(max(params->dwChannelGroups, 1), This->caps.dwMaxChannelGroups);
            modified |= actual.dwChannelGroups != params->dwChannelGroups;
        }

        if (params->dwValidParams & DMUS_PORTPARAMS_AUDIOCHANNELS)
        {
            /* FluidSynth only works with stereo */
            actual.dwAudioChannels = 2;
            modified |= actual.dwAudioChannels != params->dwAudioChannels;
        }

        if (params->dwValidParams & DMUS_PORTPARAMS_SAMPLERATE)
        {
            actual.dwSampleRate = min(max(params->dwSampleRate, 11025), 96000);
            modified |= actual.dwSampleRate != params->dwSampleRate;
        }

        if (params->dwValidParams & DMUS_PORTPARAMS_EFFECTS)
        {
            actual.dwEffectFlags = params->dwEffectFlags
                    & (DMUS_EFFECT_REVERB | DMUS_EFFECT_CHORUS | DMUS_EFFECT_DELAY);
            modified |= actual.dwEffectFlags != params->dwEffectFlags;
        }

        if (params->dwValidParams & DMUS_PORTPARAMS_SHARE)
        {
            actual.fShare = FALSE;
            modified |= actual.fShare != params->fShare;
        }

        if (params->dwSize < sizeof(*params))
            actual.dwValidParams &= ~DMUS_PORTPARAMS_FEATURES;
        else if (params->dwValidParams & DMUS_PORTPARAMS_FEATURES)
        {
            actual.dwFeatures = params->dwFeatures & (DMUS_PORT_FEATURE_AUDIOPATH | DMUS_PORT_FEATURE_STREAMING);
            modified |= actual.dwFeatures != params->dwFeatures;
        }

        memcpy(params, &actual, size);
    }

    fluid_settings_setnum(This->fluid_settings, "synth.sample-rate", actual.dwSampleRate);
    fluid_settings_setint(This->fluid_settings, "synth.reverb.active",
            !!(actual.dwEffectFlags & DMUS_EFFECT_REVERB));
    fluid_settings_setint(This->fluid_settings, "synth.chorus.active",
            !!(actual.dwEffectFlags & DMUS_EFFECT_CHORUS));
    fluid_settings_setint(This->fluid_settings, "synth.note-cut", 1);
    fluid_settings_setint(This->fluid_settings, "synth.midi-channels", UNIT_CHANNELS); /* WINESKIN */
    /* WINESKIN: see MAX_OUTPUTS */
    fluid_settings_setint(This->fluid_settings, "synth.audio-groups", MAX_OUTPUTS);
    fluid_settings_setint(This->fluid_settings, "synth.audio-channels", MAX_OUTPUTS);
    fluid_settings_setint(This->fluid_settings, "synth.effects-groups", MAX_EFFECTS);

    /* native limits the total voice gain to 6 dB */
    gain = BASE_GAIN;
    /* compensate gain added in synth_preset_noteon */
    gain -= CENTER_PAN_GAIN;
    fluid_settings_setnum(This->fluid_settings, "synth.gain", pow(10., gain / 200.));

    if (!(This->units[0] = synth_unit_create(This))) /* WINESKIN */
    {
        LeaveCriticalSection(&This->cs);
        return E_OUTOFMEMORY;
    }
    This->volume_changed = FALSE;
    /* WINESKIN: no channel is assigned to buses */
    memset(This->outputs, 0, sizeof(This->outputs));
    memset(This->channel_outputs, 0, sizeof(This->channel_outputs));
    This->last_output = 0;

    This->params = actual;
    This->open = TRUE;
    LeaveCriticalSection(&This->cs);

    return modified ? S_FALSE : S_OK;
}

static HRESULT WINAPI synth_Close(IDirectMusicSynth8 *iface)
{
    struct synth *This = impl_from_IDirectMusicSynth8(iface);
    struct preset *preset;
    struct voice *voice;
    void *next;
    UINT i;

    TRACE("(%p)\n", This);

    EnterCriticalSection(&This->cs);
    if (!This->open)
    {
        LeaveCriticalSection(&This->cs);
        return DMUS_E_ALREADYCLOSED;
    }

    for (i = 0; i < MAX_UNITS; i++) /* WINESKIN */
    {
        if (This->units[i]) synth_unit_destroy(This, This->units[i]);
        This->units[i] = NULL;
    }

    LIST_FOR_EACH_ENTRY_SAFE(voice, next, &This->voices, struct voice, entry)
    {
        list_remove(&voice->entry);
        if (voice->wave)
            wave_release(voice->wave);
        free(voice);
    }

    LIST_FOR_EACH_ENTRY_SAFE(preset, next, &This->presets, struct preset, entry)
    {
        list_remove(&preset->entry);
        delete_fluid_preset(preset->fluid_preset);
        free(preset);
    }

    This->open = FALSE;
    LeaveCriticalSection(&This->cs);

    return S_OK;
}

static HRESULT WINAPI synth_SetNumChannelGroups(IDirectMusicSynth8 *iface,
        DWORD groups)
{
    struct synth *This = impl_from_IDirectMusicSynth8(iface);
    HRESULT hr = S_OK;

    TRACE("(%p, %ld)\n", This, groups);

    /* WINESKIN */
    EnterCriticalSection(&This->cs);
    if (!This->open) hr = DMUS_E_SYNTHNOTCONFIGURED;
    else if (!groups || groups > This->caps.dwMaxChannelGroups) hr = E_INVALIDARG;
    else This->params.dwChannelGroups = groups;
    LeaveCriticalSection(&This->cs);

    return hr;
}

static HRESULT synth_download_articulation2(struct synth *This, ULONG *offsets, BYTE *data,
        UINT index, struct list *articulations)
{
    DMUS_ARTICULATION2 *articulation_info;
    struct articulation *articulation;
    CONNECTION *connections;
    CONNECTIONLIST *list;
    UINT size;

    for (; index; index = articulation_info->ulNextArtIdx)
    {
        articulation_info = (DMUS_ARTICULATION2 *)(data + offsets[index]);
        list = (CONNECTIONLIST *)(data + offsets[articulation_info->ulArtIdx]);
        connections = (CONNECTION *)(list + 1);

        if (TRACE_ON(dmsynth)) dump_connectionlist(list);
        if (articulation_info->ulFirstExtCkIdx) FIXME("Articulation extensions not implemented\n");
        if (list->cbSize != sizeof(*list)) return DMUS_E_BADARTICULATION;

        size = offsetof(struct articulation, connections[list->cConnections]);
        if (!(articulation = calloc(1, size))) return E_OUTOFMEMORY;
        articulation->list = *list;
        memcpy(articulation->connections, connections, list->cConnections * sizeof(*connections));
        list_add_tail(articulations, &articulation->entry);
    }

    return S_OK;
}

static HRESULT synth_download_articulation(struct synth *This, DMUS_DOWNLOADINFO *info, ULONG *offsets, BYTE *data,
        UINT index, struct list *list)
{
    if (info->dwDLType == DMUS_DOWNLOADINFO_INSTRUMENT2)
        return synth_download_articulation2(This, offsets, data, index, list);
    else
    {
        FIXME("DMUS_ARTICPARAMS support not implemented\n");
        return S_OK;
    }
}

static struct wave *synth_find_wave_from_id(struct synth *This, DWORD id)
{
    struct wave *wave;

    EnterCriticalSection(&This->cs);
    LIST_FOR_EACH_ENTRY(wave, &This->waves, struct wave, entry)
    {
        if (wave->id == id)
        {
            wave_addref(wave);
            LeaveCriticalSection(&This->cs);
            return wave;
        }
    }
    LeaveCriticalSection(&This->cs);

    WARN("Failed to find wave with id %#lx\n", id);
    return NULL;
}

static HRESULT synth_download_instrument(struct synth *This, DMUS_DOWNLOADINFO *info, ULONG *offsets,
        BYTE *data, HANDLE *ret_handle)
{
    DMUS_INSTRUMENT *instrument_info = (DMUS_INSTRUMENT *)(data + offsets[0]);
    struct instrument *instrument;
    DMUS_REGION *region_info;
    struct region *region;
    ULONG index;

    if (TRACE_ON(dmsynth))
    {
        dump_dmus_instrument(instrument_info);

        if (instrument_info->ulCopyrightIdx)
        {
            DMUS_COPYRIGHT *copyright = (DMUS_COPYRIGHT *)(data + offsets[instrument_info->ulCopyrightIdx]);
            TRACE("Copyright = '%s'\n",  (char *)copyright->byCopyright);
        }
    }

    if (instrument_info->ulFirstExtCkIdx) FIXME("Instrument extensions not implemented\n");

    if (!(instrument = calloc(1, sizeof(*instrument)))) return E_OUTOFMEMORY;
    instrument->id = info->dwDLId;
    instrument->patch = instrument_info->ulPatch;
    instrument->flags = instrument_info->ulFlags;
    list_init(&instrument->regions);
    list_init(&instrument->articulations);
    instrument->synth = This;

    for (index = instrument_info->ulFirstRegionIdx; index; index = region_info->ulNextRegionIdx)
    {
        region_info = (DMUS_REGION *)(data + offsets[index]);
        if (TRACE_ON(dmsynth)) dump_dmus_region(region_info);
        if (region_info->ulFirstExtCkIdx) FIXME("Region extensions not implemented\n");

        if (!(region = calloc(1, offsetof(struct region, wave_loops[region_info->WSMP.cSampleLoops])))) goto error;
        region->key_range = region_info->RangeKey;
        region->vel_range = region_info->RangeVelocity;
        region->flags = region_info->fusOptions;
        region->group = region_info->usKeyGroup;
        region->wave_link = region_info->WaveLink;
        region->wave_sample = region_info->WSMP;
        memcpy(region->wave_loops, region_info->WLOOP, region_info->WSMP.cSampleLoops * sizeof(WLOOP));
        list_init(&region->articulations);

        if (!(region->wave = synth_find_wave_from_id(This, region->wave_link.ulTableIndex)))
        {
            free(region);
            instrument_destroy(instrument);
            return DMUS_E_BADWAVELINK;
        }

        list_add_tail(&instrument->regions, &region->entry);

        if (region_info->ulRegionArtIdx && FAILED(synth_download_articulation(This, info, offsets, data,
                region_info->ulRegionArtIdx, &region->articulations)))
            goto error;
    }

    if (FAILED(synth_download_articulation(This, info, offsets, data,
            instrument_info->ulGlobalArtIdx, &instrument->articulations)))
        goto error;

    EnterCriticalSection(&This->cs);
    list_add_tail(&This->instruments, &instrument->entry);
    LeaveCriticalSection(&This->cs);

    *ret_handle = instrument;
    return S_OK;

error:
    instrument_destroy(instrument);
    return E_OUTOFMEMORY;
}

static HRESULT synth_download_wave(struct synth *This, DMUS_DOWNLOADINFO *info, ULONG *offsets,
        BYTE *data, HANDLE *ret_handle)
{
    DMUS_WAVE *wave_info = (DMUS_WAVE *)(data + offsets[0]);
    DMUS_WAVEDATA *wave_data = (DMUS_WAVEDATA *)(data + offsets[wave_info->ulWaveDataIdx]);
    const WAVEFORMATEX *format = &wave_info->WaveformatEx; /* WINESKIN */
    UINT sample_count, channels, bytes, i, c;
    fluid_sample_t *fluid_samples[2] = {0};
    short *samples[2];
    struct wave *wave;
    BOOL copy;
    size_t size;

    if (TRACE_ON(dmsynth))
    {
        dump_dmus_wave(wave_info);

        if (wave_info->ulCopyrightIdx)
        {
            DMUS_COPYRIGHT *copyright = (DMUS_COPYRIGHT *)(data + offsets[wave_info->ulCopyrightIdx]);
            TRACE("Copyright = '%s'\n",  (char *)copyright->byCopyright);
        }

        TRACE("Found %lu bytes of wave data\n", wave_data->cbSize);
    }

    if (wave_info->ulFirstExtCkIdx) FIXME("Wave extensions not implemented\n");
    if (format->wFormatTag != WAVE_FORMAT_PCM) return DMUS_E_NOTPCM;

    /* WINESKIN: 8, 16, 24 and 32-bit samples of any number of channels: the first two channels play, each as 16-bit
       samples of its own (the left in fluid_sample, the right in fluid_sample_right); the samples of 16-bit mono
       waves are read where they are */
    channels = format->nChannels;
    bytes = format->wBitsPerSample ? (format->wBitsPerSample + 7) / 8 : format->nBlockAlign / max(channels, 1);
    if (!channels || !bytes || bytes > 4 || format->nBlockAlign < channels * bytes) return DMUS_E_BADWAVE;
    if (channels > 2) FIXME("Only the first two of %u channels play\n", channels);
    channels = min(channels, 2);
    sample_count = wave_data->cbSize / format->nBlockAlign;
    copy = channels != 1 || bytes != 2 || format->nBlockAlign != 2;

    size = copy ? offsetof(struct wave, samples[channels * sample_count]) : sizeof(struct wave);
    if (!(wave = calloc(1, size))) return E_OUTOFMEMORY;
    wave->ref = 1;
    wave->id = info->dwDLId;
    wave->sample_count = sample_count;

    samples[0] = copy ? wave->samples : (short *)wave_data->byData;
    samples[1] = wave->samples + sample_count;
    for (i = 0; copy && i < sample_count; i++)
    {
        for (c = 0; c < channels; c++)
        {
            const BYTE *src = wave_data->byData + i * format->nBlockAlign + c * bytes;
            /* the most significant 16 bits, unsigned for 8-bit samples */
            if (bytes == 1) samples[c][i] = (src[0] - 0x80) << 8;
            else samples[c][i] = (short)(src[bytes - 2] | (src[bytes - 1] << 8));
        }
    }

    for (c = 0; c < channels; c++)
    {
        if (!(fluid_samples[c] = new_fluid_sample()))
        {
            WARN("Failed to allocate FluidSynth sample\n");
            if (c) delete_fluid_sample(fluid_samples[0]);
            free(wave);
            return E_OUTOFMEMORY;
        }

        /* Although the doc says there should be 8-frame padding around the data,
         * FluidSynth doesn't actually require this since version 1.0.8. */
        fluid_sample_set_sound_data(fluid_samples[c], samples[c], NULL, sample_count,
                format->nSamplesPerSec, FALSE);
    }
    wave->fluid_sample = fluid_samples[0];
    wave->fluid_sample_right = fluid_samples[1];

    EnterCriticalSection(&This->cs);
    list_add_tail(&This->waves, &wave->entry);
    LeaveCriticalSection(&This->cs);

    *ret_handle = wave;
    return S_OK;
}

static HRESULT WINAPI synth_Download(IDirectMusicSynth8 *iface, HANDLE *ret_handle, void *data, BOOL *ret_free)
{
    struct synth *This = impl_from_IDirectMusicSynth8(iface);
    DMUS_DOWNLOADINFO *info = data;
    ULONG *offsets = (ULONG *)(info + 1);

    TRACE("(%p)->(%p, %p, %p)\n", This, ret_handle, data, free);

    if (!ret_handle || !data || !ret_free) return E_POINTER;
    *ret_handle = 0;
    *ret_free = TRUE;

    if (TRACE_ON(dmsynth))
    {
        TRACE("Dump DMUS_DOWNLOADINFO struct:\n");
        TRACE(" - dwDLType                = %lu\n", info->dwDLType);
        TRACE(" - dwDLId                  = %lu\n", info->dwDLId);
        TRACE(" - dwNumOffsetTableEntries = %lu\n", info->dwNumOffsetTableEntries);
        TRACE(" - cbSize                  = %lu\n", info->cbSize);
    }

    if (!info->dwNumOffsetTableEntries) return DMUS_E_BADOFFSETTABLE;
    if (((BYTE *)data + offsets[0]) != (BYTE *)(offsets + info->dwNumOffsetTableEntries)) return DMUS_E_BADOFFSETTABLE;

    switch (info->dwDLType)
    {
    case DMUS_DOWNLOADINFO_INSTRUMENT:
    case DMUS_DOWNLOADINFO_INSTRUMENT2:
        return synth_download_instrument(This, info, offsets, data, ret_handle);
    case DMUS_DOWNLOADINFO_WAVE:
        *ret_free = FALSE;
        return synth_download_wave(This, info, offsets, data, ret_handle);
    case DMUS_DOWNLOADINFO_WAVEARTICULATION:
        FIXME("Download type DMUS_DOWNLOADINFO_WAVEARTICULATION not yet supported\n");
        return E_NOTIMPL;
    case DMUS_DOWNLOADINFO_STREAMINGWAVE:
        FIXME("Download type DMUS_DOWNLOADINFO_STREAMINGWAVE not yet supported\n");
        return E_NOTIMPL;
    case DMUS_DOWNLOADINFO_ONESHOTWAVE:
        FIXME("Download type DMUS_DOWNLOADINFO_ONESHOTWAVE not yet supported\n");
        return E_NOTIMPL;
    default:
        WARN("Unknown download type %lu\n", info->dwDLType);
        return DMUS_E_UNKNOWNDOWNLOAD;
    }

    return S_OK;
}

static HRESULT WINAPI synth_Unload(IDirectMusicSynth8 *iface, HANDLE handle,
        HRESULT (CALLBACK *callback)(HANDLE, HANDLE), HANDLE user_data)
{
    struct synth *This = impl_from_IDirectMusicSynth8(iface);
    struct instrument *instrument;
    struct wave *wave;

    TRACE("(%p)->(%p, %p, %p)\n", This, handle, callback, user_data);

    EnterCriticalSection(&This->cs);
    LIST_FOR_EACH_ENTRY(instrument, &This->instruments, struct instrument, entry)
    {
        if (instrument == handle)
        {
            list_remove(&instrument->entry);
            LeaveCriticalSection(&This->cs);

            instrument_destroy(instrument);
            return S_OK;
        }
    }

    LIST_FOR_EACH_ENTRY(wave, &This->waves, struct wave, entry)
    {
        if (wave == handle)
        {
            wave->callback = callback;
            wave->user_data = user_data;
            list_remove(&wave->entry);
            LeaveCriticalSection(&This->cs);

            wave_release(wave);
            return S_OK;
        }
    }
    LeaveCriticalSection(&This->cs);

    return E_FAIL;
}

/* WINESKIN: makes the unit of a channel group if it doesn't exist yet. The caller's thread does it, as making a
 * FluidSynth synthesizer takes milliseconds that a render doesn't have. */
static HRESULT synth_prepare_unit(struct synth *This, DWORD group)
{
    struct synth_unit *unit;
    UINT index;

    if (group) group--;
    if (group >= MAX_GROUPS) return E_INVALIDARG;
    index = group / UNIT_GROUPS;

    EnterCriticalSection(&This->cs);
    unit = This->units[index];
    LeaveCriticalSection(&This->cs);
    if (unit) return S_OK;

    if (!This->open) return S_OK;
    if (!(unit = synth_unit_create(This))) return E_OUTOFMEMORY;

    EnterCriticalSection(&This->cs);
    if (This->open && !This->units[index])
    {
        This->units[index] = unit;
        /* the volumes may be others than when the unit was made */
        This->volume_changed = TRUE;
        unit = NULL;
    }
    LeaveCriticalSection(&This->cs);

    if (unit) synth_unit_destroy(This, unit);
    return S_OK;
}

/* WINESKIN: events play in the order of their times, those of the same time in the order they came */
static void synth_queue_event(struct synth *This, struct event *event)
{
    struct event *next_event;

    EnterCriticalSection(&This->cs);
    LIST_FOR_EACH_ENTRY(next_event, &This->events, struct event, entry)
        if (next_event->time > event->time) break;
    list_add_before(&next_event->entry, &event->entry);
    LeaveCriticalSection(&This->cs);
}

static HRESULT WINAPI synth_PlayBuffer(IDirectMusicSynth8 *iface,
        REFERENCE_TIME time, BYTE *buffer, DWORD size)
{
    struct synth *This = impl_from_IDirectMusicSynth8(iface);
    DMUS_EVENTHEADER *head = (DMUS_EVENTHEADER *)buffer;
    BYTE *end = buffer + size, *data;
    HRESULT hr;

    TRACE("(%p, %I64d, %p, %lu)\n", This, time, buffer, size);

    while ((data = (BYTE *)(head + 1)) < end)
    {
        DMUS_EVENTHEADER *next = ROUND_ADDR(data + head->cbEvent + 7, 7);
        struct event *event;
        LONGLONG position;

        if ((BYTE *)next > end) return E_INVALIDARG;
        if (FAILED(hr = IDirectMusicSynthSink_RefTimeToSample(This->sink,
                time + head->rtDelta, &position)))
            return hr;

        if ((head->dwFlags & DMUS_EVENT_STRUCTURED) && head->cbEvent > 3)
            FIXME("Unexpected MIDI event size %lu\n", head->cbEvent);
        else
        {
            if (FAILED(hr = synth_prepare_unit(This, head->dwChannelGroup))) return hr; /* WINESKIN */
            if (!(event = calloc(1, offsetof(struct event, midi[max(3, head->cbEvent)])))) return E_OUTOFMEMORY;
            memcpy(event->midi, data, head->cbEvent);
            event->time = time + head->rtDelta;
            event->position = position;
            event->group = head->dwChannelGroup; /* WINESKIN */
            event->type = head->dwFlags & DMUS_EVENT_STRUCTURED ? EVENT_MIDI : EVENT_SYSEX;
            event->size = head->cbEvent;
            synth_queue_event(This, event);
        }

        head = next;
    }

    return S_OK;
}

static HRESULT WINAPI synth_GetRunningStats(IDirectMusicSynth8 *iface,
        DMUS_SYNTHSTATS *stats)
{
    struct synth *This = impl_from_IDirectMusicSynth8(iface);

    FIXME("(%p)->(%p): stub\n", This, stats);

    return S_OK;
}

static HRESULT WINAPI synth_GetPortCaps(IDirectMusicSynth8 *iface,
        DMUS_PORTCAPS *caps)
{
    struct synth *This = impl_from_IDirectMusicSynth8(iface);

    TRACE("(%p)->(%p)\n", This, caps);

    if (!caps || caps->dwSize < sizeof(*caps))
        return E_INVALIDARG;

    *caps = This->caps;

    return S_OK;
}

static HRESULT WINAPI synth_SetMasterClock(IDirectMusicSynth8 *iface,
        IReferenceClock *clock)
{
    struct synth *This = impl_from_IDirectMusicSynth8(iface);

    TRACE("(%p)->(%p)\n", This, clock);

    if (!clock)
        return E_POINTER;
    return S_OK;
}

static HRESULT WINAPI synth_GetLatencyClock(IDirectMusicSynth8 *iface,
        IReferenceClock **clock)
{
    struct synth *This = impl_from_IDirectMusicSynth8(iface);

    TRACE("(%p)->(%p)\n", iface, clock);

    if (!clock)
        return E_POINTER;
    if (!This->sink)
        return DMUS_E_NOSYNTHSINK;

    return IDirectMusicSynthSink_GetLatencyClock(This->sink, clock);
}

static HRESULT WINAPI synth_Activate(IDirectMusicSynth8 *iface, BOOL enable)
{
    struct synth *This = impl_from_IDirectMusicSynth8(iface);
    HRESULT hr;

    TRACE("(%p)->(%d)\n", This, enable);

    if (enable == This->active) return S_FALSE;

    if (!This->sink)
    {
        This->active = FALSE;
        return enable ? DMUS_E_NOSYNTHSINK : DMUS_E_SYNTHNOTCONFIGURED;
    }

    if (FAILED(hr = IDirectMusicSynthSink_Activate(This->sink, enable))
            && hr != DMUS_E_SYNTHACTIVE)
    {
        This->active = FALSE;
        return DMUS_E_SYNTHNOTCONFIGURED;
    }

    This->active = enable;

    return S_OK;
}

static HRESULT WINAPI synth_SetSynthSink(IDirectMusicSynth8 *iface,
        IDirectMusicSynthSink *sink)
{
    struct synth *This = impl_from_IDirectMusicSynth8(iface);

    TRACE("(%p)->(%p)\n", iface, sink);

    if (sink == This->sink)
        return S_OK;

    if (!sink || This->sink) IDirectMusicSynthSink_Release(This->sink);

    This->sink = sink;
    if (!sink)
        return S_OK;

    IDirectMusicSynthSink_AddRef(This->sink);
    return IDirectMusicSynthSink_Init(sink, (IDirectMusicSynth *)iface);
}

/* WINESKIN: renders the units that sound, and unit 0: output 0 to the samples, and the outputs and effects units to
 * the sound of the buses asked for, whose data pointers move on past what is rendered. A unit sounds for 4 seconds
 * after its last voice has ended (the reverb). */
static void synth_render_units(struct synth *This, short *buffer, DWORD length, struct render_buses *buses)
{
    float *out[2 * MAX_OUTPUTS], *fx[4 * MAX_EFFECTS], *effects, *left, *right;
    struct synth_unit *units[MAX_UNITS];
    UINT i, j, k, count = 0;
    UINT64 used = 1;

    for (i = 0; i < MAX_UNITS; i++)
    {
        struct synth_unit *unit = This->units[i];

        if (!unit) continue;
        /* also updates the status of the voices, which rendering doesn't */
        if (fluid_synth_get_active_voice_count(unit->fluid_synth)) unit->idle = 0;
        else if (unit->idle >= 4 * This->params.dwSampleRate && i) continue;
        else unit->idle += length;
        unit->block_pos = (unit->block_pos + length) % BLOCK_SIZE;
        units[count++] = unit;
    }

    if (!count)
    {
        memset(buffer, 0, length * 2 * sizeof(*buffer));
        for (k = 0; buses && k < 2 * buses->count; k++) buses->data[k] += length;
        return;
    }

    /* FluidSynth adds the sound of each unit to the buffers of the outputs that have channels, and of the effects
       units: fx has each effects unit's reverb, left and right, then its chorus */
    for (i = 1; i < MAX_OUTPUTS; i++) if (This->outputs[i].channels) used |= (UINT64)1 << i;
    for (i = 0; i < MAX_OUTPUTS; i++)
    {
        out[2 * i] = used & ((UINT64)1 << i) ? This->render_buffer + 2 * i * RENDER_CHUNK : NULL;
        out[2 * i + 1] = out[2 * i] ? out[2 * i] + RENDER_CHUNK : NULL;
    }
    effects = This->render_buffer + 2 * MAX_OUTPUTS * RENDER_CHUNK;
    for (i = 0; i < 4 * MAX_EFFECTS; i++) fx[i] = effects + i * RENDER_CHUNK;

    while (length)
    {
        UINT size = min(length, RENDER_CHUNK);

        for (i = 0; i < 2 * MAX_OUTPUTS; i++) if (out[i]) memset(out[i], 0, size * sizeof(float));
        memset(effects, 0, 4 * MAX_EFFECTS * RENDER_CHUNK * sizeof(float));
        for (i = 0; i < count; i++)
            fluid_synth_process(units[i]->fluid_synth, size, 4 * MAX_EFFECTS, fx, 2 * MAX_OUTPUTS, out);

        for (j = 0; j < size; j++)
        {
            float l = out[0][j] + fx[0][j] + fx[2][j], r = out[1][j] + fx[1][j] + fx[3][j];
            *buffer++ = floorf(max(-32768.f, min(32767.f, l * 32766.f)) + 0.5f);
            *buffer++ = floorf(max(-32768.f, min(32767.f, r * 32766.f)) + 0.5f);
        }

        for (k = 0; buses && k < buses->count; k++)
        {
            const struct bus_source *source = &buses->sources[k];

            left = buses->data[2 * k];
            right = buses->data[2 * k + 1];
            if (source->reverb >= 0)
                for (j = 0; j < size; j++)
                {
                    left[j] += fx[4 * source->reverb][j];
                    right[j] += fx[4 * source->reverb + 1][j];
                }
            if (source->chorus >= 0)
                for (j = 0; j < size; j++)
                {
                    left[j] += fx[4 * source->chorus + 2][j];
                    right[j] += fx[4 * source->chorus + 3][j];
                }
            for (i = 1; i < MAX_OUTPUTS; i++)
            {
                if (!(source->outputs & used & ((UINT64)1 << i))) continue;
                for (j = 0; j < size; j++)
                {
                    left[j] += out[2 * i][j];
                    right[j] += out[2 * i + 1][j];
                }
            }
            buses->data[2 * k] += size;
            buses->data[2 * k + 1] += size;
        }

        length -= size;
    }
}

/* WINESKIN: what a bus carries, as the sink's buffers have it (see struct wine_dmus_bus_buffer). A bus no buffer takes
 * is mono, unless it is one of the standard speakers or sends, which carry what their names say. */
static DWORD synth_bus_function(struct synth *This, DWORD bus)
{
    UINT i;

    for (i = 0; i < MAX_BUS_FUNCTIONS; i++)
        if (This->bus_functions[i].refs && This->bus_functions[i].bus == bus) return This->bus_functions[i].function;
    return bus < DSBUSID_DYNAMIC_0 ? bus : DSBUSID_DYNAMIC_0;
}

/* WINESKIN: takes or gives back the functions of the buses of a buffer the sink feeds */
static void synth_set_bus_functions(struct synth *This, const struct wine_dmus_bus_buffer *desc, BOOL attach)
{
    UINT i, j, unused;

    for (i = 0; i < min(desc->bus_count, ARRAY_SIZE(desc->buses)); i++)
    {
        for (j = 0, unused = MAX_BUS_FUNCTIONS; j < MAX_BUS_FUNCTIONS; j++)
        {
            if (!This->bus_functions[j].refs) unused = min(unused, j);
            else if (This->bus_functions[j].bus == desc->buses[i]) break;
        }

        if (!attach)
        {
            if (j < MAX_BUS_FUNCTIONS) This->bus_functions[j].refs--;
        }
        else if (j < MAX_BUS_FUNCTIONS)
        {
            This->bus_functions[j].function = desc->functions[i];
            This->bus_functions[j].refs++;
        }
        else if (unused < MAX_BUS_FUNCTIONS)
        {
            This->bus_functions[unused].bus = desc->buses[i];
            This->bus_functions[unused].function = desc->functions[i];
            This->bus_functions[unused].refs = 1;
        }
        else WARN("No room for the function of bus %#lx\n", desc->buses[i]);
    }
}

/* WINESKIN: the effects unit (1 to MAX_EFFECTS - 1) of a send bus of a function (DSBUSID_REVERB_SEND or
 * DSBUSID_CHORUS_SEND), given one if it has none: a free one, or that of a bus no buffer takes as a send of that
 * function (what is left of its reverb or chorus then sounds on this bus); -1 if every unit has a bus that a buffer
 * takes so */
static int synth_get_effects_unit(struct synth *This, DWORD *unit_buses, DWORD bus, DWORD function)
{
    UINT i, j;

    for (i = 1; i < MAX_EFFECTS; i++) if (unit_buses[i] == bus) return i;
    for (i = 1; i < MAX_EFFECTS; i++)
    {
        if (unit_buses[i] != DSBUSID_NULL) continue;
        unit_buses[i] = bus;
        return i;
    }
    for (i = 1; i < MAX_EFFECTS; i++)
    {
        for (j = 0; j < MAX_BUS_FUNCTIONS; j++)
            if (This->bus_functions[j].refs && This->bus_functions[j].bus == unit_buses[i]
                    && This->bus_functions[j].function == function)
                break;
        if (j < MAX_BUS_FUNCTIONS) continue;
        unit_buses[i] = bus;
        return i;
    }

    WARN("No effects unit left for bus %#lx\n", bus);
    return -1;
}

/* WINESKIN: has a voice that hasn't started render to an output: a stereo one if it has a bus that carries the left or
 * right of stereo sound, else a mono one, whose voices sound at the center whatever their pan */
static void synth_set_voice_output(struct synth *This, fluid_voice_t *fluid_voice, UINT index)
{
    const struct output *output = &This->outputs[index];
    int reverb = index ? -1 : 0, chorus = index ? -1 : 0;
    BOOL stereo = !index;
    UINT i;

    for (i = 0; i < output->bus_count; i++)
    {
        DWORD bus = output->buses[i], function = synth_bus_function(This, bus);

        if (function == DSBUSID_REVERB_SEND) reverb = synth_get_effects_unit(This, This->reverb_buses, bus, function);
        else if (function == DSBUSID_CHORUS_SEND) chorus = synth_get_effects_unit(This, This->chorus_buses, bus, function);
        else if (function == DSBUSID_LEFT || function == DSBUSID_RIGHT) stereo = TRUE;
    }

    fluid_voice_set_output(fluid_voice, index, reverb, chorus, !stereo);
}

/* WINESKIN: where the sound of a bus comes from */
static void synth_get_bus_source(struct synth *This, DWORD bus, struct bus_source *source)
{
    DWORD function = synth_bus_function(This, bus);
    UINT i, j;

    source->outputs = 0;
    source->reverb = source->chorus = -1;

    if (function == DSBUSID_REVERB_SEND)
    {
        for (i = 1; i < MAX_EFFECTS; i++) if (This->reverb_buses[i] == bus) source->reverb = i;
    }
    else if (function == DSBUSID_CHORUS_SEND)
    {
        for (i = 1; i < MAX_EFFECTS; i++) if (This->chorus_buses[i] == bus) source->chorus = i;
    }
    else for (i = 1; i < MAX_OUTPUTS; i++)
    {
        for (j = 0; j < This->outputs[i].bus_count; j++)
            if (This->outputs[i].buses[j] == bus) source->outputs |= (UINT64)1 << i;
    }
}

/* WINESKIN: a system exclusive message to a channel group. Master volume (universal real time, device control) sets the
 * volume of the group's channels, on the curve of the volume controller (GM level 1). GM, GM2, GS and XG System On (and
 * GS's mode set, XG's All Parameter Reset) reset the group (synth_unit_reset_group()); GM System Off leaves GM mode.
 * GS's Use For Rhythm Part has a channel play drum instruments or melodic ones; in XG mode, bank 126 and 127 (MSB) are
 * those of drums. */
static void synth_process_sysex(struct synth *This, struct synth_unit *unit, UINT group, const struct event *event)
{
    const BYTE *data = event->midi;
    UINT size = event->size, chan, i;
    BYTE sum;

    if (size < 6 || data[0] != MIDI_SYSEX1 || data[size - 1] != MIDI_SYSEX2)
        goto unknown;

    if (size == 8 && data[1] == 0x7f && data[3] == 0x04 && data[4] == 0x01)
    {
        /* 127 in the upper 7 bits is full volume whatever the lower 7 bits */
        double volume = min(1., ((data[5] & 0x7f) | ((data[6] & 0x7f) << 7)) / (127. * 128.));

        TRACE("group %lu master volume %f\n", event->group, volume);

        unit->group_attenuation[group] = volume ? min(960., -400. * log10(volume)) : 960.;
        for (chan = 0; chan < GROUP_CHANNELS; chan++)
            update_channel_volume(This, unit, group * GROUP_CHANNELS + chan);
        return;
    }

    if (size == 6 && data[1] == 0x7e && data[3] == 0x09)
    {
        if (data[4] == 0x01) synth_unit_reset_group(This, unit, group, MIDI_MODE_GM, 0);
        else if (data[4] == 0x03) synth_unit_reset_group(This, unit, group, MIDI_MODE_GM, 40);
        else if (data[4] == 0x02) unit->group_mode[group] = MIDI_MODE_NONE;
        else goto unknown;
        return;
    }

    if (size == 11 && data[1] == 0x41 && data[3] == 0x42 && data[4] == 0x12)
    {
        /* Roland's checksum: the address, data and checksum add up to a multiple of 128 */
        for (i = 5, sum = 0; i < 10; i++) sum += data[i];
        if (sum & 0x7f)
        {
            WARN("GS message %s with a wrong checksum\n", wine_dbgstr_an((const char *)data, size));
            return;
        }

        if ((data[5] == 0x40 || data[5] == 0x00) && data[6] == 0x00 && data[7] == 0x7f)
        {
            synth_unit_reset_group(This, unit, group, MIDI_MODE_GS, 40);
            return;
        }
        if (data[5] == 0x40 && (data[6] & 0xf0) == 0x10 && data[7] == 0x15)
        {
            /* parts 1 to 16 are blocks 1 to 9, 0 (the tenth) then 10 to 15 */
            i = data[6] & 0x0f;
            chan = !i ? 9 : i <= 9 ? i - 1 : i;
            TRACE("group %lu channel %u drums %u\n", event->group, chan, data[8]);
            synth_unit_set_drums(unit, group * GROUP_CHANNELS + chan, !!data[8]);
            return;
        }
        goto unknown;
    }

    if (size == 9 && data[1] == 0x43 && (data[2] & 0xf0) == 0x10 && data[3] == 0x4c && !data[4] && !data[5]
            && (data[6] == 0x7e || data[6] == 0x7f) && !data[7])
    {
        synth_unit_reset_group(This, unit, group, MIDI_MODE_XG, 40);
        return;
    }

unknown:
    FIXME("System exclusive message %s of %u bytes not implemented\n",
            wine_dbgstr_an((const char *)data, min(size, 16)), size);
}

/* WINESKIN: Render(), and the sound of buses */
static HRESULT synth_render(struct synth *This, short *buffer, DWORD length, LONGLONG position,
        struct render_buses *buses)
{
    struct event *event, *next;
    struct voice *voice;
    UINT i;
    int chan;

    EnterCriticalSection(&This->cs);
    for (i = 0; buses && i < buses->count; i++) synth_get_bus_source(This, buses->buses[i], &buses->sources[i]);
    if (This->volume_changed) /* WINESKIN */
    {
        for (i = 0; i < MAX_UNITS; i++)
            for (chan = 0; This->units[i] && chan < UNIT_CHANNELS; chan++)
                update_channel_volume(This, This->units[i], chan);
        This->volume_changed = FALSE;
    }
    LIST_FOR_EACH_ENTRY_SAFE(event, next, &This->events, struct event, entry)
    {
        BYTE status = event->midi[0] & 0xf0, chan = event->midi[0] & 0x0f;
        LONGLONG offset = event->position - BLOCK_SIZE - position; /* WINESKIN */
        int sfont_id, bank_num, preset_num;
        fluid_synth_t *fluid_synth;
        struct synth_unit *unit;
        UINT group, fluid_chan;

        if (event->type == EVENT_VOICE_PLAY) chan = event->voice.channel; /* WINESKIN */

        if (offset >= length) break;
        if (offset > 0)
        {
            synth_render_units(This, buffer, offset, buses);
            buffer += offset * 2;
            position += offset;
            length -= offset;
        }

        TRACE("group %lu status %#x chan %#x midi %#x %#x\n", event->group, status, chan, event->midi[1], event->midi[2]);

        /* WINESKIN: see synth_wave_noteon() */
        if (event->type == EVENT_VOICE_STOP)
        {
            for (i = 0; i < MAX_UNITS; i++)
                if (This->units[i]) fluid_synth_stop(This->units[i]->fluid_synth, WAVE_VOICE_ID(event->voice.id));
            list_remove(&event->entry);
            event_destroy(event);
            continue;
        }

        /* WINESKIN */
        if (!(unit = synth_get_unit(This, event->group, &group)))
        {
            list_remove(&event->entry);
            event_destroy(event);
            continue;
        }
        fluid_synth = unit->fluid_synth;
        fluid_chan = group * GROUP_CHANNELS + chan;

        if (event->type == EVENT_VOICE_PLAY) /* WINESKIN: see synth_wave_noteon() */
        {
            offset = event->position - position - (BLOCK_SIZE - unit->block_pos) % BLOCK_SIZE;
            This->note_delay = max(0, min(BLOCK_SIZE, offset));
            This->note_output = This->channel_outputs[event->group ? event->group - 1 : 0][chan];
            This->voice = &event->voice;
            if (fluid_synth_start(fluid_synth, WAVE_VOICE_ID(event->voice.id), This->wave_preset, 0, fluid_chan,
                    WAVE_VOICE_ROOT_KEY, 127) != FLUID_OK)
                WARN("Failed to start voice %lu of wave %u\n", event->voice.id, event->voice.wave->id);
            This->voice = NULL;
            This->note_output = 0;
        }
        else if (event->type == EVENT_SYSEX) /* WINESKIN */
            synth_process_sysex(This, unit, group, event);
        else if (event->midi[0] == MIDI_SYSTEM_RESET)
        {
            for (i = 0; i < MAX_UNITS; i++)
                if (This->units[i]) synth_unit_reset(This, This->units[i]);
        }
        else switch (status)
        {
        case MIDI_NOTE_OFF:
            fluid_synth_noteoff(fluid_synth, fluid_chan, event->midi[1]);
            break;
        case MIDI_NOTE_ON:
            /* WINESKIN: see BLOCK_SIZE */
            offset = event->position - position - (BLOCK_SIZE - unit->block_pos) % BLOCK_SIZE;
            This->note_delay = max(0, min(BLOCK_SIZE, offset));
            /* WINESKIN: see MAX_OUTPUTS */
            This->note_unit = unit;
            This->note_output = This->channel_outputs[event->group ? event->group - 1 : 0][chan];
            fluid_synth_noteon(fluid_synth, fluid_chan, event->midi[1], event->midi[2]);
            This->note_unit = NULL;
            This->note_output = 0;
            break;
        case MIDI_CONTROL_CHANGE:
            fluid_synth_cc(fluid_synth, fluid_chan, event->midi[1], event->midi[2]);
            if (event->midi[1] == MIDI_CC_BANK_LSB || event->midi[1] == MIDI_CC_BANK_MSB)
            {
                int bank_lsb, bank_msb;
                fluid_synth_get_cc(fluid_synth, fluid_chan, MIDI_CC_BANK_LSB, &bank_lsb);
                fluid_synth_get_cc(fluid_synth, fluid_chan, MIDI_CC_BANK_MSB, &bank_msb);
                fluid_synth_bank_select(fluid_synth, fluid_chan, bank_lsb | (bank_msb << 7));
            }
            /* WINESKIN: see synth_process_sysex() */
            if (event->midi[1] == MIDI_CC_BANK_MSB && unit->group_mode[group] == MIDI_MODE_XG)
                synth_unit_set_drums(unit, fluid_chan, event->midi[2] == 126 || event->midi[2] == 127);
            /* WINESKIN: Reset All Controllers and the generators set with data entry (NRPN) take the volumes */
            if (event->midi[1] == 0x79 || event->midi[1] == 0x06 || event->midi[1] == 0x26)
                update_channel_volume(This, unit, fluid_chan);
            break;
        case MIDI_PROGRAM_CHANGE:
            fluid_synth_get_program(fluid_synth, fluid_chan, &sfont_id, &bank_num, &preset_num);
            fluid_synth_program_select(fluid_synth, fluid_chan, sfont_id, bank_num, event->midi[1]);
            break;
        case MIDI_CHANNEL_PRESSURE:
            fluid_synth_channel_pressure(fluid_synth, fluid_chan, event->midi[1]);
            break;
        case MIDI_PITCH_BEND_CHANGE:
            fluid_synth_pitch_bend(fluid_synth, fluid_chan, event->midi[1] | (event->midi[2] << 7));
            break;
        default:
            FIXME("MIDI event not implemented: %#x %#x %#x\n", event->midi[0], event->midi[1], event->midi[2]);
            break;
        }

        list_remove(&event->entry);
        event_destroy(event); /* WINESKIN */
    }
    /* the notes started may have given send buses effects units */
    for (i = 0; buses && i < buses->count; i++) synth_get_bus_source(This, buses->buses[i], &buses->sources[i]);
    LeaveCriticalSection(&This->cs);

    if (length) synth_render_units(This, buffer, length, buses);

    /* rendering does not update the voice status, so we have to
     * trigger the update manually */
    for (i = 0; i < MAX_UNITS; i++)
        if (This->units[i]) fluid_synth_get_active_voice_count(This->units[i]->fluid_synth);

    LIST_FOR_EACH_ENTRY(voice, &This->voices, struct voice, entry)
    {
        if (fluid_voice_is_playing(voice->fluid_voice))
            continue;
        if (!voice->wave)
            continue;
        wave_release(voice->wave);
        voice->wave = NULL;
    }

    return S_OK;
}

static HRESULT WINAPI synth_Render(IDirectMusicSynth8 *iface, short *buffer,
        DWORD length, LONGLONG position)
{
    struct synth *This = impl_from_IDirectMusicSynth8(iface);

    TRACE("(%p, %p, %ld, %I64d)\n", This, buffer, length, position);

    return synth_render(This, buffer, length, position, NULL); /* WINESKIN */
}

static HRESULT WINAPI synth_SetChannelPriority(IDirectMusicSynth8 *iface,
        DWORD channel_group, DWORD channel, DWORD priority)
{
    /* struct synth *This = impl_from_IDirectMusicSynth8(iface); */

    /* Silenced because of too many messages - 1000 groups * 16 channels ;=) */
    /* FIXME("(%p)->(%ld, %ld, %ld): stub\n", This, channel_group, channel, priority); */

    return S_OK;
}

static HRESULT WINAPI synth_GetChannelPriority(IDirectMusicSynth8 *iface,
        DWORD channel_group, DWORD channel, DWORD *priority)
{
    struct synth *This = impl_from_IDirectMusicSynth8(iface);

    FIXME("(%p, %ld, %ld, %p): stub\n", This, channel_group, channel, priority);

    return S_OK;
}

static HRESULT WINAPI synth_GetFormat(IDirectMusicSynth8 *iface,
        WAVEFORMATEX *format, DWORD *size)
{
    struct synth *This = impl_from_IDirectMusicSynth8(iface);
    WAVEFORMATEX fmt;

    TRACE("(%p, %p, %p)\n", This, format, size);

    if (!size)
        return E_POINTER;
    if (!This->open)
        return DMUS_E_SYNTHNOTCONFIGURED;

    if (format) {
        fmt.wFormatTag = WAVE_FORMAT_PCM;
        fmt.nChannels = This->params.dwAudioChannels;
        fmt.nSamplesPerSec = This->params.dwSampleRate;
        fmt.wBitsPerSample = 16;
        fmt.nBlockAlign = This->params.dwAudioChannels * fmt.wBitsPerSample / 8;
        fmt.nAvgBytesPerSec = This->params.dwSampleRate * fmt.nBlockAlign;
        fmt.cbSize = 0;
        memcpy(format, &fmt, min(*size, sizeof(fmt)));
    }
    *size = sizeof(fmt);

    return S_OK;
}

static HRESULT WINAPI synth_GetAppend(IDirectMusicSynth8 *iface, DWORD *append)
{
    TRACE("(%p)->(%p)\n", iface, append);

    /* We don't need extra space at the end of buffers passed to us for now */
    *append = 0;

    return S_OK;
}

/* WINESKIN: a voice of a downloaded wave starts on a channel at a time: see synth_wave_noteon() */
static HRESULT WINAPI synth_PlayVoice(IDirectMusicSynth8 *iface,
        REFERENCE_TIME ref_time, DWORD voice_id, DWORD channel_group, DWORD channel, DWORD dwDLId,
        LONG prPitch, LONG vrVolume, SAMPLE_TIME stVoiceStart, SAMPLE_TIME stLoopStart,
        SAMPLE_TIME stLoopEnd)
{
    struct synth *This = impl_from_IDirectMusicSynth8(iface);
    struct event *event;
    LONGLONG position;
    struct wave *wave;
    HRESULT hr;

    TRACE("(%p, 0x%s, %ld, %ld, %ld, %ld, %li, %li, 0x%s, 0x%s, 0x%s)\n",
          This, wine_dbgstr_longlong(ref_time), voice_id, channel_group, channel, dwDLId, prPitch, vrVolume,
          wine_dbgstr_longlong(stVoiceStart), wine_dbgstr_longlong(stLoopStart), wine_dbgstr_longlong(stLoopEnd));

    if (!This->open) return DMUS_E_SYNTHNOTCONFIGURED;
    if (!This->sink) return DMUS_E_NOSYNTHSINK;
    if (channel >= GROUP_CHANNELS) return E_INVALIDARG;
    if (FAILED(hr = IDirectMusicSynthSink_RefTimeToSample(This->sink, ref_time, &position))) return hr;
    if (FAILED(hr = synth_prepare_unit(This, channel_group))) return hr;
    if (!(wave = synth_find_wave_from_id(This, dwDLId))) return DMUS_E_NOT_DOWNLOADED_TO_PORT;

    if (!(event = calloc(1, sizeof(*event) + 3)))
    {
        wave_release(wave);
        return E_OUTOFMEMORY;
    }
    event->time = ref_time;
    event->position = position;
    event->group = channel_group;
    event->type = EVENT_VOICE_PLAY;
    event->voice.id = voice_id;
    event->voice.channel = channel;
    event->voice.wave = wave;
    event->voice.pitch = prPitch;
    event->voice.volume = vrVolume;
    event->voice.start = stVoiceStart;
    event->voice.loop_start = stLoopStart;
    event->voice.loop_end = stLoopEnd;
    synth_queue_event(This, event);

    return S_OK;
}

/* WINESKIN: a wave voice stops at a time, with its release */
static HRESULT WINAPI synth_StopVoice(IDirectMusicSynth8 *iface,
        REFERENCE_TIME ref_time, DWORD voice_id)
{
    struct synth *This = impl_from_IDirectMusicSynth8(iface);
    struct event *event;
    LONGLONG position;
    HRESULT hr;

    TRACE("(%p, 0x%s, %ld)\n", This, wine_dbgstr_longlong(ref_time), voice_id);

    if (!This->open) return DMUS_E_SYNTHNOTCONFIGURED;
    if (!This->sink) return DMUS_E_NOSYNTHSINK;
    if (FAILED(hr = IDirectMusicSynthSink_RefTimeToSample(This->sink, ref_time, &position))) return hr;

    if (!(event = calloc(1, sizeof(*event) + 3))) return E_OUTOFMEMORY;
    event->time = ref_time;
    event->position = position;
    event->type = EVENT_VOICE_STOP;
    event->voice.id = voice_id;
    synth_queue_event(This, event);

    return S_OK;
}

static HRESULT WINAPI synth_GetVoiceState(IDirectMusicSynth8 *iface,
        DWORD dwVoice[], DWORD cbVoice, DMUS_VOICE_STATE dwVoiceState[])
{
    struct synth *This = impl_from_IDirectMusicSynth8(iface);

    FIXME("(%p, %p, %ld, %p): stub\n", This, dwVoice, cbVoice, dwVoiceState);

    return S_OK;
}

static HRESULT WINAPI synth_Refresh(IDirectMusicSynth8 *iface, DWORD download_id,
        DWORD flags)
{
    struct synth *This = impl_from_IDirectMusicSynth8(iface);

    FIXME("(%p, %ld, %ld): stub\n", This, download_id, flags);

    return S_OK;
}

/* WINESKIN: see MAX_OUTPUTS. A channel's buses take the output that has the same buses, whose voices sound again if no
 * channel used it, or else one no channel uses: of those, the one freed longest ago, as its voices may still sound. */
static HRESULT WINAPI synth_AssignChannelToBuses(IDirectMusicSynth8 *iface,
        DWORD channel_group, DWORD channel, DWORD *pdwBuses, DWORD cBuses)
{
    struct synth *This = impl_from_IDirectMusicSynth8(iface);
    UINT i, index = 0, old, next;

    TRACE("(%p, %ld, %ld, %p, %ld)\n", This, channel_group, channel, pdwBuses, cBuses);

    if (channel_group) channel_group--;
    if (channel_group >= MAX_GROUPS || channel >= GROUP_CHANNELS || cBuses > WINE_DMUS_MAX_CHANNEL_BUSES
            || (cBuses && !pdwBuses))
        return E_INVALIDARG;

    EnterCriticalSection(&This->cs);

    old = This->channel_outputs[channel_group][channel];
    for (i = 1; cBuses && !index && i < MAX_OUTPUTS; i++)
    {
        struct output *output = &This->outputs[i];
        if (output->bus_count == cBuses && !memcmp(output->buses, pdwBuses, cBuses * sizeof(*pdwBuses)))
            index = i;
    }
    for (i = 0; cBuses && !index && i < MAX_OUTPUTS - 1; i++)
    {
        next = 1 + (This->last_output + i) % (MAX_OUTPUTS - 1);
        if (This->outputs[next].channels) continue;
        This->outputs[next].bus_count = cBuses;
        memcpy(This->outputs[next].buses, pdwBuses, cBuses * sizeof(*pdwBuses));
        This->last_output = index = next;
    }
    if (cBuses && !index)
        WARN("No output left for channel group %lu channel %lu, it renders to the synthesizer's samples\n",
                channel_group + 1, channel);

    if (old) This->outputs[old].channels--;
    if (index) This->outputs[index].channels++;
    This->channel_outputs[channel_group][channel] = index;

    LeaveCriticalSection(&This->cs);

    return S_OK;
}

static const IDirectMusicSynth8Vtbl synth_vtbl =
{
	synth_QueryInterface,
	synth_AddRef,
	synth_Release,
	synth_Open,
	synth_Close,
	synth_SetNumChannelGroups,
	synth_Download,
	synth_Unload,
	synth_PlayBuffer,
	synth_GetRunningStats,
	synth_GetPortCaps,
	synth_SetMasterClock,
	synth_GetLatencyClock,
	synth_Activate,
	synth_SetSynthSink,
	synth_Render,
	synth_SetChannelPriority,
	synth_GetChannelPriority,
	synth_GetFormat,
	synth_GetAppend,
	synth_PlayVoice,
	synth_StopVoice,
	synth_GetVoiceState,
	synth_Refresh,
	synth_AssignChannelToBuses,
};

/* WINESKIN: see dmsynth_private.h */
HRESULT synth_render_buses(IDirectMusicSynth *iface, short *buffer, DWORD length, LONGLONG position,
        UINT count, const DWORD *buses, float **data)
{
    struct render_buses render;
    struct synth *This;
    UINT i;

    if (!iface || iface->lpVtbl != (const IDirectMusicSynthVtbl *)&synth_vtbl) return E_NOTIMPL;
    This = impl_from_IDirectMusicSynth8((IDirectMusicSynth8 *)iface);

    TRACE("(%p, %p, %ld, %I64d, %u, %p, %p)\n", This, buffer, length, position, count, buses, data);

    render.count = min(count, WINE_DMUS_MAX_SINK_BUSES);
    render.buses = buses;
    for (i = 0; i < 2 * render.count; i++)
    {
        render.data[i] = data[i];
        memset(data[i], 0, length * sizeof(float));
    }

    return synth_render(This, buffer, length, position, &render);
}

static inline struct synth *impl_from_IKsControl(IKsControl *iface)
{
    return CONTAINING_RECORD(iface, struct synth, IKsControl_iface);
}

static HRESULT WINAPI synth_control_QueryInterface(IKsControl* iface, REFIID riid, LPVOID *ppobj)
{
    struct synth *This = impl_from_IKsControl(iface);

    return synth_QueryInterface(&This->IDirectMusicSynth8_iface, riid, ppobj);
}

static ULONG WINAPI synth_control_AddRef(IKsControl* iface)
{
    struct synth *This = impl_from_IKsControl(iface);

    return synth_AddRef(&This->IDirectMusicSynth8_iface);
}

static ULONG WINAPI synth_control_Release(IKsControl* iface)
{
    struct synth *This = impl_from_IKsControl(iface);

    return synth_Release(&This->IDirectMusicSynth8_iface);
}

static HRESULT WINAPI synth_control_KsProperty(IKsControl* iface, PKSPROPERTY Property,
        ULONG PropertyLength, LPVOID PropertyData, ULONG DataLength, ULONG* BytesReturned)
{
    struct synth *This = impl_from_IKsControl(iface);

    TRACE("(%p, %p, %lu, %p, %lu, %p)\n", iface, Property, PropertyLength, PropertyData, DataLength, BytesReturned);

    TRACE("Property = %s - %lu - %lu\n", debugstr_guid(&Property->Set), Property->Id, Property->Flags);

    if (Property->Flags == KSPROPERTY_TYPE_SET)
    {
        if (DataLength < sizeof(LONG))
            return E_NOT_SUFFICIENT_BUFFER;

        if (IsEqualGUID(&Property->Set, &GUID_DMUS_PROP_Volume))
        {
            LONG volume = max(DMUS_VOLUME_MIN, min(DMUS_VOLUME_MAX, *(LONG*)PropertyData));

            if (Property->Id == 0)
            {
                EnterCriticalSection(&This->cs);
                This->volume0 = volume;
                This->volume_changed = TRUE; /* WINESKIN */
                LeaveCriticalSection(&This->cs);
            }
            else if (Property->Id == 1)
            {
                EnterCriticalSection(&This->cs);
                This->volume1 = volume;
                This->volume_changed = TRUE; /* WINESKIN */
                LeaveCriticalSection(&This->cs);
            }
            else
                return DMUS_E_UNKNOWN_PROPERTY;
        }
        else if (IsEqualGUID(&Property->Set, &GUID_WINE_DMUS_PROP_BusBuffer)) /* WINESKIN */
        {
            if (DataLength < sizeof(struct wine_dmus_bus_buffer)) return E_NOT_SUFFICIENT_BUFFER;
            if (Property->Id > 1) return DMUS_E_UNKNOWN_PROPERTY;
            EnterCriticalSection(&This->cs);
            synth_set_bus_functions(This, PropertyData, !Property->Id);
            LeaveCriticalSection(&This->cs);
        }
        else
        {
            FIXME("Unknown property %s\n", debugstr_guid(&Property->Set));
        }

        return S_OK;
    }

    if (Property->Flags != KSPROPERTY_TYPE_GET)
    {
        FIXME("Property flags %lu not yet supported\n", Property->Flags);
        return S_FALSE;
    }

    if (DataLength <  sizeof(DWORD))
        return E_NOT_SUFFICIENT_BUFFER;

    if (IsEqualGUID(&Property->Set, &GUID_DMUS_PROP_INSTRUMENT2))
    {
        *(DWORD*)PropertyData = TRUE;
        *BytesReturned = sizeof(DWORD);
    }
    else if (IsEqualGUID(&Property->Set, &GUID_DMUS_PROP_DLS2))
    {
        *(DWORD*)PropertyData = TRUE;
        *BytesReturned = sizeof(DWORD);
    }
    else if (IsEqualGUID(&Property->Set, &GUID_DMUS_PROP_GM_Hardware))
    {
        *(DWORD*)PropertyData = FALSE;
        *BytesReturned = sizeof(DWORD);
    }
    else if (IsEqualGUID(&Property->Set, &GUID_DMUS_PROP_GS_Hardware))
    {
        *(DWORD*)PropertyData = FALSE;
        *BytesReturned = sizeof(DWORD);
    }
    else if (IsEqualGUID(&Property->Set, &GUID_DMUS_PROP_XG_Hardware))
    {
        *(DWORD*)PropertyData = FALSE;
        *BytesReturned = sizeof(DWORD);
    }
    else if (IsEqualGUID(&Property->Set, &GUID_DMUS_PROP_Volume))
    {
        if (Property->Id >= 2)
            return DMUS_E_UNKNOWN_PROPERTY;
        return DMUS_E_GET_UNSUPPORTED;
    }
    else
    {
        FIXME("Unknown property %s\n", debugstr_guid(&Property->Set));
        *(DWORD*)PropertyData = FALSE;
        *BytesReturned = sizeof(DWORD);
    }

    return S_OK;
}

static HRESULT WINAPI synth_control_KsMethod(IKsControl* iface, PKSMETHOD Method,
        ULONG MethodLength, LPVOID MethodData, ULONG DataLength, ULONG* BytesReturned)
{
    FIXME("(%p, %p, %lu, %p, %lu, %p): stub\n", iface, Method, MethodLength, MethodData, DataLength, BytesReturned);

    return E_NOTIMPL;
}

static HRESULT WINAPI synth_control_KsEvent(IKsControl* iface, PKSEVENT Event,
        ULONG EventLength, LPVOID EventData, ULONG DataLength, ULONG* BytesReturned)
{
    FIXME("(%p, %p, %lu, %p, %lu, %p): stub\n", iface, Event, EventLength, EventData, DataLength, BytesReturned);

    return E_NOTIMPL;
}


static const IKsControlVtbl synth_control_vtbl =
{
    synth_control_QueryInterface,
    synth_control_AddRef,
    synth_control_Release,
    synth_control_KsProperty,
    synth_control_KsMethod,
    synth_control_KsEvent,
};

static const char *synth_preset_get_name(fluid_preset_t *fluid_preset)
{
    return "DirectMusicSynth";
}

static int synth_preset_get_bank(fluid_preset_t *fluid_preset)
{
    TRACE("(%p)\n", fluid_preset);
    return 0;
}

static int synth_preset_get_num(fluid_preset_t *fluid_preset)
{
    struct preset *preset = fluid_preset_get_data(fluid_preset);

    TRACE("(%p)\n", fluid_preset);

    return preset->patch;
}

static BOOL gen_from_connection(const CONNECTION *conn, UINT *gen)
{
    switch (conn->usDestination)
    {
    case CONN_DST_FILTER_CUTOFF: *gen = GEN_FILTERFC; return TRUE;
    case CONN_DST_FILTER_Q: *gen = GEN_FILTERQ; return TRUE;
    case CONN_DST_CHORUS: *gen = GEN_CHORUSSEND; return TRUE;
    case CONN_DST_REVERB: *gen = GEN_REVERBSEND; return TRUE;
    case CONN_DST_PAN: *gen = GEN_PAN; return TRUE;
    case CONN_DST_LFO_STARTDELAY: *gen = GEN_MODLFODELAY; return TRUE;
    case CONN_DST_LFO_FREQUENCY: *gen = GEN_MODLFOFREQ; return TRUE;
    case CONN_DST_VIB_STARTDELAY: *gen = GEN_VIBLFODELAY; return TRUE;
    case CONN_DST_VIB_FREQUENCY: *gen = GEN_VIBLFOFREQ; return TRUE;
    case CONN_DST_EG2_DELAYTIME: *gen = GEN_MODENVDELAY; return TRUE;
    case CONN_DST_EG2_ATTACKTIME: *gen = GEN_MODENVATTACK; return TRUE;
    case CONN_DST_EG2_HOLDTIME: *gen = GEN_MODENVHOLD; return TRUE;
    case CONN_DST_EG2_DECAYTIME: *gen = GEN_MODENVDECAY; return TRUE;
    case CONN_DST_EG2_SUSTAINLEVEL: *gen = GEN_MODENVSUSTAIN; return TRUE;
    case CONN_DST_EG2_RELEASETIME: *gen = GEN_MODENVRELEASE; return TRUE;
    case CONN_DST_EG1_DELAYTIME: *gen = GEN_VOLENVDELAY; return TRUE;
    case CONN_DST_EG1_ATTACKTIME: *gen = GEN_VOLENVATTACK; return TRUE;
    case CONN_DST_EG1_HOLDTIME: *gen = GEN_VOLENVHOLD; return TRUE;
    case CONN_DST_EG1_DECAYTIME: *gen = GEN_VOLENVDECAY; return TRUE;
    case CONN_DST_EG1_SUSTAINLEVEL: *gen = GEN_VOLENVSUSTAIN; return TRUE;
    case CONN_DST_EG1_RELEASETIME: *gen = GEN_VOLENVRELEASE; return TRUE;
    case CONN_DST_EG1_SHUTDOWNTIME: return FALSE;
    case CONN_DST_GAIN: *gen = GEN_ATTENUATION; return TRUE;
    case CONN_DST_PITCH: *gen = GEN_PITCH; return TRUE;
    default: FIXME("Unsupported connection %s\n", debugstr_connection(conn)); return FALSE;
    }
}

static BOOL set_gen_from_connection(fluid_voice_t *fluid_voice, const CONNECTION *conn)
{
    double value;
    UINT gen;

    if (conn->usControl != CONN_SRC_NONE) return FALSE;
    if (conn->usTransform != CONN_TRN_NONE)
    {
        if (conn->usTransform != CONN_TRANSFORM(CONN_TRN_BIPOLAR, CONN_TRN_NONE, CONN_TRN_NONE)) return FALSE;
        if (conn->usSource != CONN_SRC_LFO && conn->usSource != CONN_SRC_VIBRATO) return FALSE;
    }

    if (conn->usSource == CONN_SRC_NONE)
    {
        if (!gen_from_connection(conn, &gen)) return FALSE;
    }
    else if (conn->usSource == CONN_SRC_LFO)
    {
        switch (conn->usDestination)
        {
        case CONN_DST_PITCH: gen = GEN_MODLFOTOPITCH; break;
        case CONN_DST_FILTER_CUTOFF: gen = GEN_MODLFOTOFILTERFC; break;
        case CONN_DST_GAIN: gen = GEN_MODLFOTOVOL; break;
        default: return FALSE;
        }
    }
    else if (conn->usSource == CONN_SRC_EG2)
    {
        switch (conn->usDestination)
        {
        case CONN_DST_PITCH: gen = GEN_MODENVTOPITCH; break;
        case CONN_DST_FILTER_CUTOFF: gen = GEN_MODENVTOFILTERFC; break;
        default: return FALSE;
        }
    }
    else if (conn->usSource == CONN_SRC_VIBRATO)
    {
        switch (conn->usDestination)
        {
        case CONN_DST_PITCH: gen = GEN_VIBLFOTOPITCH; break;
        default: return FALSE;
        }
    }
    else
    {
        return FALSE;
    }

    /* SF2 / FluidSynth "Sustain Level" meaning is reversed */
    if (gen == GEN_MODENVSUSTAIN || gen == GEN_VOLENVSUSTAIN) value = 1000 - conn->lScale / 65536.;
    /* FIXME: SF2 and FluidSynth use 1200 * log2(f / 8.176) for absolute freqs,
     * whereas DLS2 uses (1200 * log2(f / 440.) + 6900) * 65536. The values
     * are very close but not strictly identical and we may need a conversion.
     */
    else if (conn->lScale == 0x80000000) value = -32768;
    else value = conn->lScale / 65536.;
    fluid_voice_gen_set(fluid_voice, gen, value);

    return TRUE;
}

static BOOL mod_from_connection(USHORT source, USHORT transform, UINT *fluid_source, UINT *fluid_flags)
{
    UINT flags = FLUID_MOD_GC;
    if (source >= CONN_SRC_CC && source <= CONN_SRC_CC + 0x7f)
    {
        *fluid_source = source - CONN_SRC_CC;
        flags = FLUID_MOD_CC;
    }
    else switch (source)
    {
    case CONN_SRC_NONE: *fluid_source = FLUID_MOD_NONE; break;
    case CONN_SRC_KEYONVELOCITY: *fluid_source = FLUID_MOD_VELOCITY; break;
    case CONN_SRC_KEYNUMBER: *fluid_source = FLUID_MOD_KEY; break;
    case CONN_SRC_PITCHWHEEL: *fluid_source = FLUID_MOD_PITCHWHEEL; break;
    case CONN_SRC_POLYPRESSURE: *fluid_source = FLUID_MOD_KEYPRESSURE; break;
    case CONN_SRC_CHANNELPRESSURE: *fluid_source = FLUID_MOD_CHANNELPRESSURE; break;
    case CONN_SRC_RPN0: *fluid_source = FLUID_MOD_PITCHWHEELSENS; break;
    default: return FALSE;
    }

    if (transform & CONN_TRN_INVERT) flags |= FLUID_MOD_NEGATIVE;
    if (transform & CONN_TRN_BIPOLAR) flags |= FLUID_MOD_BIPOLAR;
    switch (transform & CONN_TRN_SWITCH)
    {
    case CONN_TRN_NONE: flags |= FLUID_MOD_LINEAR; break;
    case CONN_TRN_CONCAVE: flags |= FLUID_MOD_CONCAVE; break;
    case CONN_TRN_CONVEX: flags |= FLUID_MOD_CONVEX; break;
    case CONN_TRN_SWITCH: flags |= FLUID_MOD_SWITCH; break;
    }

    *fluid_flags = flags;
    return TRUE;
}

static void add_mod_from_connection(fluid_voice_t *fluid_voice, const CONNECTION *conn)
{
    UINT src1 = FLUID_MOD_NONE, flags1 = 0, src2 = FLUID_MOD_NONE, flags2 = 0;
    fluid_mod_t *mod;
    UINT gen = -1;
    double value;

    switch (MAKELONG(conn->usSource, conn->usDestination))
    {
    case MAKELONG(CONN_SRC_LFO, CONN_DST_PITCH): gen = GEN_MODLFOTOPITCH; break;
    case MAKELONG(CONN_SRC_VIBRATO, CONN_DST_PITCH): gen = GEN_VIBLFOTOPITCH; break;
    case MAKELONG(CONN_SRC_EG2, CONN_DST_PITCH): gen = GEN_MODENVTOPITCH; break;
    case MAKELONG(CONN_SRC_LFO, CONN_DST_FILTER_CUTOFF): gen = GEN_MODLFOTOFILTERFC; break;
    case MAKELONG(CONN_SRC_EG2, CONN_DST_FILTER_CUTOFF): gen = GEN_MODENVTOFILTERFC; break;
    case MAKELONG(CONN_SRC_LFO, CONN_DST_GAIN): gen = GEN_MODLFOTOVOL; break;
    }

    if (conn->usControl != CONN_SRC_NONE && gen != -1)
    {
        if (!mod_from_connection(conn->usControl, (conn->usTransform >> 4) & 0x3f, &src1, &flags1))
            return;
    }
    else
    {
        if (!mod_from_connection(conn->usSource, (conn->usTransform >> 10) & 0x3f, &src1, &flags1))
            return;
        if (!mod_from_connection(conn->usControl, (conn->usTransform >> 4) & 0x3f, &src2, &flags2))
            return;
    }

    if (gen == -1 && !gen_from_connection(conn, &gen)) return;

    if (!(mod = new_fluid_mod())) return;
    fluid_mod_set_source1(mod, src1, flags1);
    fluid_mod_set_source2(mod, src2, flags2);
    fluid_mod_set_dest(mod, gen);

    /* SF2 / FluidSynth "Sustain Level" meaning is reversed */
    if (gen == GEN_MODENVSUSTAIN || gen == GEN_VOLENVSUSTAIN) value = -conn->lScale / 65536.;
    /* FIXME: SF2 and FluidSynth use 1200 * log2(f / 8.176) for absolute freqs,
     * whereas DLS2 uses (1200 * log2(f / 440.) + 6900) * 65536. The values
     * are very close but not strictly identical and we may need a conversion.
     */
    else if (gen == GEN_MODLFOTOVOL && src1 == FLUID_MOD_CHANNELPRESSURE) value = conn->lScale / 655360.;
    else if (conn->lScale == 0x80000000) value = -32768;
    else value = conn->lScale / 65536.;
    fluid_mod_set_amount(mod, value);

    fluid_voice_add_mod(fluid_voice, mod, FLUID_VOICE_OVERWRITE);
    delete_fluid_mod(mod);
}

static void add_voice_connections(fluid_voice_t *fluid_voice, const CONNECTIONLIST *list,
        const CONNECTION *connections)
{
    UINT i;

    for (i = 0; i < list->cConnections; i++)
    {
        const CONNECTION *conn = connections + i;

        if (set_gen_from_connection(fluid_voice, conn)) continue;

        add_mod_from_connection(fluid_voice, conn);
    }
}

/* WINESKIN: native keeps its own concave key-on velocity to gain curve whatever an instrument's
 * articulation says (tests/dmsynth.c, "velocity -> gain"). macOS's DLS collection states that
 * connection in its DLS level 1 articulations (-96 dB, concave), which as a FluidSynth modulator
 * would be a linear gain boost: every note at the voice gain limit and the mix clipping. */
static void add_downloaded_voice_connections(fluid_voice_t *fluid_voice, const CONNECTIONLIST *list,
        const CONNECTION *connections)
{
    UINT i;

    for (i = 0; i < list->cConnections; i++)
    {
        const CONNECTION *conn = connections + i;

        if (conn->usSource == CONN_SRC_KEYONVELOCITY && conn->usControl == CONN_SRC_NONE
                && conn->usDestination == CONN_DST_GAIN)
            continue;

        if (set_gen_from_connection(fluid_voice, conn)) continue;

        add_mod_from_connection(fluid_voice, conn);
    }
}

static void set_default_voice_connections(fluid_voice_t *fluid_voice)
{
    const CONNECTION connections[] =
    {
#define ABS_PITCH_HZ(f) (LONG)((1200 * log2((f) / 440.) + 6900) * 65536)
#define ABS_TIME_MS(x) ((x) ? (LONG)(1200 * log2((x) / 1000.) * 65536) : 0x80000000)
#define REL_PITCH_CTS(x) ((x) * 65536)
#define REL_GAIN_DB(x) ((-x) * 10 * 65536)

        /* Modulator LFO */
        {.usDestination = CONN_DST_LFO_FREQUENCY, .lScale = ABS_PITCH_HZ(5)},
        {.usDestination = CONN_DST_LFO_STARTDELAY, .lScale = ABS_TIME_MS(10)},

        /* Vibrato LFO */
        {.usDestination = CONN_DST_VIB_FREQUENCY, .lScale = ABS_PITCH_HZ(5)},
        {.usDestination = CONN_DST_VIB_STARTDELAY, .lScale = ABS_TIME_MS(10)},
        /* Vol EG */
        {.usDestination = CONN_DST_EG1_DELAYTIME, .lScale = ABS_TIME_MS(0)},
        {.usDestination = CONN_DST_EG1_ATTACKTIME, .lScale = ABS_TIME_MS(0)},
        {.usDestination = CONN_DST_EG1_HOLDTIME, .lScale = ABS_TIME_MS(0)},
        {.usDestination = CONN_DST_EG1_DECAYTIME, .lScale = ABS_TIME_MS(0)},
        {.usDestination = CONN_DST_EG1_SUSTAINLEVEL, .lScale = 1000 * 65536},
        {.usDestination = CONN_DST_EG1_RELEASETIME, .lScale = ABS_TIME_MS(0)},
        {.usDestination = CONN_DST_EG1_SHUTDOWNTIME, .lScale = ABS_TIME_MS(15)},
        {.usSource = CONN_SRC_KEYONVELOCITY, .usDestination = CONN_DST_EG1_ATTACKTIME, .lScale = 0},
        {.usSource = CONN_SRC_KEYNUMBER, .usDestination = CONN_DST_EG1_DECAYTIME, .lScale = 0},
        {.usSource = CONN_SRC_KEYNUMBER, .usDestination = CONN_DST_EG1_HOLDTIME, .lScale = 0},

        /* Modulator EG */
        {.usDestination = CONN_DST_EG2_DELAYTIME, .lScale = ABS_TIME_MS(0)},
        {.usDestination = CONN_DST_EG2_ATTACKTIME, .lScale = ABS_TIME_MS(0)},
        {.usDestination = CONN_DST_EG2_HOLDTIME, .lScale = ABS_TIME_MS(0)},
        {.usDestination = CONN_DST_EG2_DECAYTIME, .lScale = ABS_TIME_MS(0)},
        {.usDestination = CONN_DST_EG2_SUSTAINLEVEL, .lScale = 1000 * 65536},
        {.usDestination = CONN_DST_EG2_RELEASETIME, .lScale = ABS_TIME_MS(0)},
        {.usSource = CONN_SRC_KEYONVELOCITY, .usDestination = CONN_DST_EG2_ATTACKTIME, .lScale = 0},
        {.usSource = CONN_SRC_KEYNUMBER, .usDestination = CONN_DST_EG2_DECAYTIME, .lScale = 0},
        {.usSource = CONN_SRC_KEYNUMBER, .usDestination = CONN_DST_EG2_HOLDTIME, .lScale = 0},

        /* Key number generator */
        /* FIXME: This doesn't seem to be supported by FluidSynth, there's also no MIDINOTE source */
        /* {.usSource = CONN_SRC_MIDINOTE?, .usDestination = CONN_DST_KEYNUMBER, .lScale = REL_PITCH_CTS(12800)}, */
        {
            .usSource = CONN_SRC_RPN2, .usDestination = CONN_DST_KEYNUMBER, .lScale = REL_PITCH_CTS(6400),
            .usTransform = CONN_TRANSFORM(CONN_TRN_BIPOLAR, CONN_TRN_NONE, CONN_TRN_NONE),
        },

        /* Filter */
        {.usDestination = CONN_DST_FILTER_CUTOFF, .lScale = 0x7fffffff},
        {.usDestination = CONN_DST_FILTER_Q, .lScale = 0},
        {
            .usSource = CONN_SRC_LFO, .usDestination = CONN_DST_FILTER_CUTOFF, .lScale = 0,
            .usTransform = CONN_TRANSFORM(CONN_TRN_BIPOLAR, CONN_TRN_NONE, CONN_TRN_NONE),
        },
        {
            .usSource = CONN_SRC_LFO, .usControl = CONN_SRC_CC1, .usDestination = CONN_DST_FILTER_CUTOFF, .lScale = 0,
            .usTransform = CONN_TRANSFORM(CONN_TRN_BIPOLAR, CONN_TRN_NONE, CONN_TRN_NONE),
        },
        {
            .usSource = CONN_SRC_LFO, .usControl = CONN_SRC_CHANNELPRESSURE, .usDestination = CONN_DST_FILTER_CUTOFF, .lScale = 0,
            .usTransform = CONN_TRANSFORM(CONN_TRN_BIPOLAR, CONN_TRN_NONE, CONN_TRN_NONE),
        },
        {.usSource = CONN_SRC_EG2, .usDestination = CONN_DST_FILTER_CUTOFF, .lScale = 0},
        {.usSource = CONN_SRC_KEYONVELOCITY, .usDestination = CONN_DST_FILTER_CUTOFF, .lScale = 0},
        {.usSource = CONN_SRC_KEYNUMBER, .usDestination = CONN_DST_FILTER_CUTOFF, .lScale = 0},

        /* Gain */
        {
            .usSource = CONN_SRC_LFO, .usDestination = CONN_DST_GAIN, .lScale = REL_GAIN_DB(0),
            .usTransform = CONN_TRANSFORM(CONN_TRN_BIPOLAR, CONN_TRN_NONE, CONN_TRN_NONE),
        },
        {
            .usSource = CONN_SRC_LFO, .usControl = CONN_SRC_CC1, .usDestination = CONN_DST_GAIN, .lScale = REL_GAIN_DB(0),
            .usTransform = CONN_TRANSFORM(CONN_TRN_BIPOLAR, CONN_TRN_NONE, CONN_TRN_NONE),
        },
        {
            .usSource = CONN_SRC_LFO, .usControl = CONN_SRC_CHANNELPRESSURE, .usDestination = CONN_DST_GAIN, .lScale = REL_GAIN_DB(0),
            .usTransform = CONN_TRANSFORM(CONN_TRN_BIPOLAR, CONN_TRN_NONE, CONN_TRN_NONE),
        },
        {
            .usSource = CONN_SRC_KEYONVELOCITY, .usDestination = CONN_DST_GAIN, .lScale = REL_GAIN_DB(-96),
            .usTransform = CONN_TRANSFORM(CONN_TRN_CONCAVE | CONN_TRN_INVERT, CONN_TRN_NONE, CONN_TRN_NONE),
        },
        {
            .usSource = CONN_SRC_CC7, .usDestination = CONN_DST_GAIN, .lScale = REL_GAIN_DB(-96),
            .usTransform = CONN_TRANSFORM(CONN_TRN_CONCAVE | CONN_TRN_INVERT, CONN_TRN_NONE, CONN_TRN_NONE),
        },
        {
            .usSource = CONN_SRC_CC11, .usDestination = CONN_DST_GAIN, .lScale = REL_GAIN_DB(-96),
            .usTransform = CONN_TRANSFORM(CONN_TRN_CONCAVE | CONN_TRN_INVERT, CONN_TRN_NONE, CONN_TRN_NONE),
        },

        /* Pitch */
        {.usDestination = CONN_DST_PITCH, .lScale = REL_PITCH_CTS(0)},
        {
            .usSource = CONN_SRC_PITCHWHEEL, .usControl = CONN_SRC_RPN0, .usDestination = CONN_DST_PITCH, .lScale = REL_PITCH_CTS(12800),
            .usTransform = CONN_TRANSFORM(CONN_TRN_BIPOLAR, CONN_TRN_NONE, CONN_TRN_NONE),
        },
        /* FIXME: key to pitch default should be 12800 but FluidSynth GEN_PITCH modulator doesn't work as expected */
        {.usSource = CONN_SRC_KEYNUMBER, .usDestination = CONN_DST_PITCH, .lScale = REL_PITCH_CTS(0)},
        {
            .usSource = CONN_SRC_RPN1, .usDestination = CONN_DST_PITCH, .lScale = REL_PITCH_CTS(100),
            .usTransform = CONN_TRANSFORM(CONN_TRN_BIPOLAR, CONN_TRN_NONE, CONN_TRN_NONE),
        },
        {
            .usSource = CONN_SRC_VIBRATO, .usDestination = CONN_DST_PITCH, .lScale = REL_PITCH_CTS(0),
            .usTransform = CONN_TRANSFORM(CONN_TRN_BIPOLAR, CONN_TRN_NONE, CONN_TRN_NONE),
        },
        {
            .usSource = CONN_SRC_VIBRATO, .usControl = CONN_SRC_CC1, .usDestination = CONN_DST_PITCH, .lScale = REL_PITCH_CTS(0),
            .usTransform = CONN_TRANSFORM(CONN_TRN_BIPOLAR, CONN_TRN_NONE, CONN_TRN_NONE),
        },
        {
            .usSource = CONN_SRC_VIBRATO, .usControl = CONN_SRC_CHANNELPRESSURE, .usDestination = CONN_DST_PITCH, .lScale = REL_PITCH_CTS(0),
            .usTransform = CONN_TRANSFORM(CONN_TRN_BIPOLAR, CONN_TRN_NONE, CONN_TRN_NONE),
        },
        {
            .usSource = CONN_SRC_LFO, .usDestination = CONN_DST_PITCH, .lScale = REL_PITCH_CTS(0),
            .usTransform = CONN_TRANSFORM(CONN_TRN_BIPOLAR, CONN_TRN_NONE, CONN_TRN_NONE),
        },
        {
            .usSource = CONN_SRC_LFO, .usControl = CONN_SRC_CC1, .usDestination = CONN_DST_PITCH, .lScale = REL_PITCH_CTS(0),
            .usTransform = CONN_TRANSFORM(CONN_TRN_BIPOLAR, CONN_TRN_NONE, CONN_TRN_NONE),
        },
        {
            .usSource = CONN_SRC_LFO, .usControl = CONN_SRC_CHANNELPRESSURE, .usDestination = CONN_DST_PITCH, .lScale = REL_PITCH_CTS(0),
            .usTransform = CONN_TRANSFORM(CONN_TRN_BIPOLAR, CONN_TRN_NONE, CONN_TRN_NONE),
        },
        {.usSource = CONN_SRC_EG2, .usDestination = CONN_DST_PITCH, .lScale = REL_PITCH_CTS(0)},

        /* Output */
        {.usDestination = CONN_DST_PAN, .lScale = 0},
        {
            .usSource = CONN_SRC_CC10, .usDestination = CONN_DST_PAN, .lScale = 508 * 65536,
            .usTransform = CONN_TRANSFORM(CONN_TRN_BIPOLAR, CONN_TRN_NONE, CONN_TRN_NONE),
        },
        {.usSource = CONN_SRC_CC91, .usDestination = CONN_DST_REVERB, .lScale = 1000 * 65536},
        {.usDestination = CONN_DST_REVERB, .lScale = 0},
        {.usSource = CONN_SRC_CC93, .usDestination = CONN_DST_CHORUS, .lScale = 1000 * 65536},
        {.usDestination = CONN_DST_CHORUS, .lScale = 0},

#undef ABS_PITCH_HZ
#undef ABS_TIME_MS
#undef REL_PITCH_CTS
#undef REL_GAIN_DB
    };
    CONNECTIONLIST list = {.cbSize = sizeof(CONNECTIONLIST), .cConnections = ARRAY_SIZE(connections)};

    fluid_voice_gen_set(fluid_voice, GEN_KEYNUM, -1.);
    fluid_voice_gen_set(fluid_voice, GEN_VELOCITY, -1.);
    fluid_voice_gen_set(fluid_voice, GEN_SCALETUNE, 100.0);

    add_voice_connections(fluid_voice, &list, connections);
}

/* WINESKIN: the synthesizer keeps the wave of a FluidSynth voice while the voice plays (see synth_render()) */
static BOOL synth_keep_voice_wave(struct synth *synth, fluid_voice_t *fluid_voice, struct wave *wave)
{
    struct voice *voice;

    LIST_FOR_EACH_ENTRY(voice, &synth->voices, struct voice, entry)
    {
        if (voice->fluid_voice == fluid_voice)
        {
            if (voice->wave)
            {
                wave_release(voice->wave);
                voice->wave = NULL;
            }
            break;
        }
    }

    if (&voice->entry == &synth->voices)
    {
        if (!(voice = calloc(1, sizeof(struct voice))))
            return FALSE;
        voice->fluid_voice = fluid_voice;
        list_add_tail(&synth->voices, &voice->entry);
    }

    voice->wave = wave;
    wave_addref(voice->wave);
    return TRUE;
}

static int play_region(struct synth *synth, fluid_synth_t *fluid_synth, struct instrument *instrument,
        struct region *region, int chan, int key, int vel)
{
    struct articulation *articulation;
    fluid_voice_t *fluid_voice;
    fluid_sample_t *fluid_sample;
    struct wave *wave;

    wave = region->wave;

    /* WINESKIN: a region of a wave of two channels plays the one its wave link names, the left unless it names the
       right alone */
    fluid_sample = wave->fluid_sample;
    if (wave->fluid_sample_right && (region->wave_link.ulChannel & (WAVELINK_CHANNEL_LEFT | WAVELINK_CHANNEL_RIGHT))
            == WAVELINK_CHANNEL_RIGHT)
        fluid_sample = wave->fluid_sample_right;

    if (!(fluid_voice = fluid_synth_alloc_voice(fluid_synth, fluid_sample, chan, key, vel)))
    {
        WARN("Failed to allocate FluidSynth voice\n");
        return FLUID_FAILED;
    }

    if (!synth_keep_voice_wave(synth, fluid_voice, wave)) return FLUID_FAILED; /* WINESKIN */

    set_default_voice_connections(fluid_voice);
    if (region->wave_sample.cSampleLoops)
    {
        WLOOP *loop = region->wave_loops;

        if (loop->ulType == WLOOP_TYPE_FORWARD)
            fluid_voice_gen_set(fluid_voice, GEN_SAMPLEMODE, FLUID_LOOP_DURING_RELEASE);
        else if (loop->ulType == WLOOP_TYPE_RELEASE)
            fluid_voice_gen_set(fluid_voice, GEN_SAMPLEMODE, FLUID_LOOP_UNTIL_RELEASE);
        else
            FIXME("Unsupported loop type %lu\n", loop->ulType);

        fluid_voice_gen_set(fluid_voice, GEN_STARTLOOPADDROFS, loop->ulStart);
        fluid_voice_gen_set(fluid_voice, GEN_ENDLOOPADDROFS, loop->ulStart + loop->ulLength);
    }
    fluid_voice_gen_set(fluid_voice, GEN_OVERRIDEROOTKEY, region->wave_sample.usUnityNote);
    fluid_voice_gen_set(fluid_voice, GEN_FINETUNE, region->wave_sample.sFineTune);
    LIST_FOR_EACH_ENTRY(articulation, &instrument->articulations, struct articulation, entry)
        /* add_voice_connections(fluid_voice, &articulation->list, articulation->connections); */
        add_downloaded_voice_connections(fluid_voice, &articulation->list, articulation->connections); /* WINESKIN */
    LIST_FOR_EACH_ENTRY(articulation, &region->articulations, struct articulation, entry)
        /* add_voice_connections(fluid_voice, &articulation->list, articulation->connections); */
        add_downloaded_voice_connections(fluid_voice, &articulation->list, articulation->connections); /* WINESKIN */
    fluid_voice_gen_incr(fluid_voice, GEN_ATTENUATION,
            region->wave_sample.lAttenuation / -65536.);
    /* Unlike FluidSynth, native applies the gain limit after the panning. At
     * least for the center pan we can replicate this by applying a panning
     * attenuation here. */
    fluid_voice_gen_incr(fluid_voice, GEN_ATTENUATION, -CENTER_PAN_GAIN);
    fluid_voice_gen_set(fluid_voice, GEN_EXCLUSIVECLASS, region->group);
    fluid_voice_set_start_delay(fluid_voice, synth->note_delay); /* WINESKIN */
    synth_set_voice_output(synth, fluid_voice, synth->note_output); /* WINESKIN */
    fluid_synth_start_voice(fluid_synth, fluid_voice);

    return FLUID_OK;
}

/* WINESKIN: sets the fine and coarse generators of a sample address offset */
static void set_voice_address(fluid_voice_t *fluid_voice, int fine_gen, int coarse_gen, UINT offset)
{
    fluid_voice_gen_set(fluid_voice, fine_gen, offset % 32768);
    fluid_voice_gen_set(fluid_voice, coarse_gen, offset / 32768);
}

/* WINESKIN: starts the FluidSynth voices of the wave voice being started (synth->voice, see WAVE_VOICE_ID()) */
static int synth_wave_noteon(fluid_preset_t *fluid_preset, fluid_synth_t *fluid_synth, int chan, int key, int vel)
{
    struct synth *synth = fluid_preset_get_data(fluid_preset);
    const struct wave_voice *voice = synth->voice;
    fluid_sample_t *fluid_samples[2];
    fluid_voice_t *fluid_voice;
    UINT i, count;

    TRACE("(%p, %p, %u, %u, %u)\n", fluid_preset, fluid_synth, chan, key, vel);

    if (!voice) return FLUID_FAILED;
    fluid_samples[0] = voice->wave->fluid_sample;
    fluid_samples[1] = voice->wave->fluid_sample_right;
    count = fluid_samples[1] ? 2 : 1;

    for (i = 0; i < count; i++)
    {
        if (!(fluid_voice = fluid_synth_alloc_voice(fluid_synth, fluid_samples[i], chan, WAVE_VOICE_KEY, vel)))
        {
            WARN("Failed to allocate FluidSynth voice\n");
            return FLUID_FAILED;
        }
        if (!synth_keep_voice_wave(synth, fluid_voice, voice->wave)) return FLUID_FAILED;

        set_default_voice_connections(fluid_voice);
        fluid_voice_gen_set(fluid_voice, GEN_KEYNUM, WAVE_VOICE_ROOT_KEY);
        fluid_voice_gen_set(fluid_voice, GEN_OVERRIDEROOTKEY, WAVE_VOICE_ROOT_KEY);
        fluid_voice_gen_set(fluid_voice, GEN_COARSETUNE, voice->pitch / 100);
        fluid_voice_gen_set(fluid_voice, GEN_FINETUNE, voice->pitch % 100);
        set_voice_address(fluid_voice, GEN_STARTADDROFS, GEN_STARTADDRCOARSEOFS,
                min(voice->start, voice->wave->sample_count));
        if (voice->loop_end > voice->loop_start && voice->loop_end <= voice->wave->sample_count)
        {
            fluid_voice_gen_set(fluid_voice, GEN_SAMPLEMODE, FLUID_LOOP_DURING_RELEASE);
            set_voice_address(fluid_voice, GEN_STARTLOOPADDROFS, GEN_STARTLOOPADDRCOARSEOFS, voice->loop_start);
            set_voice_address(fluid_voice, GEN_ENDLOOPADDROFS, GEN_ENDLOOPADDRCOARSEOFS, voice->loop_end);
        }
        if (count == 2) fluid_voice_gen_set(fluid_voice, GEN_PAN, i ? 500. : -500.);
        fluid_voice_gen_incr(fluid_voice, GEN_ATTENUATION, voice->volume / -10.);
        /* see play_region() */
        fluid_voice_gen_incr(fluid_voice, GEN_ATTENUATION, -CENTER_PAN_GAIN);
        fluid_voice_set_start_delay(fluid_voice, synth->note_delay);
        synth_set_voice_output(synth, fluid_voice, synth->note_output);
        fluid_synth_start_voice(fluid_synth, fluid_voice);
        TRACE("voice %lu channel %d output %u: fluid voice %p, attenuation %f cB\n", voice->id, chan,
                synth->note_output, fluid_voice, fluid_voice_gen_get(fluid_voice, GEN_ATTENUATION));
    }

    return FLUID_OK;
}

static const char *synth_wave_preset_get_name(fluid_preset_t *fluid_preset)
{
    return "DirectMusicSynth waves";
}

static int synth_wave_preset_get_number(fluid_preset_t *fluid_preset)
{
    return 0;
}

static void synth_wave_preset_free(fluid_preset_t *fluid_preset)
{
}

static int play_instrument_no_fallback(struct synth *synth, fluid_synth_t *fluid_synth, int chan, int patch, int key,
        int vel, struct instrument **out_instrument, struct region **out_region)
{
    struct instrument *instrument;
    struct region *region;

    *out_instrument = NULL;
    *out_region = NULL;

    LIST_FOR_EACH_ENTRY(instrument, &synth->instruments, struct instrument, entry)
    {
        if (instrument->patch == patch)
            break;
    }

    if (&instrument->entry == &synth->instruments)
        return FLUID_FAILED;

    *out_instrument = instrument;

    LIST_FOR_EACH_ENTRY(region, &instrument->regions, struct region, entry)
    {
        if (key < region->key_range.usLow || key > region->key_range.usHigh) continue;
        if (vel < region->vel_range.usLow || vel > region->vel_range.usHigh) continue;
        *out_region = region;
        if (FLUID_OK != play_region(synth, fluid_synth, instrument, region, chan, key, vel))
            return FLUID_FAILED;
    }

    if (&region->entry == &instrument->regions)
        return FLUID_FAILED;

    return FLUID_OK;
}

static int play_instrument(struct synth *synth, fluid_synth_t *fluid_synth, int chan, int patch, int key, int vel)
{
    struct instrument *instrument;
    struct region *region;
    int result;

    result = play_instrument_no_fallback(synth, fluid_synth, chan, patch, key, vel, &instrument, &region);
    if (!region && (patch & F_INSTRUMENT_DRUMS))
        result = play_instrument_no_fallback(synth, fluid_synth, chan, F_INSTRUMENT_DRUMS, key, vel,
                &instrument, &region);

    if (!instrument)
        WARN("Could not find instrument with patch %#x\n", patch);
    else if (!region)
        WARN("Failed to find instrument matching note / velocity\n");

    return result;
}

static int synth_preset_noteon(fluid_preset_t *fluid_preset, fluid_synth_t *fluid_synth, int chan, int key, int vel)
{
    struct preset *preset = fluid_preset_get_data(fluid_preset);
    struct synth *synth = preset->synth;
    UINT patch;

    TRACE("(%p, %p, %u, %u, %u)\n", fluid_preset, fluid_synth, chan, key, vel);

    EnterCriticalSection(&synth->cs);

    patch = preset->patch;
    patch |= (preset->bank << 8) & 0x007f00;
    patch |= (preset->bank << 9) & 0x7f0000;
    /* WINESKIN: see synth_process_sysex(); XG's drum banks select drums */
    if (synth->note_unit && synth->note_unit->fluid_synth == fluid_synth)
    {
        if (synth->note_unit->drums[chan])
        {
            if (synth->note_unit->group_mode[chan / GROUP_CHANNELS] == MIDI_MODE_XG) patch &= ~0x7f0000;
            patch |= F_INSTRUMENT_DRUMS;
        }
    }
    else if (chan % GROUP_CHANNELS == 9)
        patch |= F_INSTRUMENT_DRUMS;

    if (FLUID_OK != play_instrument(synth, fluid_synth, chan, patch, key, vel))
    {
        LeaveCriticalSection(&synth->cs);
        return FLUID_FAILED;
    }

    LeaveCriticalSection(&synth->cs);

    return FLUID_OK;
}

static void synth_preset_free(fluid_preset_t *fluid_preset)
{
}

static const char *synth_sfont_get_name(fluid_sfont_t *fluid_sfont)
{
    return "DirectMusicSynth";
}

static fluid_preset_t *synth_sfont_get_preset(fluid_sfont_t *fluid_sfont, int bank, int patch)
{
    struct synth *synth = fluid_sfont_get_data(fluid_sfont);
    fluid_preset_t *fluid_preset;
    struct preset *preset;

    TRACE("(%p, %d, %d)\n", fluid_sfont, bank, patch);

    EnterCriticalSection(&synth->cs);

    LIST_FOR_EACH_ENTRY(preset, &synth->presets, struct preset, entry)
    {
        if (preset->bank == bank && preset->patch == patch)
        {
            LeaveCriticalSection(&synth->cs);
            return preset->fluid_preset;
        }
    }

    if (!(fluid_preset = new_fluid_preset(fluid_sfont, synth_preset_get_name, synth_preset_get_bank,
            synth_preset_get_num, synth_preset_noteon, synth_preset_free)))
    {
        LeaveCriticalSection(&synth->cs);
        return NULL;
    }

    if (!(preset = calloc(1, sizeof(struct preset))))
    {
        delete_fluid_preset(fluid_preset);
        LeaveCriticalSection(&synth->cs);
        return NULL;
    }

    preset->bank = bank;
    preset->patch = patch;
    preset->fluid_preset = fluid_preset;
    preset->synth = synth;
    fluid_preset_set_data(fluid_preset, preset);
    list_add_tail(&synth->presets, &preset->entry);

    TRACE("Created fluid_preset %p\n", fluid_preset);

    LeaveCriticalSection(&synth->cs);

    return fluid_preset;
}

static void synth_sfont_iter_start(fluid_sfont_t *fluid_sfont)
{
    FIXME("(%p): stub\n", fluid_sfont);
}

static fluid_preset_t *synth_sfont_iter_next(fluid_sfont_t *fluid_sfont)
{
    FIXME("(%p): stub\n", fluid_sfont);
    return NULL;
}

static int synth_sfont_free(fluid_sfont_t *fluid_sfont)
{
    return 0;
}

HRESULT synth_create(IUnknown **ret_iface)
{
    struct synth *obj;
    UINT i; /* WINESKIN */

    TRACE("(%p)\n", ret_iface);

    *ret_iface = NULL;
    if (!(obj = calloc(1, sizeof(*obj)))) return E_OUTOFMEMORY;
    obj->IDirectMusicSynth8_iface.lpVtbl = &synth_vtbl;
    obj->IKsControl_iface.lpVtbl = &synth_control_vtbl;
    obj->ref = 1;

    obj->volume0 = 0;
    obj->volume1 = 600;

    obj->caps.dwSize = sizeof(DMUS_PORTCAPS);
    obj->caps.dwFlags = DMUS_PC_DLS | DMUS_PC_SOFTWARESYNTH | DMUS_PC_DIRECTSOUND | DMUS_PC_DLS2 | DMUS_PC_AUDIOPATH | DMUS_PC_WAVE;
    obj->caps.guidPort = CLSID_DirectMusicSynth;
    obj->caps.dwClass = DMUS_PC_OUTPUTCLASS;
    obj->caps.dwType = DMUS_PORT_USER_MODE_SYNTH;
    obj->caps.dwMemorySize = DMUS_PC_SYSTEMMEMORY;
    obj->caps.dwMaxChannelGroups = 1000;
    obj->caps.dwMaxVoices = 1000;
    obj->caps.dwMaxAudioChannels = 2;
    obj->caps.dwEffectFlags = DMUS_EFFECT_REVERB;
    lstrcpyW(obj->caps.wszDescription, L"Microsoft Synthesizer");

    list_init(&obj->instruments);
    list_init(&obj->waves);
    list_init(&obj->events);
    list_init(&obj->voices);
    list_init(&obj->presets);

    /* WINESKIN */
    for (i = 0; i < MAX_EFFECTS; i++) obj->reverb_buses[i] = obj->chorus_buses[i] = DSBUSID_NULL;
    if (!(obj->render_buffer = malloc((2 * MAX_OUTPUTS + 4 * MAX_EFFECTS) * RENDER_CHUNK * sizeof(float)))) goto failed;

    if (!(obj->fluid_settings = new_fluid_settings())) goto failed;
    if (!(obj->fluid_sfont = new_fluid_sfont(synth_sfont_get_name, synth_sfont_get_preset,
            synth_sfont_iter_start, synth_sfont_iter_next, synth_sfont_free)))
        goto failed;
    fluid_sfont_set_data(obj->fluid_sfont, obj);
    /* WINESKIN: see synth_wave_noteon() */
    if (!(obj->wave_preset = new_fluid_preset(obj->fluid_sfont, synth_wave_preset_get_name,
            synth_wave_preset_get_number, synth_wave_preset_get_number, synth_wave_noteon, synth_wave_preset_free)))
        goto failed;
    fluid_preset_set_data(obj->wave_preset, obj);

    InitializeCriticalSectionEx(&obj->cs, 0, RTL_CRITICAL_SECTION_FLAG_FORCE_DEBUG_INFO);
    obj->cs.DebugInfo->Spare[0] = (DWORD_PTR)(__FILE__ ": cs");

    TRACE("Created DirectMusicSynth %p\n", obj);
    *ret_iface = (IUnknown *)&obj->IDirectMusicSynth8_iface;
    return S_OK;

failed:
    if (obj->fluid_sfont) delete_fluid_sfont(obj->fluid_sfont); /* WINESKIN */
    delete_fluid_settings(obj->fluid_settings);
    free(obj->render_buffer); /* WINESKIN */
    free(obj);
    return E_OUTOFMEMORY;
}
