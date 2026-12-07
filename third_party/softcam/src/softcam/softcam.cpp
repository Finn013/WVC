#include "softcam.h"

#include <olectl.h>
#include <initguid.h>

#include <softcamcore/DShowSoftcam.h>
#include <softcamcore/SenderAPI.h>
#include <softcamcore/WvcLog.h>


// WVC Camera {32E48B39-D01F-4852-9568-C345CD9082BE}
DEFINE_GUID(CLSID_DShowSoftcam,
0x32e48b39, 0xd01f, 0x4852, 0x95, 0x68, 0xc3, 0x45, 0xcd, 0x90, 0x82, 0xbe);


namespace {

// Setup data

const wchar_t FILTER_NAME[] = L"WVC Camera";
const GUID &FILTER_CLASSID = CLSID_DShowSoftcam;

const AMOVIESETUP_MEDIATYPE s_pin_types[] =
{
    {
        &MEDIATYPE_Video,       // Major type
        &MEDIASUBTYPE_NULL      // Minor type
    }
};

const AMOVIESETUP_PIN s_pins[] =
{
    {
        const_cast<LPWSTR>(L"Output"),  // Pin string name
        FALSE,                  // Is it rendered
        TRUE,                   // Is it an output
        FALSE,                  // Can we have none
        FALSE,                  // Can we have many
        &CLSID_NULL,            // Connects to filter
        NULL,                   // Connects to pin
        1,                      // Number of types
        s_pin_types             // Pin details
    }
};

const REGFILTER2 s_reg_filter2 =
{
    1,
    MERIT_DO_NOT_USE,
    1,
    s_pins
};

CUnknown * WINAPI CreateSoftcamInstance(LPUNKNOWN lpunk, HRESULT *phr)
{
    return softcam::Softcam::CreateInstance(lpunk, FILTER_CLASSID, phr);
}

} // namespace

// COM global table of objects in this dll

CFactoryTemplate g_Templates[] =
{
    {
        FILTER_NAME,
        &FILTER_CLASSID,
        &CreateSoftcamInstance,
        NULL,
        nullptr
    }
};
int g_cTemplates = sizeof(g_Templates) / sizeof(g_Templates[0]);


static HRESULT RegisterImpl();
static HRESULT UnregisterImpl();

STDAPI DllRegisterServer()
{
    const HRESULT hr = RegisterImpl();
    if (SUCCEEDED(hr))
        softcam::wvcLog(softcam::WL_INFO, L"Камера «WVC Camera» зарегистрирована в Windows (%ls)", sizeof(void*) == 8 ? L"64-бит" : L"32-бит");
    else
        softcam::wvcLog(softcam::WL_ERR, L"Регистрация «WVC Camera» не удалась: 0x%08lX (нужны права администратора)", (unsigned long)hr);
    return hr;
}

STDAPI DllUnregisterServer()
{
    const HRESULT hr = UnregisterImpl();
    if (SUCCEEDED(hr))
        softcam::wvcLog(softcam::WL_INFO, L"Камера «WVC Camera» удалена из Windows (%ls)", sizeof(void*) == 8 ? L"64-бит" : L"32-бит");
    else
        softcam::wvcLog(softcam::WL_WARN, L"Удаление «WVC Camera» из Windows: 0x%08lX", (unsigned long)hr);
    return hr;
}

static HRESULT RegisterImpl()
{
    HRESULT hr = AMovieDllRegisterServer2(TRUE);
    if (FAILED(hr))
    {
        return hr;
    }
    hr = CoInitialize(nullptr);
    if (FAILED(hr))
    {
        return hr;
    }
    do
    {
        IFilterMapper2 *pFM2 = nullptr;
        hr = CoCreateInstance(
                CLSID_FilterMapper2, nullptr, CLSCTX_INPROC_SERVER,
                IID_IFilterMapper2, (void**)&pFM2);
        if (FAILED(hr))
        {
            break;
        }
        pFM2->UnregisterFilter(
                &CLSID_VideoInputDeviceCategory,
                0,
                FILTER_CLASSID);
        hr = pFM2->RegisterFilter(
                FILTER_CLASSID,
                FILTER_NAME,
                0,
                &CLSID_VideoInputDeviceCategory,
                FILTER_NAME,
                &s_reg_filter2);
        pFM2->Release();
    } while (0);
    CoFreeUnusedLibraries();
    CoUninitialize();
    return hr;
}

static HRESULT UnregisterImpl()
{
    HRESULT hr = AMovieDllRegisterServer2(FALSE);
    if (FAILED(hr))
    {
        return hr;
    }
    hr = CoInitialize(nullptr);
    if (FAILED(hr))
    {
        return hr;
    }
    do
    {
        IFilterMapper2 *pFM2 = nullptr;
        hr = CoCreateInstance(
                CLSID_FilterMapper2, nullptr, CLSCTX_INPROC_SERVER,
                IID_IFilterMapper2, (void**)&pFM2);
        if (FAILED(hr))
        {
            break;
        }
        hr = pFM2->UnregisterFilter(
                &CLSID_VideoInputDeviceCategory,
                FILTER_NAME,
                FILTER_CLASSID);
        pFM2->Release();
    } while (0);
    CoFreeUnusedLibraries();
    CoUninitialize();
    return hr;
}

extern "C" BOOL WINAPI DllEntryPoint(HINSTANCE, ULONG, LPVOID);

BOOL APIENTRY DllMain(HANDLE hModule, DWORD  dwReason, LPVOID lpReserved)
{
    return DllEntryPoint((HINSTANCE)(hModule), dwReason, lpReserved);
}


//
// Softcam Sender API
//

extern "C" scCamera scCreateCamera(int width, int height, float framerate)
{
    return softcam::sender::CreateCamera(width, height, framerate);
}

extern "C" void     scDeleteCamera(scCamera camera)
{
    return softcam::sender::DeleteCamera(camera);
}

extern "C" void     scSendFrame(scCamera camera, const void* image_bits)
{
    return softcam::sender::SendFrame(camera, image_bits);
}

// WVC: deliver at once, no pacing (the sender follows a real camera's clock and calls this once per camera frame)
extern "C" void     scSendFrameNow(scCamera camera, const void* image_bits)
{
    return softcam::sender::SendFrameNow(camera, image_bits);
}

extern "C" bool     scWaitForConnection(scCamera camera, float timeout)
{
    return softcam::sender::WaitForConnection(camera, timeout);
}

// WVC 0.15: milliseconds since an application last read a frame (0xFFFFFFFF: never / older DLL in that application),
// the version of the reading DLL (1500 = 0.15.0, 0 = unknown / older), the camera generation, and whether any receiver
// is attached. Returns false when `camera` is not the current camera.
extern "C" bool     scGetReaderInfo(scCamera camera, unsigned* ms_since_read, unsigned* reader_version,
                                    unsigned* generation, bool* connected)
{
    return softcam::sender::GetReaderInfo(camera, ms_since_read, reader_version, generation, connected);
}

extern "C" bool     scIsConnected(scCamera camera)
{
    return softcam::sender::IsConnected(camera);
}
