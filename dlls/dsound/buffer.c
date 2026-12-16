/*  			DirectSound
 *
 * Copyright 1998 Marcus Meissner
 * Copyright 1998 Rob Riggs
 * Copyright 2000-2002 TransGaming Technologies, Inc.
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

#include <stdarg.h>

#define COBJMACROS

#include "windef.h"
#include "winbase.h"
#include "winuser.h"
#include "mmsystem.h"
#include "vfwmsgs.h"
#include "wine/debug.h"
#include "dsound.h"
#include "dsound_private.h"
#include "dsconf.h"

WINE_DEFAULT_DEBUG_CHANNEL(dsound);

/*******************************************************************************
 *		IDirectSoundNotify
 */

static inline struct IDirectSoundBufferImpl *impl_from_IDirectSoundNotify(IDirectSoundNotify *iface)
{
    return CONTAINING_RECORD(iface, struct IDirectSoundBufferImpl, IDirectSoundNotify_iface);
}

static HRESULT WINAPI IDirectSoundNotifyImpl_QueryInterface(IDirectSoundNotify *iface, REFIID riid,
        void **ppobj)
{
    IDirectSoundBufferImpl *This = impl_from_IDirectSoundNotify(iface);

    TRACE("(%p,%s,%p)\n", This, debugstr_guid(riid), ppobj);

    return IDirectSoundBuffer8_QueryInterface(&This->IDirectSoundBuffer8_iface, riid, ppobj);
}

static ULONG WINAPI IDirectSoundNotifyImpl_AddRef(IDirectSoundNotify *iface)
{
    IDirectSoundBufferImpl *This = impl_from_IDirectSoundNotify(iface);
    ULONG ref = InterlockedIncrement(&This->refn);

    TRACE("(%p) ref %ld\n", This, ref);

    if(ref == 1)
        InterlockedIncrement(&This->numIfaces);

    return ref;
}

static ULONG WINAPI IDirectSoundNotifyImpl_Release(IDirectSoundNotify *iface)
{
    IDirectSoundBufferImpl *This = impl_from_IDirectSoundNotify(iface);
    ULONG ref = InterlockedDecrement(&This->refn);

    TRACE("(%p) ref %ld\n", This, ref);

    if (!ref && !InterlockedDecrement(&This->numIfaces))
        secondarybuffer_destroy(This);

    return ref;
}

static int __cdecl notify_compar(const void *l, const void *r)
{
    const DSBPOSITIONNOTIFY *left = l;
    const DSBPOSITIONNOTIFY *right = r;

    /* place DSBPN_OFFSETSTOP at the start of the sorted array */
    if(left->dwOffset == DSBPN_OFFSETSTOP){
        if(right->dwOffset != DSBPN_OFFSETSTOP)
            return -1;
    }else if(right->dwOffset == DSBPN_OFFSETSTOP)
        return 1;

    if(left->dwOffset == right->dwOffset)
        return 0;

    if(left->dwOffset < right->dwOffset)
        return -1;

    return 1;
}

static HRESULT WINAPI IDirectSoundNotifyImpl_SetNotificationPositions(IDirectSoundNotify *iface,
        DWORD howmuch, const DSBPOSITIONNOTIFY *notify)
{
        IDirectSoundBufferImpl *This = impl_from_IDirectSoundNotify(iface);

	TRACE("(%p,0x%08lx,%p)\n",This,howmuch,notify);

        if (howmuch > 0 && notify == NULL) {
	    WARN("invalid parameter: notify == NULL\n");
	    return DSERR_INVALIDPARAM;
	}

	if (TRACE_ON(dsound)) {
	    unsigned int	i;
	    for (i=0;i<howmuch;i++)
		TRACE("notify at %ld to %p\n",
		    notify[i].dwOffset,notify[i].hEventNotify);
	}

	if (howmuch > 0) {
	    /* Make an internal copy of the caller-supplied array.
	     * Replace the existing copy if one is already present. */
            free(This->notifies);
            This->notifies = malloc(howmuch * sizeof(DSBPOSITIONNOTIFY));

            if (This->notifies == NULL) {
		    WARN("out of memory\n");
		    return DSERR_OUTOFMEMORY;
	    }
            CopyMemory(This->notifies, notify, howmuch * sizeof(DSBPOSITIONNOTIFY));
            This->nrofnotifies = howmuch;
            qsort(This->notifies, howmuch, sizeof(DSBPOSITIONNOTIFY), notify_compar);
	} else {
           free(This->notifies);
           This->notifies = NULL;
           This->nrofnotifies = 0;
	}

	return S_OK;
}

static const IDirectSoundNotifyVtbl dsnvt =
{
    IDirectSoundNotifyImpl_QueryInterface,
    IDirectSoundNotifyImpl_AddRef,
    IDirectSoundNotifyImpl_Release,
    IDirectSoundNotifyImpl_SetNotificationPositions,
};

/*******************************************************************************
 *		IDirectSoundBuffer
 */

static inline IDirectSoundBufferImpl *impl_from_IDirectSoundBuffer8(IDirectSoundBuffer8 *iface)
{
    return CONTAINING_RECORD(iface, IDirectSoundBufferImpl, IDirectSoundBuffer8_iface);
}

static inline BOOL is_primary_buffer(IDirectSoundBufferImpl *This)
{
    return (This->dsbd.dwFlags & DSBCAPS_PRIMARYBUFFER) != 0;
}

static HRESULT WINAPI IDirectSoundBufferImpl_SetFormat(IDirectSoundBuffer8 *iface,
        LPCWAVEFORMATEX wfex)
{
    IDirectSoundBufferImpl *This = impl_from_IDirectSoundBuffer8(iface);

    TRACE("(%p,%p)\n", iface, wfex);

    if (is_primary_buffer(This))
        return primarybuffer_SetFormat(This->device, wfex);
    else {
        WARN("not available for secondary buffers.\n");
        return DSERR_INVALIDCALL;
    }
}

static HRESULT WINAPI IDirectSoundBufferImpl_SetVolume(IDirectSoundBuffer8 *iface, LONG vol)
{
        IDirectSoundBufferImpl *This = impl_from_IDirectSoundBuffer8(iface);
	LONG oldVol;

	HRESULT hres = DS_OK;

	TRACE("(%p,%ld)\n",This,vol);

	if (!(This->dsbd.dwFlags & DSBCAPS_CTRLVOLUME)) {
		WARN("control unavailable: This->dsbd.dwFlags = 0x%08lx\n", This->dsbd.dwFlags);
		return DSERR_CONTROLUNAVAIL;
	}

	if ((vol > DSBVOLUME_MAX) || (vol < DSBVOLUME_MIN)) {
		WARN("invalid parameter: vol = %ld\n", vol);
		return DSERR_INVALIDPARAM;
	}

	AcquireSRWLockExclusive(&This->lock);

	if (This->dsbd.dwFlags & DSBCAPS_CTRL3D) {
		oldVol = This->ds3db_lVolume;
		This->ds3db_lVolume = vol;
		if (vol != oldVol)
			/* recalc 3d volume, which in turn recalcs the pans */
			DSOUND_Calc3DBuffer(This);
	} else {
		oldVol = This->volpan.lVolume;
		This->volpan.lVolume = vol;
		if (vol != oldVol)
			DSOUND_RecalcVolPan(&(This->volpan));
	}

	ReleaseSRWLockExclusive(&This->lock);

	return hres;
}

