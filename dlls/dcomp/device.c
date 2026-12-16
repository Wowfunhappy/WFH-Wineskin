/*
 * Copyright 2020 Nikolay Sivov for CodeWeavers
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
#include <math.h>

#define COBJMACROS
#include "windef.h"
#include "winbase.h"
#include "wingdi.h"
#include "winuser.h"
#include "objidl.h"
#include "dxgi1_6.h"
#include "d2d1_1.h"
#include "dcomptypes.h"
#include "dcompanimation.h"
#include "initguid.h"
#include "dcomp.h"
#include "wine/wined3d.h"
#include "wine/winedxgi.h"
#include "wine/debug.h"
#include "wine/list.h"

WINE_DEFAULT_DEBUG_CHANNEL(dcomp);

/* WINESKIN: the DirectComposition device of DCompositionCreateDevice(): targets for windows and trees of visuals whose
 * content is a swap chain for composition (IDXGIFactory2::CreateSwapChainForComposition()). Commit() places each such
 * swap chain in the target's window at the visual's offset, cut to the visuals' clips, at its own size; dxgi.dll shows
 * its presents there (IWineDXGICompositionSwapChain). A window shows one swap chain: the first in drawing order.
 * Not done (E_NOTIMPL): surfaces, transforms other than translations, effects, animations, clip objects. Alpha is not
 * blended with the window, the rest of a window that shows a swap chain is black, and a window keeps the last picture
 * of a swap chain that leaves it. WINESKIN_NO_DCOMP=1 turns it all off. */

static CRITICAL_SECTION dcomp_cs;
static CRITICAL_SECTION_DEBUG dcomp_cs_debug =
{
    0, 0, &dcomp_cs,
    { &dcomp_cs_debug.ProcessLocksList, &dcomp_cs_debug.ProcessLocksList },
      0, 0, { (DWORD_PTR)(__FILE__ ": dcomp_cs") }
};
static CRITICAL_SECTION dcomp_cs = { &dcomp_cs_debug, -1, 0, 0, 0, 0 };

static struct list dcomp_targets = LIST_INIT(dcomp_targets);

static BOOL dcomp_disabled(void)
{
    char value[2];

    return GetEnvironmentVariableA("WINESKIN_NO_DCOMP", value, sizeof(value)) == 1 && value[0] == '1';
}

struct dcomp_device
{
    IDCompositionDevice IDCompositionDevice_iface;
    LONG refcount;
    IDXGIDevice *dxgi_device;
    struct list targets;
    struct list placements;
};

/* A swap chain that Commit() placed in a window. */
struct dcomp_placement
{
    struct list entry;
    IWineDXGICompositionSwapChain *swapchain;
    struct dcomp_target *target;
    POINT origin;
    BOOL clipped;
    RECT clip;
    BOOL seen;
};

struct dcomp_target
{
    IDCompositionTarget IDCompositionTarget_iface;
    LONG refcount;
    struct dcomp_device *device;
    HWND hwnd;
    BOOL topmost;
    struct dcomp_visual *root;
    BOOL filled; /* during Commit(): a swap chain is placed in the window */
    struct list entry;
    struct list global_entry;
};

struct dcomp_visual
{
    IDCompositionVisual IDCompositionVisual_iface;
    LONG refcount;
    struct dcomp_device *device;
    float offset_x, offset_y;
    float transform_x, transform_y;
    BOOL clipped;
    D2D_RECT_F clip;
    IUnknown *content;
    enum DCOMPOSITION_BITMAP_INTERPOLATION_MODE interpolation_mode;
    enum DCOMPOSITION_BORDER_MODE border_mode;
    enum DCOMPOSITION_COMPOSITE_MODE composite_mode;
    struct dcomp_visual *parent;
    struct dcomp_target *root_of;
    struct list children;
    struct list entry;
};

static const struct IDCompositionVisualVtbl dcomp_visual_vtbl;

static inline struct dcomp_device *impl_from_IDCompositionDevice(IDCompositionDevice *iface)
{
    return CONTAINING_RECORD(iface, struct dcomp_device, IDCompositionDevice_iface);
}

static inline struct dcomp_target *impl_from_IDCompositionTarget(IDCompositionTarget *iface)
{
    return CONTAINING_RECORD(iface, struct dcomp_target, IDCompositionTarget_iface);
}

static inline struct dcomp_visual *impl_from_IDCompositionVisual(IDCompositionVisual *iface)
{
    return CONTAINING_RECORD(iface, struct dcomp_visual, IDCompositionVisual_iface);
}

static struct dcomp_visual *unsafe_impl_from_IDCompositionVisual(IDCompositionVisual *iface)
{
    if (!iface || iface->lpVtbl != &dcomp_visual_vtbl)
        return NULL;
    return impl_from_IDCompositionVisual(iface);
}

/* Called with dcomp_cs held. */
static void dcomp_placement_remove(struct dcomp_placement *placement)
{
    IWineDXGICompositionSwapChain_set_composition_target(placement->swapchain, NULL, NULL, NULL);
    IWineDXGICompositionSwapChain_Release(placement->swapchain);
    list_remove(&placement->entry);
    free(placement);
}

static LONG dcomp_round(float value)
{
    if (value >= 2147483647.0f)
        return 2147483647;
    if (value <= -2147483647.0f)
        return -2147483647;
    return lroundf(value);
}

