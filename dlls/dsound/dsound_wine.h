/*
 * WINESKIN: send effects and mix-in buffers, between DirectSound and DirectMusic's audio paths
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

#ifndef __WINE_DSOUND_WINE_H
#define __WINE_DSOUND_WINE_H

/* DirectMusic's audio path configurations have mix-in buffers and effects that send to them. Native's DirectSound
 * has identifiers for both that are in no public header; the ones here are this Wine's own, with values made for
 * it, and mean something to this dsound.dll only. Another module includes this file by its path
 * ("../dsound/dsound_wine.h"). */

/* A mix-in buffer is a secondary buffer without sound of its own: it plays what send effects of other buffers of
 * its device give it, through its own effects, volume and pan. CreateSoundBuffer() makes one for a DSBUFFERDESC
 * whose dwReserved is this value; dwBufferBytes is not used. It has no memory (Lock() and SetCurrentPosition() say
 * DSERR_INVALIDCALL) and plays until it is stopped. */
#define WINE_DSOUND_MIXIN_BUFFER 0xf1dfe524

/* A send effect is an entry of IDirectSoundBuffer8::SetFX() with this class and, in DSEFFECTDESC.dwReserved1, the
 * IDirectSoundBuffer of a mix-in buffer of the same device: what the effects before it in the chain made of the
 * buffer's sound is also added to the mix-in buffer. It is no DMO; IDirectSoundBuffer8::GetObjectInPath() gives its
 * IWineDirectSoundSend and its IPersistStream, whose stream is a struct wine_dsound_send_params (one that ends after
 * the attenuation is taken too). */
DEFINE_GUID(CLSID_WineDirectSoundSend, 0x6d4e6bda, 0xa66b, 0x499d, 0xb5, 0x69, 0x7b, 0xe0, 0x77, 0x54, 0x8d, 0x72);
DEFINE_GUID(IID_IWineDirectSoundSend, 0x6e37efc1, 0xae5f, 0x4572, 0xa8, 0xb7, 0xb1, 0xef, 0x9b, 0x2b, 0x11, 0x86);

struct wine_dsound_send_params
{
    LONG attenuation;   /* hundredths of a decibel, DSBVOLUME_MIN (silent) to DSBVOLUME_MAX */
    DWORD reserved;
};

#define INTERFACE IWineDirectSoundSend
DECLARE_INTERFACE_(IWineDirectSoundSend,IUnknown)
{
    /*** IUnknown methods ***/
    STDMETHOD(QueryInterface)(THIS_ REFIID, void**) PURE;
    STDMETHOD_(ULONG,AddRef)(THIS) PURE;
    STDMETHOD_(ULONG,Release)(THIS) PURE;

    /*** IWineDirectSoundSend methods ***/
    STDMETHOD(SetAllParameters)(THIS_ const struct wine_dsound_send_params *params) PURE;
    STDMETHOD(GetAllParameters)(THIS_ struct wine_dsound_send_params *params) PURE;
};
#undef INTERFACE

#if !defined(__cplusplus) || defined(CINTERFACE)
#define IWineDirectSoundSend_QueryInterface(p,a,b) (p)->lpVtbl->QueryInterface(p,a,b)
#define IWineDirectSoundSend_AddRef(p)             (p)->lpVtbl->AddRef(p)
#define IWineDirectSoundSend_Release(p)            (p)->lpVtbl->Release(p)
#define IWineDirectSoundSend_SetAllParameters(p,a) (p)->lpVtbl->SetAllParameters(p,a)
#define IWineDirectSoundSend_GetAllParameters(p,a) (p)->lpVtbl->GetAllParameters(p,a)
#endif

#endif /* __WINE_DSOUND_WINE_H */