static HRESULT WINAPI IDirectSoundBufferImpl_GetVolume(IDirectSoundBuffer8 *iface, LONG *vol)
{
        IDirectSoundBufferImpl *This = impl_from_IDirectSoundBuffer8(iface);

	TRACE("(%p,%p)\n",This,vol);

	if (!(This->dsbd.dwFlags & DSBCAPS_CTRLVOLUME)) {
		WARN("control unavailable\n");
		return DSERR_CONTROLUNAVAIL;
	}

	if (vol == NULL) {
		WARN("invalid parameter: vol == NULL\n");
		return DSERR_INVALIDPARAM;
	}

	*vol = This->volpan.lVolume;

	return DS_OK;
}

static HRESULT WINAPI IDirectSoundBufferImpl_SetFrequency(IDirectSoundBuffer8 *iface, DWORD freq)
{
        IDirectSoundBufferImpl *This = impl_from_IDirectSoundBuffer8(iface);
	DWORD oldFreq;

	TRACE("(%p,%ld)\n",This,freq);

        if (is_primary_buffer(This)) {
                WARN("not available for primary buffers.\n");
                return DSERR_CONTROLUNAVAIL;
        }

	if (!(This->dsbd.dwFlags & DSBCAPS_CTRLFREQUENCY)) {
		WARN("control unavailable\n");
		return DSERR_CONTROLUNAVAIL;
	}

	if (freq == DSBFREQUENCY_ORIGINAL)
		freq = This->pwfx->nSamplesPerSec;

	if ((freq < DSBFREQUENCY_MIN) || (freq > DSBFREQUENCY_MAX)) {
		WARN("invalid parameter: freq = %ld\n", freq);
		return DSERR_INVALIDPARAM;
	}

	AcquireSRWLockExclusive(&This->lock);

	if (This->dsbd.dwFlags & DSBCAPS_CTRL3D) {
		oldFreq = This->ds3db_freq;
		This->ds3db_freq = freq;
		if (freq != oldFreq)
			DSOUND_Calc3DBuffer(This);
	} else {
		oldFreq = This->freq;
		This->freq = freq;
		if (freq != oldFreq)
			DSOUND_RecalcFormat(This);
	}

	ReleaseSRWLockExclusive(&This->lock);

	return DS_OK;
}

/* What the buffer plays next is not the continuation of what its effects had before. */
static void filters_discontinuity(IDirectSoundBufferImpl *This)
{
	int i;

	for (i = 0; i < This->num_filters; i++) {
		if (This->filters[i].send)
			ds_send_restart(This->filters[i].send);
		else
			IMediaObject_Discontinuity(This->filters[i].obj, 0);
	}
}

static void filters_release(DSFilter *filters, DWORD count)
{
	DWORD i;

	for (i = 0; i < count; i++) {
		if (filters[i].obj) IMediaObject_Release(filters[i].obj);
		if (filters[i].inplace) IMediaObjectInPlace_Release(filters[i].inplace);
		if (filters[i].send) ds_send_release(filters[i].send);
	}
	free(filters);
}

static HRESULT WINAPI IDirectSoundBufferImpl_Play(IDirectSoundBuffer8 *iface, DWORD reserved1,
        DWORD reserved2, DWORD flags)
{
        IDirectSoundBufferImpl *This = impl_from_IDirectSoundBuffer8(iface);
	HRESULT hres = DS_OK;

	TRACE("(%p,%08lx,%08lx,%08lx)\n",This,reserved1,reserved2,flags);

	AcquireSRWLockExclusive(&This->lock);

	This->playflags = flags;
	This->resources = TRUE;
	/* a mix-in buffer has no end: it plays what is sent to it until it is stopped */
	if (This->mixin_ring)
		This->playflags |= DSBPLAY_LOOPING;
	if (This->state == STATE_STOPPED) {
		ds_mixin_restart(This);
		This->state = STATE_STARTING;
		This->input_tail_valid = FALSE;
	}

	filters_discontinuity(This);

	ReleaseSRWLockExclusive(&This->lock);

	return hres;
}

static HRESULT WINAPI IDirectSoundBufferImpl_Stop(IDirectSoundBuffer8 *iface)
{
        IDirectSoundBufferImpl *This = impl_from_IDirectSoundBuffer8(iface);
	HRESULT hres = DS_OK;

	TRACE("(%p)\n",This);

	AcquireSRWLockExclusive(&This->lock);

	if (This->state != STATE_STOPPED)
	{
		This->sec_mixpos = This->sec_playpos;
		This->state = STATE_STOPPED;
		DSOUND_CheckEvent(This, 0, 0);
	}
	This->resources = FALSE;

	ReleaseSRWLockExclusive(&This->lock);

	return hres;
}

static ULONG WINAPI IDirectSoundBufferImpl_AddRef(IDirectSoundBuffer8 *iface)
{
    IDirectSoundBufferImpl *This = impl_from_IDirectSoundBuffer8(iface);
    ULONG ref = InterlockedIncrement(&This->ref);

    TRACE("(%p) ref %ld\n", This, ref);

    if(ref == 1)
        InterlockedIncrement(&This->numIfaces);

    return ref;
}

static ULONG WINAPI IDirectSoundBufferImpl_Release(IDirectSoundBuffer8 *iface)
{
    IDirectSoundBufferImpl *This = impl_from_IDirectSoundBuffer8(iface);
    ULONG ref;

    if (is_primary_buffer(This)){
        ref = capped_refcount_dec(&This->ref);
        if(!ref)
            capped_refcount_dec(&This->numIfaces);
        TRACE("(%p) ref %ld\n", This, ref);
        return ref;
    }

    ref = InterlockedDecrement(&This->ref);
    if (!ref && !InterlockedDecrement(&This->numIfaces))
            secondarybuffer_destroy(This);

    TRACE("(%p) ref %ld\n", This, ref);

    return ref;
}

static HRESULT WINAPI IDirectSoundBufferImpl_GetCurrentPosition(IDirectSoundBuffer8 *iface,
        DWORD *playpos, DWORD *writepos)
{
        IDirectSoundBufferImpl *This = impl_from_IDirectSoundBuffer8(iface);

	TRACE("(%p,%p,%p)\n",This,playpos,writepos);

	AcquireSRWLockShared(&This->lock);

	if (playpos)
		*playpos = This->sec_playpos;
	if (writepos)
		*writepos = This->sec_mixpos;

	ReleaseSRWLockShared(&This->lock);

	TRACE("playpos = %ld, writepos = %ld, buflen=%ld (%p, time=%lu)\n",
		playpos?*playpos:-1, writepos?*writepos:-1, This->buflen, This, GetTickCount());

	return DS_OK;
}

static HRESULT WINAPI IDirectSoundBufferImpl_GetStatus(IDirectSoundBuffer8 *iface, DWORD *status)
{
        IDirectSoundBufferImpl *This = impl_from_IDirectSoundBuffer8(iface);

	TRACE("(%p,%p)\n",This,status);

	if (status == NULL) {
		WARN("invalid parameter: status = NULL\n");
		return DSERR_INVALIDPARAM;
	}

	*status = 0;
	AcquireSRWLockShared(&This->lock);
	if (This->state != STATE_STOPPED) {
		*status |= DSBSTATUS_PLAYING;
		if (This->playflags & DSBPLAY_LOOPING)
			*status |= DSBSTATUS_LOOPING;
	}
	if ((This->dsbd.dwFlags & DSBCAPS_LOCDEFER) && This->resources)
		*status |= DSBSTATUS_LOCSOFTWARE;
	ReleaseSRWLockShared(&This->lock);

	TRACE("status=%lx\n", *status);
	return DS_OK;
}


