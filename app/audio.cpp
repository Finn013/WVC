// WVC 0.16: «Звук в Zoom».
// The sound of one program is captured with process loopback (ActivateAudioInterfaceAsync on
// VAD\Process_Loopback, Windows 10 2004 / build 19041+, the program's whole process tree) and played into VB-CABLE
// «CABLE Input» (WASAPI shared render). Zoom takes «CABLE Output» as its microphone. The program keeps sounding in
// the user's own speakers. Optionally the real microphone is mixed in.
// Everything runs on one worker thread (MTA). Internal format: 48 kHz stereo float. Small ring buffers (~20–50 ms)
// with gentle drift control (one frame skipped / repeated per 10 ms block) and hard bounds (drop / silence).
#include "common.h"

#include <mmreg.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <audiopolicy.h>
#include <tlhelp32.h>

// --- things older SDK / mingw headers may lack: declared here under our own names ---------------------------------
#ifndef AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM
#define AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM 0x80000000
#endif
#ifndef AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY
#define AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY 0x08000000
#endif
#ifndef AUDCLNT_STREAMFLAGS_LOOPBACK
#define AUDCLNT_STREAMFLAGS_LOOPBACK 0x00020000
#endif
#ifndef AUDCLNT_STREAMFLAGS_EVENTCALLBACK
#define AUDCLNT_STREAMFLAGS_EVENTCALLBACK 0x00040000
#endif
#ifndef AUDCLNT_BUFFERFLAGS_SILENT
#define AUDCLNT_BUFFERFLAGS_SILENT 0x2
#endif

