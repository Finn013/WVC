// WVC 0.18: Windows Graphics Capture (Windows 10 1903+) for a window source «straight from the window» on the GPU
// path: the window's own picture arrives as a texture on the GPU renderer's device (no PrintWindow, no copy to memory).
// The frame pool is free-threaded and polled by the render thread (TryGetNextFrame), so no dispatcher is needed.
// Windows 10 2004+: the mouse pointer is left out (WVC draws its own when «курсор» is on);
// Windows 11: the yellow capture border is switched off where Windows allows it.
// Without the C++/WinRT headers (other compilers) this file builds to stubs and PrintWindow stays in use.
#include "common.h"

#include <d3d11.h>

#if defined(_MSC_VER) && defined(__has_include)
#if __has_include(<winrt/Windows.Graphics.Capture.h>) && __has_include(<windows.graphics.capture.interop.h>)
#define WVC_HAVE_WGC 1
#endif
#endif

#ifdef WVC_HAVE_WGC
#include <inspectable.h>
#include <unknwn.h>
#include <winrt/base.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Metadata.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>
#include <winrt/Windows.Graphics.DirectX.h>
#include <winrt/Windows.Graphics.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>
#pragma comment(lib, "runtimeobject")

namespace wgc = winrt::Windows::Graphics::Capture;
namespace wdx = winrt::Windows::Graphics::DirectX;
using winrt::Windows::Foundation::Metadata::ApiInformation;

struct WgcCap {
    wgc::GraphicsCaptureItem item{nullptr};
    wgc::Direct3D11CaptureFramePool pool{nullptr};
    wgc::GraphicsCaptureSession session{nullptr};
    wdx::Direct3D11::IDirect3DDevice rtDev{nullptr};
    winrt::event_token closedTok{};
    std::atomic<bool> closed{false};
    winrt::Windows::Graphics::SizeInt32 size{};
    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    ID3D11Texture2D* tex = nullptr;
    ID3D11ShaderResourceView* srv = nullptr;
    int w = 0, h = 0;
    bool have = false;
};

static std::wstring ErrText(const winrt::hresult_error& e) {
    const HRESULT hr = static_cast<HRESULT>(static_cast<int32_t>(e.code()));
    return HrMsg(hr);
}

bool WgcAvailable(std::wstring* why) {
    try {
        if (!ApiInformation::IsTypePresent(L"Windows.Graphics.Capture.GraphicsCaptureSession")) {
            *why = L"нужна Windows 10 версии 1903 или новее";
            return false;
        }
        if (!wgc::GraphicsCaptureSession::IsSupported()) {
            *why = L"Windows Graphics Capture не поддерживается этой системой";
            return false;
        }
        return true;
    } catch (const winrt::hresult_error& e) {
        *why = L"Windows Graphics Capture недоступен: " + ErrText(e);
    } catch (...) {
        *why = L"Windows Graphics Capture недоступен";
    }
    return false;
}

WgcCap* WgcOpen(void* devp, HWND hwnd, std::wstring* why) {
    ID3D11Device* dev = static_cast<ID3D11Device*>(devp);
    if (!dev || !hwnd) {
        *why = L"нет окна";
        return nullptr;
    }
    std::unique_ptr<WgcCap> c(new WgcCap);
    try {
        auto interop = winrt::get_activation_factory<wgc::GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
        wgc::GraphicsCaptureItem item{nullptr};
        winrt::check_hresult(interop->CreateForWindow(hwnd, winrt::guid_of<wgc::GraphicsCaptureItem>(), winrt::put_abi(item)));
        winrt::com_ptr<IDXGIDevice> dxgi;
        winrt::check_hresult(dev->QueryInterface(__uuidof(IDXGIDevice), dxgi.put_void()));
        winrt::com_ptr<::IInspectable> insp;
        winrt::check_hresult(CreateDirect3D11DeviceFromDXGIDevice(dxgi.get(), insp.put()));
        c->rtDev = insp.as<wdx::Direct3D11::IDirect3DDevice>();
        c->item = item;
        c->size = item.Size();
        if (c->size.Width < 1 || c->size.Height < 1) {
            *why = L"окно нулевого размера";
            return nullptr;
        }
        c->pool = wgc::Direct3D11CaptureFramePool::CreateFreeThreaded(c->rtDev, wdx::DirectXPixelFormat::B8G8R8A8UIntNormalized, 2,
                                                                      c->size);
        c->session = c->pool.CreateCaptureSession(item);
        WgcCap* raw = c.get();
        c->closedTok = item.Closed([raw](auto&&, auto&&) { raw->closed = true; });
#ifdef NTDDI_WIN10_VB
        try {  // Windows 10 2004+: WVC draws the pointer itself (option «курсор»)
            if (ApiInformation::IsPropertyPresent(L"Windows.Graphics.Capture.GraphicsCaptureSession", L"IsCursorCaptureEnabled"))
                c->session.IsCursorCaptureEnabled(false);
        } catch (...) {
        }
#endif
#ifdef NTDDI_WIN10_CO
        try {  // Windows 11: no yellow border around the captured window
            if (ApiInformation::IsPropertyPresent(L"Windows.Graphics.Capture.GraphicsCaptureSession", L"IsBorderRequired"))
                c->session.IsBorderRequired(false);
        } catch (const winrt::hresult_error& e) {
            static bool once = false;
            if (!once) {
                once = true;
                LogI(L"Окна", L"Windows не разрешила убрать жёлтую рамку захвата окна (" + ErrText(e) +
                                  L") — рамка видна только на экране, в камеру не попадает");
            }
        } catch (...) {
        }
#endif
        c->session.StartCapture();
    } catch (const winrt::hresult_error& e) {
        *why = ErrText(e);
        try {
            if (c->session) c->session.Close();
            if (c->pool) c->pool.Close();
        } catch (...) {
        }
        return nullptr;
    } catch (...) {
        *why = L"неизвестная ошибка";
        return nullptr;
    }
    dev->AddRef();
    c->dev = dev;
    dev->GetImmediateContext(&c->ctx);
    return c.release();
}