static HRESULT WINAPI IDirectSoundBufferImpl_GetFormat(IDirectSoundBuffer8 *iface,
        LPWAVEFORMATEX lpwf, DWORD wfsize, DWORD *wfwritten)
{
    IDirectSoundBufferImpl *This = impl_from_IDirectSoundBuffer8(iface);
    DWORD size;

    TRACE("(%p,%p,%ld,%p)\n",This,lpwf,wfsize,wfwritten);

    size = sizeof(WAVEFORMATEX) + This->pwfx->cbSize;

    if (lpwf) { /* NULL is valid */
        if (wfsize >= size) {
            CopyMemory(lpwf,This->pwfx,size);
            if (wfwritten)
                *wfwritten = size;
        } else {
            WARN("invalid parameter: wfsize too small\n");
            CopyMemory(lpwf,This->pwfx,wfsize);
            if (wfwritten)
                *wfwritten = wfsize;
            return DSERR_INVALIDPARAM;
        }
    } else {
        if (wfwritten)
            *wfwritten = sizeof(WAVEFORMATEX) + This->pwfx->cbSize;
        else {
            WARN("invalid parameter: wfwritten == NULL\n");
            return DSERR_INVALIDPARAM;
        }
    }

    return DS_OK;
}

static HRESULT WINAPI IDirectSoundBufferImpl_Lock(IDirectSoundBuffer8 *iface, DWORD writecursor,
        DWORD writebytes, void **lplpaudioptr1, DWORD *audiobytes1, void **lplpaudioptr2,
        DWORD *audiobytes2, DWORD flags)
{
        IDirectSoundBufferImpl *This = impl_from_IDirectSoundBuffer8(iface);
	HRESULT hres = DS_OK;

        TRACE("(%p,%lu,%lu,%p,%p,%p,%p,0x%08lx) at %lu\n", This, writecursor, writebytes, lplpaudioptr1,
                audiobytes1, lplpaudioptr2, audiobytes2, flags, GetTickCount());

        if (!audiobytes1 || !lplpaudioptr1)
            return DSERR_INVALIDPARAM;

        if (This->mixin_ring) {
            WARN("a mix-in buffer has no memory to lock\n");
            return DSERR_INVALIDCALL;
        }

        *(LPBYTE*)lplpaudioptr1 = NULL;
        *audiobytes1 = 0;
        if (lplpaudioptr2)
            *(LPBYTE*)lplpaudioptr2 = NULL;
        if (audiobytes2)
            *audiobytes2 = 0;

        /* when this flag is set, writecursor is meaningless and must be calculated */
	if (flags & DSBLOCK_FROMWRITECURSOR) {
		/* GetCurrentPosition does too much magic to duplicate here */
		hres = IDirectSoundBufferImpl_GetCurrentPosition(iface, NULL, &writecursor);
		if (hres != DS_OK) {
			WARN("IDirectSoundBufferImpl_GetCurrentPosition failed\n");
			return hres;
		}
	}

        /* when this flag is set, writebytes is meaningless and must be set */
	if (flags & DSBLOCK_ENTIREBUFFER)
		writebytes = This->buflen;

	if (writecursor >= This->buflen) {
		WARN("Invalid parameter, writecursor: %lu >= buflen: %lu\n",
		     writecursor, This->buflen);
		return DSERR_INVALIDPARAM;
        }

	if (writebytes > This->buflen) {
		WARN("Invalid parameter, writebytes: %lu > buflen: %lu\n",
		     writebytes, This->buflen);
		return DSERR_INVALIDPARAM;
        }

	AcquireSRWLockShared(&This->lock);

	if (writecursor+writebytes <= This->buflen) {
		*(LPBYTE*)lplpaudioptr1 = This->buffer->memory+writecursor;
		*audiobytes1 = writebytes;
		TRACE("Locked %p (%lu bytes) and %p (%lu bytes) writecursor=%lu\n",
		  *(LPBYTE*)lplpaudioptr1, *audiobytes1, lplpaudioptr2 ? *(LPBYTE*)lplpaudioptr2 : NULL, audiobytes2 ? *audiobytes2: 0, writecursor);
		TRACE("->%lu\n", writebytes);
		This->buffer->lockedbytes += writebytes;
	} else {
		*(LPBYTE*)lplpaudioptr1 = This->buffer->memory+writecursor;
		*audiobytes1 = This->buflen-writecursor;
		This->buffer->lockedbytes += *audiobytes1;
		if (lplpaudioptr2)
			*(LPBYTE*)lplpaudioptr2 = This->buffer->memory;
		if (audiobytes2) {
			*audiobytes2 = writebytes-(This->buflen-writecursor);
			This->buffer->lockedbytes += *audiobytes2;
		}
		TRACE("Locked %p (%lu bytes) and %p (%lu bytes) writecursor=%lu\n",
                      *(LPBYTE*)lplpaudioptr1, *audiobytes1, lplpaudioptr2 ? *(LPBYTE*)lplpaudioptr2 : NULL,
                      audiobytes2 ? *audiobytes2: 0, writecursor);
	}

	ReleaseSRWLockShared(&This->lock);

	return DS_OK;
}

static HRESULT WINAPI IDirectSoundBufferImpl_SetCurrentPosition(IDirectSoundBuffer8 *iface,
        DWORD newpos)
{
        IDirectSoundBufferImpl *This = impl_from_IDirectSoundBuffer8(iface);
	HRESULT hres = DS_OK;

	TRACE("(%p,%lu)\n",This,newpos);

        if (This->mixin_ring) {
            WARN("a mix-in buffer has no position to set\n");
            return DSERR_INVALIDCALL;
        }

        if (newpos >= This->buflen) {
            return E_INVALIDARG;
        }

	AcquireSRWLockExclusive(&This->lock);

	/* start mixing from this new location instead */
	newpos -= newpos%This->pwfx->nBlockAlign;
	This->sec_mixpos = newpos;
	This->sec_playpos = newpos;

	/* a playing buffer's effects go on with other sound than what they had (Play() says so for a stopped one) */
	if (This->state != STATE_STOPPED)
		filters_discontinuity(This);

	/* at this point, do not attempt to reset buffers, mess with primary mix position,
           or anything like that to reduce latency. The data already prebuffered cannot be changed */

	ReleaseSRWLockExclusive(&This->lock);

	return hres;
}

static HRESULT WINAPI IDirectSoundBufferImpl_SetPan(IDirectSoundBuffer8 *iface, LONG pan)
{
        IDirectSoundBufferImpl *This = impl_from_IDirectSoundBuffer8(iface);
	HRESULT hres = DS_OK;

	TRACE("(%p,%ld)\n",This,pan);

	if ((pan > DSBPAN_RIGHT) || (pan < DSBPAN_LEFT)) {
		WARN("invalid parameter: pan = %ld\n", pan);
		return DSERR_INVALIDPARAM;
	}

	if (!(This->dsbd.dwFlags & DSBCAPS_CTRLPAN)) {
		WARN("control unavailable\n");
		return DSERR_CONTROLUNAVAIL;
	}

	AcquireSRWLockExclusive(&This->lock);

	if (This->volpan.lPan != pan) {
		This->volpan.lPan = pan;
		DSOUND_RecalcVolPan(&(This->volpan));
	}

	ReleaseSRWLockExclusive(&This->lock);

	return hres;
}