namespace {
// same layout as AUDIOCLIENT_ACTIVATION_PARAMS { AUDIOCLIENT_ACTIVATION_TYPE; union { AUDIOCLIENT_PROCESS_LOOPBACK_PARAMS } }
struct WvcLoopbackParams {
    DWORD activationType;   // AUDIOCLIENT_ACTIVATION_TYPE_PROCESS_LOOPBACK = 1
    DWORD targetProcessId;
    DWORD loopbackMode;     // PROCESS_LOOPBACK_MODE_INCLUDE_TARGET_PROCESS_TREE = 0
};
const wchar_t* const kProcessLoopbackDevice = L"VAD\\Process_Loopback";  // VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK

const GUID kIidAudioClient = {0x1CB9AD4C, 0xDBFA, 0x4c32, {0xB1, 0x78, 0xC2, 0xF5, 0x68, 0xA7, 0x03, 0xB2}};
const GUID kIidCaptureClient = {0xC8ADBD64, 0xE71E, 0x48a0, {0xA4, 0xDE, 0x18, 0x5C, 0x39, 0x5C, 0xD3, 0x17}};
const GUID kIidRenderClient = {0xF294ACFC, 0x3146, 0x4483, {0xA7, 0xBF, 0xAD, 0xDC, 0xA7, 0xC2, 0x60, 0xE2}};
const GUID kClsidEnumerator = {0xBCDE0395, 0xE52F, 0x467C, {0x8E, 0x3D, 0xC4, 0x57, 0x92, 0x91, 0x69, 0x2E}};
const GUID kIidEnumerator = {0xA95664D2, 0x9614, 0x4F35, {0xA7, 0x46, 0xDE, 0x8D, 0xB6, 0x36, 0x17, 0xE6}};
const GUID kIidSessionManager2 = {0x77AA99A0, 0x1BD6, 0x484F, {0x8B, 0xC7, 0x2C, 0x65, 0x4C, 0x9A, 0x9B, 0x6F}};
const GUID kIidSessionControl2 = {0xbfb7ff88, 0x7239, 0x4fc9, {0x8f, 0xa2, 0x07, 0xc9, 0x50, 0xbe, 0x9c, 0x6d}};
const GUID kIidCompletionHandler = {0x41D949AB, 0x9862, 0x444A, {0x80, 0xF6, 0xC2, 0x61, 0x33, 0x4D, 0xA5, 0xEB}};
const GUID kIidAgileObject = {0x94ea2b94, 0xe9cc, 0x49e0, {0xc0, 0xff, 0xee, 0x64, 0xca, 0x8f, 0x5b, 0x90}};
const GUID kSubFloat = {0x00000003, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};
const PROPERTYKEY kPkeyFriendlyName = {{0xa45c254e, 0xdf1c, 0x4efd, {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}}, 14};

typedef HRESULT(WINAPI* ActivateAsyncFn)(LPCWSTR, REFIID, PROPVARIANT*, IActivateAudioInterfaceCompletionHandler*,
                                         IActivateAudioInterfaceAsyncOperation**);

const int kRate = 48000;
const int kBlock = 480;  // 10 ms

std::wstring Hr(HRESULT hr) {
    wchar_t b[24];
    swprintf(b, 24, L"0x%08X", static_cast<unsigned>(hr));
    std::wstring s = b;
    const wchar_t* n = nullptr;
    switch (hr) {
    case AUDCLNT_E_DEVICE_INVALIDATED: n = L"устройство отключено"; break;
    case AUDCLNT_E_UNSUPPORTED_FORMAT: n = L"формат не поддерживается"; break;
    case AUDCLNT_E_DEVICE_IN_USE: n = L"устройство занято"; break;
    case AUDCLNT_E_SERVICE_NOT_RUNNING: n = L"служба звука Windows не запущена"; break;
    case E_ACCESSDENIED: n = L"доступ запрещён (разрешение на микрофон в параметрах Windows?)"; break;
    case E_NOTIMPL: n = L"не поддерживается этой Windows"; break;
    case E_INVALIDARG: n = L"неверный параметр"; break;
    case static_cast<HRESULT>(0x800705B4L): n = L"нет ответа"; break;  // HRESULT_FROM_WIN32(ERROR_TIMEOUT)
    default: break;
    }
    if (n) s += std::wstring(L" — ") + n;
    else s = HrMsg(hr);  // 0.17: the Windows text of any other code
    return s;
}

std::wstring Lower(std::wstring s) {
    for (auto& c : s) c = static_cast<wchar_t>(towlower(c));
    return s;
}

bool ContainsI(const std::wstring& hay, const wchar_t* needle) { return Lower(hay).find(Lower(needle)) != std::wstring::npos; }

DWORD WindowsBuildOnce() {
    DWORD build = 0;
    typedef LONG(WINAPI * RtlGetVersionFn)(OSVERSIONINFOW*);
    HMODULE nt = GetModuleHandleW(L"ntdll.dll");
    auto fn = nt ? reinterpret_cast<RtlGetVersionFn>(reinterpret_cast<void*>(GetProcAddress(nt, "RtlGetVersion"))) : nullptr;
    OSVERSIONINFOW vi{};
    vi.dwOSVersionInfoSize = sizeof(vi);
    if (fn && fn(&vi) == 0) build = vi.dwMajorVersion >= 10 ? vi.dwBuildNumber : 1;
    if (!build) build = 1;
    return build;
}

DWORD WindowsBuild() {
    static const DWORD b = WindowsBuildOnce();
    return b;
}

// --- sample formats --------------------------------------------------------------------------------------------
struct Fmt {
    int ch = 2, rate = kRate, sb = 4;  // channels, rate, bytes per sample (container)
    bool flt = true;
};

Fmt FmtOf(const WAVEFORMATEX* wf) {
    Fmt f;
    f.ch = (std::max)(1, static_cast<int>(wf->nChannels));
    f.rate = static_cast<int>(wf->nSamplesPerSec);
    f.sb = (std::max)(1, static_cast<int>(wf->nBlockAlign) / f.ch);
    f.flt = wf->wFormatTag == WAVE_FORMAT_IEEE_FLOAT;
    if (wf->wFormatTag == WAVE_FORMAT_EXTENSIBLE && wf->cbSize >= 22)
        f.flt = IsEqualGUID(reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(wf)->SubFormat, kSubFloat) != 0;
    return f;
}

std::wstring FmtText(const Fmt& f) {
    return std::to_wstring(f.rate) + L" Гц, " + std::to_wstring(f.ch) + L" кан., " + (f.flt ? L"float" : L"PCM") +
           std::to_wstring(f.sb * 8);
}

WAVEFORMATEX MakeFmt(bool flt, int bits) {
    WAVEFORMATEX w{};
    w.wFormatTag = flt ? WAVE_FORMAT_IEEE_FLOAT : WAVE_FORMAT_PCM;
    w.nChannels = 2;
    w.nSamplesPerSec = kRate;
    w.wBitsPerSample = static_cast<WORD>(bits);
    w.nBlockAlign = static_cast<WORD>(2 * bits / 8);
    w.nAvgBytesPerSec = w.nSamplesPerSec * w.nBlockAlign;
    w.cbSize = 0;
    return w;
}

inline float ReadSample(const BYTE* p, const Fmt& f) {
    if (f.flt) return f.sb == 8 ? static_cast<float>(*reinterpret_cast<const double*>(p)) : *reinterpret_cast<const float*>(p);
    switch (f.sb) {
    case 1: return (static_cast<int>(p[0]) - 128) / 128.0f;
    case 2: return *reinterpret_cast<const int16_t*>(p) / 32768.0f;
    case 3: {
        int v = p[0] | (p[1] << 8) | (p[2] << 16);
        if (v & 0x800000) v |= ~0xFFFFFF;
        return v / 8388608.0f;
    }
    default: return static_cast<float>(*reinterpret_cast<const int32_t*>(p) / 2147483648.0);
    }
}

inline void WriteSample(BYTE* p, const Fmt& f, float v) {
    v = std::clamp(v, -1.0f, 1.0f);
    if (f.flt) {
        if (f.sb == 8) *reinterpret_cast<double*>(p) = v;
        else *reinterpret_cast<float*>(p) = v;
        return;
    }
    switch (f.sb) {
    case 1: p[0] = static_cast<BYTE>(std::lround(v * 127.0f) + 128); break;
    case 2: *reinterpret_cast<int16_t*>(p) = static_cast<int16_t>(std::lround(v * 32767.0f)); break;
    case 3: {
        const int x = static_cast<int>(std::lround(v * 8388607.0f));
        p[0] = static_cast<BYTE>(x & 0xFF);
        p[1] = static_cast<BYTE>((x >> 8) & 0xFF);
        p[2] = static_cast<BYTE>((x >> 16) & 0xFF);
        break;
    }
    default: *reinterpret_cast<int32_t*>(p) = static_cast<int32_t>(std::llround(static_cast<double>(v) * 2147483647.0));
    }
}

// device frames -> stereo float
void DecodeStereo(const BYTE* d, UINT32 n, const Fmt& f, std::vector<float>& out) {
    const size_t base = out.size();
    out.resize(base + 2 * static_cast<size_t>(n));
    float* o = out.data() + base;
    const int stride = f.sb * f.ch;
    for (UINT32 i = 0; i < n; ++i) {
        const BYTE* fr = d + static_cast<size_t>(i) * stride;
        const float l = ReadSample(fr, f);
        const float r = f.ch > 1 ? ReadSample(fr + f.sb, f) : l;
        o[2 * i] = l;
        o[2 * i + 1] = r;
    }
}

// stereo float -> device frames
void EncodeStereo(const float* s, UINT32 n, BYTE* d, const Fmt& f) {
    const int stride = f.sb * f.ch;
    for (UINT32 i = 0; i < n; ++i) {
        BYTE* fr = d + static_cast<size_t>(i) * stride;
        const float l = s[2 * i], r = s[2 * i + 1];
        if (f.ch == 1) {
            WriteSample(fr, f, 0.5f * (l + r));
            continue;
        }
        WriteSample(fr, f, l);
        WriteSample(fr + f.sb, f, r);
        for (int c = 2; c < f.ch; ++c) WriteSample(fr + c * f.sb, f, 0.0f);
    }
}

// linear resampler, stereo float, push mode (keeps its phase between calls)
struct Resampler {
    double step = 1;  // input frames per output frame
    double pos = 0;
    float prev[2] = {0, 0};
    bool has = false;
    void Set(int inRate, int outRate) {
        step = static_cast<double>(inRate) / (std::max)(1, outRate);
        pos = 0;
        has = false;
    }
    bool Passthrough() const { return std::fabs(step - 1.0) < 1e-9; }
    void Push(const float* in, size_t n, std::vector<float>& out) {
        if (Passthrough()) {
            out.insert(out.end(), in, in + 2 * n);
            return;
        }
        for (size_t i = 0; i < n; ++i) {
            const float l = in[2 * i], r = in[2 * i + 1];
            if (!has) {
                prev[0] = l;
                prev[1] = r;
                has = true;
                continue;
            }
            while (pos < 1.0) {
                const float t = static_cast<float>(pos);
                out.push_back(prev[0] + (l - prev[0]) * t);
                out.push_back(prev[1] + (r - prev[1]) * t);
                pos += step;
            }
            pos -= 1.0;
            prev[0] = l;
            prev[1] = r;
        }
    }
};

// ring of stereo frames; when full the oldest frames go
struct Ring {
    std::vector<float> b = std::vector<float>(static_cast<size_t>(kRate) * 2);  // 1 s
    size_t r = 0, n = 0;
    size_t Cap() const { return b.size() / 2; }
    void Push(const float* s, size_t fr) {
        const size_t cap = Cap();
        for (size_t i = 0; i < fr; ++i) {
            if (n == cap) {
                r = (r + 1) % cap;
                --n;
            }
            const size_t w = (r + n) % cap;
            b[2 * w] = s[2 * i];
            b[2 * w + 1] = s[2 * i + 1];
            ++n;
        }
    }
    size_t Pop(float* d, size_t fr) {
        const size_t k = (std::min)(fr, n), cap = Cap();
        for (size_t i = 0; i < k; ++i) {
            d[2 * i] = b[2 * r];
            d[2 * i + 1] = b[2 * r + 1];
            r = (r + 1) % cap;
        }
        n -= k;
        return k;
    }
    void Drop(size_t fr) {
        const size_t k = (std::min)(fr, n);
        r = (r + k) % Cap();
        n -= k;
    }
    void Clear() { r = n = 0; }
};

// a source feeding the mix: keeps ~20–50 ms queued
struct Feed {
    Ring ring;
    bool primed = false;
    int underruns = 0, drops = 0;
    // one block of kBlock frames into out (silence where there is nothing)
    void Pull(float* out) {
        const size_t lo = kRate / 50, hi = kRate / 20, hard = kRate / 10, keep = kRate / 25;  // 20, 50, 100, 40 ms
        if (ring.n > hard) {
            ring.Drop(ring.n - keep);
            ++drops;
        }
        if (!primed) {
            if (ring.n >= lo) primed = true;
            else {
                std::fill(out, out + 2 * kBlock, 0.0f);
                return;
            }
        }
        if (ring.n > hi) {  // the source runs a little fast: one frame skipped (inaudible)
            float tmp[2 * (kBlock + 1)];
            ring.Pop(tmp, kBlock + 1);
            const int skip = kBlock / 2;
            std::copy(tmp, tmp + 2 * skip, out);
            std::copy(tmp + 2 * (skip + 1), tmp + 2 * (kBlock + 1), out + 2 * skip);
            return;
        }
        if (ring.n >= static_cast<size_t>(kBlock) && ring.n < lo * 3 / 4) {  // a little slow: one frame repeated
            ring.Pop(out, kBlock - 1);
            out[2 * (kBlock - 1)] = out[2 * (kBlock - 2)];
            out[2 * (kBlock - 1) + 1] = out[2 * (kBlock - 2) + 1];
            return;
        }
        const size_t got = ring.Pop(out, kBlock);
        if (got < static_cast<size_t>(kBlock)) {  // ran dry (the program went quiet or stalled): silence, prime again
            std::fill(out + 2 * got, out + 2 * kBlock, 0.0f);
            primed = false;
            ++underruns;
        }
    }
};

void PeakMax(std::atomic<float>& a, float v) {
    float cur = a.load();
    while (v > cur && !a.compare_exchange_weak(cur, v)) {
    }
}

float PeakOf(const float* s, size_t n, float gain) {
    float p = 0;
    for (size_t i = 0; i < 2 * n; ++i) p = (std::max)(p, std::fabs(s[i]));
    return (std::min)(1.0f, p * gain);
}

// --- devices -----------------------------------------------------------------------------------------------------
std::wstring DevName(IMMDevice* d) {
    std::wstring name;
    IPropertyStore* ps = nullptr;
    if (SUCCEEDED(d->OpenPropertyStore(STGM_READ, &ps)) && ps) {
        PROPVARIANT v;
        PropVariantInit(&v);
        if (SUCCEEDED(ps->GetValue(kPkeyFriendlyName, &v)) && v.vt == VT_LPWSTR && v.pwszVal) name = v.pwszVal;
        PropVariantClear(&v);
        ps->Release();
    }
    return name;
}

std::wstring DevId(IMMDevice* d) {
    std::wstring s;
    LPWSTR id = nullptr;
    if (SUCCEEDED(d->GetId(&id)) && id) {
        s = id;
        CoTaskMemFree(id);
    }
    return s;
}

IMMDeviceEnumerator* NewEnumerator() {
    IMMDeviceEnumerator* e = nullptr;
    CoCreateInstance(kClsidEnumerator, nullptr, CLSCTX_ALL, kIidEnumerator, reinterpret_cast<void**>(&e));
    return e;
}

bool IsCableInput(const std::wstring& n) { return ContainsI(n, L"CABLE Input"); }
bool IsCableOutput(const std::wstring& n) { return ContainsI(n, L"CABLE Output"); }

// the VB-CABLE playback device (AddRef'd) or null
IMMDevice* FindCable(IMMDeviceEnumerator* en, std::wstring* name) {
    IMMDeviceCollection* col = nullptr;
    IMMDevice* found = nullptr;
    if (SUCCEEDED(en->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &col)) && col) {
        UINT n = 0;
        col->GetCount(&n);
        for (UINT i = 0; i < n && !found; ++i) {
            IMMDevice* d = nullptr;
            if (FAILED(col->Item(i, &d)) || !d) continue;
            const std::wstring nm = DevName(d);
            if (IsCableInput(nm)) {
                found = d;
                if (name) *name = nm;
            } else {
                d->Release();
            }
        }
        col->Release();
    }
    return found;
}

