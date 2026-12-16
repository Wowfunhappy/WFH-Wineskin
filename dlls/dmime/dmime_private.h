/* DirectMusicInteractiveEngine Private Include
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

#ifndef __WINE_DMIME_PRIVATE_H
#define __WINE_DMIME_PRIVATE_H

#include <stdio.h>
#include <stdarg.h>
#include <string.h>

#define COBJMACROS

#include "windef.h"
#include "winbase.h"
#include "winnt.h"
#include "wingdi.h"
#include "winuser.h"

#include "wine/debug.h"
#include "wine/list.h"
#include "winreg.h"
#include "objbase.h"

#include "dmusici.h"
#include "dmusicf.h"
#include "dmusics.h"
#include "dmusicc.h"

#include "dmobject.h"
#include "dmusic_buses.h" /* WINESKIN */
#include "mmreg.h" /* WINESKIN */
#include "dmksctrl.h" /* WINESKIN */
#include "ksmedia.h" /* WINESKIN */

/*****************************************************************************
 * Interfaces
 */
typedef struct IDirectMusicAudioPathImpl IDirectMusicAudioPathImpl;
struct midi_parser;

/* WINESKIN: an effect of a buffer of audio paths: the class of its object, and the data the object loads. One whose
 * header names a send buffer is a send effect (GUID_DSFX_SEND) to the mix-in buffer of that name in the path, whatever
 * class the header names. */
struct path_effect_desc
{
    DSOUND_IO_DXDMO_HEADER header;
    DWORD data_size;
    const BYTE *data;
};

/* WINESKIN: what a buffer of audio paths is made from, a standard buffer's (path_buffer_desc_standard()) or that of an
 * audio path configuration's buffer descriptor: the buffer's name, whether it is the performance's one of that name for
 * all paths or the path's own, its DirectSound capabilities, channels, volume and pan, what the bus of each channel
 * carries (see struct wine_dmus_bus_buffer), its 3D parameters and effects.
 * A mix-in buffer (DSBCAPS_MIXIN) has no buses: its sound is what send effects of the path's other buffers give it. */
struct path_buffer_desc
{
    GUID guid;
    BOOL shared;
    BOOL mixin;
    BOOL named_buses; /* its buses are the ones its functions name, not dynamic ones of its own */
    DWORD flags;
    WORD channels;
    LONG volume, pan;
    DWORD bus_count;
    DWORD functions[WINE_DMUS_MAX_BUFFER_BUSES];
    const DSOUND_IO_3D *params_3d;
    UINT effect_count;
    const struct path_effect_desc *effects;
};

/* WINESKIN: PChannels of an audio path (count of them from base on) and the buffers they render to, by their index
 * in the path's buffers; mixin: they name a mix-in buffer, which takes nothing from the synthesizer */
struct path_range_desc
{
    DWORD base, count;
    UINT buffer_count;
    UINT *buffers;
    BOOL mixin;
};

/* WINESKIN: what an audio path is made from: its buffers and which of its PChannels render to which (to none of the
 * mix-in buffers, which are in no range) */
struct path_desc
{
    struct path_buffer_desc *buffers;
    UINT buffer_count;
    struct path_range_desc *ranges;
    UINT range_count;
};

/* WINESKIN: a DirectSound buffer of audio paths, which the sink of their port feeds with the sound of the buses it takes
 * (dmusic_buses.h). A shared buffer is the performance's one of its name for all paths. A mix-in buffer is not the
 * sink's: it plays by itself, a shared one from when it is made, a path's own while the path is active. */
struct path_buffer
{
    struct list entry; /* in the performance's shared buffers, or an empty list */
    LONG ref; /* the paths that have it, and the performance for a shared one */
    GUID guid; /* a standard buffer's (GUID_Buffer_Stereo, ...) or that of a configuration's buffer descriptor */
    struct wine_dmus_bus_buffer desc;
    BOOL mixin;
    BOOL attached; /* to the sink; a mix-in buffer: playing */
    BOOL owned; /* its dynamic buses are taken in the performance */
};

/* WINESKIN: PChannels of an audio path, the buffers they render to (indexes in the path's) and the buses of those */
struct path_range
{
    DWORD base, count;
    UINT buffer_count;
    UINT *buffers;
    DWORD bus_count, buses[WINE_DMUS_MAX_CHANNEL_BUSES];
};