static HRESULT WINAPI IDirectSoundBufferImpl_GetPan(IDirectSoundBuffer8 *iface, LONG *pan)
{
        IDirectSoundBufferImpl *This = impl_from_IDirectSoundBuffer8(iface);

	TRACE("(%p,%p)\n",This,pan);

	if (!(This->dsbd.dwFlags & DSBCAPS_CTRLPAN)) {
		WARN("control unavailable\n");
		return DSERR_CONTROLUNAVAIL;
	}

	if (pan == NULL) {
		WARN("invalid parameter: pan = NULL\n");
		return DSERR_INVALIDPARAM;
	}

	*pan = This->volpan.lPan;

	return DS_OK;
}

static HRESULT WINAPI IDirectSoundBufferImpl_Unlock(IDirectSoundBuffer8 *iface, void *p1, DWORD x1,
        void *p2, DWORD x2)
{
        IDirectSoundBufferImpl *This = impl_from_IDirectSoundBuffer8(iface), *iter;
	HRESULT hres = DS_OK;

	TRACE("(%p,%p,%lu,%p,%lu)\n", This, p1, x1, p2, x2);

	if (!p2)
		x2 = 0;

	if((p1 && ((BYTE*)p1 < This->buffer->memory || (BYTE*)p1 >= This->buffer->memory + This->buflen)) ||
	   (p2 && ((BYTE*)p2 < This->buffer->memory || (BYTE*)p2 >= This->buffer->memory + This->buflen)))
		return DSERR_INVALIDPARAM;

	if (x1 || x2)
	{
		AcquireSRWLockShared(&This->device->buffer_list_lock);
		LIST_FOR_EACH_ENTRY(iter, &This->buffer->buffers, IDirectSoundBufferImpl, entry )
		{
			AcquireSRWLockShared(&iter->lock);
			if (x1)
                        {
			    if(x1 + (DWORD_PTR)p1 - (DWORD_PTR)iter->buffer->memory > iter->buflen)
			      hres = DSERR_INVALIDPARAM;
			    else
			      iter->buffer->lockedbytes -= x1;
                        }

			if (x2)
			{
			    if(x2 + (DWORD_PTR)p2 - (DWORD_PTR)iter->buffer->memory > iter->buflen)
			      hres = DSERR_INVALIDPARAM;
			    else
			      iter->buffer->lockedbytes -= x2;
			}
			ReleaseSRWLockShared(&iter->lock);
		}
		ReleaseSRWLockShared(&This->device->buffer_list_lock);
	}

	return hres;
}

static HRESULT WINAPI IDirectSoundBufferImpl_Restore(IDirectSoundBuffer8 *iface)
{
        IDirectSoundBufferImpl *This = impl_from_IDirectSoundBuffer8(iface);

	FIXME("(%p):stub\n",This);
	return DS_OK;
}

static HRESULT WINAPI IDirectSoundBufferImpl_GetFrequency(IDirectSoundBuffer8 *iface, DWORD *freq)
{
        IDirectSoundBufferImpl *This = impl_from_IDirectSoundBuffer8(iface);

	TRACE("(%p,%p)\n",This,freq);

	if (freq == NULL) {
		WARN("invalid parameter: freq = NULL\n");
		return DSERR_INVALIDPARAM;
	}

	*freq = (This->dsbd.dwFlags & DSBCAPS_CTRL3D) ? This->ds3db_freq : This->freq;
	TRACE("-> %ld\n", *freq);

	return DS_OK;
}

static const char* dump_DSFX_guid(const DSEFFECTDESC *desc)
{
#define FE(guid) if (IsEqualGUID(&guid, &desc->guidDSFXClass)) return #guid
    FE(GUID_DSFX_STANDARD_GARGLE);
    FE(GUID_DSFX_STANDARD_CHORUS);
    FE(GUID_DSFX_STANDARD_FLANGER);
    FE(GUID_DSFX_STANDARD_ECHO);
    FE(GUID_DSFX_STANDARD_DISTORTION);
    FE(GUID_DSFX_STANDARD_COMPRESSOR);
    FE(GUID_DSFX_STANDARD_PARAMEQ);
    FE(GUID_DSFX_STANDARD_I3DL2REVERB);
    FE(GUID_DSFX_WAVES_REVERB);
    FE(GUID_DSFX_SEND);
#undef FE

    return debugstr_guid(&desc->guidDSFXClass);
}

/* Whether a send from a buffer to the mix-in buffer dest would come back to the buffer through dest's own sends.
 * With the device's buffer list locked. */
static BOOL send_makes_loop(const IDirectSoundBufferImpl *from, IDirectSoundBufferImpl *dest, unsigned int depth)
{
	IDirectSoundBufferImpl *next;
	BOOL ret = FALSE;
	int i;

	if (dest == from || depth > 64) return TRUE;
	AcquireSRWLockShared(&dest->lock);
	for (i = 0; i < dest->num_filters && !ret; i++) {
		if (!dest->filters[i].send || !(next = ds_send_get_dest(dest->filters[i].send))) continue;
		ret = send_makes_loop(from, next, depth + 1);
	}
	ReleaseSRWLockShared(&dest->lock);
	return ret;
}

/* A send effect of SetFX() (class GUID_DSFX_SEND): desc->dwReserved1 is the IDirectSoundBuffer of a mix-in buffer of the
 * same device. */
static HRESULT create_send(IDirectSoundBufferImpl *This, const DSEFFECTDESC *desc, struct ds_send **send)
{
	DirectSoundDevice *device = This->device;
	IDirectSoundBufferImpl *dest = NULL;
	HRESULT hr;
	int i;

	AcquireSRWLockShared(&device->buffer_list_lock);
	for (i = 0; i < device->nrofbuffers; i++) {
		if ((DWORD_PTR)&device->buffers[i]->IDirectSoundBuffer8_iface == desc->dwReserved1)
			dest = device->buffers[i];
	}
	if (!dest || !dest->mixin_ring) {
		WARN("%#Ix is no mix-in buffer of this device\n", desc->dwReserved1);
		hr = DSERR_BADSENDBUFFERGUID;
	}
	else if (send_makes_loop(This, dest, 0)) {
		WARN("the send to %p comes back to %p\n", dest, This);
		hr = DSERR_SENDLOOP;
	}
	else hr = ds_send_create(dest, send);
	ReleaseSRWLockShared(&device->buffer_list_lock);
	return hr;
}

