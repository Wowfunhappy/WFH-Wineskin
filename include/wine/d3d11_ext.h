/* Private interface of Direct3D 11 device contexts for the driver extensions that nvapi.dll offers. */
#ifndef __WINE_D3D11_EXT_H
#define __WINE_D3D11_EXT_H

/* Through QueryInterface() of an immediate or deferred device context. */
static const GUID IID_IWineD3D11ContextExt =
        {0xf2e955ba, 0x5301, 0x438e, {0xb1, 0x2c, 0x24, 0xd2, 0x08, 0x02, 0x41, 0x65}};

typedef struct IWineD3D11ContextExt IWineD3D11ContextExt;
typedef struct IWineD3D11ContextExtVtbl
{
    HRESULT (STDMETHODCALLTYPE *QueryInterface)(IWineD3D11ContextExt *iface, REFIID iid, void **out);
    ULONG (STDMETHODCALLTYPE *AddRef)(IWineD3D11ContextExt *iface);
    ULONG (STDMETHODCALLTYPE *Release)(IWineD3D11ContextExt *iface);
    /* The depth bounds test of the draws that follow: with "enable", a fragment whose depth buffer value lies
     * outside [min, max] is discarded. It stays set until the next call or ClearState(). E_NOTIMPL where the
     * device has no depth bounds test. */
    HRESULT (STDMETHODCALLTYPE *SetDepthBounds)(IWineD3D11ContextExt *iface, BOOL enable, float min, float max);
} IWineD3D11ContextExtVtbl;
struct IWineD3D11ContextExt
{
    const IWineD3D11ContextExtVtbl *lpVtbl;
};

#endif