// --- processes ---------------------------------------------------------------------------------------------------
std::wstring ExeOfPid(DWORD pid) {
    std::wstring s;
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (h) {
        wchar_t buf[MAX_PATH * 2] = {};
        DWORD n = MAX_PATH * 2;
        if (QueryFullProcessImageNameW(h, 0, buf, &n)) s = FileNameOf(buf);
        CloseHandle(h);
    }
    return s;
}

ULONGLONG CreationTime(DWORD pid) {
    ULONGLONG t = ~0ULL;
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (h) {
        FILETIME c, e, k, u;
        if (GetProcessTimes(h, &c, &e, &k, &u)) t = (static_cast<ULONGLONG>(c.dwHighDateTime) << 32) | c.dwLowDateTime;
        CloseHandle(h);
    }
    return t;
}

// the root process of that exe (its parent is not the same exe), the oldest one if there are several
DWORD FindTargetPid(const std::wstring& exe, int* roots) {
    if (roots) *roots = 0;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;
    std::vector<std::pair<DWORD, DWORD>> same;  // pid, parent
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    const DWORD self = GetCurrentProcessId();
    if (Process32FirstW(snap, &pe)) {
        do {
            if (pe.th32ProcessID != self && _wcsicmp(pe.szExeFile, exe.c_str()) == 0)
                same.push_back({pe.th32ProcessID, pe.th32ParentProcessID});
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    DWORD best = 0;
    ULONGLONG bestT = ~0ULL;
    int nRoots = 0;
    for (const auto& p : same) {
        bool parentSame = false;
        for (const auto& q : same)
            if (q.first == p.second) parentSame = true;
        if (parentSame) continue;
        ++nRoots;
        const ULONGLONG t = CreationTime(p.first);
        if (!best || t < bestT) {
            best = p.first;
            bestT = t;
        }
    }
    if (roots) *roots = nRoots;
    return best;
}

// --- process loopback activation ------------------------------------------------------------------------------------
class ActivateHandler final : public IActivateAudioInterfaceCompletionHandler, public IAgileObject {
public:
    HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    ~ActivateHandler() {
        if (ev) CloseHandle(ev);
    }
    STDMETHODIMP QueryInterface(REFIID riid, void** pp) override {
        if (!pp) return E_POINTER;
        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, kIidCompletionHandler)) {
            *pp = static_cast<IActivateAudioInterfaceCompletionHandler*>(this);
        } else if (IsEqualIID(riid, kIidAgileObject)) {
            *pp = static_cast<IAgileObject*>(this);
        } else {
            *pp = nullptr;
            return E_NOINTERFACE;
        }
        AddRef();
        return S_OK;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return static_cast<ULONG>(++refs); }
    STDMETHODIMP_(ULONG) Release() override {
        const long r = --refs;
        if (r == 0) delete this;
        return static_cast<ULONG>(r);
    }
    STDMETHODIMP ActivateCompleted(IActivateAudioInterfaceAsyncOperation*) override {
        SetEvent(ev);
        return S_OK;
    }

private:
    std::atomic<long> refs{1};
};