void WgcClose(WgcCap* c) {
    if (!c) return;
    try {
        if (c->item) c->item.Closed(c->closedTok);
    } catch (...) {
    }
    try {
        if (c->session) c->session.Close();
    } catch (...) {
    }
    try {
        if (c->pool) c->pool.Close();
    } catch (...) {
    }
    c->session = nullptr;
    c->pool = nullptr;
    c->item = nullptr;
    c->rtDev = nullptr;
    SafeRelease(c->srv);
    SafeRelease(c->tex);
    SafeRelease(c->ctx);
    SafeRelease(c->dev);
    delete c;
}

bool WgcFrame(WgcCap* c, void** srv, int* w, int* h, bool* failed, std::wstring* why) {
    *failed = false;
    if (!c) return false;
    if (c->closed) {
        *failed = true;
        *why = L"окно закрыто";
        return false;
    }
    try {
        wgc::Direct3D11CaptureFrame last{nullptr};
        for (int i = 0; i < 8; ++i) {  // only the newest picture matters
            wgc::Direct3D11CaptureFrame f = c->pool.TryGetNextFrame();
            if (!f) break;
            if (last) last.Close();
            last = f;
        }
        if (last) {
            const winrt::Windows::Graphics::SizeInt32 cs = last.ContentSize();
            auto access = last.Surface().as<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
            winrt::com_ptr<ID3D11Texture2D> t;
            winrt::check_hresult(access->GetInterface(__uuidof(ID3D11Texture2D), t.put_void()));
            D3D11_TEXTURE2D_DESC td{};
            t->GetDesc(&td);
            const int cw = (std::min)(static_cast<int>(cs.Width), static_cast<int>(td.Width));
            const int ch = (std::min)(static_cast<int>(cs.Height), static_cast<int>(td.Height));
            if (cw > 0 && ch > 0) {
                if (!c->tex || c->w != cw || c->h != ch) {
                    SafeRelease(c->srv);
                    SafeRelease(c->tex);
                    D3D11_TEXTURE2D_DESC nd{};
                    nd.Width = static_cast<UINT>(cw);
                    nd.Height = static_cast<UINT>(ch);
                    nd.MipLevels = 1;
                    nd.ArraySize = 1;
                    nd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
                    nd.SampleDesc.Count = 1;
                    nd.Usage = D3D11_USAGE_DEFAULT;
                    nd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                    winrt::check_hresult(c->dev->CreateTexture2D(&nd, nullptr, &c->tex));
                    winrt::check_hresult(c->dev->CreateShaderResourceView(c->tex, nullptr, &c->srv));
                    c->w = cw;
                    c->h = ch;
                }
                D3D11_BOX box{0, 0, 0, static_cast<UINT>(cw), static_cast<UINT>(ch), 1};
                c->ctx->CopySubresourceRegion(c->tex, 0, 0, 0, 0, t.get(), 0, &box);
                c->have = true;
            }
            last.Close();
            if (cs.Width > 0 && cs.Height > 0 && (cs.Width != c->size.Width || cs.Height != c->size.Height)) {
                c->size = cs;  // the window was resized: buffers of the new size from now on
                c->pool.Recreate(c->rtDev, wdx::DirectXPixelFormat::B8G8R8A8UIntNormalized, 2, cs);
            }
        }
    } catch (const winrt::hresult_error& e) {
        *failed = true;
        *why = ErrText(e);
        return false;
    } catch (...) {
        *failed = true;
        *why = L"неизвестная ошибка";
        return false;
    }
    if (!c->have || !c->srv) return false;
    *srv = c->srv;
    *w = c->w;
    *h = c->h;
    return true;
}

#else  // no C++/WinRT: PrintWindow only

struct WgcCap {};
bool WgcAvailable(std::wstring* why) {
    *why = L"эта сборка без Windows Graphics Capture";
    return false;
}
WgcCap* WgcOpen(void*, HWND, std::wstring* why) {
    *why = L"эта сборка без Windows Graphics Capture";
    return nullptr;
}
void WgcClose(WgcCap* c) { delete c; }
bool WgcFrame(WgcCap*, void**, int*, int*, bool* failed, std::wstring* why) {
    *failed = true;
    *why = L"эта сборка без Windows Graphics Capture";
    return false;
}

#endif