/* WINESKIN: an audio path's PChannels, volume, buffers and buses, which the performance keeps (performance.c). The path's
 * PChannels, 0 to count - 1, are PChannels of the performance's from base on. Messages name a path's PChannels by either:
 * base is 0 or at least count, so that a PChannel that is already the performance's converts to itself. The volume is a
 * factor of the volume controller (CC 7, gain is its square), going from start_factor at start_time to factor at
 * end_time. The PChannels of an active path render to the buses of the buffers of their range (the first that has
 * them; those in no range to no bus, which is the synthesizer's own buffer; those of a range that names mix-in buffers
 * and no buffer with buses to DSBUSID_NULL), those of an inactive one to DSBUSID_NULL, which no buffer takes. */
struct path_channels
{
    struct list entry; /* in the performance's audio paths, or an empty list */
    DWORD base, count;
    double start_factor, factor;
    REFERENCE_TIME start_time, end_time;
    REFERENCE_TIME settle_time; /* when every event that was sent with an earlier volume is played */
    DWORD serial; /* of the last volume change */
    struct path_buffer **buffers;
    UINT buffer_count;
    struct path_range *ranges;
    UINT range_count;
    BOOL active;
};

/*****************************************************************************
 * ClassFactory
 */
extern HRESULT create_dmperformance(REFIID riid, void **ret_iface);
extern HRESULT create_dmsegment(REFIID riid, void **ret_iface);
extern HRESULT create_dmsegmentstate(REFIID riid, void **ret_iface);
extern HRESULT create_dmgraph(REFIID riid, void **ret_iface);
extern HRESULT create_dmaudiopath(REFIID riid, void **ret_iface);
extern HRESULT create_dmaudiopath_config(REFIID riid, void **ret_iface);

extern HRESULT create_dmlyricstrack(REFIID riid, void **ret_iface);
extern HRESULT create_dmmarkertrack(REFIID riid, void **ret_iface);
extern HRESULT create_dmparamcontroltrack(REFIID riid, void **ret_iface);
extern HRESULT create_dmsegtriggertrack(REFIID riid, void **ret_iface);
extern HRESULT create_dmseqtrack(REFIID riid, void **ret_iface);
extern HRESULT create_dmsysextrack(REFIID riid, void **ret_iface);
extern HRESULT create_dmtempotrack(REFIID riid, void **ret_iface);
extern HRESULT create_dmtimesigtrack(REFIID riid, void **ret_iface);
extern HRESULT create_dmwavetrack(REFIID riid, void **ret_iface);

/* Parse a MIDI file. Note the stream might still be modified even when this function fails. */
extern HRESULT parse_midi(IStream *stream, IDirectMusicSegment8 *segment);

extern struct path_channels *audiopath_get_channels(IDirectMusicAudioPath *iface); /* WINESKIN */
extern void set_audiopath_perf_pointer(IDirectMusicAudioPath*,IDirectMusicPerformance8*);
extern void set_audiopath_primary_dsound_buffer(IDirectMusicAudioPath*,IDirectSoundBuffer*);

extern HRESULT segment_get_rt_length(IDirectMusicSegment *iface, REFERENCE_TIME *length);
extern DWORD segment_get_track_config(IDirectMusicSegment *iface, IDirectMusicTrack *track); /* WINESKIN */

extern HRESULT segment_state_create(IDirectMusicSegment *segment, MUSIC_TIME start_time,
        IDirectMusicPerformance8 *performance, IDirectMusicAudioPath *audio_path, IDirectMusicSegmentState **ret_iface);
extern HRESULT segment_state_play(IDirectMusicSegmentState *iface, IDirectMusicPerformance8 *performance);
extern HRESULT segment_state_tick(IDirectMusicSegmentState *iface, IDirectMusicPerformance8 *performance);
extern HRESULT segment_state_stop(IDirectMusicSegmentState *iface, IDirectMusicPerformance8 *performance);
extern HRESULT segment_state_end_play(IDirectMusicSegmentState *iface, IDirectMusicPerformance8 *performance);
extern BOOL segment_state_has_segment(IDirectMusicSegmentState *iface, IDirectMusicSegment *segment);
extern BOOL segment_state_is_playing(IDirectMusicSegmentState *iface); /* WINESKIN */
extern BOOL segment_state_was_stopped(IDirectMusicSegmentState *iface); /* WINESKIN */
extern void performance_set_tempo(IDirectMusicPerformance8 *iface, MUSIC_TIME music_time, double tempo); /* WINESKIN */
extern BOOL performance_is_tempo_segment(IDirectMusicPerformance8 *iface, IDirectMusicSegment *segment); /* WINESKIN */
extern HRESULT performance_get_start_time(IDirectMusicPerformance8 *iface, MUSIC_TIME *music_time); /* WINESKIN */
extern void performance_set_path_volume(IDirectMusicPerformance8 *iface, IDirectMusicAudioPath *audio_path,
        LONG volume, DWORD duration); /* WINESKIN */