static HRESULT WINAPI IDirectSoundBufferImpl_SetFX(IDirectSoundBuffer8 *iface, DWORD dwEffectsCount,
        LPDSEFFECTDESC pDSFXDesc, DWORD *pdwResultCodes)
{
        IDirectSoundBufferImpl *This = impl_from_IDirectSoundBuffer8(iface);
	const WAVEFORMATEXTENSIBLE *wfxe = (const WAVEFORMATEXTENSIBLE *)This->pwfx;
	DSFilter *filters = NULL, *old_filters;
	DWORD u, old_count;
	WAVEFORMATEX format;
	HRESULT hr, hr2;
	DMO_MEDIA_TYPE dmt;
	BOOL ieee, deferred;

	TRACE("(%p,%lu,%p,%p)\n", This, dwEffectsCount, pDSFXDesc, pdwResultCodes);

	if ((dwEffectsCount > 0 && !pDSFXDesc) ||
		(dwEffectsCount == 0 && (pDSFXDesc || pdwResultCodes))
	)
		return E_INVALIDARG;

	if (!(This->dsbd.dwFlags & DSBCAPS_CTRLFX)) {
		WARN("attempted to call SetFX on buffer without DSBCAPS_CTRLFX\n");
		return DSERR_CONTROLUNAVAIL;
	}

	if (This->state != STATE_STOPPED)
		return DSERR_INVALIDCALL;

	if (This->buffer->lockedbytes > 0)
		return DSERR_INVALIDCALL;

	/* the effects of a deferred buffer are placed when it gets its resources */
	deferred = (This->dsbd.dwFlags & DSBCAPS_LOCDEFER) && !This->resources;

	for (u = 0; u < dwEffectsCount; u++) {
		BOOL send = IsEqualGUID(&pDSFXDesc[u].guidDSFXClass, &GUID_DSFX_SEND);

		if (pDSFXDesc[u].dwSize != sizeof(DSEFFECTDESC)
				|| (pDSFXDesc[u].dwFlags & ~(DSFX_LOCHARDWARE | DSFX_LOCSOFTWARE))
				|| (pDSFXDesc[u].dwFlags & (DSFX_LOCHARDWARE | DSFX_LOCSOFTWARE)) == (DSFX_LOCHARDWARE | DSFX_LOCSOFTWARE)
				|| pDSFXDesc[u].dwReserved2 || (pDSFXDesc[u].dwReserved1 && !send)) {
			WARN("invalid description of effect %lu\n", u);
			return DSERR_INVALIDPARAM;
		}
	}

	if (pdwResultCodes)
		for (u=0; u<dwEffectsCount; u++) pdwResultCodes[u] = DSFXR_UNKNOWN;

	hr = DS_OK;

	if (dwEffectsCount) {
		filters = calloc(dwEffectsCount, sizeof(DSFilter));
		if (!filters) {
			WARN("out of memory\n");
			return DSERR_OUTOFMEMORY;
		}

		/* the effects get the buffer's samples: its format as a plain WAVEFORMATEX */
		format = *This->pwfx;
		if (format.wFormatTag == WAVE_FORMAT_EXTENSIBLE) {
			ieee = IsEqualGUID(&wfxe->SubFormat, &KSDATAFORMAT_SUBTYPE_IEEE_FLOAT);
			format.wFormatTag = ieee ? WAVE_FORMAT_IEEE_FLOAT : WAVE_FORMAT_PCM;
		} else
			ieee = format.wFormatTag == WAVE_FORMAT_IEEE_FLOAT;
		format.cbSize = 0;

		dmt.majortype = KSDATAFORMAT_TYPE_AUDIO;
		dmt.subtype = ieee ? KSDATAFORMAT_SUBTYPE_IEEE_FLOAT : KSDATAFORMAT_SUBTYPE_PCM;
		dmt.bFixedSizeSamples = TRUE;
		dmt.bTemporalCompression = FALSE;
		dmt.lSampleSize = This->pwfx->nBlockAlign;
		dmt.formattype = FORMAT_WaveFormatEx;
		dmt.pUnk = NULL;
		dmt.cbFormat = sizeof(WAVEFORMATEX);
		dmt.pbFormat = (BYTE*)&format;
	}

	for (u = 0; u < dwEffectsCount; u++) {
		TRACE("%ld: 0x%08lx, %s\n", u, pDSFXDesc[u].dwFlags, dump_DSFX_guid(&pDSFXDesc[u]));

		filters[u].guid = pDSFXDesc[u].guidDSFXClass;

		if (pDSFXDesc[u].dwFlags & DSFX_LOCHARDWARE) {
			WARN("effect %lu: no effects in hardware\n", u);
			hr2 = DSERR_FXUNAVAILABLE;
		}
		else if (IsEqualGUID(&pDSFXDesc[u].guidDSFXClass, &GUID_DSFX_SEND)) {
			hr2 = create_send(This, &pDSFXDesc[u], &filters[u].send);
			if (hr2 == DSERR_SENDLOOP && pdwResultCodes)
				pdwResultCodes[u] = DSFXR_SENDLOOP;
		}
		else {
			hr2 = CoCreateInstance(&pDSFXDesc[u].guidDSFXClass, NULL, CLSCTX_INPROC_SERVER, &IID_IMediaObject, (LPVOID*)&filters[u].obj);

			if (SUCCEEDED(hr2)) {
				hr2 = IMediaObject_SetInputType(filters[u].obj, 0, &dmt, 0);
				if (FAILED(hr2))
					WARN("Could not set DMO input type\n");
			}

			if (SUCCEEDED(hr2)) {
				hr2 = IMediaObject_SetOutputType(filters[u].obj, 0, &dmt, 0);
				if (FAILED(hr2))
					WARN("Could not set DMO output type\n");
			}

			if (SUCCEEDED(hr2) && FAILED(IMediaObject_QueryInterface(filters[u].obj, &IID_IMediaObjectInPlace, (void*)&filters[u].inplace)))
				filters[u].inplace = NULL;
		}

		if (FAILED(hr2)) {
			if (hr == DS_OK)
				hr = hr2;
		} else if (pdwResultCodes)
			pdwResultCodes[u] = deferred ? DSFXR_UNALLOCATED : DSFXR_LOCSOFTWARE;
	}

	if (FAILED(hr)) {
		/* the effects that could be made are known to be there, nothing is known of the others; the buffer
		 * is left without effects */
		if (pdwResultCodes) {
			for (u = 0; u < dwEffectsCount; u++)
				if (pdwResultCodes[u] == DSFXR_LOCSOFTWARE || pdwResultCodes[u] == DSFXR_UNALLOCATED)
					pdwResultCodes[u] = DSFXR_PRESENT;
		}
		filters_release(filters, dwEffectsCount);
		filters = NULL;
		dwEffectsCount = 0;
	}

	AcquireSRWLockExclusive(&This->lock);
	old_filters = This->filters;
	old_count = This->num_filters;
	This->filters = filters;
	This->num_filters = dwEffectsCount;
	ReleaseSRWLockExclusive(&This->lock);

	filters_release(old_filters, old_count);

	return hr;
}

/* A buffer created with DSBCAPS_LOCDEFER gets its resources before it plays: in software, as every buffer has them
 * (the placement flags of Play() ask for nothing else), and its effects with them. A buffer that has them already
 * keeps them; they go when playback stops. The result codes need as many places as the buffer has effects. */
static HRESULT WINAPI IDirectSoundBufferImpl_AcquireResources(IDirectSoundBuffer8 *iface,
        DWORD dwFlags, DWORD dwEffectsCount, DWORD *pdwResultCodes)
{
        IDirectSoundBufferImpl *This = impl_from_IDirectSoundBuffer8(iface);
	HRESULT hr = DS_OK;
	DWORD u;

	TRACE("(%p,%08lx,%lu,%p)\n",This,dwFlags,dwEffectsCount,pdwResultCodes);

	AcquireSRWLockExclusive(&This->lock);
	if (!(This->dsbd.dwFlags & DSBCAPS_LOCDEFER)) {
		WARN("buffer not created with DSBCAPS_LOCDEFER\n");
		hr = DSERR_INVALIDCALL;
	} else if (pdwResultCodes && dwEffectsCount != This->num_filters) {
		WARN("%lu result codes for %u effects\n", dwEffectsCount, This->num_filters);
		hr = DSERR_INVALIDPARAM;
	} else {
		This->resources = TRUE;
		if (pdwResultCodes)
			for (u = 0; u < dwEffectsCount; u++) pdwResultCodes[u] = DSFXR_LOCSOFTWARE;
	}
	ReleaseSRWLockExclusive(&This->lock);

	return hr;
}