HRESULT ActivateProcessLoopback(DWORD pid, IAudioClient** out) {
    *out = nullptr;
    static const ActivateAsyncFn fn = []() -> ActivateAsyncFn {  // mmdevapi.dll, Windows 8+ (no import library needed)
        HMODULE m = LoadLibraryW(L"mmdevapi.dll");
        return m ? reinterpret_cast<ActivateAsyncFn>(reinterpret_cast<void*>(GetProcAddress(m, "ActivateAudioInterfaceAsync")))
                 : nullptr;
    }();
    if (!fn) return E_NOTIMPL;
    WvcLoopbackParams params{1, pid, 0};
    PROPVARIANT pv;
    PropVariantInit(&pv);
    pv.vt = VT_BLOB;
    pv.blob.cbSize = sizeof(params);
    pv.blob.pBlobData = reinterpret_cast<BYTE*>(&params);
    ActivateHandler* h = new ActivateHandler();
    IActivateAudioInterfaceAsyncOperation* op = nullptr;
    HRESULT hr = fn(kProcessLoopbackDevice, kIidAudioClient, &pv, h, &op);
    if (SUCCEEDED(hr)) {
        if (WaitForSingleObject(h->ev, 5000) != WAIT_OBJECT_0) {
            hr = HRESULT_FROM_WIN32(ERROR_TIMEOUT);
        } else {
            HRESULT act = E_FAIL;
            IUnknown* unk = nullptr;
            hr = op->GetActivateResult(&act, &unk);
            if (SUCCEEDED(hr)) hr = act;
            if (SUCCEEDED(hr) && unk) hr = unk->QueryInterface(kIidAudioClient, reinterpret_cast<void**>(out));
            else if (SUCCEEDED(hr)) hr = E_FAIL;
            if (unk) unk->Release();
        }
    }
    if (op) op->Release();
    h->Release();
    return hr;
}

// --- one stream (capture or render) ----------------------------------------------------------------------------
struct Stream {
    IAudioClient* ac = nullptr;
    IAudioCaptureClient* cc = nullptr;
    IAudioRenderClient* rc = nullptr;
    HANDLE ev = nullptr;
    Fmt fmt;
    UINT32 bufFrames = 0;
    Resampler rs;
    std::vector<float> tmp, tmp2;
    bool ok() const { return ac != nullptr; }
    void Close() {
        if (ac) ac->Stop();
        SafeRelease(cc);
        SafeRelease(rc);
        SafeRelease(ac);
        if (ev) {
            CloseHandle(ev);
            ev = nullptr;
        }
        tmp.clear();
        tmp2.clear();
    }
};

// Initialize a shared stream: first 48 kHz stereo float with Windows converting, then the device's own format
HRESULT InitShared(Stream& s, DWORD flags, REFERENCE_TIME buf, std::wstring* fmtNote) {
    WAVEFORMATEX want = MakeFmt(true, 32);
    HRESULT hr = s.ac->Initialize(AUDCLNT_SHAREMODE_SHARED,
                                  flags | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY, buf, 0,
                                  &want, nullptr);
    if (SUCCEEDED(hr)) {
        s.fmt = FmtOf(&want);
        if (fmtNote) *fmtNote = L"48000 Гц стерео float (Windows преобразует)";
        return hr;
    }
    WAVEFORMATEX* mix = nullptr;
    HRESULT hm = s.ac->GetMixFormat(&mix);
    if (FAILED(hm) || !mix) return hr;
    // a fresh client: a failed Initialize may leave it unusable — the caller re-activates when this fails too
    const HRESULT hr2 = s.ac->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, buf, 0, mix, nullptr);
    if (SUCCEEDED(hr2)) {
        s.fmt = FmtOf(mix);
        if (fmtNote) *fmtNote = FmtText(s.fmt) + L" (формат устройства, WVC преобразует сам)";
    }
    CoTaskMemFree(mix);
    return SUCCEEDED(hr2) ? hr2 : hr;
}

// --- shared state between the UI and the worker ---------------------------------------------------------------
struct AuShared {
    std::mutex mx;
    AudioCfg cfg;
    int cfgVer = 1;
    AudioStatus st;
    std::atomic<bool> stop{false};
    std::atomic<float> peak{0}, micPeak{0};
    HANDLE wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    HANDLE done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    ~AuShared() {
        CloseHandle(wake);
        CloseHandle(done);
    }
};

std::mutex g_auMx;
std::shared_ptr<AuShared> g_au;
AudioCfg g_auCfg;

void SetStatus(AuShared& sh, const std::function<void(AudioStatus&)>& f) {
    std::lock_guard<std::mutex> lk(sh.mx);
    f(sh.st);
}