extern void performance_remove_path(IDirectMusicPerformance8 *iface, struct path_channels *path); /* WINESKIN */
extern void performance_activate_path(IDirectMusicPerformance8 *iface, struct path_channels *path, BOOL active); /* WINESKIN */
extern void path_buffer_release(struct path_buffer *buffer); /* WINESKIN */
extern IDirectMusicAudioPath *segment_state_get_audio_path(IDirectMusicSegmentState *iface); /* WINESKIN */
extern void segment_states_convert_pchannel(DWORD track_id, DWORD *pchannel); /* WINESKIN */
/* WINESKIN: what a wave message (DMUS_WAVE_PMSG) of a wave track plays: a wave downloaded to a port, which the port's
 * synthesizer plays as a voice of the message's PChannel (wavetrack.c, DMUS_PMSGT_WAVE in performance.c) */
struct wave_voice_info
{
    IDirectMusicPort *port;
    DWORD download_id;
    DWORD sample_rate;
    DWORD length; /* in samples */
    DWORD loop_start, loop_end; /* in samples, a loop if loop_end is after loop_start */
};
extern BOOL wave_track_get_voice_info(IUnknown *iface, struct wave_voice_info *info); /* WINESKIN: of a punkUser */
extern HRESULT sysex_track_add_item(IDirectMusicTrack *iface, MUSIC_TIME time, DWORD pchannel,
        const BYTE *data, UINT size); /* WINESKIN */
extern BOOL segment_state_has_track(IDirectMusicSegmentState *iface, DWORD track_id);

extern HRESULT wave_track_create_from_chunk(IStream *stream, struct chunk_entry *parent,
        IDirectMusicTrack8 **ret_iface, REFERENCE_TIME *ret_duration);

extern void sequence_track_set_items(IDirectMusicTrack8 *track, DMUS_IO_SEQ_ITEM *items, unsigned int count);

extern HRESULT performance_get_dsound(IDirectMusicPerformance8 *iface, IDirectSound **dsound);
extern HRESULT performance_send_segment_start(IDirectMusicPerformance8 *iface, MUSIC_TIME music_time,
        IDirectMusicSegmentState *state);
extern HRESULT performance_send_segment_tick(IDirectMusicPerformance8 *iface, MUSIC_TIME music_time,
        IDirectMusicSegmentState *state);
extern HRESULT performance_send_segment_end(IDirectMusicPerformance8 *iface, MUSIC_TIME music_time,
        IDirectMusicSegmentState *state, BOOL abort);

extern BOOL path_buffer_desc_standard(const GUID *guid, BOOL shared, struct path_buffer_desc *desc); /* WINESKIN */
extern void path_desc_free(struct path_desc *desc); /* WINESKIN */
extern void path_channels_free(struct path_channels *path); /* WINESKIN */
HRESULT path_config_get_audio_path_params(IUnknown *iface, struct path_desc *desc, DMUS_PORTPARAMS *params);

/*****************************************************************************
 * Auxiliary definitions
 */
typedef struct _DMUS_PRIVATE_TEMPO_ITEM {
  struct list entry; /* for listing elements */
  DMUS_IO_TEMPO_ITEM item;
} DMUS_PRIVATE_TEMPO_ITEM, *LPDMUS_PRIVATE_TEMPO_ITEM;

typedef struct _DMUS_PRIVATE_TEMPO_PLAY_STATE {
  DWORD dummy;
} DMUS_PRIVATE_TEMPO_PLAY_STATE, *LPDMUS_PRIVATE_TEMPO_PLAY_STATE;

/*****************************************************************************
 * Misc.
 */

#endif	/* __WINE_DMIME_PRIVATE_H */