static HRESULT WINAPI IDirectSoundBufferImpl_GetObjectInPath(IDirectSoundBuffer8 *iface,
        REFGUID clsid, DWORD index, REFGUID iid, void **out)
{
    IDirectSoundBufferImpl *This = impl_from_IDirectSoundBuffer8(iface);
    HRESULT hr = DSERR_OBJECTNOTFOUND;
    DWORD i, count = 0;

    TRACE("(%p,%s,%lu,%s,%p)\n", This, debugstr_guid(clsid), index, debugstr_guid(iid), out);

    if (!out)
        return E_INVALIDARG;

    AcquireSRWLockShared(&This->lock);
    for (i = 0; i < This->num_filters; i++)
    {
        if (IsEqualGUID(clsid, &This->filters[i].guid) || IsEqualGUID(clsid, &GUID_All_Objects))
        {
            if (count++ == index)
            {
                if (This->filters[i].send)
                    hr = ds_send_query_interface(This->filters[i].send, iid, out);
                else
                    hr = IMediaObject_QueryInterface(This->filters[i].obj, iid, out);
                break;
            }
        }
    }
    ReleaseSRWLockShared(&This->lock);
    return hr;
}

static HRESULT WINAPI IDirectSoundBufferImpl_Initialize(IDirectSoundBuffer8 *iface,
        IDirectSound *dsound, LPCDSBUFFERDESC dbsd)
{
        IDirectSoundBufferImpl *This = impl_from_IDirectSoundBuffer8(iface);

	WARN("(%p) already initialized\n", This);
	return DSERR_ALREADYINITIALIZED;
}

static HRESULT WINAPI IDirectSoundBufferImpl_GetCaps(IDirectSoundBuffer8 *iface, LPDSBCAPS caps)
{
        IDirectSoundBufferImpl *This = impl_from_IDirectSoundBuffer8(iface);

  	TRACE("(%p)->(%p)\n",This,caps);

	if (caps == NULL) {
		WARN("invalid parameter: caps == NULL\n");
		return DSERR_INVALIDPARAM;
	}

	if (caps->dwSize < sizeof(*caps)) {
		WARN("invalid parameter: caps->dwSize = %ld\n",caps->dwSize);
		return DSERR_INVALIDPARAM;
	}

	caps->dwFlags = This->dsbd.dwFlags;
	caps->dwFlags |= DSBCAPS_LOCSOFTWARE;

	/* a mix-in buffer has the size that was asked for and no memory of that size */
	caps->dwBufferBytes = This->mixin_ring ? This->dsbd.dwBufferBytes : This->buflen;

	/* According to windows, this is zero*/
	caps->dwUnlockTransferRate = 0;
	caps->dwPlayCpuOverhead = 0;

	return DS_OK;
}

static HRESULT WINAPI IDirectSoundBufferImpl_QueryInterface(IDirectSoundBuffer8 *iface, REFIID riid,
        void **ppobj)
{
        IDirectSoundBufferImpl *This = impl_from_IDirectSoundBuffer8(iface);

	TRACE("(%p,%s,%p)\n",This,debugstr_guid(riid),ppobj);

	if (ppobj == NULL) {
		WARN("invalid parameter\n");
		return E_INVALIDARG;
	}

	*ppobj = NULL;	/* assume failure */

	if ( IsEqualGUID(riid, &IID_IUnknown) ||
	     IsEqualGUID(riid, &IID_IDirectSoundBuffer) ||
	     IsEqualGUID(riid, &IID_IDirectSoundBuffer8) ) {
                IDirectSoundBuffer8_AddRef(iface);
                *ppobj = iface;
                return S_OK;
	}

        if ( IsEqualGUID( &IID_IDirectSoundNotify, riid ) ) {
            if(This->dsbd.dwFlags & DSBCAPS_CTRLPOSITIONNOTIFY) {
                IDirectSoundNotify_AddRef(&This->IDirectSoundNotify_iface);
                *ppobj = &This->IDirectSoundNotify_iface;
                return S_OK;
            }

            TRACE( "App requested IDirectSoundNotify without DSBCAPS_CTRLPOSITIONNOTIFY flag.\n");
            return E_NOINTERFACE;
        }

	if ( IsEqualGUID( &IID_IDirectSound3DBuffer, riid ) ) {
            if(This->dsbd.dwFlags & DSBCAPS_CTRL3D){
                IDirectSound3DBuffer_AddRef(&This->IDirectSound3DBuffer_iface);
                *ppobj = &This->IDirectSound3DBuffer_iface;
                return S_OK;
            }
            TRACE("app requested IDirectSound3DBuffer on non-3D secondary buffer\n");
            return E_NOINTERFACE;
	}

	if ( IsEqualGUID( &IID_IDirectSound3DListener, riid ) ) {
		ERR("app requested IDirectSound3DListener on secondary buffer\n");
		return E_NOINTERFACE;
	}

	if ( IsEqualGUID( &IID_IKsPropertySet, riid ) ) {
                IKsPropertySet_AddRef(&This->IKsPropertySet_iface);
                *ppobj = &This->IKsPropertySet_iface;
                return S_OK;
	}

	FIXME( "Unknown IID %s\n", debugstr_guid( riid ) );

	return E_NOINTERFACE;
}

static const IDirectSoundBuffer8Vtbl dsbvt =
{
	IDirectSoundBufferImpl_QueryInterface,
	IDirectSoundBufferImpl_AddRef,
	IDirectSoundBufferImpl_Release,
	IDirectSoundBufferImpl_GetCaps,
	IDirectSoundBufferImpl_GetCurrentPosition,
	IDirectSoundBufferImpl_GetFormat,
	IDirectSoundBufferImpl_GetVolume,
	IDirectSoundBufferImpl_GetPan,
	IDirectSoundBufferImpl_GetFrequency,
	IDirectSoundBufferImpl_GetStatus,
	IDirectSoundBufferImpl_Initialize,
	IDirectSoundBufferImpl_Lock,
	IDirectSoundBufferImpl_Play,
	IDirectSoundBufferImpl_SetCurrentPosition,
	IDirectSoundBufferImpl_SetFormat,
	IDirectSoundBufferImpl_SetVolume,
	IDirectSoundBufferImpl_SetPan,
	IDirectSoundBufferImpl_SetFrequency,
	IDirectSoundBufferImpl_Stop,
	IDirectSoundBufferImpl_Unlock,
	IDirectSoundBufferImpl_Restore,
	IDirectSoundBufferImpl_SetFX,
	IDirectSoundBufferImpl_AcquireResources,
	IDirectSoundBufferImpl_GetObjectInPath
};