/* Called with dcomp_cs held. */
static void dcomp_device_place_content(struct dcomp_device *device, struct dcomp_target *target,
        IUnknown *content, float x, float y, const D2D_RECT_F *clip)
{
    IWineDXGICompositionSwapChain *swapchain;
    struct dcomp_placement *placement, *found = NULL;
    BOOL changed;
    POINT origin;
    RECT rect;
    HRESULT hr;

    if (FAILED(IUnknown_QueryInterface(content, &IID_IWineDXGICompositionSwapChain, (void **)&swapchain)))
        return;

    LIST_FOR_EACH_ENTRY(placement, &device->placements, struct dcomp_placement, entry)
    {
        if (placement->swapchain == swapchain)
        {
            found = placement;
            break;
        }
    }

    if ((found && found->seen) || target->filled)
    {
        FIXME("Swapchain %p in window %p: a swapchain is shown once, a window shows one.\n", swapchain, target->hwnd);
        IWineDXGICompositionSwapChain_Release(swapchain);
        return;
    }

    origin.x = dcomp_round(x);
    origin.y = dcomp_round(y);
    if (clip)
        SetRect(&rect, dcomp_round(clip->left), dcomp_round(clip->top), dcomp_round(clip->right), dcomp_round(clip->bottom));

    if (!found)
    {
        if (!(found = calloc(1, sizeof(*found))))
        {
            IWineDXGICompositionSwapChain_Release(swapchain);
            return;
        }
        IWineDXGICompositionSwapChain_AddRef(found->swapchain = swapchain);
        list_add_tail(&device->placements, &found->entry);
        changed = TRUE;
    }
    else
    {
        changed = found->target != target || found->origin.x != origin.x || found->origin.y != origin.y
                || found->clipped != !!clip || (clip && !EqualRect(&found->clip, &rect));
    }
    IWineDXGICompositionSwapChain_Release(swapchain);

    found->seen = TRUE;
    found->target = target;
    found->origin = origin;
    if ((found->clipped = !!clip))
        found->clip = rect;
    target->filled = TRUE;

    if (changed && FAILED(hr = IWineDXGICompositionSwapChain_set_composition_target(found->swapchain,
            target->hwnd, &found->origin, found->clipped ? &found->clip : NULL)))
    {
        WARN("Failed to place swapchain %p in window %p, hr %#lx.\n", found->swapchain, target->hwnd, hr);
        dcomp_placement_remove(found);
    }
}

/* Called with dcomp_cs held. x and y are the window position of the parent's origin; clip is in window coordinates. */
static void dcomp_visual_place(struct dcomp_device *device, struct dcomp_target *target,
        struct dcomp_visual *visual, float x, float y, const D2D_RECT_F *clip)
{
    struct dcomp_visual *child;
    D2D_RECT_F visual_clip;

    x += visual->offset_x + visual->transform_x;
    y += visual->offset_y + visual->transform_y;

    if (visual->clipped)
    {
        visual_clip.left = visual->clip.left + x;
        visual_clip.top = visual->clip.top + y;
        visual_clip.right = visual->clip.right + x;
        visual_clip.bottom = visual->clip.bottom + y;
        if (clip)
        {
            visual_clip.left = max(visual_clip.left, clip->left);
            visual_clip.top = max(visual_clip.top, clip->top);
            visual_clip.right = min(visual_clip.right, clip->right);
            visual_clip.bottom = min(visual_clip.bottom, clip->bottom);
        }
        clip = &visual_clip;
    }

    if (visual->content)
        dcomp_device_place_content(device, target, visual->content, x, y, clip);

    LIST_FOR_EACH_ENTRY(child, &visual->children, struct dcomp_visual, entry)
        dcomp_visual_place(device, target, child, x, y, clip);
}

/* IDCompositionVisual */

static HRESULT STDMETHODCALLTYPE dcomp_visual_QueryInterface(IDCompositionVisual *iface, REFIID iid, void **out)
{
    TRACE("iface %p, iid %s, out %p.\n", iface, debugstr_guid(iid), out);

    if (IsEqualGUID(iid, &IID_IDCompositionVisual) || IsEqualGUID(iid, &IID_IUnknown))
    {
        IDCompositionVisual_AddRef(*out = iface);
        return S_OK;
    }

    WARN("%s not implemented.\n", debugstr_guid(iid));
    *out = NULL;
    return E_NOINTERFACE;
}

static ULONG STDMETHODCALLTYPE dcomp_visual_AddRef(IDCompositionVisual *iface)
{
    struct dcomp_visual *visual = impl_from_IDCompositionVisual(iface);
    ULONG refcount = InterlockedIncrement(&visual->refcount);

    TRACE("%p increasing refcount to %lu.\n", iface, refcount);
    return refcount;
}

static ULONG STDMETHODCALLTYPE dcomp_visual_Release(IDCompositionVisual *iface)
{
    struct dcomp_visual *visual = impl_from_IDCompositionVisual(iface);
    ULONG refcount = InterlockedDecrement(&visual->refcount);
    struct dcomp_visual *child, *next;

    TRACE("%p decreasing refcount to %lu.\n", iface, refcount);

    if (!refcount)
    {
        EnterCriticalSection(&dcomp_cs);
        LIST_FOR_EACH_ENTRY_SAFE(child, next, &visual->children, struct dcomp_visual, entry)
        {
            list_remove(&child->entry);
            child->parent = NULL;
            IDCompositionVisual_Release(&child->IDCompositionVisual_iface);
        }
        LeaveCriticalSection(&dcomp_cs);
        if (visual->content)
            IUnknown_Release(visual->content);
        IDCompositionDevice_Release(&visual->device->IDCompositionDevice_iface);
        free(visual);
    }
    return refcount;
}