// --- the worker ------------------------------------------------------------------------------------------------------
void AudioMain(std::shared_ptr<AuShared> sh) {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    // a little higher priority for glitch-free sound (avrt «Audio»), if available
    {
        typedef HANDLE(WINAPI * AvSetFn)(LPCWSTR, LPDWORD);
        HMODULE avrt = LoadLibraryW(L"avrt.dll");
        auto fn = avrt ? reinterpret_cast<AvSetFn>(reinterpret_cast<void*>(GetProcAddress(avrt, "AvSetMmThreadCharacteristicsW"))) : nullptr;
        DWORD idx = 0;
        if (!fn || !fn(L"Audio", &idx)) SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    }
    const DWORD build = WindowsBuild();
    const bool osOk = build >= 19041;
    SetStatus(*sh, [&](AudioStatus& s) {
        s.running = true;
        s.osBuild = build;
    });
    LogMsg(L"Звук в Zoom: включён (Windows сборка " + std::to_wstring(build) + L")");
    if (!osOk)
        LogErr(L"Звук в Zoom: захват звука программы требует Windows 10 версии 2004 (сборка 19041) или новее — здесь сборка " +
               std::to_wstring(build) + L". Работает только подмешивание микрофона.");

    IMMDeviceEnumerator* en = NewEnumerator();
    if (!en) LogErr(L"Звук в Zoom: не создан IMMDeviceEnumerator");

    Stream ren, cap, mic;
    Feed prog, micFeed;
    std::vector<float> pend;  // stereo float at the render device's rate, waiting to be written
    std::vector<float> blkP(2 * kBlock), blkM(2 * kBlock), mix(2 * kBlock);
    ULONGLONG renRetry = 0, capRetry = 0, micRetry = 0;
    HANDLE proc = nullptr;  // the captured process (to notice it exiting)
    DWORD pid = 0;
    std::wstring capExe;  // exe being captured
    AudioCfg cfg;
    int seenVer = 0;
    std::wstring lastRenErr, lastCapErr, lastMicErr, waitLogged;
    std::wstring micOpenId;  // which microphone is open ("" = default)
    int cableLogged = -1;

    auto closeCap = [&](const wchar_t* why) {
        if (cap.ok() && why) LogMsg(std::wstring(L"Звук в Zoom: захват остановлен — ") + why);
        cap.Close();
        prog.ring.Clear();
        prog.primed = false;
        if (proc) {
            CloseHandle(proc);
            proc = nullptr;
        }
        pid = 0;
        capExe.clear();
    };

    while (!sh->stop) {
        const ULONGLONG now = GetTickCount64();
        {
            std::lock_guard<std::mutex> lk(sh->mx);
            if (sh->cfgVer != seenVer) {
                const AudioCfg old = cfg;
                cfg = sh->cfg;
                if (seenVer) {
                    if (Lower(old.exe) != Lower(cfg.exe)) {
                        capRetry = 0;
                        waitLogged.clear();
                        lastCapErr.clear();
                    }
                    if (old.micOn != cfg.micOn || old.micId != cfg.micId) micRetry = 0;
                }
                seenVer = sh->cfgVer;
            }
        }
        // the program changed: stop the old capture
        if (cap.ok() && _wcsicmp(capExe.c_str(), cfg.exe.c_str()) != 0) closeCap(L"выбрана другая программа");
        if (!cap.ok() && proc) closeCap(nullptr);

        // --- render: VB-CABLE «CABLE Input» ---
        if (!ren.ok() && en && now >= renRetry) {
            renRetry = now + 2000;
            std::wstring name;
            IMMDevice* dev = FindCable(en, &name);
            const int found = dev ? 1 : 0;
            if (found != cableLogged) {
                if (found) LogMsg(L"Звук в Zoom: найден «" + name + L"»");
                else LogErr(L"Звук в Zoom: VB-CABLE («CABLE Input») не найден — установите VB-CABLE и перезагрузите компьютер");
                cableLogged = found;
            }
            SetStatus(*sh, [&](AudioStatus& s) {
                s.cable = found;
                s.cableName = name;
            });
            if (dev) {
                HRESULT hr = dev->Activate(kIidAudioClient, CLSCTX_ALL, nullptr, reinterpret_cast<void**>(&ren.ac));
                std::wstring note;
                if (SUCCEEDED(hr)) {
                    hr = InitShared(ren, 0, 1000000, &note);  // 100 ms buffer, WVC keeps ~30 ms queued
                    if (FAILED(hr)) {  // the client may be spoiled by the first try: once more with a fresh one
                        SafeRelease(ren.ac);
                        hr = dev->Activate(kIidAudioClient, CLSCTX_ALL, nullptr, reinterpret_cast<void**>(&ren.ac));
                        if (SUCCEEDED(hr)) {
                            WAVEFORMATEX* mixf = nullptr;
                            hr = ren.ac->GetMixFormat(&mixf);
                            if (SUCCEEDED(hr) && mixf) {
                                hr = ren.ac->Initialize(AUDCLNT_SHAREMODE_SHARED, 0, 1000000, 0, mixf, nullptr);
                                if (SUCCEEDED(hr)) {
                                    ren.fmt = FmtOf(mixf);
                                    note = FmtText(ren.fmt) + L" (формат устройства)";
                                }
                                CoTaskMemFree(mixf);
                            }
                        }
                    }
                }
                if (SUCCEEDED(hr)) hr = ren.ac->GetBufferSize(&ren.bufFrames);
                if (SUCCEEDED(hr)) hr = ren.ac->GetService(kIidRenderClient, reinterpret_cast<void**>(&ren.rc));
                if (SUCCEEDED(hr)) hr = ren.ac->Start();
                if (SUCCEEDED(hr)) {
                    ren.rs.Set(kRate, ren.fmt.rate);
                    pend.clear();
                    LogMsg(L"Звук в Zoom: вывод в «" + name + L"» открыт: " + note + L", буфер " +
                           std::to_wstring(ren.bufFrames * 1000 / static_cast<UINT32>((std::max)(1, ren.fmt.rate))) + L" мс");
                    lastRenErr.clear();
                    SetStatus(*sh, [&](AudioStatus& s) { s.renderErr.clear(); });
                } else {
                    const std::wstring e = L"не открылся вывод в «" + name + L"»: " + Hr(hr);
                    if (e != lastRenErr) LogErr(L"Звук в Zoom: " + e);
                    lastRenErr = e;
                    SetStatus(*sh, [&](AudioStatus& s) { s.renderErr = e; });
                    ren.Close();
                }
                dev->Release();
            }
        }

        // --- capture: the program (process loopback) ---
        if (!cap.ok() && now >= capRetry) {
            capRetry = now + 1000;
            if (cfg.exe.empty()) {
                SetStatus(*sh, [&](AudioStatus& s) {
                    s.cap = AU_NO_EXE;
                    s.exe.clear();
                    s.pid = 0;
                });
            } else if (!osOk) {
                SetStatus(*sh, [&](AudioStatus& s) {
                    s.cap = AU_OS_OLD;
                    s.exe = cfg.exe;
                });
            } else {
                int roots = 0;
                const DWORD p = FindTargetPid(cfg.exe, &roots);
                if (!p) {
                    if (waitLogged != cfg.exe) {
                        LogMsg(L"Звук в Zoom: жду запуска " + cfg.exe + L" (ищу раз в секунду)");
                        waitLogged = cfg.exe;
                    }
                    SetStatus(*sh, [&](AudioStatus& s) {
                        s.cap = AU_WAIT_PROC;
                        s.exe = cfg.exe;
                        s.pid = 0;
                    });
                } else {
                    HRESULT hr = ActivateProcessLoopback(p, &cap.ac);
                    std::wstring fmtNote;
                    if (SUCCEEDED(hr)) {
                        // float first; then 16-bit PCM (some builds are picky); both 48 kHz stereo, Windows converts
                        for (int attempt = 0; attempt < 2; ++attempt) {
                            WAVEFORMATEX wf = attempt == 0 ? MakeFmt(true, 32) : MakeFmt(false, 16);
                            if (attempt == 1) {
                                SafeRelease(cap.ac);
                                hr = ActivateProcessLoopback(p, &cap.ac);
                                if (FAILED(hr)) break;
                            }
                            hr = cap.ac->Initialize(AUDCLNT_SHAREMODE_SHARED,
                                                    AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_EVENTCALLBACK |
                                                        AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM,
                                                    500000, 0, &wf, nullptr);
                            if (SUCCEEDED(hr)) {
                                cap.fmt = FmtOf(&wf);
                                fmtNote = attempt == 0 ? L"48000 Гц стерео float" : L"48000 Гц стерео PCM16";
                                break;
                            }
                        }
                    }
                    if (SUCCEEDED(hr)) {
                        cap.ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
                        hr = cap.ac->SetEventHandle(cap.ev);
                    }
                    if (SUCCEEDED(hr)) hr = cap.ac->GetService(kIidCaptureClient, reinterpret_cast<void**>(&cap.cc));
                    if (SUCCEEDED(hr)) hr = cap.ac->Start();
                    if (SUCCEEDED(hr)) {
                        pid = p;
                        capExe = cfg.exe;
                        proc = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, p);
                        prog.ring.Clear();
                        prog.primed = false;
                        LogMsg(L"Звук в Zoom: захват " + cfg.exe + L" (PID " + std::to_wstring(p) + L", со всеми дочерними " +
                               L"процессами), " + fmtNote + (roots > 1 ? L"; запущено несколько независимых " + cfg.exe +
                                                                             L" — беру самый ранний" : L""));
                        lastCapErr.clear();
                        SetStatus(*sh, [&](AudioStatus& s) {
                            s.cap = AU_CAPTURING;
                            s.exe = cfg.exe;
                            s.pid = p;
                            s.err.clear();
                        });
                        waitLogged.clear();
                    } else {
                        cap.Close();
                        const std::wstring e = L"не удалось захватить звук " + cfg.exe + L" (PID " + std::to_wstring(p) +
                                               L"): " + Hr(hr);
                        if (e != lastCapErr) LogErr(L"Звук в Zoom: " + e + L" — повторяю каждые 3 с");
                        lastCapErr = e;
                        capRetry = now + 3000;
                        SetStatus(*sh, [&](AudioStatus& s) {
                            s.cap = AU_ERROR;
                            s.exe = cfg.exe;
                            s.pid = p;
                            s.err = e;
                        });
                    }
                }
            }
        }

        // --- microphone (optional) ---
        if (mic.ok() && (!cfg.micOn || micOpenId != cfg.micId)) {
            LogMsg(L"Звук в Zoom: микрофон закрыт");
            mic.Close();
            micFeed.ring.Clear();
            micFeed.primed = false;
            SetStatus(*sh, [&](AudioStatus& s) { s.mic = 0; });
        }
        if (!cfg.micOn) {
            SetStatus(*sh, [&](AudioStatus& s) {
                s.mic = 0;
                s.micErr.clear();
            });
        } else if (!mic.ok() && en && now >= micRetry) {
            micRetry = now + 3000;
            IMMDevice* dev = nullptr;
            HRESULT hr = cfg.micId.empty() ? en->GetDefaultAudioEndpoint(eCapture, eConsole, &dev)
                                           : en->GetDevice(cfg.micId.c_str(), &dev);
            std::wstring name = dev ? DevName(dev) : L"";
            if (SUCCEEDED(hr) && dev && IsCableOutput(name)) {
                hr = E_INVALIDARG;
                name += L" — это выход VB-CABLE, получилось бы эхо; выберите настоящий микрофон";
            }
            std::wstring note;
            if (SUCCEEDED(hr) && dev) hr = dev->Activate(kIidAudioClient, CLSCTX_ALL, nullptr, reinterpret_cast<void**>(&mic.ac));
            if (SUCCEEDED(hr) && mic.ac) {
                hr = InitShared(mic, 0, 1000000, &note);
                if (FAILED(hr)) {
                    SafeRelease(mic.ac);
                    hr = dev->Activate(kIidAudioClient, CLSCTX_ALL, nullptr, reinterpret_cast<void**>(&mic.ac));
                    if (SUCCEEDED(hr)) {
                        WAVEFORMATEX* mixf = nullptr;
                        hr = mic.ac->GetMixFormat(&mixf);
                        if (SUCCEEDED(hr) && mixf) {
                            hr = mic.ac->Initialize(AUDCLNT_SHAREMODE_SHARED, 0, 1000000, 0, mixf, nullptr);
                            if (SUCCEEDED(hr)) {
                                mic.fmt = FmtOf(mixf);
                                note = FmtText(mic.fmt) + L" (формат устройства)";
                            }
                            CoTaskMemFree(mixf);
                        }
                    }
                }
            }
            if (SUCCEEDED(hr) && mic.ac) hr = mic.ac->GetService(kIidCaptureClient, reinterpret_cast<void**>(&mic.cc));
            if (SUCCEEDED(hr) && mic.ac) hr = mic.ac->Start();
            if (SUCCEEDED(hr) && mic.ac) {
                mic.rs.Set(mic.fmt.rate, kRate);
                micOpenId = cfg.micId;
                micFeed.ring.Clear();
                micFeed.primed = false;
                LogMsg(L"Звук в Zoom: микрофон «" + name + L"» открыт, " + note);
                lastMicErr.clear();
                SetStatus(*sh, [&](AudioStatus& s) {
                    s.mic = 1;
                    s.micName = name;
                    s.micErr.clear();
                });
            } else {
                mic.Close();
                const std::wstring e = L"микрофон «" + (name.empty() ? cfg.micName : name) + L"» не открылся: " + Hr(hr);
                if (e != lastMicErr) LogErr(L"Звук в Zoom: " + e);
                lastMicErr = e;
                SetStatus(*sh, [&](AudioStatus& s) {
                    s.mic = 2;
                    s.micErr = e;
                });
            }
            if (dev) dev->Release();
        }

        // --- wait a little (a packet from the program, the UI, or 5 ms) ---
        HANDLE hs[2] = {sh->wake, cap.ev};
        WaitForMultipleObjects(cap.ev ? 2 : 1, hs, FALSE, 5);
        if (sh->stop) break;

        // the program exited?
        if (proc && WaitForSingleObject(proc, 0) == WAIT_OBJECT_0) {
            closeCap((cfg.exe + L" закрылась — жду её снова").c_str());
            capRetry = GetTickCount64() + 1000;
            SetStatus(*sh, [&](AudioStatus& s) {
                s.cap = AU_WAIT_PROC;
                s.pid = 0;
            });
        }

        // drain the program
        if (cap.ok()) {
            HRESULT hr = S_OK;
            UINT32 n = 0;
            while (SUCCEEDED(hr = cap.cc->GetNextPacketSize(&n)) && n) {
                BYTE* d = nullptr;
                UINT32 fr = 0;
                DWORD fl = 0;
                hr = cap.cc->GetBuffer(&d, &fr, &fl, nullptr, nullptr);
                if (FAILED(hr)) break;
                cap.tmp.clear();
                if ((fl & AUDCLNT_BUFFERFLAGS_SILENT) || !d) cap.tmp.assign(2 * static_cast<size_t>(fr), 0.0f);
                else DecodeStereo(d, fr, cap.fmt, cap.tmp);
                cap.cc->ReleaseBuffer(fr);
                prog.ring.Push(cap.tmp.data(), fr);
                PeakMax(sh->peak, PeakOf(cap.tmp.data(), fr, cfg.vol / 100.0f));
            }
            if (FAILED(hr)) {
                const std::wstring e = L"захват " + cfg.exe + L" прервался: " + Hr(hr);
                LogErr(L"Звук в Zoom: " + e + L" — открываю снова");
                closeCap(nullptr);
                capRetry = GetTickCount64() + 1000;
                SetStatus(*sh, [&](AudioStatus& s) {
                    s.cap = AU_ERROR;
                    s.err = e;
                });
            }
        }
        // drain the microphone
        if (mic.ok()) {
            HRESULT hr = S_OK;
            UINT32 n = 0;
            while (SUCCEEDED(hr = mic.cc->GetNextPacketSize(&n)) && n) {
                BYTE* d = nullptr;
                UINT32 fr = 0;
                DWORD fl = 0;
                hr = mic.cc->GetBuffer(&d, &fr, &fl, nullptr, nullptr);
                if (FAILED(hr)) break;
                mic.tmp.clear();
                if ((fl & AUDCLNT_BUFFERFLAGS_SILENT) || !d) mic.tmp.assign(2 * static_cast<size_t>(fr), 0.0f);
                else DecodeStereo(d, fr, mic.fmt, mic.tmp);
                mic.cc->ReleaseBuffer(fr);
                mic.tmp2.clear();
                mic.rs.Push(mic.tmp.data(), fr, mic.tmp2);
                const size_t frames = mic.tmp2.size() / 2;
                micFeed.ring.Push(mic.tmp2.data(), frames);
                PeakMax(sh->micPeak, PeakOf(mic.tmp2.data(), frames, cfg.micVol / 100.0f));
            }
            if (FAILED(hr)) {
                const std::wstring e = L"микрофон прервался: " + Hr(hr);
                LogErr(L"Звук в Zoom: " + e + L" — открываю снова");
                mic.Close();
                micRetry = GetTickCount64() + 1000;
                SetStatus(*sh, [&](AudioStatus& s) {
                    s.mic = 2;
                    s.micErr = e;
                });
            }
        }

        // feed VB-CABLE: keep ~30 ms queued in the device
        if (ren.ok()) {
            UINT32 pad = 0;
            HRESULT hr = ren.ac->GetCurrentPadding(&pad);
            const UINT32 target = (std::min)(ren.bufFrames, static_cast<UINT32>(ren.fmt.rate * 3 / 100));
            if (SUCCEEDED(hr) && pad < target) {
                const UINT32 need = target - pad;
                const float gp = cfg.muted ? 0.0f : cfg.vol / 100.0f, gm = cfg.micVol / 100.0f;
                const bool useMic = cfg.micOn && mic.ok();
                while (pend.size() / 2 < need) {
                    prog.Pull(blkP.data());
                    if (useMic) micFeed.Pull(blkM.data());
                    for (int i = 0; i < 2 * kBlock; ++i) {
                        float v = blkP[static_cast<size_t>(i)] * gp;
                        if (useMic) v += blkM[static_cast<size_t>(i)] * gm;
                        mix[static_cast<size_t>(i)] = std::clamp(v, -1.0f, 1.0f);
                    }
                    ren.rs.Push(mix.data(), kBlock, pend);
                }
                BYTE* d = nullptr;
                hr = ren.rc->GetBuffer(need, &d);
                if (SUCCEEDED(hr)) {
                    EncodeStereo(pend.data(), need, d, ren.fmt);
                    hr = ren.rc->ReleaseBuffer(need, 0);
                    pend.erase(pend.begin(), pend.begin() + 2 * static_cast<size_t>(need));
                }
            }
            if (FAILED(hr)) {
                const std::wstring e = L"вывод в VB-CABLE прервался: " + Hr(hr);
                LogErr(L"Звук в Zoom: " + e + L" — открываю снова");
                ren.Close();
                renRetry = GetTickCount64() + 1000;
                cableLogged = -1;
                SetStatus(*sh, [&](AudioStatus& s) { s.renderErr = e; });
            }
        } else {
            // nowhere to play: keep the queues short (levels still show what is captured)
            if (prog.ring.n > static_cast<size_t>(kRate / 10)) prog.ring.Drop(prog.ring.n - kRate / 25);
            if (micFeed.ring.n > static_cast<size_t>(kRate / 10)) micFeed.ring.Drop(micFeed.ring.n - kRate / 25);
        }
    }
    closeCap(nullptr);
    mic.Close();
    ren.Close();
    SafeRelease(en);
    LogMsg(L"Звук в Zoom: выключен");
    SetStatus(*sh, [&](AudioStatus& s) {
        s = AudioStatus();
        s.running = false;
    });
    SetEvent(sh->done);
    CoUninitialize();
}
}  // namespace