HRESULT secondarybuffer_create(DirectSoundDevice *device, const DSBUFFERDESC *dsbd,
        IDirectSoundBuffer **buffer)
{
	IDirectSoundBufferImpl *dsb;
	LPWAVEFORMATEX wfex = dsbd->lpwfxFormat;
	HRESULT err = DS_OK;
	DWORD capf = 0;
	size_t bufsize;
	BOOL mixin = !!(dsbd->dwFlags & DSBCAPS_MIXIN);

        TRACE("(%p,%p,%p)\n", device, dsbd, buffer);

	/* a mix-in buffer has no memory for the application, whatever size is asked for */
	if (!mixin && (dsbd->dwBufferBytes < DSBSIZE_MIN || dsbd->dwBufferBytes > DSBSIZE_MAX)) {
		WARN("invalid parameter: dsbd->dwBufferBytes = %ld\n", dsbd->dwBufferBytes);
		return DSERR_INVALIDPARAM; /* FIXME: which error? */
	}

	/* a buffer with effects holds at least DSBSIZE_FX_MIN milliseconds */
	if ((dsbd->dwFlags & DSBCAPS_CTRLFX) && !mixin
			&& dsbd->dwBufferBytes < MulDiv(wfex->nAvgBytesPerSec, DSBSIZE_FX_MIN, 1000)) {
		WARN("%ld bytes are less than %u ms for effects\n", dsbd->dwBufferBytes, DSBSIZE_FX_MIN);
		return DSERR_BUFFERTOOSMALL;
	}

	dsb = calloc(1, sizeof(*dsb));

        if (!dsb)
		return DSERR_OUTOFMEMORY;

	TRACE("Created buffer at %p\n", dsb);

        dsb->ref = 1;
        dsb->refn = 0;
        dsb->ref3D = 0;
        dsb->refiks = 0;
        dsb->numIfaces = 1;
	dsb->device = device;
	dsb->IDirectSoundBuffer8_iface.lpVtbl = &dsbvt;
        dsb->IDirectSoundNotify_iface.lpVtbl = &dsnvt;
        dsb->IDirectSound3DBuffer_iface.lpVtbl = &ds3dbvt;
        dsb->IKsPropertySet_iface.lpVtbl = &iksbvt;

	/* size depends on version */
	CopyMemory(&dsb->dsbd, dsbd, dsbd->dwSize);

	dsb->pwfx = DSOUND_CopyFormat(wfex);
        if (!dsb->pwfx) {
                IDirectSoundBuffer8_Release(&dsb->IDirectSoundBuffer8_iface);
		return DSERR_OUTOFMEMORY;
	}

	if (mixin) {
		/* a second of the format: the positions the mixer keeps go round in it */
		dsb->buflen = dsbd->lpwfxFormat->nSamplesPerSec * dsbd->lpwfxFormat->nBlockAlign;
		dsb->mixin_ring_frames = dsbd->lpwfxFormat->nSamplesPerSec;
		dsb->mixin_ring = calloc(dsb->mixin_ring_frames * dsbd->lpwfxFormat->nChannels, sizeof(float));
		if (!dsb->mixin_ring) {
			IDirectSoundBuffer8_Release(&dsb->IDirectSoundBuffer8_iface);
			return DSERR_OUTOFMEMORY;
		}
	}
	else if (dsbd->dwBufferBytes % dsbd->lpwfxFormat->nBlockAlign)
		dsb->buflen = dsbd->dwBufferBytes +
			(dsbd->lpwfxFormat->nBlockAlign -
			(dsbd->dwBufferBytes % dsbd->lpwfxFormat->nBlockAlign));
	else
		dsb->buflen = dsbd->dwBufferBytes;

	dsb->freq = dsbd->lpwfxFormat->nSamplesPerSec;
	dsb->notifies = NULL;
	dsb->nrofnotifies = 0;

	/* Check necessary hardware mixing capabilities */
	if (wfex->nChannels==2) capf |= DSCAPS_SECONDARYSTEREO;
	else capf |= DSCAPS_SECONDARYMONO;
	if (wfex->wBitsPerSample==16) capf |= DSCAPS_SECONDARY16BIT;
	else capf |= DSCAPS_SECONDARY8BIT;

	TRACE("capf = 0x%08lx, device->drvcaps.dwFlags = 0x%08lx\n", capf, device->drvcaps.dwFlags);

	/* Allocate an empty buffer */
	bufsize = (sizeof(*(dsb->buffer)) + sizeof(void *) - 1) & ~(sizeof(void *) - 1);
	dsb->buffer = malloc(bufsize + dsb->buflen);
        if (!dsb->buffer) {
                IDirectSoundBuffer8_Release(&dsb->IDirectSoundBuffer8_iface);
		return DSERR_OUTOFMEMORY;
	}

	/* Allocate system memory for buffer */
	dsb->buffer->memory = (BYTE *)dsb->buffer + bufsize;

	dsb->buffer->ref = 1;
	dsb->buffer->lockedbytes = 0;
	list_init(&dsb->buffer->buffers);
	list_add_head(&dsb->buffer->buffers, &dsb->entry);
	FillMemory(dsb->buffer->memory, dsb->buflen, dsbd->lpwfxFormat->wBitsPerSample == 8 ? 128 : 0);

	/* It's not necessary to initialize values to zero since */
	/* we allocated this structure with calloc... */
	dsb->sec_mixpos = 0;
	dsb->sec_playpos = 0;
	dsb->state = STATE_STOPPED;

	if (dsb->dsbd.dwFlags & DSBCAPS_CTRL3D) {
		dsb->ds3db_ds3db.dwSize = sizeof(DS3DBUFFER);
		dsb->ds3db_ds3db.vPosition.x = 0.0;
		dsb->ds3db_ds3db.vPosition.y = 0.0;
		dsb->ds3db_ds3db.vPosition.z = 0.0;
		dsb->ds3db_ds3db.vVelocity.x = 0.0;
		dsb->ds3db_ds3db.vVelocity.y = 0.0;
		dsb->ds3db_ds3db.vVelocity.z = 0.0;
		dsb->ds3db_ds3db.dwInsideConeAngle = DS3D_DEFAULTCONEANGLE;
		dsb->ds3db_ds3db.dwOutsideConeAngle = DS3D_DEFAULTCONEANGLE;
		dsb->ds3db_ds3db.vConeOrientation.x = 0.0;
		dsb->ds3db_ds3db.vConeOrientation.y = 0.0;
		dsb->ds3db_ds3db.vConeOrientation.z = 0.0;
		dsb->ds3db_ds3db.lConeOutsideVolume = DS3D_DEFAULTCONEOUTSIDEVOLUME;
		dsb->ds3db_ds3db.flMinDistance = DS3D_DEFAULTMINDISTANCE;
		dsb->ds3db_ds3db.flMaxDistance = DS3D_DEFAULTMAXDISTANCE;
		dsb->ds3db_ds3db.dwMode = DS3DMODE_NORMAL;

		dsb->ds3db_freq = dsbd->lpwfxFormat->nSamplesPerSec;

		dsb->ds3db_need_recalc = FALSE;
		DSOUND_Calc3DBuffer(dsb);
	} else {
		DSOUND_RecalcVolPan(&(dsb->volpan));

		/* calculate fragment size and write lead */
		DSOUND_RecalcFormat(dsb);
	}

	dsb->input_tail = malloc(dsb->pwfx->nChannels * dsb->input_delay * sizeof(float));
	if(!dsb->input_tail) {
		IDirectSoundBuffer8_Release(&dsb->IDirectSoundBuffer8_iface);
		return DSERR_OUTOFMEMORY;
	}

        InitializeSRWLock(&dsb->lock);

        /* register buffer */
        err = DirectSoundDevice_AddBuffer(device, dsb);
        if (err == DS_OK)
                *buffer = (IDirectSoundBuffer*)&dsb->IDirectSoundBuffer8_iface;
        else
                IDirectSoundBuffer8_Release(&dsb->IDirectSoundBuffer8_iface);

	return err;
}

