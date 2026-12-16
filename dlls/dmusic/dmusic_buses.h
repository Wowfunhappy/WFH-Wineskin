/*
 * WINESKIN: buses between a synthesizer and the DirectSound buffers of audio paths, and wave voices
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

#ifndef __WINE_DMUSIC_BUSES_H
#define __WINE_DMUSIC_BUSES_H

/* The audio paths of a performance have their port's synthesizer render into their DirectSound buffers, as native's
 * sink does: a channel renders to the buses it is assigned to (IDirectMusicSynth8::AssignChannelToBuses()), and the
 * sink feeds each buffer with the sound of the buses the buffer takes. The performance sets both through the port's
 * IKsControl (KSPROPERTY_TYPE_SET). */

/* A DirectSound buffer fed by the sink, struct wine_dmus_bus_buffer: property id 0 attaches it, id 1 detaches it.
 * The port gives it to its sink, which feeds and plays the buffer, and to its synthesizer, which takes the functions
 * of the buses from it. */
DEFINE_GUID(GUID_WINE_DMUS_PROP_BusBuffer, 0x33db5818, 0xf225, 0x4b1b, 0xb0, 0xa3, 0xda, 0xef, 0xce, 0xd6, 0x71, 0xed);

/* The buses of a channel, struct wine_dmus_channel_buses, for the port's synthesizer's AssignChannelToBuses() */
DEFINE_GUID(GUID_WINE_DMUS_PROP_ChannelBuses, 0x9b10fa78, 0x5d8b, 0x49a7, 0x89, 0xcd, 0x13, 0x6b, 0x7d, 0x33, 0x92, 0x7c);

#define WINE_DMUS_MAX_CHANNEL_BUSES 16
/* the channels of a buffer: as many as there are speaker locations (DSBUSID_FIRST_SPKR_LOC to DSBUSID_LAST_SPKR_LOC) */
#define WINE_DMUS_MAX_BUFFER_BUSES 18
#define WINE_DMUS_MAX_SINK_BUSES 64

struct wine_dmus_bus_buffer
{
    IDirectSoundBuffer *buffer;
    /* the bus of each channel of the buffer from the first on (a channel after the last bus takes none), or for a
     * stereo buffer one bus whose left and right sound its channels take */
    DWORD bus_count;
    DWORD buses[WINE_DMUS_MAX_BUFFER_BUSES];
    /* what each bus carries: DSBUSID_LEFT or DSBUSID_RIGHT the left or right of stereo sound, DSBUSID_REVERB_SEND or
     * DSBUSID_CHORUS_SEND the synthesizer's reverb or chorus (stereo), any other value mono sound */
    DWORD functions[WINE_DMUS_MAX_BUFFER_BUSES];
};

struct wine_dmus_channel_buses
{
    DWORD group, channel, count;
    DWORD buses[WINE_DMUS_MAX_CHANNEL_BUSES];
};

/* A wave voice of the port's synthesizer, struct wine_dmus_voice: property id 0 plays it (IDirectMusicSynth8::PlayVoice(),
 * the port gives it its voice_id), id 1 stops it (StopVoice()). The wave is one downloaded to the port. */
DEFINE_GUID(GUID_WINE_DMUS_PROP_Voice, 0x8ea84fa9, 0xd478, 0x4116, 0x9a, 0x3f, 0xfc, 0x10, 0x73, 0x01, 0x17, 0xef);

struct wine_dmus_voice
{
    REFERENCE_TIME time;
    DWORD voice_id;
    DWORD group, channel;
    DWORD download_id;
    LONG pitch; /* in cents */
    LONG volume; /* in hundredths of a dB */
    LONGLONG start, loop_start, loop_end; /* in samples of the wave; no loop unless loop_end is after loop_start */
};

#endif /* __WINE_DMUSIC_BUSES_H */