bool AudioProcessLoopbackOk(DWORD* build) {
    const DWORD b = WindowsBuild();
    if (build) *build = b;
    return b >= 19041;
}

void AudioSetConfig(const AudioCfg& c) {
    std::shared_ptr<AuShared> stopIt;
    {
        std::lock_guard<std::mutex> lk(g_auMx);
        g_auCfg = c;
        if (c.on) {
            if (!g_au) {
                g_au = std::make_shared<AuShared>();
                g_au->cfg = c;
                std::shared_ptr<AuShared> sh = g_au;
                std::thread([sh] { AudioMain(sh); }).detach();
            } else {
                std::lock_guard<std::mutex> lk2(g_au->mx);
                g_au->cfg = c;
                ++g_au->cfgVer;
                SetEvent(g_au->wake);
            }
        } else if (g_au) {
            stopIt = g_au;
            g_au.reset();
        }
    }
    if (stopIt) {  // not waited for: the worker ends by itself within a few ms
        stopIt->stop = true;
        SetEvent(stopIt->wake);
    }
}

AudioCfg AudioGetConfig() {
    std::lock_guard<std::mutex> lk(g_auMx);
    return g_auCfg;
}

AudioStatus AudioGetStatus() {
    std::shared_ptr<AuShared> sh;
    {
        std::lock_guard<std::mutex> lk(g_auMx);
        sh = g_au;
    }
    if (!sh) return AudioStatus();
    std::lock_guard<std::mutex> lk(sh->mx);
    AudioStatus s = sh->st;
    s.running = true;
    return s;
}