void secondarybuffer_destroy(IDirectSoundBufferImpl *This)
{
    ULONG ref = InterlockedIncrement(&This->numIfaces);

    if (ref > 1)
        WARN("Destroying buffer with %lu in use interfaces\n", ref - 1);

    if (This->dsbd.dwFlags & DSBCAPS_LOCHARDWARE)
        This->device->drvcaps.dwFreeHwMixingAllBuffers++;

    DirectSoundDevice_RemoveBuffer(This->device, This);

    This->buffer->ref--;
    list_remove(&This->entry);
    if (This->buffer->ref == 0)
        free(This->buffer);

    free(This->notifies);
    free(This->pwfx);
    free(This->input_tail);
    free(This->mixin_ring);

    filters_release(This->filters, This->num_filters);

    TRACE("(%p) released\n", This);

    free(This);
}

BOOL secondarybuffer_is_audible(IDirectSoundBufferImpl *This)
{
    UINT i;
    for (i = 0; i < This->device->pwfx->nChannels; i++) {
        if (This->volpan.dwTotalAmpFactor[i] != 0)
            return TRUE;
    }

   return FALSE;
}

HRESULT IDirectSoundBufferImpl_Duplicate(
    DirectSoundDevice *device,
    IDirectSoundBufferImpl **ppdsb,
    IDirectSoundBufferImpl *pdsb)
{
    IDirectSoundBufferImpl *dsb;
    HRESULT hres = DS_OK;
    void *input_tail;

    TRACE("(%p,%p,%p)\n", device, ppdsb, pdsb);

    dsb = malloc(sizeof(*dsb));
    if (dsb == NULL) {
        WARN("out of memory\n");
        *ppdsb = NULL;
        return DSERR_OUTOFMEMORY;
    }

    input_tail = malloc(pdsb->pwfx->nChannels * pdsb->input_delay * sizeof(float));
    if (input_tail == NULL) {
        free(dsb);
        *ppdsb = NULL;
        return DSERR_OUTOFMEMORY;
    }

    AcquireSRWLockShared(&pdsb->lock);

    CopyMemory(dsb, pdsb, sizeof(*dsb));

    dsb->pwfx = DSOUND_CopyFormat(pdsb->pwfx);

    ReleaseSRWLockShared(&pdsb->lock);

    if (dsb->pwfx == NULL) {
        free(input_tail);
        free(dsb);
        *ppdsb = NULL;
        return DSERR_OUTOFMEMORY;
    }

    /* the effects are the original's alone */
    dsb->filters = NULL;
    dsb->num_filters = 0;

    dsb->buffer->ref++;
    list_add_head(&dsb->buffer->buffers, &dsb->entry);
    dsb->ref = 0;
    dsb->refn = 0;
    dsb->ref3D = 0;
    dsb->refiks = 0;
    dsb->numIfaces = 0;
    dsb->state = STATE_STOPPED;
    dsb->resources = FALSE;
    dsb->sec_mixpos = 0;
    dsb->sec_playpos = 0;
    dsb->notifies = NULL;
    dsb->nrofnotifies = 0;
    dsb->device = device;
    dsb->input_tail = input_tail;
    DSOUND_RecalcFormat(dsb);

    InitializeSRWLock(&dsb->lock);

    /* register buffer */
    hres = DirectSoundDevice_AddBuffer(device, dsb);
    if (hres != DS_OK) {
        list_remove(&dsb->entry);
        dsb->buffer->ref--;
        free(dsb->pwfx);
        free(dsb->input_tail);
        free(dsb);
        dsb = NULL;
    }else
        IDirectSoundBuffer8_AddRef(&dsb->IDirectSoundBuffer8_iface);

    *ppdsb = dsb;
    return hres;
}

/*******************************************************************************
 *              IKsPropertySet
 */

static inline IDirectSoundBufferImpl *impl_from_IKsPropertySet(IKsPropertySet *iface)
{
    return CONTAINING_RECORD(iface, IDirectSoundBufferImpl, IKsPropertySet_iface);
}

/* IUnknown methods */
static HRESULT WINAPI IKsPropertySetImpl_QueryInterface(IKsPropertySet *iface, REFIID riid,
        void **ppobj)
{
    IDirectSoundBufferImpl *This = impl_from_IKsPropertySet(iface);

    TRACE("(%p,%s,%p)\n",This,debugstr_guid(riid),ppobj);

    return IDirectSoundBuffer8_QueryInterface(&This->IDirectSoundBuffer8_iface, riid, ppobj);
}

static ULONG WINAPI IKsPropertySetImpl_AddRef(IKsPropertySet *iface)
{
    IDirectSoundBufferImpl *This = impl_from_IKsPropertySet(iface);
    ULONG ref = InterlockedIncrement(&This->refiks);

    TRACE("(%p) ref %ld\n", This, ref);

    if(ref == 1)
        InterlockedIncrement(&This->numIfaces);

    return ref;
}

static ULONG WINAPI IKsPropertySetImpl_Release(IKsPropertySet *iface)
{
    IDirectSoundBufferImpl *This = impl_from_IKsPropertySet(iface);
    ULONG ref;

    if (is_primary_buffer(This)){
        ref = capped_refcount_dec(&This->refiks);
        if(!ref)
            capped_refcount_dec(&This->numIfaces);
        TRACE("(%p) ref %ld\n", This, ref);
        return ref;
    }

    ref = InterlockedDecrement(&This->refiks);
    if (!ref && !InterlockedDecrement(&This->numIfaces))
        secondarybuffer_destroy(This);

    TRACE("(%p) ref %ld\n", This, ref);

    return ref;
}

static HRESULT WINAPI IKsPropertySetImpl_Get(IKsPropertySet *iface, REFGUID guidPropSet,
        ULONG dwPropID, void *pInstanceData, ULONG cbInstanceData, void *pPropData,
        ULONG cbPropData, ULONG *pcbReturned)
{
    IDirectSoundBufferImpl *This = impl_from_IKsPropertySet(iface);

    TRACE("(iface=%p,guidPropSet=%s,dwPropID=%ld,pInstanceData=%p,cbInstanceData=%ld,pPropData=%p,cbPropData=%ld,pcbReturned=%p)\n",
    This,debugstr_guid(guidPropSet),dwPropID,pInstanceData,cbInstanceData,pPropData,cbPropData,pcbReturned);

    return E_PROP_ID_UNSUPPORTED;
}

static HRESULT WINAPI IKsPropertySetImpl_Set(IKsPropertySet *iface, REFGUID guidPropSet,
        ULONG dwPropID, void *pInstanceData, ULONG cbInstanceData, void *pPropData,
        ULONG cbPropData)
{
    IDirectSoundBufferImpl *This = impl_from_IKsPropertySet(iface);

    TRACE("(%p,%s,%ld,%p,%ld,%p,%ld)\n",This,debugstr_guid(guidPropSet),dwPropID,pInstanceData,cbInstanceData,pPropData,cbPropData);

    return E_PROP_ID_UNSUPPORTED;
}

static HRESULT WINAPI IKsPropertySetImpl_QuerySupport(IKsPropertySet *iface, REFGUID guidPropSet,
        ULONG dwPropID, ULONG *pTypeSupport)
{
    IDirectSoundBufferImpl *This = impl_from_IKsPropertySet(iface);

    TRACE("(%p,%s,%ld,%p)\n",This,debugstr_guid(guidPropSet),dwPropID,pTypeSupport);

    return E_PROP_ID_UNSUPPORTED;
}

const IKsPropertySetVtbl iksbvt = {
    IKsPropertySetImpl_QueryInterface,
    IKsPropertySetImpl_AddRef,
    IKsPropertySetImpl_Release,
    IKsPropertySetImpl_Get,
    IKsPropertySetImpl_Set,
    IKsPropertySetImpl_QuerySupport
};