static HRESULT STDMETHODCALLTYPE dcomp_visual_SetOffsetXAnimation(IDCompositionVisual *iface,
        IDCompositionAnimation *animation)
{
    FIXME("iface %p, animation %p stub!\n", iface, animation);
    return E_NOTIMPL;
}

static HRESULT STDMETHODCALLTYPE dcomp_visual_SetOffsetX(IDCompositionVisual *iface, float offset_x)
{
    struct dcomp_visual *visual = impl_from_IDCompositionVisual(iface);

    TRACE("iface %p, offset_x %.8e.\n", iface, offset_x);

    EnterCriticalSection(&dcomp_cs);
    visual->offset_x = offset_x;
    LeaveCriticalSection(&dcomp_cs);
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE dcomp_visual_SetOffsetYAnimation(IDCompositionVisual *iface,
        IDCompositionAnimation *animation)
{
    FIXME("iface %p, animation %p stub!\n", iface, animation);
    return E_NOTIMPL;
}

static HRESULT STDMETHODCALLTYPE dcomp_visual_SetOffsetY(IDCompositionVisual *iface, float offset_y)
{
    struct dcomp_visual *visual = impl_from_IDCompositionVisual(iface);

    TRACE("iface %p, offset_y %.8e.\n", iface, offset_y);

    EnterCriticalSection(&dcomp_cs);
    visual->offset_y = offset_y;
    LeaveCriticalSection(&dcomp_cs);
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE dcomp_visual_SetTransformObject(IDCompositionVisual *iface,
        IDCompositionTransform *transform)
{
    struct dcomp_visual *visual = impl_from_IDCompositionVisual(iface);

    TRACE("iface %p, transform %p.\n", iface, transform);

    if (transform)
    {
        FIXME("Transform objects are not implemented.\n");
        return E_NOTIMPL;
    }

    EnterCriticalSection(&dcomp_cs);
    visual->transform_x = visual->transform_y = 0.0f;
    LeaveCriticalSection(&dcomp_cs);
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE dcomp_visual_SetTransform(IDCompositionVisual *iface, const D2D_MATRIX_3X2_F *matrix)
{
    struct dcomp_visual *visual = impl_from_IDCompositionVisual(iface);

    TRACE("iface %p, matrix %p.\n", iface, matrix);

    if (!matrix)
        return E_INVALIDARG;

    if (matrix->_11 != 1.0f || matrix->_12 != 0.0f || matrix->_21 != 0.0f || matrix->_22 != 1.0f)
    {
        FIXME("Transform {%.8e, %.8e, %.8e, %.8e} is not a translation.\n",
                matrix->_11, matrix->_12, matrix->_21, matrix->_22);
        return E_NOTIMPL;
    }

    EnterCriticalSection(&dcomp_cs);
    visual->transform_x = matrix->_31;
    visual->transform_y = matrix->_32;
    LeaveCriticalSection(&dcomp_cs);
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE dcomp_visual_SetTransformParent(IDCompositionVisual *iface,
        IDCompositionVisual *parent)
{
    TRACE("iface %p, parent %p.\n", iface, parent);

    if (parent)
    {
        FIXME("Transform parents are not implemented.\n");
        return E_NOTIMPL;
    }
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE dcomp_visual_SetEffect(IDCompositionVisual *iface, IDCompositionEffect *effect)
{
    TRACE("iface %p, effect %p.\n", iface, effect);

    if (effect)
    {
        FIXME("Effects are not implemented.\n");
        return E_NOTIMPL;
    }
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE dcomp_visual_SetBitmapInterpolationMode(IDCompositionVisual *iface,
        enum DCOMPOSITION_BITMAP_INTERPOLATION_MODE mode)
{
    struct dcomp_visual *visual = impl_from_IDCompositionVisual(iface);

    TRACE("iface %p, mode %#x.\n", iface, mode);

    if (mode != DCOMPOSITION_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR
            && mode != DCOMPOSITION_BITMAP_INTERPOLATION_MODE_LINEAR
            && mode != DCOMPOSITION_BITMAP_INTERPOLATION_MODE_INHERIT)
        return E_INVALIDARG;

    /* Content is shown at its own size, so sampling makes no difference. */
    visual->interpolation_mode = mode;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE dcomp_visual_SetBorderMode(IDCompositionVisual *iface,
        enum DCOMPOSITION_BORDER_MODE mode)
{
    struct dcomp_visual *visual = impl_from_IDCompositionVisual(iface);

    TRACE("iface %p, mode %#x.\n", iface, mode);

    if (mode != DCOMPOSITION_BORDER_MODE_SOFT && mode != DCOMPOSITION_BORDER_MODE_HARD
            && mode != DCOMPOSITION_BORDER_MODE_INHERIT)
        return E_INVALIDARG;

    /* Content and clips are placed on whole pixels, so their edges are hard either way. */
    visual->border_mode = mode;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE dcomp_visual_SetClipObject(IDCompositionVisual *iface, IDCompositionClip *clip)
{
    struct dcomp_visual *visual = impl_from_IDCompositionVisual(iface);

    TRACE("iface %p, clip %p.\n", iface, clip);

    if (clip)
    {
        FIXME("Clip objects are not implemented.\n");
        return E_NOTIMPL;
    }

    EnterCriticalSection(&dcomp_cs);
    visual->clipped = FALSE;
    LeaveCriticalSection(&dcomp_cs);
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE dcomp_visual_SetClip(IDCompositionVisual *iface, const D2D_RECT_F *rect)
{
    struct dcomp_visual *visual = impl_from_IDCompositionVisual(iface);

    TRACE("iface %p, rect %p.\n", iface, rect);

    if (!rect)
        return E_INVALIDARG;

    TRACE("Clip {%.8e, %.8e, %.8e, %.8e}.\n", rect->left, rect->top, rect->right, rect->bottom);

    EnterCriticalSection(&dcomp_cs);
    visual->clipped = TRUE;
    visual->clip = *rect;
    LeaveCriticalSection(&dcomp_cs);
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE dcomp_visual_SetContent(IDCompositionVisual *iface, IUnknown *content)
{
    struct dcomp_visual *visual = impl_from_IDCompositionVisual(iface);
    IWineDXGICompositionSwapChain *swapchain;
    IUnknown *old;

    TRACE("iface %p, content %p.\n", iface, content);

    if (content)
    {
        if (FAILED(IUnknown_QueryInterface(content, &IID_IWineDXGICompositionSwapChain, (void **)&swapchain)))
        {
            WARN("Content %p is not a swapchain for composition.\n", content);
            return E_INVALIDARG;
        }
        IWineDXGICompositionSwapChain_Release(swapchain);
        IUnknown_AddRef(content);
    }

    EnterCriticalSection(&dcomp_cs);
    old = visual->content;
    visual->content = content;
    LeaveCriticalSection(&dcomp_cs);

    if (old)
        IUnknown_Release(old);
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE dcomp_visual_AddVisual(IDCompositionVisual *iface, IDCompositionVisual *child_iface,
        BOOL insert_above, IDCompositionVisual *reference_iface)
{
    struct dcomp_visual *visual = impl_from_IDCompositionVisual(iface);
    struct dcomp_visual *child = unsafe_impl_from_IDCompositionVisual(child_iface);
    struct dcomp_visual *reference = unsafe_impl_from_IDCompositionVisual(reference_iface);
    struct dcomp_visual *ancestor;
    HRESULT hr = S_OK;

    TRACE("iface %p, visual %p, insert_above %d, reference_visual %p.\n",
            iface, child_iface, insert_above, reference_iface);

    if (!child || child->device != visual->device || (reference_iface && !reference))
        return E_INVALIDARG;

    EnterCriticalSection(&dcomp_cs);
    for (ancestor = visual; ancestor; ancestor = ancestor->parent)
    {
        if (ancestor == child)
            break;
    }
    if (ancestor || child->parent || child->root_of || (reference && reference->parent != visual))
    {
        WARN("Visual %p can't be added here.\n", child_iface);
        hr = E_INVALIDARG;
    }
    else
    {
        IDCompositionVisual_AddRef(child_iface);
        child->parent = visual;
        /* Later in the list is drawn later, above. */
        if (reference)
        {
            if (insert_above)
                list_add_after(&reference->entry, &child->entry);
            else
                list_add_before(&reference->entry, &child->entry);
        }
        else if (insert_above)
        {
            list_add_tail(&visual->children, &child->entry);
        }
        else
        {
            list_add_head(&visual->children, &child->entry);
        }
    }
    LeaveCriticalSection(&dcomp_cs);
    return hr;
}

static HRESULT STDMETHODCALLTYPE dcomp_visual_RemoveVisual(IDCompositionVisual *iface, IDCompositionVisual *child_iface)
{
    struct dcomp_visual *visual = impl_from_IDCompositionVisual(iface);
    struct dcomp_visual *child = unsafe_impl_from_IDCompositionVisual(child_iface);

    TRACE("iface %p, visual %p.\n", iface, child_iface);

    EnterCriticalSection(&dcomp_cs);
    if (!child || child->parent != visual)
    {
        LeaveCriticalSection(&dcomp_cs);
        return E_INVALIDARG;
    }
    list_remove(&child->entry);
    child->parent = NULL;
    LeaveCriticalSection(&dcomp_cs);

    IDCompositionVisual_Release(child_iface);
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE dcomp_visual_RemoveAllVisuals(IDCompositionVisual *iface)
{
    struct dcomp_visual *visual = impl_from_IDCompositionVisual(iface);
    struct list children = LIST_INIT(children);
    struct dcomp_visual *child, *next;

    TRACE("iface %p.\n", iface);

    EnterCriticalSection(&dcomp_cs);
    list_move_tail(&children, &visual->children);
    LIST_FOR_EACH_ENTRY(child, &children, struct dcomp_visual, entry)
        child->parent = NULL;
    LeaveCriticalSection(&dcomp_cs);

    LIST_FOR_EACH_ENTRY_SAFE(child, next, &children, struct dcomp_visual, entry)
    {
        list_remove(&child->entry);
        IDCompositionVisual_Release(&child->IDCompositionVisual_iface);
    }
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE dcomp_visual_SetCompositeMode(IDCompositionVisual *iface,
        enum DCOMPOSITION_COMPOSITE_MODE mode)
{
    struct dcomp_visual *visual = impl_from_IDCompositionVisual(iface);

    TRACE("iface %p, mode %#x.\n", iface, mode);

    if (mode == DCOMPOSITION_COMPOSITE_MODE_DESTINATION_INVERT || mode == DCOMPOSITION_COMPOSITE_MODE_MIN_BLEND)
    {
        FIXME("Composite mode %#x is not implemented.\n", mode);
        return E_NOTIMPL;
    }
    if (mode != DCOMPOSITION_COMPOSITE_MODE_SOURCE_OVER && mode != DCOMPOSITION_COMPOSITE_MODE_INHERIT)
        return E_INVALIDARG;

    visual->composite_mode = mode;
    return S_OK;
}

static const struct IDCompositionVisualVtbl dcomp_visual_vtbl =
{
    dcomp_visual_QueryInterface,
    dcomp_visual_AddRef,
    dcomp_visual_Release,
    dcomp_visual_SetOffsetXAnimation,
    dcomp_visual_SetOffsetX,
    dcomp_visual_SetOffsetYAnimation,
    dcomp_visual_SetOffsetY,
    dcomp_visual_SetTransformObject,
    dcomp_visual_SetTransform,
    dcomp_visual_SetTransformParent,
    dcomp_visual_SetEffect,
    dcomp_visual_SetBitmapInterpolationMode,
    dcomp_visual_SetBorderMode,
    dcomp_visual_SetClipObject,
    dcomp_visual_SetClip,
    dcomp_visual_SetContent,
    dcomp_visual_AddVisual,
    dcomp_visual_RemoveVisual,
    dcomp_visual_RemoveAllVisuals,
    dcomp_visual_SetCompositeMode,
};

/* IDCompositionTarget */

static HRESULT STDMETHODCALLTYPE dcomp_target_QueryInterface(IDCompositionTarget *iface, REFIID iid, void **out)
{
    TRACE("iface %p, iid %s, out %p.\n", iface, debugstr_guid(iid), out);

    if (IsEqualGUID(iid, &IID_IDCompositionTarget) || IsEqualGUID(iid, &IID_IUnknown))
    {
        IDCompositionTarget_AddRef(*out = iface);
        return S_OK;
    }

    WARN("%s not implemented.\n", debugstr_guid(iid));
    *out = NULL;
    return E_NOINTERFACE;
}

static ULONG STDMETHODCALLTYPE dcomp_target_AddRef(IDCompositionTarget *iface)
{
    struct dcomp_target *target = impl_from_IDCompositionTarget(iface);
    ULONG refcount = InterlockedIncrement(&target->refcount);

    TRACE("%p increasing refcount to %lu.\n", iface, refcount);
    return refcount;
}

static ULONG STDMETHODCALLTYPE dcomp_target_Release(IDCompositionTarget *iface)
{
    struct dcomp_target *target = impl_from_IDCompositionTarget(iface);
    ULONG refcount = InterlockedDecrement(&target->refcount);
    struct dcomp_placement *placement, *next;
    struct dcomp_visual *root;

    TRACE("%p decreasing refcount to %lu.\n", iface, refcount);

    if (!refcount)
    {
        /* The window no longer shows what the target placed in it. */
        EnterCriticalSection(&dcomp_cs);
        LIST_FOR_EACH_ENTRY_SAFE(placement, next, &target->device->placements, struct dcomp_placement, entry)
        {
            if (placement->target == target)
                dcomp_placement_remove(placement);
        }
        list_remove(&target->entry);
        list_remove(&target->global_entry);
        if ((root = target->root))
            root->root_of = NULL;
        LeaveCriticalSection(&dcomp_cs);

        if (root)
            IDCompositionVisual_Release(&root->IDCompositionVisual_iface);
        IDCompositionDevice_Release(&target->device->IDCompositionDevice_iface);
        free(target);
    }
    return refcount;
}

static HRESULT STDMETHODCALLTYPE dcomp_target_SetRoot(IDCompositionTarget *iface, IDCompositionVisual *visual_iface)
{
    struct dcomp_target *target = impl_from_IDCompositionTarget(iface);
    struct dcomp_visual *visual = unsafe_impl_from_IDCompositionVisual(visual_iface);
    struct dcomp_visual *old;

    TRACE("iface %p, visual %p.\n", iface, visual_iface);

    if (visual_iface && (!visual || visual->device != target->device))
        return E_INVALIDARG;

    EnterCriticalSection(&dcomp_cs);
    if (visual && visual != target->root && (visual->parent || visual->root_of))
    {
        LeaveCriticalSection(&dcomp_cs);
        WARN("Visual %p is in another tree.\n", visual_iface);
        return E_INVALIDARG;
    }
    if ((old = target->root) == visual)
    {
        LeaveCriticalSection(&dcomp_cs);
        return S_OK;
    }
    if (old)
        old->root_of = NULL;
    if ((target->root = visual))
    {
        visual->root_of = target;
        IDCompositionVisual_AddRef(visual_iface);
    }
    LeaveCriticalSection(&dcomp_cs);

    if (old)
        IDCompositionVisual_Release(&old->IDCompositionVisual_iface);
    return S_OK;
}

static const struct IDCompositionTargetVtbl dcomp_target_vtbl =
{
    dcomp_target_QueryInterface,
    dcomp_target_AddRef,
    dcomp_target_Release,
    dcomp_target_SetRoot,
};

/* IDCompositionDevice */

static HRESULT STDMETHODCALLTYPE dcomp_device_QueryInterface(IDCompositionDevice *iface, REFIID iid, void **out)
{
    TRACE("iface %p, iid %s, out %p.\n", iface, debugstr_guid(iid), out);

    if (IsEqualGUID(iid, &IID_IDCompositionDevice) || IsEqualGUID(iid, &IID_IUnknown))
    {
        IDCompositionDevice_AddRef(*out = iface);
        return S_OK;
    }

    WARN("%s not implemented.\n", debugstr_guid(iid));
    *out = NULL;
    return E_NOINTERFACE;
}

static ULONG STDMETHODCALLTYPE dcomp_device_AddRef(IDCompositionDevice *iface)
{
    struct dcomp_device *device = impl_from_IDCompositionDevice(iface);
    ULONG refcount = InterlockedIncrement(&device->refcount);

    TRACE("%p increasing refcount to %lu.\n", iface, refcount);
    return refcount;
}

static ULONG STDMETHODCALLTYPE dcomp_device_Release(IDCompositionDevice *iface)
{
    struct dcomp_device *device = impl_from_IDCompositionDevice(iface);
    ULONG refcount = InterlockedDecrement(&device->refcount);
    struct dcomp_placement *placement, *next;

    TRACE("%p decreasing refcount to %lu.\n", iface, refcount);

    if (!refcount)
    {
        /* Targets and visuals hold the device: none is left, and neither are placements of theirs. */
        EnterCriticalSection(&dcomp_cs);
        LIST_FOR_EACH_ENTRY_SAFE(placement, next, &device->placements, struct dcomp_placement, entry)
            dcomp_placement_remove(placement);
        LeaveCriticalSection(&dcomp_cs);
        if (device->dxgi_device)
            IDXGIDevice_Release(device->dxgi_device);
        free(device);
    }
    return refcount;
}

static HRESULT STDMETHODCALLTYPE dcomp_device_Commit(IDCompositionDevice *iface)
{
    struct dcomp_device *device = impl_from_IDCompositionDevice(iface);
    struct dcomp_placement *placement, *next;
    struct dcomp_target *target;

    TRACE("iface %p.\n", iface);

    EnterCriticalSection(&dcomp_cs);
    LIST_FOR_EACH_ENTRY(placement, &device->placements, struct dcomp_placement, entry)
        placement->seen = FALSE;
    LIST_FOR_EACH_ENTRY(target, &device->targets, struct dcomp_target, entry)
    {
        target->filled = FALSE;
        if (target->root)
            dcomp_visual_place(device, target, target->root, 0.0f, 0.0f, NULL);
    }
    LIST_FOR_EACH_ENTRY_SAFE(placement, next, &device->placements, struct dcomp_placement, entry)
    {
        if (!placement->seen)
            dcomp_placement_remove(placement);
    }
    LeaveCriticalSection(&dcomp_cs);
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE dcomp_device_WaitForCommitCompletion(IDCompositionDevice *iface)
{
    TRACE("iface %p.\n", iface);

    /* Commit() places swapchains before it returns. */
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE dcomp_device_GetFrameStatistics(IDCompositionDevice *iface,
        DCOMPOSITION_FRAME_STATISTICS *statistics)
{
    DEVMODEW mode = {.dmSize = sizeof(mode)};
    LARGE_INTEGER now, frequency;
    unsigned int rate = 60;
    LONGLONG period;

    TRACE("iface %p, statistics %p.\n", iface, statistics);

    if (!statistics)
        return E_INVALIDARG;

    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&frequency);
    if (EnumDisplaySettingsW(NULL, ENUM_CURRENT_SETTINGS, &mode) && mode.dmDisplayFrequency > 1)
        rate = mode.dmDisplayFrequency;
    period = max(frequency.QuadPart / rate, 1);

    statistics->lastFrameTime.QuadPart = now.QuadPart - now.QuadPart % period;
    statistics->currentCompositionRate.Numerator = rate;
    statistics->currentCompositionRate.Denominator = 1;
    statistics->currentTime = now;
    statistics->timeFrequency = frequency;
    statistics->nextEstimatedFrameTime.QuadPart = statistics->lastFrameTime.QuadPart + period;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE dcomp_device_CreateTargetForHwnd(IDCompositionDevice *iface, HWND hwnd,
        BOOL topmost, IDCompositionTarget **out)
{
    struct dcomp_device *device = impl_from_IDCompositionDevice(iface);
    struct dcomp_target *target;
    DWORD pid;

    TRACE("iface %p, hwnd %p, topmost %d, target %p.\n", iface, hwnd, topmost, out);

    if (!out)
        return E_INVALIDARG;
    *out = NULL;

    if (!IsWindow(hwnd))
        return E_INVALIDARG;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid != GetCurrentProcessId())
    {
        WARN("Window %p belongs to process %#lx.\n", hwnd, pid);
        return E_ACCESSDENIED;
    }

    if (!(target = calloc(1, sizeof(*target))))
        return E_OUTOFMEMORY;
    target->IDCompositionTarget_iface.lpVtbl = &dcomp_target_vtbl;
    target->refcount = 1;
    target->hwnd = hwnd;
    target->topmost = !!topmost;

    EnterCriticalSection(&dcomp_cs);
    {
        struct dcomp_target *other;

        LIST_FOR_EACH_ENTRY(other, &dcomp_targets, struct dcomp_target, global_entry)
        {
            if (other->hwnd == hwnd && other->topmost == target->topmost)
            {
                LeaveCriticalSection(&dcomp_cs);
                free(target);
                WARN("Window %p has a target.\n", hwnd);
                return DCOMPOSITION_ERROR_WINDOW_ALREADY_COMPOSED;
            }
        }
    }
    IDCompositionDevice_AddRef(&(target->device = device)->IDCompositionDevice_iface);
    list_add_tail(&device->targets, &target->entry);
    list_add_tail(&dcomp_targets, &target->global_entry);
    LeaveCriticalSection(&dcomp_cs);

    TRACE("Created target %p.\n", target);
    *out = &target->IDCompositionTarget_iface;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE dcomp_device_CreateVisual(IDCompositionDevice *iface, IDCompositionVisual **out)
{
    struct dcomp_device *device = impl_from_IDCompositionDevice(iface);
    struct dcomp_visual *visual;

    TRACE("iface %p, visual %p.\n", iface, out);

    if (!out)
        return E_INVALIDARG;
    *out = NULL;

    if (!(visual = calloc(1, sizeof(*visual))))
        return E_OUTOFMEMORY;
    visual->IDCompositionVisual_iface.lpVtbl = &dcomp_visual_vtbl;
    visual->refcount = 1;
    visual->interpolation_mode = DCOMPOSITION_BITMAP_INTERPOLATION_MODE_INHERIT;
    visual->border_mode = DCOMPOSITION_BORDER_MODE_INHERIT;
    visual->composite_mode = DCOMPOSITION_COMPOSITE_MODE_INHERIT;
    list_init(&visual->children);
    IDCompositionDevice_AddRef(&(visual->device = device)->IDCompositionDevice_iface);

    TRACE("Created visual %p.\n", visual);
    *out = &visual->IDCompositionVisual_iface;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE dcomp_device_CreateSurface(IDCompositionDevice *iface, UINT width, UINT height,
        DXGI_FORMAT format, DXGI_ALPHA_MODE alpha_mode, IDCompositionSurface **surface)
{
    FIXME("iface %p, width %u, height %u, format %#x, alpha_mode %#x, surface %p stub!\n",
            iface, width, height, format, alpha_mode, surface);
    return E_NOTIMPL;
}

static HRESULT STDMETHODCALLTYPE dcomp_device_CreateVirtualSurface(IDCompositionDevice *iface, UINT width,
        UINT height, DXGI_FORMAT format, DXGI_ALPHA_MODE alpha_mode, IDCompositionVirtualSurface **surface)
{
    FIXME("iface %p, width %u, height %u, format %#x, alpha_mode %#x, surface %p stub!\n",
            iface, width, height, format, alpha_mode, surface);
    return E_NOTIMPL;
}

static HRESULT STDMETHODCALLTYPE dcomp_device_CreateSurfaceFromHandle(IDCompositionDevice *iface, HANDLE handle,
        IUnknown **surface)
{
    FIXME("iface %p, handle %p, surface %p stub!\n", iface, handle, surface);
    return E_NOTIMPL;
}

static HRESULT STDMETHODCALLTYPE dcomp_device_CreateSurfaceFromHwnd(IDCompositionDevice *iface, HWND hwnd,
        IUnknown **surface)
{
    FIXME("iface %p, hwnd %p, surface %p stub!\n", iface, hwnd, surface);
    return E_NOTIMPL;
}

static HRESULT STDMETHODCALLTYPE dcomp_device_CreateTranslateTransform(IDCompositionDevice *iface,
        IDCompositionTranslateTransform **transform)
{
    FIXME("iface %p, transform %p stub!\n", iface, transform);
    return E_NOTIMPL;
}

static HRESULT STDMETHODCALLTYPE dcomp_device_CreateScaleTransform(IDCompositionDevice *iface,
        IDCompositionScaleTransform **transform)
{
    FIXME("iface %p, transform %p stub!\n", iface, transform);
    return E_NOTIMPL;
}

static HRESULT STDMETHODCALLTYPE dcomp_device_CreateRotateTransform(IDCompositionDevice *iface,
        IDCompositionRotateTransform **transform)
{
    FIXME("iface %p, transform %p stub!\n", iface, transform);
    return E_NOTIMPL;
}

static HRESULT STDMETHODCALLTYPE dcomp_device_CreateSkewTransform(IDCompositionDevice *iface,
        IDCompositionSkewTransform **transform)
{
    FIXME("iface %p, transform %p stub!\n", iface, transform);
    return E_NOTIMPL;
}

static HRESULT STDMETHODCALLTYPE dcomp_device_CreateMatrixTransform(IDCompositionDevice *iface,
        IDCompositionMatrixTransform **transform)
{
    FIXME("iface %p, transform %p stub!\n", iface, transform);
    return E_NOTIMPL;
}

static HRESULT STDMETHODCALLTYPE dcomp_device_CreateTransformGroup(IDCompositionDevice *iface,
        IDCompositionTransform **transforms, UINT elements, IDCompositionTransform **transform_group)
{
    FIXME("iface %p, transforms %p, elements %u, transform_group %p stub!\n",
            iface, transforms, elements, transform_group);
    return E_NOTIMPL;
}

static HRESULT STDMETHODCALLTYPE dcomp_device_CreateTranslateTransform3D(IDCompositionDevice *iface,
        IDCompositionTranslateTransform3D **transform_3d)
{
    FIXME("iface %p, transform_3d %p stub!\n", iface, transform_3d);
    return E_NOTIMPL;
}

static HRESULT STDMETHODCALLTYPE dcomp_device_CreateScaleTransform3D(IDCompositionDevice *iface,
        IDCompositionScaleTransform3D **transform_3d)
{
    FIXME("iface %p, transform_3d %p stub!\n", iface, transform_3d);
    return E_NOTIMPL;
}

static HRESULT STDMETHODCALLTYPE dcomp_device_CreateRotateTransform3D(IDCompositionDevice *iface,
        IDCompositionRotateTransform3D **transform_3d)
{
    FIXME("iface %p, transform_3d %p stub!\n", iface, transform_3d);
    return E_NOTIMPL;
}

static HRESULT STDMETHODCALLTYPE dcomp_device_CreateMatrixTransform3D(IDCompositionDevice *iface,
        IDCompositionMatrixTransform3D **transform_3d)
{
    FIXME("iface %p, transform_3d %p stub!\n", iface, transform_3d);
    return E_NOTIMPL;
}

static HRESULT STDMETHODCALLTYPE dcomp_device_CreateTransform3DGroup(IDCompositionDevice *iface,
        IDCompositionTransform3D **transforms_3d, UINT elements, IDCompositionTransform3D **transform_3d_group)
{
    FIXME("iface %p, transforms_3d %p, elements %u, transform_3d_group %p stub!\n",
            iface, transforms_3d, elements, transform_3d_group);
    return E_NOTIMPL;
}

static HRESULT STDMETHODCALLTYPE dcomp_device_CreateEffectGroup(IDCompositionDevice *iface,
        IDCompositionEffectGroup **effect_group)
{
    FIXME("iface %p, effect_group %p stub!\n", iface, effect_group);
    return E_NOTIMPL;
}

static HRESULT STDMETHODCALLTYPE dcomp_device_CreateRectangleClip(IDCompositionDevice *iface,
        IDCompositionRectangleClip **clip)
{
    FIXME("iface %p, clip %p stub!\n", iface, clip);
    return E_NOTIMPL;
}

static HRESULT STDMETHODCALLTYPE dcomp_device_CreateAnimation(IDCompositionDevice *iface,
        IDCompositionAnimation **animation)
{
    FIXME("iface %p, animation %p stub!\n", iface, animation);
    return E_NOTIMPL;
}

static HRESULT STDMETHODCALLTYPE dcomp_device_CheckDeviceState(IDCompositionDevice *iface, BOOL *valid)
{
    TRACE("iface %p, valid %p.\n", iface, valid);

    if (!valid)
        return E_INVALIDARG;
    *valid = TRUE;
    return S_OK;
}

static const struct IDCompositionDeviceVtbl dcomp_device_vtbl =
{
    dcomp_device_QueryInterface,
    dcomp_device_AddRef,
    dcomp_device_Release,
    dcomp_device_Commit,
    dcomp_device_WaitForCommitCompletion,
    dcomp_device_GetFrameStatistics,
    dcomp_device_CreateTargetForHwnd,
    dcomp_device_CreateVisual,
    dcomp_device_CreateSurface,
    dcomp_device_CreateVirtualSurface,
    dcomp_device_CreateSurfaceFromHandle,
    dcomp_device_CreateSurfaceFromHwnd,
    dcomp_device_CreateTranslateTransform,
    dcomp_device_CreateScaleTransform,
    dcomp_device_CreateRotateTransform,
    dcomp_device_CreateSkewTransform,
    dcomp_device_CreateMatrixTransform,
    dcomp_device_CreateTransformGroup,
    dcomp_device_CreateTranslateTransform3D,
    dcomp_device_CreateScaleTransform3D,
    dcomp_device_CreateRotateTransform3D,
    dcomp_device_CreateMatrixTransform3D,
    dcomp_device_CreateTransform3DGroup,
    dcomp_device_CreateEffectGroup,
    dcomp_device_CreateRectangleClip,
    dcomp_device_CreateAnimation,
    dcomp_device_CheckDeviceState,
};

HRESULT WINAPI DCompositionCreateDevice(IDXGIDevice *dxgi_device, REFIID iid, void **out)
{
    struct dcomp_device *device;
    HRESULT hr;

    TRACE("%p, %s, %p.\n", dxgi_device, debugstr_guid(iid), out);

    if (!out)
        return E_INVALIDARG;
    *out = NULL;

    if (dcomp_disabled())
    {
        FIXME("DirectComposition is off (WINESKIN_NO_DCOMP).\n");
        return E_NOTIMPL;
    }

    if (!(device = calloc(1, sizeof(*device))))
        return E_OUTOFMEMORY;
    device->IDCompositionDevice_iface.lpVtbl = &dcomp_device_vtbl;
    device->refcount = 1;
    list_init(&device->targets);
    list_init(&device->placements);
    if ((device->dxgi_device = dxgi_device))
        IDXGIDevice_AddRef(dxgi_device);

    hr = IDCompositionDevice_QueryInterface(&device->IDCompositionDevice_iface, iid, out);
    IDCompositionDevice_Release(&device->IDCompositionDevice_iface);
    if (SUCCEEDED(hr))
        TRACE("Created device %p.\n", device);
    return hr;
}

HRESULT WINAPI DCompositionCreateDevice2(IUnknown *rendering_device, REFIID iid, void **device)
{
    FIXME("%p, %s, %p.\n", rendering_device, debugstr_guid(iid), device);

    return E_NOTIMPL;
}

HRESULT WINAPI DCompositionCreateDevice3(IUnknown *rendering_device, REFIID iid, void **device)
{
    FIXME("%p, %s, %p.\n", rendering_device, debugstr_guid(iid), device);

    return E_NOTIMPL;
}
