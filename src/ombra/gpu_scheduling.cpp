#include "ombra/gpu_scheduling.h"

#include <dxgi.h>
#include <winternl.h>
#include <d3dkmthk.h>

#include <winrt/base.h>

namespace ombra {

bool HardwareSchedulingOn(ID3D11Device* device) {
    winrt::com_ptr<IDXGIDevice>  dxgi;
    winrt::com_ptr<IDXGIAdapter> adapter;
    DXGI_ADAPTER_DESC            desc{};
    if (FAILED(device->QueryInterface(dxgi.put())) || FAILED(dxgi->GetAdapter(adapter.put())) || FAILED(adapter->GetDesc(&desc)))
        return false;

    D3DKMT_OPENADAPTERFROMLUID open{};
    open.AdapterLuid = desc.AdapterLuid;
    if (D3DKMTOpenAdapterFromLuid(&open) < 0) return false;
    D3DKMT_WDDM_2_7_CAPS    caps{};
    D3DKMT_QUERYADAPTERINFO q{};
    q.hAdapter              = open.hAdapter;
    q.Type                  = KMTQAITYPE_WDDM_2_7_CAPS;
    q.pPrivateDriverData    = &caps;
    q.PrivateDriverDataSize = sizeof(caps);
    const bool on = D3DKMTQueryAdapterInfo(&q) >= 0 && caps.HwSchEnabled;
    D3DKMT_CLOSEADAPTER close{open.hAdapter};
    D3DKMTCloseAdapter(&close);
    return on;
}

}  // namespace ombra