void AudioTakeLevels(float* prog, float* micl) {
    std::shared_ptr<AuShared> sh;
    {
        std::lock_guard<std::mutex> lk(g_auMx);
        sh = g_au;
    }
    if (prog) *prog = sh ? sh->peak.exchange(0.0f) : 0.0f;
    if (micl) *micl = sh ? sh->micPeak.exchange(0.0f) : 0.0f;
}

void AudioShutdown(DWORD waitMs) {
    std::shared_ptr<AuShared> sh;
    {
        std::lock_guard<std::mutex> lk(g_auMx);
        sh = g_au;
        g_au.reset();
    }
    if (!sh) return;
    sh->stop = true;
    SetEvent(sh->wake);
    WaitForSingleObject(sh->done, waitMs);
}

// --- UI helpers (UI thread, COM STA) ------------------------------------------------------------------------------
std::vector<AudioApp> AudioListApps() {
    std::vector<AudioApp> out;
    // pid -> exe for every process; windows -> titles
    std::map<DWORD, std::wstring> exeOf;
    {
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        if (snap != INVALID_HANDLE_VALUE) {
            PROCESSENTRY32W pe{};
            pe.dwSize = sizeof(pe);
            if (Process32FirstW(snap, &pe)) {
                do exeOf[pe.th32ProcessID] = pe.szExeFile;
                while (Process32NextW(snap, &pe));
            }
            CloseHandle(snap);
        }
    }
    struct Win {
        DWORD pid;
        std::wstring title;
    };
    std::vector<Win> wins;
    EnumWindows(
        [](HWND h, LPARAM lp) -> BOOL {
            if (!IsWindowVisible(h) || GetWindow(h, GW_OWNER)) return TRUE;
            if (GetWindowLongPtrW(h, GWL_EXSTYLE) & WS_EX_TOOLWINDOW) return TRUE;
            wchar_t t[256] = {};
            if (GetWindowTextW(h, t, 256) <= 0) return TRUE;
            DWORD pid = 0;
            GetWindowThreadProcessId(h, &pid);
            reinterpret_cast<std::vector<Win>*>(lp)->push_back({pid, t});
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&wins));
    auto titleFor = [&](DWORD pid, const std::wstring& exe) -> std::wstring {
        for (const auto& w : wins)
            if (w.pid == pid) return w.title;
        for (const auto& w : wins) {
            auto it = exeOf.find(w.pid);
            if (it != exeOf.end() && _wcsicmp(it->second.c_str(), exe.c_str()) == 0) return w.title;
        }
        return L"";
    };
    const DWORD self = GetCurrentProcessId();
    // 1) audio sessions on every playback device
    IMMDeviceEnumerator* en = NewEnumerator();
    if (en) {
        IMMDeviceCollection* col = nullptr;
        if (SUCCEEDED(en->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &col)) && col) {
            UINT n = 0;
            col->GetCount(&n);
            for (UINT i = 0; i < n; ++i) {
                IMMDevice* d = nullptr;
                if (FAILED(col->Item(i, &d)) || !d) continue;
                if (IsCableInput(DevName(d))) {  // what is played into the cable (incl. WVC itself) is not a choice
                    d->Release();
                    continue;
                }
                IAudioSessionManager2* sm = nullptr;
                if (SUCCEEDED(d->Activate(kIidSessionManager2, CLSCTX_ALL, nullptr, reinterpret_cast<void**>(&sm))) && sm) {
                    IAudioSessionEnumerator* se = nullptr;
                    if (SUCCEEDED(sm->GetSessionEnumerator(&se)) && se) {
                        int cnt = 0;
                        se->GetCount(&cnt);
                        for (int k = 0; k < cnt; ++k) {
                            IAudioSessionControl* c = nullptr;
                            if (FAILED(se->GetSession(k, &c)) || !c) continue;
                            IAudioSessionControl2* c2 = nullptr;
                            if (SUCCEEDED(c->QueryInterface(kIidSessionControl2, reinterpret_cast<void**>(&c2))) && c2) {
                                DWORD pid = 0;
                                c2->GetProcessId(&pid);
                                AudioSessionState state = AudioSessionStateInactive;
                                c2->GetState(&state);
                                if (pid && pid != self && c2->IsSystemSoundsSession() != S_OK) {
                                    std::wstring exe;
                                    auto it = exeOf.find(pid);
                                    if (it != exeOf.end()) exe = it->second;
                                    if (exe.empty()) exe = ExeOfPid(pid);
                                    if (!exe.empty()) {
                                        bool merged = false;
                                        for (auto& a : out)
                                            if (_wcsicmp(a.exe.c_str(), exe.c_str()) == 0) {
                                                a.active = a.active || state == AudioSessionStateActive;
                                                merged = true;
                                            }
                                        if (!merged) {
                                            AudioApp a;
                                            a.pid = pid;
                                            a.exe = exe;
                                            a.session = true;
                                            a.active = state == AudioSessionStateActive;
                                            a.title = titleFor(pid, exe);
                                            out.push_back(a);
                                        }
                                    }
                                }
                                c2->Release();
                            }
                            c->Release();
                        }
                        se->Release();
                    }
                    sm->Release();
                }
                d->Release();
            }
            col->Release();
        }
        en->Release();
    }
    std::stable_sort(out.begin(), out.end(), [](const AudioApp& a, const AudioApp& b) { return a.active && !b.active; });
    // 2) other programs with windows (they may start playing later)
    for (const auto& w : wins) {
        if (w.pid == self) continue;
        auto it = exeOf.find(w.pid);
        if (it == exeOf.end()) continue;
        const std::wstring& exe = it->second;
        if (_wcsicmp(exe.c_str(), L"explorer.exe") == 0 || _wcsicmp(exe.c_str(), L"TextInputHost.exe") == 0 ||
            _wcsicmp(exe.c_str(), L"ApplicationFrameHost.exe") == 0 || _wcsicmp(exe.c_str(), L"SystemSettings.exe") == 0)
            continue;
        bool dup = false;
        for (const auto& a : out)
            if (_wcsicmp(a.exe.c_str(), exe.c_str()) == 0) dup = true;
        if (dup) continue;
        AudioApp a;
        a.pid = w.pid;
        a.exe = exe;
        a.title = w.title;
        out.push_back(a);
    }
    return out;
}

std::vector<AudioDev> AudioListMics() {
    std::vector<AudioDev> out;
    IMMDeviceEnumerator* en = NewEnumerator();
    if (!en) return out;
    IMMDeviceCollection* col = nullptr;
    if (SUCCEEDED(en->EnumAudioEndpoints(eCapture, DEVICE_STATE_ACTIVE, &col)) && col) {
        UINT n = 0;
        col->GetCount(&n);
        for (UINT i = 0; i < n; ++i) {
            IMMDevice* d = nullptr;
            if (FAILED(col->Item(i, &d)) || !d) continue;
            AudioDev a;
            a.name = DevName(d);
            a.id = DevId(d);
            if (!IsCableOutput(a.name) && !a.id.empty()) out.push_back(a);
            d->Release();
        }
        col->Release();
    }
    en->Release();
    return out;
}

AudioCableInfo AudioCableCheck() {
    static AudioCableInfo cached;
    static ULONGLONG at = 0;
    const ULONGLONG now = GetTickCount64();
    if (at && now - at < 3000) return cached;
    at = now;
    AudioCableInfo r;
    IMMDeviceEnumerator* en = NewEnumerator();
    if (en) {
        IMMDevice* d = FindCable(en, &r.name);
        if (d) {
            r.found = true;
            IMMDevice* def = nullptr;
            if (SUCCEEDED(en->GetDefaultAudioEndpoint(eRender, eConsole, &def)) && def) {
                r.isDefault = DevId(def) == DevId(d);
                def->Release();
            }
            d->Release();
        }
        en->Release();
    }
    cached = r;
    return r;
}
