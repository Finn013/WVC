// WVC: live inputs shared by key — webcams (Media Foundation), media players (pictures / GIF / video),
// phones (WVC Phone over Wi-Fi or a USB cable via adb; JPEG or H.264). See docs/PHONE-PROTOCOL.md.
#include "common.h"
#include <dshow.h>
#include <dvdmedia.h>  // VIDEOINFOHEADER2
#include <set>
// dshow.h: IAMStreamConfig: the driver's own list of modes when Media Foundation shows only 30 к/с

bool g_wsaOk = false;
HWND g_notify = nullptr;
std::atomic<bool> g_streaming{false}, g_paused{false}, g_uiVisible{true}, g_quitting{false};
std::atomic<int> g_soloUid{0};
std::atomic<bool> g_hideGlare{true};

static double MeanLuma(const uint8_t* bgra, int w, int h) {
    // a sparse grid is enough for the average brightness
    const int sx = (std::max)(1, w / 64), sy = (std::max)(1, h / 36);
    double sum = 0;
    int n = 0;
    for (int y = sy / 2; y < h; y += sy) {
        const uint8_t* row = bgra + static_cast<size_t>(y) * w * 4;
        for (int x = sx / 2; x < w; x += sx) {
            const uint8_t* q = row + static_cast<size_t>(x) * 4;
            sum += (q[2] * 77 + q[1] * 150 + q[0] * 29) >> 8;
            ++n;
        }
    }
    return n ? sum / n : 0;
}

// 0.18: raw NV12 / YUY2 frames for the GPU path
std::atomic<bool> g_gpuRawFrames{false};

const uint8_t* VFrame::Bgra() {
    std::lock_guard<std::mutex> lk(cvt);
    if (!bgraOk && raw && w > 0 && h > 0) {
        px.resize(static_cast<size_t>(w) * h * 4);
        if (raw == 1)
            Nv12ToBgraFast(yuv.data(), w, yuv.data() + static_cast<size_t>(w) * h, w, w, h, px.data(), w * 4, bt709, full);
        else
            Yuy2ToBgra(yuv.data(), w * 2, w, h, px.data(), w * 4, bt709, full);
        bgraOk = true;
    }
    return px.data();
}

static double MeanLumaY(const uint8_t* y, int pitch, int w, int h) {
    const int sx = (std::max)(1, w / 64), sy = (std::max)(1, h / 36);
    double sum = 0;
    int n = 0;
    for (int r = sy / 2; r < h; r += sy)
        for (int x = sx / 2; x < w; x += sx) {
            sum += y[static_cast<size_t>(r) * pitch + static_cast<size_t>(x) * (pitch > w ? 2 : 1)];
            ++n;
        }
    return n ? sum / n : 0;
}

Input::Input() { newFrameEv = CreateEventW(nullptr, FALSE, FALSE, nullptr); }
Input::~Input() {
    if (newFrameEv) CloseHandle(newFrameEv);
}

std::shared_ptr<VFrame> Input::NewFrame(int fw, int fh) {
    const size_t n = static_cast<size_t>(fw) * fh * 4;
    std::lock_guard<std::mutex> lk(mx);
    for (auto& f : pool)
        if (f.use_count() == 1 && f != frame) {  // only the pool holds it: nobody is reading
            f->px.resize(n);
            f->w = fw;
            f->h = fh;
            f->raw = 0;
            f->bgraOk = true;
            return f;
        }
    auto f = std::make_shared<VFrame>();
    f->px.resize(n);
    f->w = fw;
    f->h = fh;
    if (pool.size() < 4) pool.push_back(f);
    return f;
}

void Input::PublishFrame(const std::shared_ptr<VFrame>& f) {
    if (!f || f->w <= 0 || f->h <= 0) return;
    if (gateArm.exchange(false)) {
        gating = true;
        gateStable = 0;
        gateLuma = -1;
        gateStart = GetTickCount64();
    }
    if (gating) {
        const double l = f->raw == 1   ? MeanLumaY(f->yuv.data(), f->w, f->w, f->h)
                         : f->raw == 2 ? MeanLumaY(f->yuv.data(), f->w * 2, f->w, f->h)
                                       : MeanLuma(f->px.data(), f->w, f->h);
        const bool steady = gateLuma >= 0 && std::fabs(l - gateLuma) < 255 * 0.02;
        gateStable = steady ? gateStable + 1 : 0;
        gateLuma = l;
        if (gateStable >= 3 || GetTickCount64() - gateStart > 2000) {
            gating = false;
            LogMsg(L"Источник «" + key.substr(0, 60) + L"»: экспозиция установилась за " +
                   std::to_wstring(GetTickCount64() - gateStart) + L" мс");
        } else {
            return;  // still adjusting: keep showing the previous picture
        }
    }
    {
        std::lock_guard<std::mutex> lk(mx);
        frame = f;
    }
    ++seq;
    status = 2;
    const ULONGLONG now = GetTickCount64();
    lastFrameAt = now;
    if (fpsT0 == 0) fpsT0 = now;
    ++fpsCount;
    if (now - fpsT0 >= 1000) {
        fpsX10 = static_cast<int>(fpsCount * 10000 / (now - fpsT0));
        fpsCount = 0;
        fpsT0 = now;
    }
    if (newFrameEv) SetEvent(newFrameEv);
}

void Input::Publish(const uint8_t* bgra, int fw, int fh) {
    auto f = NewFrame(fw, fh);
    std::memcpy(f->px.data(), bgra, static_cast<size_t>(fw) * fh * 4);
    PublishFrame(f);
}

std::shared_ptr<VFrame> Input::Latest() {
    std::lock_guard<std::mutex> lk(mx);
    return frame;
}

int Input::FpsX10() const {
    const ULONGLONG last = lastFrameAt;
    if (!last || GetTickCount64() - last > 2000) return 0;
    return fpsX10;
}

bool Input::FpsMeasuring() const {
    if (FpsX10() > 0 || status == 3) return false;
    const ULONGLONG from = fpsFrom;
    return from && GetTickCount64() - from < 2500;  // the rate is counted over 1 s once frames come
}

void Input::Clear() {
    {
        std::lock_guard<std::mutex> lk(mx);
        frame.reset();
    }
    ++seq;
}

void Input::Halt() {
    stop = true;
    if (th.joinable()) th.join();
    status = 0;
}

// ---------------------------------------------------------------------------
// Webcam picture controls: exposure, brightness, white balance (remembered per device in [CamCtl <hash>])
// ---------------------------------------------------------------------------
namespace {
std::mutex g_ccMx;
struct CamCtlRt {
    int ver = 0, applied = -1;
    bool loaded = false;  // cfg read from settings.ini (on the UI thread only)
    CamCtlCfg cfg;
    CamCtlInfo info;
};
std::map<std::wstring, CamCtlRt> g_cc;  // by device link

std::wstring CamCtlSec(const std::wstring& link) {
    unsigned long long h = 1469598103934665603ull;
    for (wchar_t c : link) h = (h ^ static_cast<unsigned long long>(std::towlower(c))) * 1099511628211ull;
    wchar_t b[40];
    swprintf(b, 40, L"CamCtl %016llx", h);
    return b;
}

void ReadRange(IAMCameraControl* cc, IAMVideoProcAmp* va, bool camCtl, long prop, CamCtlRange* r) {
    long lo = 0, hi = 0, step = 0, def = 0, flags = 0, cur = 0;
    HRESULT hr = camCtl ? (cc ? cc->GetRange(prop, &lo, &hi, &step, &def, &flags) : E_FAIL)
                        : (va ? va->GetRange(prop, &lo, &hi, &step, &def, &flags) : E_FAIL);
    if (FAILED(hr) || hi <= lo) {
        r->has = false;
        return;
    }
    r->has = true;
    r->lo = lo;
    r->hi = hi;
    r->step = step > 0 ? step : 1;
    r->def = def;
    if (SUCCEEDED(camCtl ? cc->Get(prop, &cur, &flags) : va->Get(prop, &cur, &flags))) r->cur = cur;
    else r->cur = def;
}

void ApplyCtl(const std::wstring& link, IMFMediaSource* src) {
    CamCtlCfg c;
    {
        std::lock_guard<std::mutex> lk(g_ccMx);
        c = g_cc[link].cfg;  // the webcam thread never touches settings.ini itself
    }
    IAMCameraControl* cc = nullptr;
    IAMVideoProcAmp* va = nullptr;
    src->QueryInterface(IID_PPV_ARGS(&cc));
    src->QueryInterface(IID_PPV_ARGS(&va));
    CamCtlInfo info;
    info.open = true;
    ReadRange(cc, va, true, CameraControl_Exposure, &info.exp);
    ReadRange(cc, va, false, VideoProcAmp_Brightness, &info.br);
    ReadRange(cc, va, false, VideoProcAmp_WhiteBalance, &info.wb);
    auto clampTo = [](const CamCtlRange& r, int v) { return static_cast<long>(std::clamp<long>(v, r.lo, r.hi)); };
    if (cc && info.exp.has) {
        if (c.expMode == 1) cc->Set(CameraControl_Exposure, clampTo(info.exp, c.expVal), CameraControl_Flags_Manual);
        else cc->Set(CameraControl_Exposure, info.exp.cur, CameraControl_Flags_Auto);
    }
    if (va && info.br.has) {
        if (c.brMode == 1) va->Set(VideoProcAmp_Brightness, clampTo(info.br, c.brVal), VideoProcAmp_Flags_Manual);
        else va->Set(VideoProcAmp_Brightness, info.br.def, VideoProcAmp_Flags_Manual);
    }
    if (va && info.wb.has) {
        if (c.wbMode == 1) va->Set(VideoProcAmp_WhiteBalance, clampTo(info.wb, c.wbVal), VideoProcAmp_Flags_Manual);
        else va->Set(VideoProcAmp_WhiteBalance, info.wb.cur, VideoProcAmp_Flags_Auto);
    }
    // the values now (auto settings report what the camera chose)
    ReadRange(cc, va, true, CameraControl_Exposure, &info.exp);
    ReadRange(cc, va, false, VideoProcAmp_Brightness, &info.br);
    ReadRange(cc, va, false, VideoProcAmp_WhiteBalance, &info.wb);
    SafeRelease(cc);
    SafeRelease(va);
    std::lock_guard<std::mutex> lk(g_ccMx);
    g_cc[link].info = info;
}
}  // namespace

CamCtlCfg CamCtlGet(const std::wstring& link) {  // UI thread
    std::lock_guard<std::mutex> lk(g_ccMx);
    CamCtlRt& rt = g_cc[link];
    if (!rt.loaded) {
        const std::wstring sec = CamCtlSec(link);
        CamCtlCfg& c = rt.cfg;
        c.expMode = g_ini.Int(sec, L"ExpMode", 0);
        c.expVal = g_ini.Int(sec, L"ExpVal", 0);
        c.brMode = g_ini.Int(sec, L"BrMode", 0);
        c.brVal = g_ini.Int(sec, L"BrVal", 0);
        c.wbMode = g_ini.Int(sec, L"WbMode", 0);
        c.wbVal = g_ini.Int(sec, L"WbVal", 0);
        c.mode = g_ini.Str(sec, L"Mode");
        c.rgb32 = g_ini.Int(sec, L"Rgb32", 0) != 0;
        rt.loaded = true;
    }
    return rt.cfg;
}

void CamCtlSet(const std::wstring& link, const CamCtlCfg& c) {  // UI thread
    std::lock_guard<std::mutex> lk(g_ccMx);
    g_cc[link].cfg = c;
    g_cc[link].loaded = true;
    const std::wstring sec = CamCtlSec(link);
    g_ini.SetInt(sec, L"ExpMode", c.expMode);
    g_ini.SetInt(sec, L"ExpVal", c.expVal);
    g_ini.SetInt(sec, L"BrMode", c.brMode);
    g_ini.SetInt(sec, L"BrVal", c.brVal);
    g_ini.SetInt(sec, L"WbMode", c.wbMode);
    g_ini.SetInt(sec, L"WbVal", c.wbVal);
    g_ini.Set(sec, L"Mode", c.mode);
    g_ini.SetInt(sec, L"Rgb32", c.rgb32);
    ++g_cc[link].ver;
    g_projDirty = true;
}

CamCtlInfo CamCtlInfoFor(const std::wstring& link) {
    std::lock_guard<std::mutex> lk(g_ccMx);
    auto it = g_cc.find(link);
    return it == g_cc.end() ? CamCtlInfo() : it->second.info;
}

// webcam thread
static void CamCtlOpened(const std::wstring& link, IMFMediaSource* src) {
    int v;
    {
        std::lock_guard<std::mutex> lk(g_ccMx);
        v = g_cc[link].ver;
    }
    ApplyCtl(link, src);
    std::lock_guard<std::mutex> lk(g_ccMx);
    g_cc[link].applied = v;
}

static void CamCtlPoll(const std::wstring& link, IMFMediaSource* src) {
    int v, a;
    {
        std::lock_guard<std::mutex> lk(g_ccMx);
        v = g_cc[link].ver;
        a = g_cc[link].applied;
    }
    if (v == a) return;
    ApplyCtl(link, src);
    std::lock_guard<std::mutex> lk(g_ccMx);
    g_cc[link].applied = v;
}

static void CamCtlClosed(const std::wstring& link) {
    std::lock_guard<std::mutex> lk(g_ccMx);
    g_cc[link].info.open = false;
    g_cc[link].applied = -1;
}

// ---------------------------------------------------------------------------
// Webcam modes (native formats), cached per device when it is opened
// ---------------------------------------------------------------------------
static std::mutex g_modesMx;
static std::map<std::wstring, std::vector<CamMode>> g_modes;

static std::wstring FourccOf(const GUID& g) {
    if (g == MFVideoFormat_RGB32) return L"RGB32";
    if (g == MFVideoFormat_RGB24) return L"RGB24";
    // FOURCC subtypes: Data1 holds the four characters
    std::wstring t;
    for (int i = 0; i < 4; ++i) {
        const wchar_t c = static_cast<wchar_t>((g.Data1 >> (8 * i)) & 0xFF);
        if (c >= 32 && c < 127) t += c;
    }
    if (t == L"YUY2" || t == L"MJPG" || t == L"NV12" || t == L"H264" || t == L"I420" || t == L"YV12" || t == L"UYVY" ||
        t == L"HEVC" || t == L"Y800" || t == L"L8")
        return t;
    return t.empty() ? L"?" : t;
}

std::wstring CamMode::Key() const {
    wchar_t b[80];
    swprintf(b, 80, L"%ux%u@%.2f/%ls", w, h, Fps(), fourcc.c_str());
    return b;
}

// 0.18.2: the «Формат камеры» list says what the format means
std::wstring CamMode::UiLabel() const {
    wchar_t b[100];
    const double f = Fps();
    if (std::fabs(f - std::round(f)) < 0.05)
        swprintf(b, 100, L"%u×%u, %d к/с", w, h, static_cast<int>(std::lround(f)));
    else
        swprintf(b, 100, L"%u×%u, %.2f к/с", w, h, f);
    std::wstring t = b;
    if (fourcc == L"MJPG") t += L" — MJPG (сжатие, рекомендуется)";
    else if (fourcc == L"H264" || fourcc == L"HEVC") t += L" — " + fourcc + L" (видеосжатие)";
    else if (fourcc == L"NV12" || fourcc == L"YUY2" || fourcc == L"I420" || fourcc == L"YV12" || fourcc == L"UYVY")
        t += L" — " + fourcc + L" (без сжатия)";
    else t += L" — " + fourcc;
    if (viaDs) t += L" (DirectShow)";
    if (bad) t += L" — не работал на этой камере";
    return t;
}

std::wstring CamMode::Label() const {
    wchar_t b[100];
    const double f = Fps();
    if (std::fabs(f - std::round(f)) < 0.05)
        swprintf(b, 100, L"%u×%u, %d к/с, %ls", w, h, static_cast<int>(std::lround(f)), fourcc.c_str());
    else
        swprintf(b, 100, L"%u×%u, %.2f к/с, %ls", w, h, f, fourcc.c_str());
    return viaDs ? std::wstring(b) + L" (DirectShow)" : std::wstring(b);
}

std::vector<CamMode> CamModesFor(const std::wstring& link) {
    std::lock_guard<std::mutex> lk(g_modesMx);
    auto it = g_modes.find(link);
    return it == g_modes.end() ? std::vector<CamMode>() : it->second;
}

static std::map<std::wstring, CamFpsInfo> g_fpsInfo;   // under g_modesMx
static std::map<std::wstring, std::vector<CamMode>> g_dsModes;  // asked once per device and run
static std::map<std::wstring, int> g_dsRaw;                     // 0.18.2: entries in the driver's list (before dedup)
static std::map<std::wstring, std::wstring> g_modesSig;         // 0.18.2: the last list logged, per device
static std::map<std::wstring, bool> g_fpsOk;                    // 0.18.2: a mode reached ≥ 95 % of its rate this run

// ---------------------------------------------------------------------------
// 0.18.2: modes that failed on a camera (0xC00D3704 «MFT оборудования не удалось начать передачу», or far fewer
// frames than declared): remembered per camera model (vid/pid) in settings.ini [CamBad vid_xxxx&pid_xxxx] Modes=…;
// «Авто» takes the next one. The ini is touched on the UI thread only (CamBadLoad / CamBadSave).
// ---------------------------------------------------------------------------
static std::wstring LinkIdPart(const std::wstring& link, const wchar_t* tag);
static std::map<std::wstring, std::set<std::wstring>> g_bad;  // device id -> mode keys (under g_modesMx)
static std::set<std::wstring> g_badLoaded;

static std::wstring CamDevId(const std::wstring& link) {
    const std::wstring v = LinkIdPart(link, L"vid_"), p = LinkIdPart(link, L"pid_");
    if (!v.empty() && !p.empty()) return v + L"&" + p;
    return CamCtlSec(link).substr(7);  // not USB: the hash of the link
}

void CamBadLoad(const std::wstring& link) {  // UI thread
    const std::wstring id = CamDevId(link);
    {
        std::lock_guard<std::mutex> lk(g_modesMx);
        if (g_badLoaded.count(id)) return;
    }
    const std::wstring v = g_ini.Str(L"CamBad " + id, L"Modes");
    std::set<std::wstring> keys;
    size_t a = 0;
    while (a < v.size()) {
        size_t e = v.find(L';', a);
        if (e == std::wstring::npos) e = v.size();
        if (e > a) keys.insert(v.substr(a, e - a));
        a = e + 1;
    }
    std::lock_guard<std::mutex> lk(g_modesMx);
    g_badLoaded.insert(id);
    g_bad[id].insert(keys.begin(), keys.end());
}

void CamBadSave() {  // UI thread (WM_WVC_CAMBAD)
    std::map<std::wstring, std::set<std::wstring>> all;
    {
        std::lock_guard<std::mutex> lk(g_modesMx);
        all = g_bad;
    }
    for (const auto& kv : all) {
        std::wstring v;
        for (const auto& k : kv.second) v += (v.empty() ? L"" : L";") + k;
        if (!v.empty()) g_ini.Set(L"CamBad " + kv.first, L"Modes", v);
    }
    g_projDirty = true;
}

static bool CamBadHas(const std::wstring& link, const std::wstring& key) {
    std::lock_guard<std::mutex> lk(g_modesMx);
    auto it = g_bad.find(CamDevId(link));
    return it != g_bad.end() && it->second.count(key) != 0;
}

// webcam thread: remember + tell the UI thread to save
// returns false when it was already known (then «Авто» has nothing new to try: no instant reopen loop)
static bool CamBadMark(const std::wstring& link, const std::wstring& who, const CamMode& m, const std::wstring& why, bool autoMode) {
    {
        std::lock_guard<std::mutex> lk(g_modesMx);
        if (!g_bad[CamDevId(link)].insert(m.Key()).second) return false;
        auto it = g_modes.find(link);
        if (it != g_modes.end())
            for (auto& x : it->second)
                if (x.Key() == m.Key()) x.bad = true;
    }
    LogI(L"Веб-камера", L"Камера " + who + L": режим " + m.Label() + L" запомнен как неподходящий для этой камеры (" + why +
                           L")" + (autoMode ? L" — «Авто» берёт следующий" : L" — в «Авто» он больше не выбирается"));
    if (g_notify) PostMessageW(g_notify, WM_WVC_CAMBAD, 0, 0);
    return true;
}

// 0.18.2 «Авто»: MJPG first (the camera compresses: USB has room, decoding is cheap) — the largest up to 1920×1080 with
// the highest rate the output can use; then H264; uncompressed NV12 / YUY2 only when it fits a USB 2.0 port (~24 MB/s:
// «2K HD Camera» lists NV12 1440×1080 30 к/с = 70 MB/s, which failed with 0xC00D3704 and then gave ~25 к/с)
static double UsbMBps(const CamMode& m) {
    double bpp = 2;
    if (m.fourcc == L"NV12" || m.fourcc == L"I420" || m.fourcc == L"YV12") bpp = 1.5;
    else if (m.fourcc == L"RGB24") bpp = 3;
    else if (m.fourcc == L"RGB32") bpp = 4;
    return static_cast<double>(m.w) * m.h * bpp * m.Fps() / 1e6;
}
static bool CompressedFcc(const std::wstring& f) { return f == L"MJPG" || f == L"H264" || f == L"HEVC"; }

// a better than b for an output of wantFps
static bool AutoBetter(const CamMode& a, const CamMode& b, int wantFps) {
    const double cap = wantFps + 0.5;
    const double ea = (std::min)(a.Fps(), cap), eb = (std::min)(b.Fps(), cap);
    if (std::fabs(ea - eb) > 0.5) return ea > eb;
    const UINT64 aa = static_cast<UINT64>(a.w) * a.h, ab = static_cast<UINT64>(b.w) * b.h;
    if (aa != ab) return aa > ab;
    if (a.viaDs != b.viaDs) return !a.viaDs;  // Media Foundation's own modes before DirectShow rates
    return a.Fps() < b.Fps();                 // no faster than needed
}

static int AutoPick(const std::vector<CamMode>& modes, int wantFps, const std::function<bool(const CamMode&)>& skip,
                    std::wstring* why) {
    auto bestOf = [&](const std::function<bool(const CamMode&)>& ok) {
        int best = -1;
        for (size_t i = 0; i < modes.size(); ++i) {
            const CamMode& m = modes[i];
            if (skip(m) || !ok(m)) continue;
            if (best < 0 || AutoBetter(m, modes[static_cast<size_t>(best)], wantFps)) best = static_cast<int>(i);
        }
        return best;
    };
    int b = bestOf([](const CamMode& m) { return m.fourcc == L"MJPG" && m.w <= 1920 && m.h <= 1080; });
    if (b >= 0) {
        *why = L"MJPG — сжатие на камере";
        return b;
    }
    b = bestOf([](const CamMode& m) { return (m.fourcc == L"H264" || m.fourcc == L"HEVC") && m.w <= 1920 && m.h <= 1080; });
    if (b >= 0) {
        *why = L"MJPG нет — видеосжатие " + modes[static_cast<size_t>(b)].fourcc;
        return b;
    }
    b = bestOf([](const CamMode& m) { return !CompressedFcc(m.fourcc) && m.w <= 1920 && m.h <= 1080 && UsbMBps(m) <= 24.5; });
    if (b >= 0) {
        *why = L"без сжатия, влезает в USB 2.0";
        return b;
    }
    b = bestOf([](const CamMode& m) { return m.w <= 1920 && m.h <= 1080; });
    if (b >= 0) {
        *why = L"другого нет";
        return b;
    }
    b = bestOf([](const CamMode&) { return true; });
    *why = L"другого нет";
    return b;
}

CamFpsInfo CamFpsFor(const std::wstring& link) {
    std::lock_guard<std::mutex> lk(g_modesMx);
    auto it = g_fpsInfo.find(link);
    return it == g_fpsInfo.end() ? CamFpsInfo() : it->second;
}

static std::wstring FpsText(double f) {
    wchar_t b[32];
    if (std::fabs(f - std::round(f)) < 0.05) swprintf(b, 32, L"%d", static_cast<int>(std::lround(f)));
    else swprintf(b, 32, L"%.2f", f);
    return b;
}

// one line of the raw list: "MJPG 1920×1080 60 к/с (диапазон 5–60)"
static std::wstring RawModeText(const CamMode& m) {
    std::wstring t = m.fourcc + L" " + std::to_wstring(m.w) + L"×" + std::to_wstring(m.h) + L" " + FpsText(m.Fps()) + L" к/с";
    if (m.fpsMin > 0 && std::fabs(m.fpsMin - m.Fps()) > 0.05) t += L" (диапазон " + FpsText(m.fpsMin) + L"–" + FpsText(m.Fps()) + L")";
    return t;
}

static void FreeAmType(AM_MEDIA_TYPE* mt) {
    if (!mt) return;
    if (mt->cbFormat && mt->pbFormat) CoTaskMemFree(mt->pbFormat);
    if (mt->pUnk) mt->pUnk->Release();
    CoTaskMemFree(mt);
}

static std::wstring DsFourcc(const GUID& g) {
    if (g == MEDIASUBTYPE_RGB24) return L"RGB24";
    if (g == MEDIASUBTYPE_RGB32) return L"RGB32";
    return FourccOf(g);  // FOURCC subtypes have the same GUID layout in DirectShow and Media Foundation
}

// DirectShow's view of the same device (matched by its DevicePath = the Media Foundation symbolic link):
// IAMStreamConfig::GetStreamCaps, VIDEO_STREAM_CONFIG_CAPS.MinFrameInterval = the fastest rate of a format
// 0.18.1: Media Foundation links name the camera interface ({e5323777-…} KSCATEGORY_VIDEO_CAMERA), DirectShow's
// DevicePath the capture interface ({65e8773d-…}): the same device, other class GUID — compare the device part only
static std::wstring DevInstancePart(const std::wstring& path) {
    std::wstring l = path;
    for (auto& ch : l) ch = static_cast<wchar_t>(towlower(ch));
    const size_t g = l.find(L"#{");
    if (g != std::wstring::npos) l = l.substr(0, g);
    if (l.rfind(L"\\\\?\\", 0) == 0) l = l.substr(4);
    return l;
}

static std::vector<CamMode> DsProbe(const std::wstring& link, const std::wstring& camName, int* rawCount) {
    std::vector<CamMode> out;
    *rawCount = 0;
    const std::wstring want = DevInstancePart(link);
    ICreateDevEnum* de = nullptr;
    IEnumMoniker* em = nullptr;
    if (FAILED(CoCreateInstance(CLSID_SystemDeviceEnum, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&de)))) return out;
    if (de->CreateClassEnumerator(CLSID_VideoInputDeviceCategory, &em, 0) != S_OK || !em) {
        de->Release();
        return out;
    }
    // pass 0: by the device path (exact, then the device part); pass 1: by the name when exactly one camera has it
    IMoniker* pick = nullptr;
    {
        std::vector<IMoniker*> all;
        std::vector<std::wstring> paths, names;
        IMoniker* m0 = nullptr;
        while (em->Next(1, &m0, nullptr) == S_OK) {
            std::wstring dp, fn;
            IPropertyBag* bag = nullptr;
            if (SUCCEEDED(m0->BindToStorage(nullptr, nullptr, IID_PPV_ARGS(&bag)))) {
                VARIANT v;
                VariantInit(&v);
                if (SUCCEEDED(bag->Read(L"DevicePath", &v, nullptr)) && v.vt == VT_BSTR && v.bstrVal) dp = v.bstrVal;
                VariantClear(&v);
                VariantInit(&v);
                if (SUCCEEDED(bag->Read(L"FriendlyName", &v, nullptr)) && v.vt == VT_BSTR && v.bstrVal) fn = v.bstrVal;
                VariantClear(&v);
                bag->Release();
            }
            all.push_back(m0);
            paths.push_back(dp);
            names.push_back(fn);
        }
        int at = -1;
        for (size_t i = 0; i < all.size() && at < 0; ++i)
            if (_wcsicmp(paths[i].c_str(), link.c_str()) == 0) at = static_cast<int>(i);
        for (size_t i = 0; i < all.size() && at < 0; ++i)
            if (!want.empty() && !paths[i].empty() && DevInstancePart(paths[i]) == want) at = static_cast<int>(i);
        if (at < 0 && !camName.empty()) {
            int same = 0;
            for (size_t i = 0; i < all.size(); ++i)
                if (_wcsicmp(names[i].c_str(), camName.c_str()) == 0) {
                    ++same;
                    at = static_cast<int>(i);
                }
            if (same != 1) at = -1;
        }
        for (size_t i = 0; i < all.size(); ++i) {
            if (static_cast<int>(i) == at) pick = all[i];
            else all[i]->Release();
        }
    }
    static const GUID kPropSetPin = {0x9b00f101, 0x1567, 0x11d1, {0xb3, 0xf1, 0x00, 0xaa, 0x00, 0x37, 0x61, 0xc5}};
    static const GUID kPinCatStill = {0xfb6c428a, 0x0353, 0x11d1, {0x90, 0x5f, 0x00, 0x00, 0xc0, 0xcc, 0x16, 0xba}};
    IMoniker* mk = pick;
    if (mk) {
        {
            {
                IBaseFilter* flt = nullptr;
                if (SUCCEEDED(mk->BindToObject(nullptr, nullptr, IID_PPV_ARGS(&flt))) && flt) {
                    IEnumPins* ep = nullptr;
                    if (SUCCEEDED(flt->EnumPins(&ep)) && ep) {
                        IPin* pin = nullptr;
                        bool done = false;
                        while (!done && ep->Next(1, &pin, nullptr) == S_OK) {
                            PIN_DIRECTION dir = PINDIR_INPUT;
                            pin->QueryDirection(&dir);
                            bool still = false;  // 0.18.1: the photo pin is not the capture pin
                            if (dir == PINDIR_OUTPUT) {
                                IKsPropertySet* ks = nullptr;
                                if (SUCCEEDED(pin->QueryInterface(IID_PPV_ARGS(&ks))) && ks) {
                                    GUID cat{};
                                    DWORD got = 0;
                                    if (SUCCEEDED(ks->Get(kPropSetPin, 0 /* AMPROPERTY_PIN_CATEGORY */, nullptr, 0, &cat,
                                                          sizeof(cat), &got)) &&
                                        got == sizeof(cat) && cat == kPinCatStill)
                                        still = true;
                                    ks->Release();
                                }
                            }
                            IAMStreamConfig* sc = nullptr;
                            if (dir == PINDIR_OUTPUT && !still && SUCCEEDED(pin->QueryInterface(IID_PPV_ARGS(&sc))) && sc) {
                                int n = 0, sz = 0;
                                if (SUCCEEDED(sc->GetNumberOfCapabilities(&n, &sz)) && sz == sizeof(VIDEO_STREAM_CONFIG_CAPS)) {
                                    done = true;  // the first output pin with formats = the capture pin
                                    for (int i = 0; i < n && i < 512; ++i) {
                                        AM_MEDIA_TYPE* mt = nullptr;
                                        VIDEO_STREAM_CONFIG_CAPS caps{};
                                        if (FAILED(sc->GetStreamCaps(i, &mt, reinterpret_cast<BYTE*>(&caps))) || !mt) continue;
                                        CamMode m;
                                        m.viaDs = true;
                                        m.fourcc = DsFourcc(mt->subtype);
                                        if (mt->formattype == FORMAT_VideoInfo && mt->pbFormat && mt->cbFormat >= sizeof(VIDEOINFOHEADER)) {
                                            const auto* vi = reinterpret_cast<const VIDEOINFOHEADER*>(mt->pbFormat);
                                            m.w = static_cast<UINT32>(vi->bmiHeader.biWidth);
                                            m.h = static_cast<UINT32>(std::labs(vi->bmiHeader.biHeight));
                                        } else if (mt->formattype == FORMAT_VideoInfo2 && mt->pbFormat &&
                                                   mt->cbFormat >= sizeof(VIDEOINFOHEADER2)) {
                                            const auto* vi = reinterpret_cast<const VIDEOINFOHEADER2*>(mt->pbFormat);
                                            m.w = static_cast<UINT32>(vi->bmiHeader.biWidth);
                                            m.h = static_cast<UINT32>(std::labs(vi->bmiHeader.biHeight));
                                        }
                                        if (!m.w || !m.h) {
                                            m.w = static_cast<UINT32>((std::max)(0L, caps.MaxOutputSize.cx));
                                            m.h = static_cast<UINT32>((std::max)(0L, caps.MaxOutputSize.cy));
                                        }
                                        // 100-ns units: MinFrameInterval = the highest rate
                                        if (caps.MinFrameInterval > 0) {
                                            const double f = 1e7 / static_cast<double>(caps.MinFrameInterval);
                                            m.num = static_cast<UINT32>(std::lround(f * 1000));
                                            m.den = 1000;
                                        }
                                        if (caps.MaxFrameInterval > 0) m.fpsMin = 1e7 / static_cast<double>(caps.MaxFrameInterval);
                                        FreeAmType(mt);
                                        if (m.w && m.h && m.num) out.push_back(m);
                                    }
                                }
                                sc->Release();
                            }
                            pin->Release();
                        }
                        ep->Release();
                    }
                    flt->Release();
                }
            }
        }
        mk->Release();
    }
    em->Release();
    de->Release();
    // 0.18.2: drivers list every mode twice (VIDEOINFOHEADER and VIDEOINFOHEADER2): «DirectShow даёт 50 режимов» was
    // 25 modes, and the log folded the second copy of each into «… повторилось 1 раз: DS: …» — one entry per mode
    *rawCount = static_cast<int>(out.size());
    std::vector<CamMode> uniq;
    for (const auto& m : out) {
        bool dup = false;
        for (const auto& u : uniq) dup = dup || u.Key() == m.Key();
        if (!dup) uniq.push_back(m);
    }
    return uniq;
}

static void CamWanted(const std::wstring& link, std::wstring* mode, bool* rgb) {
    std::lock_guard<std::mutex> lk(g_ccMx);
    const CamCtlRt& rt = g_cc[link];
    *mode = rt.cfg.mode;
    *rgb = rt.cfg.rgb32;
}

// ---------------------------------------------------------------------------
// Webcam: native format with the needed frame rate, YUV converted by WVC (parallel) straight into a shared frame
// ---------------------------------------------------------------------------
static std::wstring HrText(HRESULT hr) {
    wchar_t b[16];
    swprintf(b, 16, L"0x%08X", static_cast<unsigned>(hr));
    return b;
}
// a camera held by Zoom / Teams / another app: the text shown in «Сейчас:» while WVC keeps retrying
static std::wstring BusyText(HRESULT hr) {
    const unsigned u = static_cast<unsigned>(hr);
    const bool busy = u == 0xC00DABE0u /*MF_E_VIDEO_RECORDING_DEVICE_INVALIDATED*/ ||
                      u == 0xC00DABE1u /*MF_E_VIDEO_RECORDING_DEVICE_PREEMPTED*/ || u == 0x80070020u /*sharing violation*/ ||
                      u == 0x800700AAu /*busy*/;
    return busy ? L"Камера занята другой программой (Zoom?). В Zoom выберите «WVC Camera» — WVC подхватит камеру сама."
                : L"Камера не отвечает (" + HrText(hr) + L"). Повтор каждые 3 с или «Перезапустить камеру».";
}

namespace {
const GUID kLowLatencyAttr = {0x9c27891a, 0xed7a, 0x40e1, {0x88, 0xe8, 0xb2, 0x27, 0x27, 0xa0, 0x24, 0xee}};

struct WebcamInput : Input {
    std::wstring link;
    std::wstring camName;        // 0.17: for the log («Веб-камера «HD Pro Webcam C920»: …»)
    bool convWarned = false;     // a frame format Convert cannot handle: said once per session
    int opens = 0;
    bool absent = false;         // 0.18.1: the link is not among the cameras Windows lists now
    mutable std::mutex nameMx;   // 0.18.2: Who() is also read by the UI thread (stuck-step messages)
    std::wstring Who() const {
        std::lock_guard<std::mutex> lk(nameMx);
        return L"«" + (camName.empty() ? link.substr(0, 60) : camName) + L"»";
    }
    // the open device: another thread may shut it down so a ReadSample stuck on a busy camera returns at once
    std::mutex smx;
    IMFMediaSource* live = nullptr;
    std::atomic<bool> restartNow{false};       // «Перезапустить камеру»: reopen at once, not after 3 s
    std::atomic<ULONGLONG> sessionAt{0};       // when the current session opened the device (0 = none)
    // 0.18.2: what the thread is doing now (a Media Foundation / driver call that may hang) and since when —
    // InputsSync (UI) watches it without waiting: 8 s → the device is shut down, 20 s → the thread is left behind
    std::atomic<const wchar_t*> step{nullptr};
    std::atomic<ULONGLONG> stepAt{0};
    std::atomic<bool> stepKicked{false};
    std::atomic<bool> abandoned{false};
    void Step(const wchar_t* s) {
        stepAt = GetTickCount64();
        stepKicked = false;
        step = s;
    }
    // 0.18.2: IMFMediaSource::Shutdown on a worker thread — on a wedged camera it can wait as long as the stuck
    // ReadSample / SetCurrentMediaType; the caller (the UI thread) never waits for it, and smx is held only to AddRef
    void Kick(bool reopen) {
        if (reopen) restartNow = true;
        IMFMediaSource* s = nullptr;
        {
            std::lock_guard<std::mutex> lk(smx);
            s = live;
            if (s) s->AddRef();
        }
        if (!s) return;
        std::thread([s] {
            const HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            s->Shutdown();
            s->Release();
            if (SUCCEEDED(hr)) CoUninitialize();
        }).detach();
    }
    void Halt() override {  // 0.18.2: called on a reaper thread (ReapAsync) or for a thread that has already ended
        stop = true;
        Kick(false);
        if (th.joinable()) th.join();
        status = 0;
    }
    void Start() override {
        stop = false;
        restartNow = false;
        status = 1;
        if (g_hideGlare) gateArm = true;
        running = true;
        fpsFrom = GetTickCount64();
        th = std::thread([this] {
            Run();
            Step(nullptr);
            running = false;
        });
    }
    void Run() {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        Step(L"список камер (MFEnumDeviceSources)");
        {
            std::wstring nm;
            for (const auto& c : EnumWebcams())
                if (_wcsicmp(c.link.c_str(), link.c_str()) == 0) nm = c.name;
            std::lock_guard<std::mutex> lk(nameMx);
            if (!nm.empty()) camName = nm;
            absent = nm.empty();
        }
        const int lv = opens++ == 0 ? LV_INFO : LV_DEBUG;  // retries every 3 s: only in «Подробно»
        if (absent)
            LogAt(lv == LV_INFO ? LV_WARN : LV_DEBUG, L"Веб-камера",
                  L"Камера " + Who() + L" не подключена (её нет среди камер Windows, и такой же камеры на другом "
                  L"USB-порту не нашлось) — подключите её; WVC будет пробовать каждые 3 с");
        LogAt(lv, L"Веб-камера", L"Открываю камеру " + Who());
        for (int round = 0; !stop; ++round) {
            const int r = Session(round);  // 0 stopped / failed, 2 = open again with another format
            if (r != 2) break;
        }
        if (!stop) {
            failedAt = GetTickCount64();
            status = 3;
        } else {
            LogI(L"Веб-камера", L"Камера " + Who() + L" закрыта");
        }
        CoUninitialize();
    }

    int Session(int round) {
        IMFAttributes* a = nullptr;
        IMFMediaSource* src = nullptr;
        IMFAttributes* ra = nullptr;
        IMFSourceReader* rd = nullptr;
        IMFMediaType* outType = nullptr;
        IMFMediaType* cur = nullptr;
        DWORD stream = static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM);
        bool ok = false;
        UINT32 fw = 0, fh = 0;
        LONG defStride = 0;
        GUID outSub = GUID_NULL;
        bool bt709 = false, full = false;
        std::wstring wantMode, openedMode;
        bool wantRgb = false;
        CamWanted(link, &wantMode, &wantRgb);
        CamMode chosen;
        UINT32 chosenRate[2] = {0, 1};  // MF_MT_FRAME_RATE the camera accepted
        int result = 0;
        const int autoFps = g_outFps > 0 ? g_outFps : 30;
        HRESULT hrStep = S_OK;
        const wchar_t* failStep = nullptr;  // 0.17: which step failed (for the log)
        convWarned = false;
        std::wstring autoWhy;
        do {
            Step(L"MFCreateDeviceSource (открытие камеры)");
            failStep = L"MFCreateAttributes";
            if (FAILED(hrStep = MFCreateAttributes(&a, 2))) break;
            a->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE, MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);
            a->SetString(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK, link.c_str());
            const HRESULT hrOpen = MFCreateDeviceSource(a, &src);
            if (FAILED(hrOpen)) {
                failStep = nullptr;  // logged here
                // 0.18.1: a camera that is not in the system was already reported once (ПРЕДУПР «не подключена»);
                // repeated failures of the same camera go to «Подробно» (the log keeps a 5-min summary of repeats)
                if (round == 0)
                    LogHr(absent || opens > 1 ? LV_DEBUG : LV_ERR, L"Веб-камера", L"Камера " + Who() + L" не открылась", hrOpen,
                          static_cast<unsigned>(hrOpen) == 0x80070005u
                              ? L"Windows запрещает доступ: «Параметры → Конфиденциальность → Камера» — разрешите классическим приложениям"
                              : L"камеру держит другая программа или она отключена; WVC повторяет каждые 3 с");
                std::lock_guard<std::mutex> lk(mx);
                info = BusyText(hrOpen);
                break;
            }
            {
                std::lock_guard<std::mutex> lk(smx);
                live = src;
            }
            sessionAt = GetTickCount64();
            Step(L"настройки картинки (IAMCameraControl / IAMVideoProcAmp)");
            CamCtlOpened(link, src);
            failStep = L"MFCreateAttributes (reader)";
            if (FAILED(hrStep = MFCreateAttributes(&ra, 3))) break;
            ra->SetUINT32(MF_SOURCE_READER_ENABLE_ADVANCED_VIDEO_PROCESSING, TRUE);
            ra->SetUINT32(kLowLatencyAttr, TRUE);
            failStep = L"MFCreateSourceReaderFromMediaSource";
            Step(L"MFCreateSourceReaderFromMediaSource");
            if (FAILED(hrStep = MFCreateSourceReaderFromMediaSource(src, ra, &rd))) break;
            failStep = nullptr;
            Step(L"перечисление режимов (GetNativeMediaType)");
            // native formats: every type of every video stream (MJPG, NV12, YUY2, all sizes and rates). A type
            // with the same size but another rate is its own mode (the key holds the rate).
            std::vector<CamMode> modes;
            std::vector<DWORD> idx, sidx;
            // some cameras put their fast (60 к/с) formats on a second video stream: read them all
            // 0.18.1: the still-photo pin (PINNAME_VIDEO_STILL, «MF поток 1 … 1 к/с» on many UVC cameras) is not a
            // video mode: it fails with 0x80070057 as soon as it is read — never listed, never chosen by «Авто»
            std::vector<bool> stillStream(8, false);
            {
                static const GUID kStreamCategory = {0x2939e7b8, 0xa62e, 0x4579, {0xb6, 0x74, 0xd4, 0x07, 0x3d, 0xfa, 0xbb, 0xba}};
                static const GUID kPinStill = {0xfb6c428a, 0x0353, 0x11d1, {0x90, 0x5f, 0x00, 0x00, 0xc0, 0xcc, 0x16, 0xba}};
                IMFPresentationDescriptor* pd = nullptr;
                if (SUCCEEDED(src->CreatePresentationDescriptor(&pd)) && pd) {
                    DWORD ns = 0;
                    pd->GetStreamDescriptorCount(&ns);
                    for (DWORD k = 0; k < ns && k < 8; ++k) {
                        BOOL sel = FALSE;
                        IMFStreamDescriptor* sd = nullptr;
                        if (SUCCEEDED(pd->GetStreamDescriptorByIndex(k, &sel, &sd)) && sd) {
                            GUID cat{};
                            if (SUCCEEDED(sd->GetGUID(kStreamCategory, &cat)) && cat == kPinStill) stillStream[k] = true;
                            sd->Release();
                        }
                    }
                    pd->Release();
                }
            }
            int stillSkipped = 0;
            for (DWORD sn = 0; sn < 8; ++sn) {
                BOOL selDummy = FALSE;
                if (FAILED(rd->GetStreamSelection(sn, &selDummy))) break;
                // a stream after the first whose every type is ≤ 5 к/с = a photo pin even without the category
                bool slowOnly = sn > 0;
                for (DWORD i = 0; slowOnly; ++i) {
                    IMFMediaType* t = nullptr;
                    if (FAILED(rd->GetNativeMediaType(sn, i, &t))) break;
                    UINT32 nn = 0, dd = 1, mn = 0, md = 1;
                    MFGetAttributeRatio(t, MF_MT_FRAME_RATE, &nn, &dd);
                    MFGetAttributeRatio(t, MF_MT_FRAME_RATE_RANGE_MAX, &mn, &md);
                    const double f = (std::max)(dd ? static_cast<double>(nn) / dd : 0.0, md ? static_cast<double>(mn) / md : 0.0);
                    if (f > 5.5) slowOnly = false;
                    t->Release();
                }
                if (stillStream[sn] || slowOnly) {
                    for (DWORD i = 0;; ++i) {
                        IMFMediaType* t = nullptr;
                        if (FAILED(rd->GetNativeMediaType(sn, i, &t))) break;
                        t->Release();
                        ++stillSkipped;
                    }
                    continue;
                }
                for (DWORD i = 0;; ++i) {
                    IMFMediaType* t = nullptr;
                    if (FAILED(rd->GetNativeMediaType(sn, i, &t))) break;
                    GUID major{};
                    t->GetGUID(MF_MT_MAJOR_TYPE, &major);
                    if (major != MFMediaType_Video) {
                        t->Release();
                        break;
                    }
                    CamMode m;
                    GUID sub{};
                    t->GetGUID(MF_MT_SUBTYPE, &sub);
                    MFGetAttributeSize(t, MF_MT_FRAME_SIZE, &m.w, &m.h);
                    MFGetAttributeRatio(t, MF_MT_FRAME_RATE, &m.num, &m.den);
                    UINT32 mn = 0, md = 1;
                    // a range: the mode is its maximum (set as MF_MT_FRAME_RATE when chosen)
                    if (SUCCEEDED(MFGetAttributeRatio(t, MF_MT_FRAME_RATE_RANGE_MAX, &mn, &md)) && md &&
                        static_cast<double>(mn) / md > m.Fps()) {
                        m.num = mn;
                        m.den = md;
                    }
                    mn = 0;
                    md = 1;
                    if (SUCCEEDED(MFGetAttributeRatio(t, MF_MT_FRAME_RATE_RANGE_MIN, &mn, &md)) && md && mn)
                        m.fpsMin = static_cast<double>(mn) / md;
                    m.fourcc = FourccOf(sub);
                    t->Release();
                    if (!m.w || !m.h) continue;
                    modes.push_back(m);
                    idx.push_back(i);
                    sidx.push_back(sn);
                }
            }
            double mfTop = 0;
            for (const auto& m : modes) mfTop = (std::max)(mfTop, m.Fps());
            if (modes.empty())
                LogE(L"Веб-камера", L"Камера " + Who() + L" не сообщила ни одного видеорежима — переподключите её или обновите драйвер");
            // Media Foundation shows no more than 30: ask DirectShow (the driver's own list), once per device and run
            std::vector<CamMode> ds;
            bool dsAsked = false;
            if (!modes.empty() && mfTop < 30.5) {
                bool have = false;
                {
                    std::lock_guard<std::mutex> lk(g_modesMx);
                    auto it = g_dsModes.find(link);
                    if (it != g_dsModes.end()) {
                        have = true;
                        ds = it->second;
                    }
                }
                if (!have) {
                    Step(L"список режимов DirectShow");
                    int raw = 0;
                    ds = DsProbe(link, camName, &raw);
                    std::lock_guard<std::mutex> lk(g_modesMx);
                    g_dsModes[link] = ds;
                    g_dsRaw[link] = raw;
                }
                dsAsked = true;
            }
            double dsTop = 0;
            for (const auto& m : ds) dsTop = (std::max)(dsTop, m.Fps());
            // a faster DirectShow mode becomes a candidate: the same MF type asked for the DirectShow rate
            const size_t mfCount = modes.size();
            for (const auto& d : ds) {
                if (d.Fps() < 30.5) continue;
                bool dup = false;
                int base = -1;
                for (size_t i = 0; i < mfCount; ++i) {
                    const CamMode& m = modes[i];
                    if (m.w != d.w || m.h != d.h || m.fourcc != d.fourcc) continue;
                    if (std::fabs(m.Fps() - d.Fps()) < 0.5) dup = true;
                    if (base < 0 || m.Fps() > modes[static_cast<size_t>(base)].Fps()) base = static_cast<int>(i);
                }
                for (size_t i = mfCount; i < modes.size(); ++i) dup = dup || modes[i].Key() == d.Key();
                if (dup || base < 0) continue;
                modes.push_back(d);
                idx.push_back(idx[static_cast<size_t>(base)]);
                sidx.push_back(sidx[static_cast<size_t>(base)]);
            }
            if (!modes.empty()) {
                // 0.18.2: the whole list once; asked again with the same answer (a reopen, a mode change) — one line
                std::wstring sig;
                for (size_t i = 0; i < mfCount; ++i) sig += std::to_wstring(sidx[i]) + L":" + modes[i].Key() + L";";
                sig += L"|";
                for (const auto& d : ds) sig += d.Key() + L";";
                bool same = false;
                int dsRaw = 0;
                {
                    std::lock_guard<std::mutex> lk(g_modesMx);
                    auto it = g_modesSig.find(link);
                    same = it != g_modesSig.end() && it->second == sig;
                    g_modesSig[link] = sig;
                    auto r = g_dsRaw.find(link);
                    dsRaw = r == g_dsRaw.end() ? 0 : r->second;
                }
                if (same)
                    LogI(L"Веб-камера", L"Камера " + Who() + L": режимы те же (" + std::to_wstring(mfCount) +
                                           (dsAsked ? L" Media Foundation + " + std::to_wstring(ds.size()) + L" DirectShow" : L"") + L")");
                // what the driver really offers: the answer to «где 60 к/с?»
                if (!same) {
                    LogMsg(L"Веб-камера: драйвер даёт " + std::to_wstring(mfCount) + L" режимов (Media Foundation), максимум " +
                           FpsText(mfTop) + L" к/с" +
                           (stillSkipped ? L" (ещё " + std::to_wstring(stillSkipped) +
                                               L" режимов фото-потока скрыто — они не для видео)"
                                         : std::wstring()) +
                           L":");
                    for (size_t i = 0; i < mfCount; ++i)
                        LogMsg(L"  MF поток " + std::to_wstring(sidx[i]) + L" #" + std::to_wstring(idx[i]) + L": " + RawModeText(modes[i]));
                    if (dsAsked) {
                        LogMsg(L"Веб-камера: DirectShow даёт " + std::to_wstring(ds.size()) + L" режимов, максимум " + FpsText(dsTop) +
                               L" к/с" +
                               (dsRaw > static_cast<int>(ds.size())
                                    ? L" (в списке драйвера " + std::to_wstring(dsRaw) + L" записей: повторы одного режима убраны)"
                                    : std::wstring()) +
                               (ds.empty() ? L" (устройство не найдено или список пуст)" : L":"));
                        for (const auto& d : ds) LogMsg(L"  DS: " + RawModeText(d));
                    }
                }
                CamFpsInfo fi;
                fi.known = true;
                fi.mfMax = mfTop;
                fi.dsMax = dsTop;
                const CamMode* top = nullptr;
                for (const auto& m : modes)
                    if (!top || m.Fps() > top->Fps() + 0.5 ||
                        (std::fabs(m.Fps() - top->Fps()) <= 0.5 && m.w * m.h > top->w * top->h))
                        top = &m;
                if (top) fi.best = top->Label();
                std::lock_guard<std::mutex> lk(g_modesMx);
                g_fpsInfo[link] = fi;
            }
            {
                // the list for «Свойства» (unique by key, sorted: bigger first, then faster)
                std::vector<CamMode> list;
                for (const auto& m : modes) {
                    bool dup = false;
                    for (const auto& o : list) dup = dup || o.Key() == m.Key();
                    if (!dup) list.push_back(m);
                }
                for (auto& m : list) m.bad = CamBadHas(link, m.Key());
                std::sort(list.begin(), list.end(), [](const CamMode& x, const CamMode& y) {
                    if (x.w * x.h != y.w * y.h) return x.w * x.h > y.w * y.h;
                    if (std::fabs(x.Fps() - y.Fps()) > 0.01) return x.Fps() > y.Fps();
                    return x.fourcc < y.fourcc;
                });
                std::lock_guard<std::mutex> lk(g_modesMx);
                g_modes[link] = list;
            }
            int best = -1;
            if (!wantMode.empty())
                for (size_t i = 0; i < modes.size() && best < 0; ++i)
                    if (modes[i].Key() == wantMode) best = static_cast<int>(i);
            std::set<std::wstring> refused;  // modes the camera did not accept in this session
            auto skipMode = [&](const CamMode& m) { return refused.count(m.Key()) != 0 || CamBadHas(link, m.Key()); };
            if (best < 0) {
                // 0.18.2: «Авто» — MJPG, then H264, then uncompressed that fits USB 2.0; failed modes skipped
                best = AutoPick(modes, autoFps, skipMode, &autoWhy);
                if (best < 0) best = AutoPick(modes, autoFps, [&](const CamMode& m) { return refused.count(m.Key()) != 0; }, &autoWhy);
                if (!wantMode.empty() && round == 0) LogMsg(L"Веб-камера: выбранного режима " + wantMode + L" больше нет — выбираю сам");
            }
            // the chosen native type with MF_MT_FRAME_RATE = the mode's rate (the maximum of a range)
            auto apply = [&](int i) -> bool {
                const CamMode& m = modes[static_cast<size_t>(i)];
                const DWORD sn = sidx[static_cast<size_t>(i)];
                rd->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_ALL_STREAMS), FALSE);
                rd->SetStreamSelection(sn, TRUE);
                IMFMediaType* t = nullptr;
                if (FAILED(rd->GetNativeMediaType(sn, idx[static_cast<size_t>(i)], &t))) return false;
                if (m.num) MFSetAttributeRatio(t, MF_MT_FRAME_RATE, m.num, m.den);
                const HRESULT hr = rd->SetCurrentMediaType(sn, nullptr, t);
                t->Release();
                if (FAILED(hr)) {
                    LogHr(LV_WARN, L"Веб-камера", L"Камера " + Who() + L" не приняла режим " + m.Label(), hr,
                          L"беру другой режим");
                    return false;
                }
                stream = sn;
                chosen = m;
                IMFMediaType* c = nullptr;  // what the camera now runs at
                if (SUCCEEDED(rd->GetCurrentMediaType(sn, &c))) {
                    UINT32 n = 0, d = 1;
                    if (SUCCEEDED(MFGetAttributeRatio(c, MF_MT_FRAME_RATE, &n, &d)) && d && n) {
                        if (std::fabs(static_cast<double>(n) / d - m.Fps()) > 0.5)
                            LogMsg(L"Веб-камера: просили " + FpsText(m.Fps()) + L" к/с, камера выставила " +
                                   FpsText(static_cast<double>(n) / d));
                        chosenRate[0] = n;
                        chosenRate[1] = d;
                    }
                    c->Release();
                }
                return true;
            };
            Step(L"SetCurrentMediaType (режим камеры)");
            if (best >= 0 && !apply(best)) {
                // a DirectShow rate or a remembered mode the camera refused: the next one «Авто» would take
                const int first = best;
                bool applied = false;
                for (int tries = 0; tries < 4 && !applied; ++tries) {
                    refused.insert(modes[static_cast<size_t>(best)].Key());
                    std::wstring why;
                    int alt = AutoPick(modes, autoFps, skipMode, &why);
                    if (alt < 0) break;
                    best = alt;
                    applied = apply(alt);
                    if (applied) autoWhy = why;
                }
                if (!applied) {  // as before 0.15b: read whatever the camera runs
                    best = first;
                    chosen = modes[static_cast<size_t>(best)];
                    stream = sidx[static_cast<size_t>(best)];
                    rd->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_ALL_STREAMS), FALSE);
                    rd->SetStreamSelection(stream, TRUE);
                }
            }
            // output: the native YUV as is (no conversion by Media Foundation) or NV12 from MJPG (the Media
            // Foundation decoder inside the reader, same rate); RGB32 = old way
            std::vector<GUID> outs;
            if (wantRgb) outs = {MFVideoFormat_RGB32};
            else if (chosen.fourcc == L"YUY2") outs = {MFVideoFormat_YUY2, MFVideoFormat_NV12, MFVideoFormat_RGB32};
            else outs = {MFVideoFormat_NV12, MFVideoFormat_YUY2, MFVideoFormat_RGB32};
            failStep = L"MFCreateMediaType";
            Step(L"SetCurrentMediaType (вывод NV12 / YUY2 / RGB32)");
            if (FAILED(hrStep = MFCreateMediaType(&outType))) break;
            failStep = nullptr;
            bool set = false;
            HRESULT hrSet = S_OK;
            for (const GUID& g : outs) {
                // with the size and the camera's rate (so the decoder / processor never halves it), then looser
                for (int k = 0; k < 3 && !set; ++k) {
                    outType->DeleteAllItems();
                    outType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
                    outType->SetGUID(MF_MT_SUBTYPE, g);
                    if (k < 2 && chosen.w && chosen.h) MFSetAttributeSize(outType, MF_MT_FRAME_SIZE, chosen.w, chosen.h);
                    if (k == 0) {
                        if (!chosenRate[0]) continue;
                        MFSetAttributeRatio(outType, MF_MT_FRAME_RATE, chosenRate[0], chosenRate[1]);
                    }
                    hrSet = rd->SetCurrentMediaType(stream, nullptr, outType);
                    set = SUCCEEDED(hrSet);
                }
                if (set) break;
            }
            if (!set) {
                LogHr(LV_ERR, L"Веб-камера", L"Камера " + Who() + L": режим " + chosen.Label() +
                                                 L" не преобразуется ни в NV12, ни в YUY2, ни в RGB32", hrSet,
                      L"выберите другой режим или «Совместимое преобразование» в свойствах источника");
                break;
            }
            failStep = L"GetCurrentMediaType";
            if (FAILED(hrStep = rd->GetCurrentMediaType(stream, &cur))) break;
            failStep = nullptr;
            ok = ReadType(cur, &fw, &fh, &defStride, &outSub, &bt709, &full);
            if (!ok) LogE(L"Веб-камера", L"Камера " + Who() + L" сообщила формат без размера кадра — переподключите её");
        } while (false);
        if (failStep && FAILED(hrStep))
            LogHr(LV_ERR, L"Веб-камера", L"Камера " + Who() + L": Media Foundation, шаг " + failStep, hrStep,
                  L"повтор каждые 3 с; если не проходит — «Перезапустить камеру» или переподключите камеру");
        if (ok) {
            opens = 0;  // 0.18.1: the next failure after a working session is reported again
            openedMode = wantMode;
            std::wstring outName = outSub == MFVideoFormat_NV12 ? L"NV12" : outSub == MFVideoFormat_YUY2 ? L"YUY2" : L"RGB32";
            {
                std::lock_guard<std::mutex> lk(mx);
                info = chosen.Label() + (chosen.fourcc == outName ? L"" : L" → " + outName) + (wantMode.empty() ? L" (авто)" : L"");
            }
            LogI(L"Веб-камера", L"Камера " + Who() + L" открыта: " + chosen.Label() + L" → " + outName + L", кадр " +
                                   std::to_wstring(fw) + L"×" + std::to_wstring(fh) +
                                   (wantMode.empty() ? L" (режим выбран автоматически: " + autoWhy + L")" : L" (режим из свойств)"));
            ULONGLONG lastPoll = GetTickCount64();
            const ULONGLONG openedAt = lastPoll;
            fpsFrom = openedAt;  // 0.18.2: «измеряю…» until the first second of frames is counted
            bool fpsLogged = false, fpsJudged = false, fpsLow = false;
            const bool uncompressed = !CompressedFcc(chosen.fourcc);
            while (!stop) {
                const ULONGLONG now = GetTickCount64();
                if (now - lastPoll >= 250) {
                    lastPoll = now;
                    Step(L"настройки картинки (IAMCameraControl / IAMVideoProcAmp)");
                    CamCtlPoll(link, src);
                    std::wstring m;
                    bool rgb;
                    CamWanted(link, &m, &rgb);
                    if (m != openedMode || rgb != wantRgb || (m.empty() && g_outFps > 0 && g_outFps != autoFps)) {
                        LogI(L"Веб-камера", L"Камера " + Who() + L": меняю режим (изменились свойства или частота вывода)");
                        result = 2;
                        break;
                    }
                }
                DWORD si = 0, flags = 0;
                LONGLONG ts = 0;
                IMFSample* sample = nullptr;
                Step(L"ReadSample (ожидание кадра)");
                HRESULT hr = rd->ReadSample(stream, 0, &si, &flags, &ts, &sample);
                if (FAILED(hr) || (flags & (MF_SOURCE_READERF_ERROR | MF_SOURCE_READERF_ENDOFSTREAM))) {
                    SafeRelease(sample);
                    if (stop) break;
                    if (restartNow.exchange(false)) {
                        LogI(L"Веб-камера", L"Камера " + Who() + L": перезапуск");
                        result = 2;
                        break;
                    }
                    // 0.18.2: «MFT оборудования не удалось начать передачу» = this mode does not work on this camera
                    if (static_cast<unsigned>(hr) == 0xC00D3704u) {
                        const bool fresh =
                            CamBadMark(link, Who(), chosen, L"0xC00D3704 — MFT оборудования не начал передачу", wantMode.empty());
                        if (fresh && wantMode.empty() && !stop) {
                            LogHr(LV_WARN, L"Веб-камера", L"Камера " + Who() + L": режим " + chosen.Label() + L" не запустился", hr,
                                  L"«Авто» сразу открывает следующий режим");
                            result = 2;
                            break;
                        }
                    }
                    if (FAILED(hr))
                        LogHr(LV_ERR, L"Веб-камера", L"Камера " + Who() + L" перестала отдавать кадры", hr,
                              static_cast<unsigned>(hr) == 0xC00DABE1u || static_cast<unsigned>(hr) == 0xC00DABE0u
                                  ? L"камеру забрала другая программа (Zoom?) или её отключили; WVC подхватит её сама"
                                  : L"переоткрываю через 3 с");
                    else
                        LogE(L"Веб-камера", L"Камера " + Who() + L" перестала отдавать кадры (" +
                                                ((flags & MF_SOURCE_READERF_ENDOFSTREAM) ? L"конец потока" : L"ошибка потока") +
                                                L") — переоткрываю через 3 с");
                    std::lock_guard<std::mutex> lk(mx);
                    info = BusyText(hr);
                    break;
                }
                if (flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) {
                    SafeRelease(cur);
                    if (SUCCEEDED(rd->GetCurrentMediaType(stream, &cur))) ReadType(cur, &fw, &fh, &defStride, &outSub, &bt709, &full);
                }
                if (!sample) continue;
                Convert(sample, fw, fh, defStride, outSub, bt709, full);
                sample->Release();
                const double want = chosen.Fps();
                if (!fpsLogged && GetTickCount64() - openedAt >= 4000) {  // measured, not what the driver promised
                    fpsLogged = true;
                    const double got = FpsX10() / 10.0;
                    fpsLow = want > 1 && got < want * 0.85;
                    if (want > 1 && got >= want * 0.95) {
                        std::lock_guard<std::mutex> lk(g_modesMx);
                        g_fpsOk[link] = true;
                    }
                    wchar_t b[160];
                    swprintf(b, 160, L"Веб-камера: реально %.1f к/с (режим %ls к/с)%ls", got, FpsText(want).c_str(),
                             fpsLow ? L" — меньше 85 %% заявленного, проверяю ещё 4 с" : L"");
                    LogMsg(b);
                }
                // 0.18.2: still under 85 % after 8 s = the mode does not keep its rate on this port / camera. Uncompressed
                // modes (USB bandwidth) always count; compressed ones only when this camera already showed full rate in
                // this run — otherwise it is most likely auto exposure in low light, which no mode fixes
                if (fpsLow && !fpsJudged && GetTickCount64() - openedAt >= 8000) {
                    fpsJudged = true;
                    const double got = FpsX10() / 10.0;
                    bool lightOk = false;
                    {
                        std::lock_guard<std::mutex> lk(g_modesMx);
                        lightOk = g_fpsOk[link];
                    }
                    if (got < want * 0.85) {
                        wchar_t why[120];
                        swprintf(why, 120, L"реально %.1f к/с из %ls", got, FpsText(want).c_str());
                        if (uncompressed || lightOk) {
                            if (CamBadMark(link, Who(), chosen, why, wantMode.empty()) && wantMode.empty()) {
                                result = 2;
                                break;
                            }
                        } else {
                            LogI(L"Веб-камера", L"Камера " + Who() + L": " + why +
                                                   L" — похоже на автоэкспозицию при слабом свете (сжатый режим, USB ни при чём); "
                                                   L"добавьте света или поставьте экспозицию вручную в свойствах источника");
                        }
                    }
                }
            }
        }
        Step(L"закрытие камеры (Release / Shutdown)");
        SafeRelease(cur);
        SafeRelease(outType);
        SafeRelease(rd);
        SafeRelease(ra);
        CamCtlClosed(link);
        {
            std::lock_guard<std::mutex> lk(smx);
            live = nullptr;
        }
        sessionAt = 0;
        if (restartNow.exchange(false) && !stop) result = 2;  // the button was pressed while opening
        if (src) src->Shutdown();
        SafeRelease(src);
        SafeRelease(a);
        return result;
    }

    static bool ReadType(IMFMediaType* t, UINT32* fw, UINT32* fh, LONG* stride, GUID* sub, bool* bt709, bool* full) {
        *fw = *fh = 0;
        MFGetAttributeSize(t, MF_MT_FRAME_SIZE, fw, fh);
        t->GetGUID(MF_MT_SUBTYPE, sub);
        UINT32 st = 0;
        *stride = SUCCEEDED(t->GetUINT32(MF_MT_DEFAULT_STRIDE, &st)) ? static_cast<LONG>(st) : 0;
        // like the Media Foundation video processor: unknown matrix = BT.709 for HD, unknown range = 16..235
        UINT32 mtx = 0, rng = 0;
        if (SUCCEEDED(t->GetUINT32(MF_MT_YUV_MATRIX, &mtx)) && mtx != MFVideoTransferMatrix_Unknown)
            *bt709 = mtx == MFVideoTransferMatrix_BT709;
        else
            *bt709 = *fh >= 720;
        *full = SUCCEEDED(t->GetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, &rng)) && rng == MFNominalRange_0_255;
        return *fw > 0 && *fh > 0;
    }

    void Convert(IMFSample* sample, UINT32 fw, UINT32 fh, LONG defStride, const GUID& sub, bool bt709, bool full) {
        IMFMediaBuffer* mb = nullptr;
        DWORD nb = 0;
        if (SUCCEEDED(sample->GetBufferCount(&nb)) && nb == 1) sample->GetBufferByIndex(0, &mb);  // no copy
        if (!mb && FAILED(sample->ConvertToContiguousBuffer(&mb))) return;
        BYTE* scan0 = nullptr;
        LONG pitch = 0;
        IMF2DBuffer* b2 = nullptr;
        BYTE* raw = nullptr;
        DWORD len = 0;
        bool locked2d = false, locked = false;
        const bool nv12 = sub == MFVideoFormat_NV12, yuy2 = sub == MFVideoFormat_YUY2;
        const LONG minPitch = static_cast<LONG>(nv12 ? fw : yuy2 ? fw * 2 : fw * 4);
        if (SUCCEEDED(mb->QueryInterface(IID_PPV_ARGS(&b2))) && SUCCEEDED(b2->Lock2D(&scan0, &pitch))) {
            locked2d = true;
        } else if (SUCCEEDED(mb->Lock(&raw, nullptr, &len))) {
            locked = true;
            pitch = defStride ? defStride : minPitch;
            const size_t need = static_cast<size_t>(std::labs(pitch)) * fh * (nv12 ? 3 : 2) / 2;
            scan0 = pitch < 0 ? raw + static_cast<size_t>(fh - 1) * static_cast<size_t>(-pitch) : raw;
            if (len < (nv12 || yuy2 ? need : static_cast<size_t>(std::labs(pitch)) * fh)) scan0 = nullptr;
        }
        if (!(scan0 && (nv12 || yuy2 || sub == MFVideoFormat_RGB32) && std::labs(pitch) >= minPitch) && !convWarned) {
            convWarned = true;
            LogW(L"Веб-камера", L"Камера " + Who() + L": кадр не разобран (формат " + FourccOf(sub) + L", строка " +
                                   std::to_wstring(pitch) + L" байт, буфер " + std::to_wstring(len) +
                                   L") — включите «Совместимое преобразование» в свойствах источника");
        }
        if (scan0 && (nv12 || yuy2) && g_gpuRawFrames && !(fw & 1) && !(fh & 1) && pitch >= minPitch) {
            // 0.18: the GPU path converts on the video card — keep the picture as it came (one plain copy)
            auto f = NewFrame(static_cast<int>(fw), static_cast<int>(fh));
            const size_t rowB = nv12 ? fw : static_cast<size_t>(fw) * 2;
            const size_t rows = nv12 ? fh + fh / 2 : fh;
            f->yuv.resize(rowB * rows);
            const uint8_t* srcBase = scan0;
            uint8_t* dstBase = f->yuv.data();
            ParallelFor(static_cast<int>(rows), [&](int a, int b) {
                for (int y = a; y < b; ++y)
                    std::memcpy(dstBase + rowB * y, srcBase + static_cast<size_t>(pitch) * y, rowB);
            }, 64);
            f->raw = nv12 ? 1 : 2;
            f->bt709 = bt709;
            f->full = full;
            f->bgraOk = false;
            PublishFrame(f);
        } else if (scan0 && (nv12 || yuy2 || sub == MFVideoFormat_RGB32) && std::labs(pitch) >= minPitch) {
            auto f = NewFrame(static_cast<int>(fw), static_cast<int>(fh));
            uint8_t* o = f->px.data();
            const int ow = static_cast<int>(fw) * 4;
            if (nv12)
                Nv12ToBgraFast(scan0, pitch, scan0 + static_cast<ptrdiff_t>(pitch) * fh, pitch, static_cast<int>(fw) & ~1,
                               static_cast<int>(fh), o, ow, bt709, full);
            else if (yuy2)
                Yuy2ToBgra(scan0, pitch, static_cast<int>(fw), static_cast<int>(fh), o, ow, bt709, full);
            else
                CopyBgrxOpaque(scan0, pitch, static_cast<int>(fw), static_cast<int>(fh), o, ow);
            if (nv12 && (fw & 1)) {
                for (UINT32 y = 0; y < fh; ++y) std::memcpy(o + y * ow + (fw - 1) * 4, o + y * ow + (fw - 2) * 4, 4);
            }
            PublishFrame(f);
        }
        if (locked2d) b2->Unlock2D();
        if (locked) mb->Unlock();
        SafeRelease(b2);
        mb->Release();
    }
};

// ---------------------------------------------------------------------------
// Media files player: pictures, animated GIF, video (no sound)
// ---------------------------------------------------------------------------
UINT PropUInt(IWICMetadataQueryReader* q, const wchar_t* name, UINT def) {
    if (!q) return def;
    PROPVARIANT pv;
    PropVariantInit(&pv);
    UINT v = def;
    if (SUCCEEDED(q->GetMetadataByName(name, &pv))) {
        if (pv.vt == VT_UI2) v = pv.uiVal;
        else if (pv.vt == VT_UI1) v = pv.bVal;
        else if (pv.vt == VT_UI4) v = pv.ulVal;
    }
    PropVariantClear(&pv);
    return v;
}

struct MediaInput : Input {
    std::vector<std::wstring> files;
    int seconds = 5;
    std::atomic<bool> skip{false};
    std::atomic<int> index{0};
    std::mutex nameMx;
    std::wstring now;

    void Start() override {
        stop = false;
        status = 1;
        running = true;
        fpsFrom = GetTickCount64();
        th = std::thread([this] {
            Run();
            running = false;
        });
    }
    bool Wait(ULONGLONG ms) {
        const ULONGLONG end = GetTickCount64() + ms;
        while (GetTickCount64() < end) {
            if (stop || skip) return false;
            Sleep(15);
        }
        return !(stop || skip);
    }
    void PublishOpaque(const uint8_t* px, int fw, int fh) {
        std::vector<uint8_t> t(px, px + static_cast<size_t>(fw) * fh * 4);
        for (size_t i = 3; i < t.size(); i += 4) t[i] = 255;
        Publish(t.data(), fw, fh);
    }
    bool PlayImage(const std::wstring& f) {
        std::vector<uint8_t> px;
        int fw = 0, fh = 0;
        if (!LoadImageScaled(f, 1920, 1920, GUID_WICPixelFormat32bppBGR, px, &fw, &fh)) return false;
        PublishOpaque(px.data(), fw, fh);
        Wait(static_cast<ULONGLONG>(seconds) * 1000);
        return true;
    }
    bool PlayGif(const std::wstring& f) {
        IWICImagingFactory* fac = nullptr;
        IWICBitmapDecoder* dec = nullptr;
        bool ok = false;
        if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&fac))) &&
            SUCCEEDED(fac->CreateDecoderFromFilename(f.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnLoad, &dec))) {
            UINT n = 0;
            dec->GetFrameCount(&n);
            IWICMetadataQueryReader* gq = nullptr;
            dec->GetMetadataQueryReader(&gq);
            int W = static_cast<int>(PropUInt(gq, L"/logscrdesc/Width", 0));
            int H = static_cast<int>(PropUInt(gq, L"/logscrdesc/Height", 0));
            SafeRelease(gq);
            std::vector<uint8_t> canvas;
            const ULONGLONG until = GetTickCount64() + static_cast<ULONGLONG>(seconds) * 1000;
            while (n > 0 && !stop && !skip) {
                for (UINT i = 0; i < n && !stop && !skip; ++i) {
                    IWICBitmapFrameDecode* fr = nullptr;
                    IWICFormatConverter* cv = nullptr;
                    IWICMetadataQueryReader* q = nullptr;
                    if (FAILED(dec->GetFrame(i, &fr))) break;
                    fr->GetMetadataQueryReader(&q);
                    const int fx = static_cast<int>(PropUInt(q, L"/imgdesc/Left", 0));
                    const int fy = static_cast<int>(PropUInt(q, L"/imgdesc/Top", 0));
                    UINT delay = PropUInt(q, L"/grctlext/Delay", 10) * 10;
                    const UINT disposal = PropUInt(q, L"/grctlext/Disposal", 0);
                    if (delay < 20) delay = 100;
                    UINT fw = 0, fh = 0;
                    fr->GetSize(&fw, &fh);
                    if (W <= 0 || H <= 0) {
                        W = static_cast<int>(fw);
                        H = static_cast<int>(fh);
                    }
                    if (canvas.size() != static_cast<size_t>(W) * H * 4) canvas.assign(static_cast<size_t>(W) * H * 4, 0);
                    std::vector<uint8_t> px(static_cast<size_t>(fw) * fh * 4);
                    if (SUCCEEDED(fac->CreateFormatConverter(&cv)) &&
                        SUCCEEDED(cv->Initialize(fr, GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0.0,
                                                 WICBitmapPaletteTypeCustom)) &&
                        SUCCEEDED(cv->CopyPixels(nullptr, fw * 4, static_cast<UINT>(px.size()), px.data()))) {
                        std::vector<uint8_t> before;
                        if (disposal == 3) before = canvas;
                        for (UINT y = 0; y < fh; ++y) {
                            const int cy = fy + static_cast<int>(y);
                            if (cy < 0 || cy >= H) continue;
                            for (UINT x = 0; x < fw; ++x) {
                                const int cx = fx + static_cast<int>(x);
                                if (cx < 0 || cx >= W) continue;
                                const uint8_t* sp = px.data() + (static_cast<size_t>(y) * fw + x) * 4;
                                uint8_t* dp = canvas.data() + (static_cast<size_t>(cy) * W + cx) * 4;
                                const int inv = 255 - sp[3];
                                for (int c = 0; c < 3; ++c) dp[c] = static_cast<uint8_t>(sp[c] + dp[c] * inv / 255);
                                dp[3] = 255;
                            }
                        }
                        PublishOpaque(canvas.data(), W, H);
                        ok = true;
                        if (disposal == 2) {
                            for (UINT y = 0; y < fh; ++y) {
                                const int cy = fy + static_cast<int>(y);
                                if (cy < 0 || cy >= H) continue;
                                for (UINT x = 0; x < fw; ++x) {
                                    const int cx = fx + static_cast<int>(x);
                                    if (cx >= 0 && cx < W)
                                        std::memset(canvas.data() + (static_cast<size_t>(cy) * W + cx) * 4, 0, 4);
                                }
                            }
                        } else if (disposal == 3) {
                            canvas.swap(before);
                        }
                    }
                    SafeRelease(q);
                    SafeRelease(cv);
                    SafeRelease(fr);
                    if (!ok) break;
                    Wait(delay);
                }
                if (!ok || n == 1 || GetTickCount64() >= until) break;
            }
            if (n == 1 && ok) Wait(static_cast<ULONGLONG>(seconds) * 1000);
        }
        if (!ok && !stop)
            LogW(L"Медиа", L"GIF не показан: «" + FileNameOf(f) + L"»" + (dec ? L" (кадр не декодируется)" : L" (файл не открылся)") +
                               L" — пересохраните GIF или выберите другой файл");
        SafeRelease(dec);
        SafeRelease(fac);
        return ok;
    }
    bool PlayVideo(const std::wstring& f) {
        IMFAttributes* ra = nullptr;
        IMFSourceReader* rd = nullptr;
        IMFMediaType* outType = nullptr;
        IMFMediaType* cur = nullptr;
        const DWORD stream = static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM);
        bool ok = false;
        UINT32 fw = 0, fh = 0;
        LONG defStride = 0;
        HRESULT hr0 = S_OK;
        const wchar_t* step = L"";
        do {
            step = L"MFCreateAttributes";
            if (FAILED(hr0 = MFCreateAttributes(&ra, 1))) break;
            ra->SetUINT32(MF_SOURCE_READER_ENABLE_ADVANCED_VIDEO_PROCESSING, TRUE);
            step = L"файл не открылся (нет файла или формат не поддерживается Windows)";
            if (FAILED(hr0 = MFCreateSourceReaderFromURL(f.c_str(), ra, &rd))) break;
            rd->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_ALL_STREAMS), FALSE);
            rd->SetStreamSelection(stream, TRUE);
            step = L"MFCreateMediaType";
            if (FAILED(hr0 = MFCreateMediaType(&outType))) break;
            outType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
            outType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
            step = L"нет декодера для видео в этом файле";
            if (FAILED(hr0 = rd->SetCurrentMediaType(stream, nullptr, outType))) break;
            step = L"GetCurrentMediaType";
            if (FAILED(hr0 = rd->GetCurrentMediaType(stream, &cur))) break;
            MFGetAttributeSize(cur, MF_MT_FRAME_SIZE, &fw, &fh);
            UINT32 st = 0;
            if (SUCCEEDED(cur->GetUINT32(MF_MT_DEFAULT_STRIDE, &st))) defStride = static_cast<LONG>(st);
            ok = fw && fh;
            step = L"в файле нет видеодорожки";
            hr0 = ok ? S_OK : E_FAIL;
        } while (false);
        if (!ok)
            LogHr(LV_WARN, L"Медиа", L"Видео не воспроизводится: «" + FileNameOf(f) + L"» (" + step + L")", hr0,
                  L"перекодируйте в MP4 (H.264) или установите кодеки (HEVC / Media Feature Pack)");
        else
            LogD(L"Медиа", L"Видео «" + FileNameOf(f) + L"»: " + std::to_wstring(fw) + L"×" + std::to_wstring(fh));
        bool played = false;
        if (ok) {
            std::vector<uint8_t> local(static_cast<size_t>(fw) * fh * 4);
            const ULONGLONG t0 = GetTickCount64();
            LONGLONG firstTs = -1;
            while (!stop && !skip) {
                DWORD si = 0, flags = 0;
                LONGLONG ts = 0;
                IMFSample* sample = nullptr;
                HRESULT hr = rd->ReadSample(stream, 0, &si, &flags, &ts, &sample);
                if (FAILED(hr) || (flags & (MF_SOURCE_READERF_ERROR | MF_SOURCE_READERF_ENDOFSTREAM))) {
                    if (FAILED(hr) || (flags & MF_SOURCE_READERF_ERROR))
                        LogHr(LV_WARN, L"Медиа", L"Ошибка чтения видео «" + FileNameOf(f) + L"»", FAILED(hr) ? hr : E_FAIL,
                              L"файл повреждён? Перехожу к следующему");
                    SafeRelease(sample);
                    break;
                }
                if (flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) {
                    SafeRelease(cur);
                    if (SUCCEEDED(rd->GetCurrentMediaType(stream, &cur))) {
                        MFGetAttributeSize(cur, MF_MT_FRAME_SIZE, &fw, &fh);
                        UINT32 st = 0;
                        defStride = SUCCEEDED(cur->GetUINT32(MF_MT_DEFAULT_STRIDE, &st)) ? static_cast<LONG>(st) : 0;
                        local.assign(static_cast<size_t>(fw) * fh * 4, 0);
                    }
                }
                if (!sample) continue;
                if (firstTs < 0) firstTs = ts;
                const LONGLONG dueMs = (ts - firstTs) / 10000;
                const LONGLONG nowMs = static_cast<LONGLONG>(GetTickCount64() - t0);
                if (dueMs > nowMs && !Wait(static_cast<ULONGLONG>(dueMs - nowMs))) {
                    sample->Release();
                    break;
                }
                IMFMediaBuffer* mb = nullptr;
                if (SUCCEEDED(sample->ConvertToContiguousBuffer(&mb))) {
                    BYTE* scan0 = nullptr;
                    LONG pitch = 0;
                    IMF2DBuffer* b2 = nullptr;
                    BYTE* raw = nullptr;
                    DWORD len = 0;
                    bool locked2d = false, locked = false;
                    if (SUCCEEDED(mb->QueryInterface(IID_PPV_ARGS(&b2))) && SUCCEEDED(b2->Lock2D(&scan0, &pitch))) {
                        locked2d = true;
                    } else if (SUCCEEDED(mb->Lock(&raw, nullptr, &len))) {
                        locked = true;
                        pitch = defStride ? defStride : static_cast<LONG>(fw * 4);
                        scan0 = pitch < 0 ? raw + static_cast<size_t>(fh - 1) * static_cast<size_t>(-pitch) : raw;
                        if (len < static_cast<size_t>(std::labs(pitch)) * fh) scan0 = nullptr;
                    }
                    if (scan0) {
                        for (UINT32 y = 0; y < fh; ++y)
                            std::memcpy(local.data() + static_cast<size_t>(y) * fw * 4,
                                        scan0 + static_cast<ptrdiff_t>(y) * pitch, static_cast<size_t>(fw) * 4);
                        PublishOpaque(local.data(), static_cast<int>(fw), static_cast<int>(fh));
                        played = true;
                    }
                    if (locked2d) b2->Unlock2D();
                    if (locked) mb->Unlock();
                    SafeRelease(b2);
                    mb->Release();
                }
                sample->Release();
            }
        }
        SafeRelease(cur);
        SafeRelease(outType);
        SafeRelease(rd);
        SafeRelease(ra);
        return played;
    }
    void Run() {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        int failedInRow = 0;
        while (!stop && !files.empty()) {
            const int n = static_cast<int>(files.size());
            const int idx = ((index % n) + n) % n;
            const std::wstring& f = files[static_cast<size_t>(idx)];
            {
                std::lock_guard<std::mutex> lk(nameMx);
                now = FileNameOf(f);
            }
            skip = false;
            bool ok;
            if (IsVideoFile(f)) ok = PlayVideo(f);
            else if (LowerExt(f) == L"gif") ok = PlayGif(f);
            else ok = PlayImage(f);
            if (stop) break;
            LogD(L"Медиа", (ok ? L"Показан файл «" : L"Пропущен файл «") + FileNameOf(f) + L"»");
            if (ok) {
                failedInRow = 0;
            } else if (++failedInRow >= n) {
                LogE(L"Медиа", L"Ни один файл источника не показывается (" + std::to_wstring(n) +
                                   L" шт.) — проверьте, что файлы на месте; повтор через 2 с");
                status = 3;
                failedInRow = 0;
                Wait(2000);
            }
            skip = false;
            index = idx + 1;
        }
        CoUninitialize();
    }
};

// ---------------------------------------------------------------------------
// Phone
// ---------------------------------------------------------------------------
const int kPhoneTcpPort = 47800;
const u_short kPhoneDiscPort = 47801;
const wchar_t* kPhoneActivity = L"com.wvc.phone/.MainActivity";

std::mutex g_adbMx;
std::wstring g_adbExe;
std::vector<AdbDev> g_usbDevs;
std::atomic<bool> g_adbStartedServer{false};
std::atomic<bool> g_usbListing{false};
std::map<std::wstring, int> g_adbForwards;  // serial -> local port WVC made
std::atomic<bool> g_phoneSearching{false};
std::mutex g_foundMx;
std::vector<PhoneFound> g_found;
std::atomic<int> g_h264Avail{-1};  // -1 unknown, 0 no decoder, 1 ok
std::atomic<bool> g_h264CrashSkip{false};  // 0.18.1: JPEG for this run (the last one crashed in the decoder)

std::string PhoneA(const std::wstring& w) { return ToUtf8(w); }
std::wstring PhoneW(const std::string& a) { return FromUtf8(a); }

bool RecvAll(SOCKET s, void* buf, int n) {
    char* p = static_cast<char*>(buf);
    while (n > 0) {
        const int r = recv(s, p, n, 0);
        if (r <= 0) return false;
        p += r;
        n -= r;
    }
    return true;
}

SOCKET TcpConnect(const std::wstring& ip, int port, std::wstring* err, const std::atomic<bool>& stop) {
    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    addrinfo* res = nullptr;
    const std::string portText = std::to_string(port);
    if (getaddrinfo(PhoneA(ip).c_str(), portText.c_str(), &hints, &res) != 0 || !res) {
        *err = L"неверный IP-адрес";
        return INVALID_SOCKET;
    }
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) {
        freeaddrinfo(res);
        *err = L"сеть недоступна";
        return INVALID_SOCKET;
    }
    u_long nb = 1;
    ioctlsocket(s, FIONBIO, &nb);
    connect(s, res->ai_addr, static_cast<int>(res->ai_addrlen));
    freeaddrinfo(res);
    bool ok = false;
    for (int i = 0; i < 12 && !stop; ++i) {
        fd_set w, e;
        FD_ZERO(&w);
        FD_ZERO(&e);
        FD_SET(s, &w);
        FD_SET(s, &e);
        timeval tv{0, 250000};
        const int r = select(0, nullptr, &w, &e, &tv);
        if (r < 0 || FD_ISSET(s, &e)) {
            *err = L"телефон не принимает подключение";
            break;
        }
        if (r > 0 && FD_ISSET(s, &w)) {
            ok = true;
            break;
        }
    }
    if (!ok) {
        if (err->empty()) *err = L"телефон не отвечает";
        closesocket(s);
        return INVALID_SOCKET;
    }
    nb = 0;
    ioctlsocket(s, FIONBIO, &nb);
    BOOL nd = TRUE;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nd), sizeof(nd));
    DWORD to = 7000;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&to), sizeof(to));
    int rb = 2 << 20;
    setsockopt(s, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&rb), sizeof(rb));
    return s;
}

bool DecodeJpeg(IWICImagingFactory* f, const uint8_t* data, size_t n, int rot, std::vector<uint8_t>& out, int* ow,
                int* oh) {
    if (!f || !data || n < 4) return false;
    bool ok = false;
    IWICStream* st = nullptr;
    IWICBitmapDecoder* dec = nullptr;
    IWICBitmapFrameDecode* fr = nullptr;
    IWICBitmapFlipRotator* fl = nullptr;
    IWICFormatConverter* cv = nullptr;
    do {
        if (FAILED(f->CreateStream(&st))) break;
        if (FAILED(st->InitializeFromMemory(const_cast<BYTE*>(data), static_cast<DWORD>(n)))) break;
        if (FAILED(f->CreateDecoderFromStream(st, nullptr, WICDecodeMetadataCacheOnDemand, &dec))) break;
        if (FAILED(dec->GetFrame(0, &fr))) break;
        IWICBitmapSource* src = fr;
        if (rot & 3) {
            const WICBitmapTransformOptions t = (rot & 3) == 1   ? WICBitmapTransformRotate90
                                                : (rot & 3) == 2 ? WICBitmapTransformRotate180
                                                                 : WICBitmapTransformRotate270;
            if (FAILED(f->CreateBitmapFlipRotator(&fl)) || FAILED(fl->Initialize(fr, t))) break;
            src = fl;
        }
        if (FAILED(f->CreateFormatConverter(&cv))) break;
        if (FAILED(cv->Initialize(src, GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, nullptr, 0.0,
                                  WICBitmapPaletteTypeCustom)))
            break;
        UINT w = 0, h = 0;
        cv->GetSize(&w, &h);
        if (!w || !h || w > 8192 || h > 8192) break;
        out.resize(static_cast<size_t>(w) * h * 4);
        if (FAILED(cv->CopyPixels(nullptr, w * 4, static_cast<UINT>(out.size()), out.data()))) break;
        *ow = static_cast<int>(w);
        *oh = static_cast<int>(h);
        ok = true;
    } while (false);
    SafeRelease(cv);
    SafeRelease(fl);
    SafeRelease(fr);
    SafeRelease(dec);
    SafeRelease(st);
    return ok;
}

// BGRA rotation, clockwise by rot * 90
void RotateBgra(const std::vector<uint8_t>& in, int w, int h, int rot, std::vector<uint8_t>& out, int* ow, int* oh) {
    rot &= 3;
    if (!rot) {
        out = in;
        *ow = w;
        *oh = h;
        return;
    }
    const int W = (rot & 1) ? h : w, H = (rot & 1) ? w : h;
    out.resize(static_cast<size_t>(W) * H * 4);
    const uint32_t* s = reinterpret_cast<const uint32_t*>(in.data());
    uint32_t* d = reinterpret_cast<uint32_t*>(out.data());
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x) {
            int sx, sy;
            if (rot == 1) {
                sx = y;
                sy = h - 1 - x;
            } else if (rot == 2) {
                sx = w - 1 - x;
                sy = h - 1 - y;
            } else {
                sx = w - 1 - y;
                sy = x;
            }
            d[static_cast<size_t>(y) * W + x] = s[static_cast<size_t>(sy) * w + sx];
        }
    *ow = W;
    *oh = H;
}

// ---- adb
std::wstring AdbExe() {
    std::lock_guard<std::mutex> lk(g_adbMx);
    if (g_adbExe.empty()) {
        const std::wstring dir = ExeDir();
        for (const wchar_t* rel : {L"\\adb\\adb.exe", L"\\adb.exe"}) {
            const std::wstring p = dir + rel;
            if (GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES) {
                g_adbExe = p;
                break;
            }
        }
        if (g_adbExe.empty()) {
            wchar_t buf[MAX_PATH] = {};
            if (SearchPathW(nullptr, L"adb.exe", nullptr, MAX_PATH, buf, nullptr)) g_adbExe = buf;
        }
    }
    return g_adbExe;
}

std::wstring AdbSerialArg(const std::wstring& serial) {
    return serial.empty() ? std::wstring() : L"-s \"" + serial + L"\" ";
}

int AdbRun(const std::wstring& args, std::string* out, DWORD timeoutMs, const std::atomic<bool>* stop) {
    if (out) out->clear();
    const std::wstring exe = AdbExe();
    if (exe.empty()) return -1;
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE rd = nullptr, wr = nullptr;
    if (!CreatePipe(&rd, &wr, &sa, 64 * 1024)) return -1;
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    HANDLE nul = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);
    if (nul == INVALID_HANDLE_VALUE) nul = nullptr;
    HANDLE inherit[2] = {wr, nul};
    const DWORD nInherit = nul ? 2 : 1;
    SIZE_T attrSize = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attrSize);
    std::vector<uint8_t> attrBuf(attrSize ? attrSize : 64);
    auto* attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attrBuf.data());
    bool haveAttrs = InitializeProcThreadAttributeList(attrs, 1, 0, &attrSize) &&
                     UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit,
                                               nInherit * sizeof(HANDLE), nullptr, nullptr);
    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof(si);
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.StartupInfo.wShowWindow = SW_HIDE;
    si.StartupInfo.hStdInput = nul;
    si.StartupInfo.hStdOutput = wr;
    si.StartupInfo.hStdError = wr;
    if (haveAttrs) si.lpAttributeList = attrs;
    std::wstring cmd = L"\"" + exe + L"\" " + args;
    const size_t slash = exe.find_last_of(L"\\/");
    const std::wstring dir = slash == std::wstring::npos ? std::wstring() : exe.substr(0, slash);
    PROCESS_INFORMATION pi{};
    const BOOL ok = CreateProcessW(exe.c_str(), &cmd[0], nullptr, nullptr, TRUE,
                                   CREATE_NO_WINDOW | (haveAttrs ? EXTENDED_STARTUPINFO_PRESENT : 0), nullptr,
                                   dir.empty() ? nullptr : dir.c_str(), reinterpret_cast<STARTUPINFOW*>(&si), &pi);
    if (haveAttrs) DeleteProcThreadAttributeList(attrs);
    CloseHandle(wr);
    if (nul) CloseHandle(nul);
    if (!ok) {
        LogWinErr(LV_ERR, L"Телефон", L"adb.exe не запустился (" + exe + L")", GetLastError(),
                  L"распакуйте WVC.zip целиком; антивирус мог заблокировать adb");
        CloseHandle(rd);
        return -1;
    }
    std::string buf;
    auto drain = [&] {
        DWORD avail = 0;
        while (PeekNamedPipe(rd, nullptr, 0, nullptr, &avail, nullptr) && avail) {
            char tmp[4096];
            DWORD got = 0;
            if (!ReadFile(rd, tmp, (std::min)(avail, static_cast<DWORD>(sizeof(tmp))), &got, nullptr) || !got) break;
            if (buf.size() < (1u << 20)) buf.append(tmp, got);
        }
    };
    const ULONGLONG t0 = GetTickCount64();
    int code = -2;
    for (;;) {
        drain();
        if (WaitForSingleObject(pi.hProcess, 20) == WAIT_OBJECT_0) {
            drain();
            DWORD ec = 0;
            GetExitCodeProcess(pi.hProcess, &ec);
            code = static_cast<int>(ec);
            break;
        }
        if ((stop && stop->load()) || GetTickCount64() - t0 > timeoutMs) {
            if (!(stop && stop->load()))
                LogW(L"Телефон", L"adb не ответил за " + std::to_wstring(timeoutMs / 1000) + L" с (adb " + args.substr(0, 60) +
                                     L") — закройте Android Studio / scrcpy или переподключите кабель");
            WaitForSingleObject(pi.hProcess, 1000);
            break;
        }
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    CloseHandle(rd);
    if (buf.find("daemon started successfully") != std::string::npos) g_adbStartedServer = true;
    if (out) out->swap(buf);
    return code;
}

std::string AdbTrim(std::string t) {
    while (!t.empty() && (t.back() == '\r' || t.back() == '\n' || t.back() == ' ' || t.back() == '\t')) t.pop_back();
    size_t b = 0;
    while (b < t.size() && (t[b] == ' ' || t[b] == '\t' || t[b] == '\r' || t[b] == '\n')) ++b;
    return t.substr(b);
}

std::vector<std::string> AdbLines(const std::string& out) {
    std::vector<std::string> v;
    size_t pos = 0;
    while (pos < out.size()) {
        size_t e = out.find('\n', pos);
        if (e == std::string::npos) e = out.size();
        std::string line = AdbTrim(out.substr(pos, e - pos));
        if (!line.empty()) v.push_back(line);
        pos = e + 1;
    }
    return v;
}

std::vector<AdbDev> AdbDevices(const std::atomic<bool>* stop, int* rc) {
    std::string out;
    *rc = AdbRun(L"devices -l", &out, 15000, stop);
    std::vector<AdbDev> v;
    if (*rc != 0) return v;
    for (const std::string& line : AdbLines(out)) {
        if (line[0] == '*' || line.rfind("List of devices", 0) == 0 || line.rfind("adb ", 0) == 0) continue;
        const size_t a = line.find_first_of(" \t");
        if (a == std::string::npos) continue;
        const size_t b = line.find_first_not_of(" \t", a);
        if (b == std::string::npos) continue;
        const size_t c = line.find_first_of(" \t", b);
        std::string state = line.substr(b, c == std::string::npos ? std::string::npos : c - b);
        if (state == "no") state = "no permissions";
        AdbDev d;
        d.serial = PhoneW(line.substr(0, a));
        d.state = PhoneW(state);
        const size_t m = line.find(" model:");
        if (m != std::string::npos) {
            const size_t me = line.find_first_of(" \t", m + 7);
            std::string model = line.substr(m + 7, me == std::string::npos ? std::string::npos : me - m - 7);
            std::replace(model.begin(), model.end(), '_', ' ');
            d.model = PhoneW(model);
        }
        v.push_back(d);
    }
    return v;
}

std::wstring AdbModel(const std::wstring& serial, const std::atomic<bool>* stop) {
    std::string out;
    if (AdbRun(AdbSerialArg(serial) + L"shell getprop ro.product.model", &out, 5000, stop) != 0) return std::wstring();
    return PhoneW(AdbTrim(out));
}

bool LocalPortFree(int port) {
    SOCKET t = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (t == INVALID_SOCKET) return false;
    BOOL ex = TRUE;
    setsockopt(t, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&ex), sizeof(ex));
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(static_cast<u_short>(port));
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    const bool ok = bind(t, reinterpret_cast<sockaddr*>(&a), sizeof(a)) == 0;
    closesocket(t);
    return ok;
}

void AdbRemoveForward(const std::wstring& serial, bool async) {
    int port = 0;
    {
        std::lock_guard<std::mutex> lk(g_adbMx);
        auto it = g_adbForwards.find(serial);
        if (it == g_adbForwards.end()) return;
        port = it->second;
        g_adbForwards.erase(it);
    }
    auto fn = [serial, port] {
        AdbRun(AdbSerialArg(serial) + L"forward --remove tcp:" + std::to_wstring(port), nullptr, 3000, nullptr);
    };
    if (async)
        std::thread(fn).detach();
    else
        fn();
}

struct PhoneInput;
std::map<std::wstring, int> g_phoneUser;  // key -> 1 connect / -1 disconnect
std::mutex g_phoneUserMx;

struct PhoneInput : Input {
    std::wstring link;  // IP, or "usb:<preferred serial>"
    // what the phone should send (set from the UI thread)
    std::atomic<int> wantSrc{0}, wantRes{0}, wantCodec{0}, wantFps{30};
    std::atomic<int> sentSrc{-1}, sentRes{-1}, sentFps{-1};
    std::mutex pmx;  // socket + strings
    SOCKET sock = INVALID_SOCKET;
    std::wstring name, state, err, usbModel, usbSerial, codec;
    std::atomic<int> recvFpsX10{0}, decFpsX10{0}, kbps{0}, resRep{-1};
    std::atomic<bool> forceJpeg{false};
    ULONGLONG launchAt = 0;
    int notRunningRuns = 0;    // 0.18.1: USB tries in a row where WVC Phone did not answer
    std::wstring phoneHint = L"WVC Phone не запущен — открываю его на телефоне";

    void Start() override {
        stop = false;
        status = 1;
        running = true;
        fpsFrom = GetTickCount64();
        th = std::thread([this] {
            Run();
            running = false;
        });
    }
    void Halt() override {
        stop = true;
        {
            std::lock_guard<std::mutex> lk(pmx);
            if (sock != INVALID_SOCKET) {
                closesocket(sock);
                sock = INVALID_SOCKET;
            }
        }
        if (th.joinable()) th.join();
        status = 0;
        recvFpsX10 = decFpsX10 = kbps = 0;
        std::lock_guard<std::mutex> lk(pmx);
        state.clear();
        if (link.rfind(L"usb:", 0) == 0 && !usbSerial.empty()) AdbRemoveForward(usbSerial, true);
    }
    bool SendLine(const std::string& line) {
        std::lock_guard<std::mutex> lk(pmx);
        if (sock == INVALID_SOCKET) return false;
        const std::string l = line + "\n";
        return send(sock, l.data(), static_cast<int>(l.size()), 0) == static_cast<int>(l.size());
    }
    std::string SrcCmd(int src, int codecMode) {
        static const char* names[3] = {"back", "front", "screen"};
        src = std::clamp(src, 0, 2);
        if (codecMode == 2 && src < 2) return std::string("SRC ") + names[src] + "_screen";
        return std::string("SRC ") + names[src];
    }
    void SyncWanted() {  // UI thread: tell the phone what changed
        if (status != 2) return;
        const int s = wantSrc, r = wantRes;
        if (s != sentSrc && SendLine(SrcCmd(s, wantCodec))) {
            sentSrc = s;
            if (s < 2 && g_hideGlare) gateArm = true;  // a camera starts: hide its first bright frames
        }
        if (r != sentRes && SendLine(r == 1 ? "RES 1080" : "RES 720")) sentRes = r;
        const int f = wantFps;
        if (f != sentFps && SendLine("FPS " + std::to_string(f))) sentFps = f;  // WVC Phone 0.13+ (older ones ignore it)
    }
    void HandleText(const std::string& t) {
        if (t.rfind("STATE ", 0) == 0) {
            std::wstring st = PhoneW(t.substr(6));
            const size_t us = st.find(L"_screen");
            if (us != std::wstring::npos) st = st.substr(0, us);  // back_screen -> back
            bool changed;
            {
                std::lock_guard<std::mutex> lk(pmx);
                changed = st != state;
                state = st;
            }
            const int src = st == L"back" ? 0 : st == L"front" ? 1 : st == L"screen" ? 2 : -1;
            if (src >= 0) {  // also when switched on the phone itself: WVC follows it
                sentSrc = src;
                wantSrc = src;
            }
            if (src < 0) Clear();  // no picture now: show the card
            if (changed) {
                if (st == L"need_consent")
                    LogW(L"Телефон", L"Телефон: выбран экран телефона — подтвердите на телефоне запрос на запись экрана "
                                     L"(«Начать» / «Разрешить»); до этого картинки нет");
                else
                    LogI(L"Телефон", L"Телефон: источник «" + st + L"»" + (src < 0 ? L" (нет картинки)" : L""));
            }
            if (changed && g_notify) PostMessageW(g_notify, WM_PHONE_STATE, 0, 0);
        } else if (t.rfind("RES ", 0) == 0) {
            const int r = std::atoi(t.c_str() + 4) >= 1080 ? 1 : 0;
            sentRes = r;
            wantRes = r;
            if (resRep.exchange(r) != r && g_notify) PostMessageW(g_notify, WM_PHONE_STATE, 0, 0);
        } else if (t.rfind("NAME ", 0) == 0) {
            std::lock_guard<std::mutex> lk(pmx);
            name = PhoneW(t.substr(5));
        } else if (t.rfind("FPS ", 0) == 0) {
            std::lock_guard<std::mutex> lk(mx);
            info = L"телефон: " + PhoneW(t.substr(4)) + L" к/с";
        } else if (t.rfind("CODEC ", 0) == 0) {
            std::lock_guard<std::mutex> lk(pmx);
            const std::wstring c = t.substr(6) == "h264" ? L"H.264" : L"JPEG";
            if (c != codec) LogI(L"Телефон", L"Телефон: кодек " + c);
            codec = c;
        }
    }
    int UsbPrepare(const std::wstring& prefSerial, std::wstring* model, std::wstring* serialOut, std::wstring* e) {
        const std::atomic<bool>* st = &stop;
        if (AdbExe().empty()) {
            *e = L"Не найден adb.exe: он должен лежать в папке «adb» рядом с WVC.exe — распакуйте WVC.zip целиком.";
            return 0;
        }
        int rc = 0;
        std::vector<AdbDev> devs = AdbDevices(st, &rc);
        if (st->load()) return 0;
        if (rc != 0) {
            *e = rc == -2 ? L"adb не ответил вовремя. Закройте другие программы, которые используют adb (Android Studio, "
                            L"scrcpy), или переподключите кабель."
                          : L"adb не запустился (код " + std::to_wstring(rc) + L"). Переподключите кабель.";
            return 0;
        }
        for (auto& d : devs)
            if (d.state == L"device" && d.model.empty()) d.model = AdbModel(d.serial, st);
        bool changed;
        {
            std::lock_guard<std::mutex> lk(g_adbMx);
            changed = devs.size() != g_usbDevs.size();
            for (size_t i = 0; !changed && i < devs.size(); ++i)
                changed = devs[i].serial != g_usbDevs[i].serial || devs[i].state != g_usbDevs[i].state ||
                          devs[i].model != g_usbDevs[i].model;
            g_usbDevs = devs;
        }
        if (changed) {
            std::wstring t;
            for (const auto& d : devs) t += (t.empty() ? L"" : L"; ") + d.serial + L" (" + d.state + (d.model.empty() ? L"" : L", " + d.model) + L")";
            LogI(L"Телефон", L"Телефоны по USB (adb): " + (t.empty() ? std::wstring(L"нет") : t));
        }
        if (changed && g_notify) PostMessageW(g_notify, WM_PHONE_USBLIST, 0, 0);
        const AdbDev* pick = nullptr;
        for (const auto& d : devs)
            if (d.state == L"device" && d.serial == prefSerial) pick = &d;
        for (const auto& d : devs)
            if (!pick && d.state == L"device" && prefSerial.empty()) pick = &d;
        if (!pick && !prefSerial.empty())
            for (const auto& d : devs)
                if (!pick && d.state == L"device") pick = &d;
        if (!pick) {
            bool unauthorized = false, offline = false, noperm = false;
            for (const auto& d : devs) {
                unauthorized = unauthorized || d.state == L"unauthorized";
                offline = offline || d.state == L"offline";
                noperm = noperm || d.state.rfind(L"no", 0) == 0;
            }
            if (unauthorized)
                *e = L"Подтвердите доступ на телефоне (unauthorized): нажмите на телефоне «Разрешить» в запросе "
                     L"«Разрешить отладку по USB?» (можно отметить «Всегда разрешать с этого компьютера»).";
            else if (offline)
                *e = L"Телефон по USB в состоянии offline: переподключите кабель или выключите и включите Отладку по USB.";
            else if (noperm)
                *e = L"Нет доступа к телефону по USB: переподключите кабель и подтвердите запрос на телефоне.";
            else
                *e = L"Телефон по USB не найден — подключите кабель и включите Отладку по USB.";
            return 0;
        }
        const std::wstring serial = pick->serial;
        *serialOut = serial;
        *model = pick->model.empty() ? std::wstring(L"телефон") : pick->model;
        const std::wstring sa = AdbSerialArg(serial);
        int want = 0;
        std::string out;
        if (AdbRun(L"forward --list", &out, 5000, st) == 0) {
            const std::string ser = PhoneA(serial);
            for (const std::string& line : AdbLines(out)) {
                const std::string tail = " tcp:" + std::to_string(kPhoneTcpPort);
                if (line.rfind(ser + " tcp:", 0) == 0 && line.size() > tail.size() &&
                    line.compare(line.size() - tail.size(), tail.size(), tail) == 0) {
                    want = std::atoi(line.c_str() + ser.size() + 5);
                    break;
                }
            }
        }
        if (st->load()) return 0;
        if (!want) {
            std::lock_guard<std::mutex> lk(g_adbMx);
            auto it = g_adbForwards.find(serial);
            if (it != g_adbForwards.end()) want = it->second;
        }
        if (!want && LocalPortFree(kPhoneTcpPort)) want = kPhoneTcpPort;
        const std::wstring remote = L" tcp:" + std::to_wstring(kPhoneTcpPort);
        int port = 0;
        if (want && AdbRun(sa + L"forward tcp:" + std::to_wstring(want) + remote, &out, 5000, st) == 0) port = want;
        if (!port && !st->load() && AdbRun(sa + L"forward tcp:0" + remote, &out, 5000, st) == 0)
            port = std::atoi(AdbTrim(out).c_str());
        if (st->load()) return 0;
        if (port <= 0 || port > 65535) {
            std::string why = AdbTrim(out);
            if (why.size() > 160) why.resize(160);
            *e = L"adb не смог пробросить порт к телефону" + (why.empty() ? std::wstring() : L" (" + PhoneW(why) + L")") +
                 L". Переподключите кабель.";
            return 0;
        }
        {
            std::lock_guard<std::mutex> lk(g_adbMx);
            g_adbForwards[serial] = port;
        }
        return port;
    }

    void Run() {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        const bool usb = link.rfind(L"usb:", 0) == 0;
        std::wstring e, model, serial;
        SOCKET s = INVALID_SOCKET;
        if (usb) {
            const int port = UsbPrepare(link.substr(4), &model, &serial, &e);
            if (port) {
                {
                    std::lock_guard<std::mutex> lk(pmx);
                    usbModel = model;
                    usbSerial = serial;
                }
                s = TcpConnect(L"127.0.0.1", port, &e, stop);
                if (s == INVALID_SOCKET) e = L"Не удалось подключиться к порту adb (" + e + L"). Переподключите кабель.";
            }
        } else {
            s = TcpConnect(link, kPhoneTcpPort, &e, stop);
        }
        bool gotAny = false;
        if (s != INVALID_SOCKET) {
            std::lock_guard<std::mutex> lk(pmx);
            if (stop) {
                closesocket(s);
                s = INVALID_SOCKET;
            } else {
                sock = s;
                err.clear();
                codec = L"JPEG";
            }
        }
        if (s != INVALID_SOCKET) {
            status = 2;
            // 0.18.1: «подключён» is logged when WVC Phone actually answers (the first packet), not when the adb port
            // accepts — over USB adb accepts the connection even when nothing listens on the phone
            if (g_hideGlare && wantSrc < 2) gateArm = true;
            const int codecMode = wantCodec;
            if (g_h264Avail < 0) {
                H264Decoder probe;
                g_h264Avail = probe.Init() ? 1 : 0;
                if (!g_h264Avail)
                    LogW(L"Телефон", L"Декодер H.264 Windows недоступен — телефон будет передавать JPEG (больше трафика). "
                                     L"В Windows N установите «Media Feature Pack»");
            }
            {  // 0.18.1: the last run crashed inside the Windows H.264 decoder — this run uses JPEG for the phone
                static std::atomic<bool> checked{false};
                if (!checked.exchange(true) && g_lastCrashText.find(L"msmpeg2vdec") != std::wstring::npos) {
                    g_h264CrashSkip = true;
                    LogW(L"Телефон", L"Прошлый запуск WVC упал в декодере H.264 Windows (msmpeg2vdec.dll) — в этот раз "
                                     L"телефон передаёт JPEG. При следующем запуске WVC снова попробует H.264");
                }
            }
            const bool tryH264 = codecMode != 1 && g_h264Avail == 1 && !forceJpeg && !g_h264CrashSkip;
            {  // first the codec, so the phone starts in the right mode
                std::string hello;
                if (tryH264) hello += "CODEC h264\n";
                hello += "FPS " + std::to_string(wantFps.load()) + "\n";  // before SRC: the camera starts at that rate
                hello += SrcCmd(wantSrc, codecMode) + "\n";
                hello += wantRes == 1 ? "RES 1080\n" : "RES 720\n";
                std::lock_guard<std::mutex> lk(pmx);
                send(s, hello.data(), static_cast<int>(hello.size()), 0);
            }
            sentSrc = wantSrc.load();
            sentRes = wantRes.load();
            sentFps = wantFps.load();
            // decoding on its own thread: JPEG = newest frame only; H.264 = every packet in order (drop to the next
            // key frame when it falls behind)
            struct Job {
                bool h264 = false, key = false;
                int rot = 0;
                int64_t pts = 0;
                std::vector<uint8_t> data;
            };
            std::mutex dmx;
            std::condition_variable dcv;
            std::deque<Job> hq;
            Job jpegJob;
            bool haveJpeg = false, decStop = false;
            std::atomic<int> decFrames{0};
            std::atomic<bool> needKey{false};
            std::thread decoder([&]() {
                CoInitializeEx(nullptr, COINIT_MULTITHREADED);
                IWICImagingFactory* df = nullptr;
                CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&df));
                std::unique_ptr<H264Decoder> hd;
                std::vector<uint8_t> px, rotated;
                int badRun = 0;
                for (;;) {
                    Job job;
                    bool more = false;
                    {
                        std::unique_lock<std::mutex> lk(dmx);
                        dcv.wait(lk, [&] { return decStop || haveJpeg || !hq.empty(); });
                        if (decStop) break;
                        if (!hq.empty()) {
                            job = std::move(hq.front());
                            hq.pop_front();
                            more = !hq.empty();
                        } else {
                            job = std::move(jpegJob);
                            haveJpeg = false;
                        }
                    }
                    int fw = 0, fh = 0;
                    if (!job.h264) {
                        if (DecodeJpeg(df, job.data.data(), job.data.size(), job.rot, px, &fw, &fh)) {
                            Publish(px.data(), fw, fh);
                            ++decFrames;
                        }
                        continue;
                    }
                    if (!hd) {
                        hd.reset(new H264Decoder());
                        if (!hd->Init()) {
                            forceJpeg = true;  // reconnect in JPEG
                            std::lock_guard<std::mutex> lk(pmx);
                            if (sock != INVALID_SOCKET) shutdown(sock, SD_BOTH);
                            break;
                        }
                    }
                    const bool pic = hd->Decode(job.data.data(), job.data.size(), job.pts, &px, &fw, &fh, !more);
                    if (pic) {
                        badRun = 0;
                        if (job.rot & 3) {
                            int rw = 0, rh = 0;
                            RotateBgra(px, fw, fh, job.rot, rotated, &rw, &rh);
                            Publish(rotated.data(), rw, rh);
                        } else {
                            Publish(px.data(), fw, fh);
                        }
                        ++decFrames;
                    } else if (hd->broken || (hd->errors > 0 && ++badRun > 90)) {  // a fault / ~3 s of errors: JPEG
                        if (!hd->broken)
                            LogW(L"Телефон", L"Декодер H.264: ~3 с подряд только ошибки — телефон переключается на JPEG");
                        forceJpeg = true;
                        std::lock_guard<std::mutex> lk(pmx);
                        if (sock != INVALID_SOCKET) shutdown(sock, SD_BOTH);
                        break;
                    }
                }
                SafeRelease(df);
                CoUninitialize();
            });
            std::vector<uint8_t> payload;
            int frames = 0;
            uint64_t bytes = 0;
            ULONGLONG t0 = GetTickCount64();
            e = L"связь прервалась";
            while (!stop) {
                uint8_t hdr[8];
                if (!RecvAll(s, hdr, 8)) break;
                if (!gotAny) {
                    gotAny = true;
                    notRunningRuns = 0;
                    std::wstring nm;
                    {
                        std::lock_guard<std::mutex> lk(pmx);
                        nm = usb ? usbModel : name;
                    }
                    LogI(L"Телефон", L"Телефон подключён: " + (usb ? L"USB, " + serial : L"Wi-Fi, " + link) +
                                         (nm.empty() ? L"" : L" («" + nm + L"»)"));
                }
                const uint32_t len = static_cast<uint32_t>(hdr[4]) | (static_cast<uint32_t>(hdr[5]) << 8) |
                                     (static_cast<uint32_t>(hdr[6]) << 16) | (static_cast<uint32_t>(hdr[7]) << 24);
                bytes += 8 + len;
                if (std::memcmp(hdr, "WVCF", 4) == 0) {
                    uint8_t ext[5];
                    if (len > (16u << 20) || !RecvAll(s, ext, 5)) break;
                    payload.resize(len);
                    if (len && !RecvAll(s, payload.data(), static_cast<int>(len))) break;
                    {
                        std::lock_guard<std::mutex> lk(dmx);
                        jpegJob.h264 = false;
                        jpegJob.rot = ext[4] & 3;
                        jpegJob.data.swap(payload);
                        haveJpeg = true;
                    }
                    dcv.notify_one();
                    ++frames;
                    std::lock_guard<std::mutex> lk(pmx);
                    codec = L"JPEG";
                } else if (std::memcmp(hdr, "WVCH", 4) == 0) {
                    // flags u8 (1 config, 2 key), rot u8, width u16, height u16, pts u64 (µs), Annex-B data
                    uint8_t ext[14];
                    if (len > (16u << 20) || !RecvAll(s, ext, 14)) break;
                    Job j;
                    j.h264 = true;
                    j.key = (ext[0] & 3) != 0;
                    j.rot = ext[1] & 3;
                    uint64_t pts = 0;
                    for (int b = 0; b < 8; ++b) pts |= static_cast<uint64_t>(ext[6 + b]) << (8 * b);
                    j.pts = static_cast<int64_t>(pts) * 10;
                    j.data.resize(len);
                    if (len && !RecvAll(s, j.data.data(), static_cast<int>(len))) break;
                    bool askKey = false;
                    {
                        std::lock_guard<std::mutex> lk(dmx);
                        if (needKey && !j.key) {
                            // dropping until the next key frame
                        } else {
                            needKey = false;
                            if (hq.size() > 8) {  // the decoder is behind (~0.15–0.3 s): drop to the next key frame
                                hq.clear();
                                needKey = !j.key;
                                askKey = !j.key;
                                if (j.key) hq.push_back(std::move(j));
                            } else {
                                hq.push_back(std::move(j));
                            }
                        }
                    }
                    if (askKey) SendLine("KEY");
                    dcv.notify_one();
                    if (!(ext[0] & 1)) ++frames;
                    std::lock_guard<std::mutex> lk(pmx);
                    codec = L"H.264";
                } else if (std::memcmp(hdr, "WVCS", 4) == 0) {
                    if (len > 4096) break;
                    std::string t(len, '\0');
                    if (len && !RecvAll(s, &t[0], static_cast<int>(len))) break;
                    while (!t.empty() && (t.back() == '\n' || t.back() == '\r')) t.pop_back();
                    HandleText(t);
                } else {
                    e = L"неизвестный ответ (это точно WVC Phone?)";
                    break;
                }
                const ULONGLONG now = GetTickCount64();
                if (now - t0 >= 1000) {
                    recvFpsX10 = static_cast<int>(frames * 10000 / (now - t0));
                    decFpsX10 = static_cast<int>(decFrames.exchange(0) * 10000 / (now - t0));
                    kbps = static_cast<int>(bytes * 8 / (now - t0));
                    frames = 0;
                    bytes = 0;
                    t0 = now;
                }
            }
            {
                std::lock_guard<std::mutex> lk(dmx);
                decStop = true;
            }
            dcv.notify_one();
            decoder.join();
        }
        {
            std::lock_guard<std::mutex> lk(pmx);
            if (s != INVALID_SOCKET && sock == s) {
                closesocket(s);
                sock = INVALID_SOCKET;
            }
            state.clear();
        }
        if (usb && !stop && s != INVALID_SOCKET) {
            if (!gotAny) {
                // 0.18.1: the adb port accepted but WVC Phone did not answer. Find out why (once per 15 s) and open
                // the app no more often than every 15 s; the message says what to do on the phone.
                ++notRunningRuns;
                const ULONGLONG nowL = GetTickCount64();
                if (launchAt == 0 || nowL - launchAt > 15000) {
                    launchAt = nowL;
                    std::string diag;
                    AdbRun(AdbSerialArg(serial) +
                               L"shell \"pidof com.wvc.phone; echo WAKE; dumpsys power | grep -m1 mWakefulness=\"",
                           &diag, 6000, &stop);
                    const size_t wk = diag.find("WAKE");
                    const std::string pidPart = wk == std::string::npos ? diag : diag.substr(0, wk);
                    const bool running = pidPart.find_first_of("0123456789") != std::string::npos;
                    const bool asleep = diag.find("Asleep") != std::string::npos || diag.find("Dozing") != std::string::npos;
                    if (asleep)
                        phoneHint = L"экран телефона выключен или заблокирован — разблокируйте телефон: WVC Phone "
                                    L"начинает передачу, когда он открыт";
                    else if (running)
                        phoneHint = L"WVC Phone запущен, но не отвечает — откройте его на экране телефона (оно должно "
                                    L"быть на переднем плане) и разрешите камеру, если телефон спросит";
                    else
                        phoneHint = L"WVC Phone не запущен — открываю его на телефоне; если не открылось за 15 с, "
                                    L"откройте WVC Phone вручную";
                    AdbRun(AdbSerialArg(serial) + L"shell am start -n " + kPhoneActivity, nullptr, 8000, &stop);
                }
                e = L"Телефон «" + model + L"» подключён по USB: " + phoneHint + L".";
            } else if (e == L"связь прервалась") {
                e = L"Связь с телефоном по USB прервалась (кабель отключён или WVC Phone закрыт).";
            } else {
                e = L"Ошибка связи по USB: " + e + L".";
            }
        }
        if (forceJpeg && !stop) e = L"H.264 не декодируется на этом компьютере — переключаюсь на JPEG.";
        {
            std::lock_guard<std::mutex> lk(pmx);
            if (!stop) err = e;
        }
        if (!stop) {
            const std::wstring where = usb ? L"USB" : L"Wi-Fi " + link;
            if (gotAny) LogW(L"Телефон", L"Телефон (" + where + L") отключился" + (e.empty() ? L"" : L": " + e) + L" — переподключаюсь");
            else LogW(L"Телефон", L"Телефон (" + where + L") не подключён" + (e.empty() ? L"" : L": " + e) + L" — повторю через 3 с");
        } else if (gotAny) {
            LogI(L"Телефон", L"Телефон отключён (" + (usb ? std::wstring(L"USB") : L"Wi-Fi " + link) + L")");
        }
        Clear();
        recvFpsX10 = 0;
        decFpsX10 = 0;
        kbps = 0;
        if (!stop) {
            failedAt = GetTickCount64();
            status = 3;
            if (g_notify) PostMessageW(g_notify, WM_PHONE_STATE, 0, 0);
        }
        CoUninitialize();
    }
};

// ---------------------------------------------------------------------------
// Pool
// ---------------------------------------------------------------------------
std::mutex g_inMx;
std::map<std::wstring, std::shared_ptr<Input>> g_inputs;

std::wstring PhoneLinkOf(const Item& it) {
    return it.phoneConn == 1 ? L"usb:" + it.phoneSerial : Trim(it.phoneIp);
}
}  // namespace

std::wstring InputKeyOf(const Item& it) {
    switch (it.type) {
    case IT_WEBCAM: return it.camLink.empty() ? L"" : L"cam|" + it.camLink;
    case IT_PHONE: {
        const std::wstring l = PhoneLinkOf(it);
        return l.empty() ? L"" : L"phone|" + l;
    }
    case IT_MEDIA: {
        if (it.media.empty()) return L"";
        std::wstring k = L"media|" + std::to_wstring(kImageSecs[std::clamp(it.imageSec, 0, 4)]);
        for (const auto& f : it.media) k += L"|" + f;
        return k;
    }
    default: return L"";
    }
}

std::shared_ptr<Input> GetInput(const std::wstring& key) {
    if (key.empty()) return nullptr;
    std::lock_guard<std::mutex> lk(g_inMx);
    auto it = g_inputs.find(key);
    return it == g_inputs.end() ? nullptr : it->second;
}

static std::shared_ptr<Input> CreateInput(const Item& it, const std::wstring& key) {
    std::shared_ptr<Input> in;
    if (it.type == IT_WEBCAM) {
        auto w = std::make_shared<WebcamInput>();
        w->link = it.camLink;
        CamCtlGet(it.camLink);  // load the remembered picture settings before the thread starts
        CamBadLoad(it.camLink);  // 0.18.2: modes that failed on this camera model
        in = w;
    } else if (it.type == IT_MEDIA) {
        auto m = std::make_shared<MediaInput>();
        m->files = it.media;
        m->seconds = kImageSecs[std::clamp(it.imageSec, 0, 4)];
        in = m;
    } else if (it.type == IT_PHONE) {
        auto p = std::make_shared<PhoneInput>();
        p->link = PhoneLinkOf(it);
        p->wantSrc = it.phoneSrc;
        p->wantRes = it.phoneRes;
        p->wantCodec = it.phoneCodec;
        p->wantFps = g_outFps >= 50 ? 60 : 30;
        in = p;
    }
    if (in) in->key = key;
    return in;
}

int PhoneUserState(const std::wstring& key) {
    std::lock_guard<std::mutex> lk(g_phoneUserMx);
    auto it = g_phoneUser.find(key);
    return it == g_phoneUser.end() ? 0 : it->second;
}

void PhoneUserConnect(const std::wstring& key, int v) {
    std::lock_guard<std::mutex> lk(g_phoneUserMx);
    if (v == 0)
        g_phoneUser.erase(key);
    else
        g_phoneUser[key] = v;
}

// 0.18.2: an input that is no longer needed is stopped on a thread of its own — the UI thread never joins a capture
// thread (in 0.18.1 a webcam thread wedged inside the driver hung the window for good: InputsSync → Halt → join)
namespace {
struct Reaping {
    std::wstring who;
    ULONGLONG t0 = 0;
    std::shared_ptr<std::atomic<bool>> done;
    bool warned = false;
};
std::mutex g_reapMx;
std::vector<Reaping> g_reaping;

std::wstring InputWho(const std::shared_ptr<Input>& in) {
    if (auto* wc = dynamic_cast<WebcamInput*>(in.get())) return L"Камера " + wc->Who();
    return L"Источник «" + in->key.substr(0, 60) + L"»";
}

void ReapAsync(const std::shared_ptr<Input>& in) {
    in->stop = true;
    if (auto* wc = dynamic_cast<WebcamInput*>(in.get())) wc->Kick(false);  // a worker thread shuts the device down
    auto done = std::make_shared<std::atomic<bool>>(false);
    {
        std::lock_guard<std::mutex> lk(g_reapMx);
        for (auto it = g_reaping.begin(); it != g_reaping.end();)
            it = *it->done ? g_reaping.erase(it) : it + 1;
        g_reaping.push_back(Reaping{InputWho(in), GetTickCount64(), done, false});
    }
    std::thread([in, done] {
        in->Halt();  // join: here, not on the UI thread
        *done = true;
    }).detach();
}

// UI tick: a stop that takes long is said once (the window does not wait for it)
void ReapCheck() {
    std::vector<std::wstring> slow;
    {
        std::lock_guard<std::mutex> lk(g_reapMx);
        const ULONGLONG now = GetTickCount64();
        for (auto& r : g_reaping)
            if (!*r.done && !r.warned && now - r.t0 > 5000) {
                r.warned = true;
                slow.push_back(r.who);
            }
    }
    for (const auto& w : slow)
        LogW(L"Веб-камера", w + L" не закрывается уже 5 с (драйвер не возвращает управление). Окно WVC её не ждёт; "
                                L"если камера не откроется снова — переподключите её USB-кабель или перезапустите WVC");
}
}  // namespace

void InputsSync() {
    if (g_quitting) return;
    Project p = ProjSnapshot();
    const bool live = g_streaming;
    const bool preview = g_uiVisible && p.liveWhenStopped;
    g_hideGlare = p.hideStartGlare;
    struct Want {
        const Item* item;
        int prio;
    };
    std::map<std::wstring, Want> want;
    auto add = [&](const Item& it, int prio) {
        const std::wstring k = InputKeyOf(it);
        if (k.empty()) return;
        auto f = want.find(k);
        if (f == want.end() || f->second.prio > prio) want[k] = Want{&it, prio};
    };
    Item solo;
    const int soloUid = g_soloUid;
    if (soloUid) {
        std::lock_guard<std::mutex> lk(g_soloMx);
        solo = g_soloItem;
    }
    if (soloUid) add(solo, 0);
    const int n = static_cast<int>(p.scenes.size());
    if (n > 0) {
        const Scene& cur = p.scenes[static_cast<size_t>(std::clamp(p.cur, 0, n - 1))];
        if (live || preview)
            for (const auto& it : cur.items)
                if (it.visible) add(it, 1);
        // «Следующий» is opened in advance (also while on air in the tray), so the switch has a picture at once
        if ((preview || live) && p.next >= 0 && p.next < n)
            for (const auto& it : p.scenes[static_cast<size_t>(p.next)].items)
                if (it.visible) add(it, 2);
        if (p.keepCamOn)
            for (const auto& sc : p.scenes)
                for (const auto& it : sc.items)
                    if (it.type == IT_WEBCAM) add(it, 3);
        // phones the user connected by hand
        for (const auto& sc : p.scenes)
            for (const auto& it : sc.items)
                if (it.type == IT_PHONE && PhoneUserState(InputKeyOf(it)) == 1) add(it, 4);
    }
    // a phone the user disconnected stays off until «Подключить» / «Старт»
    for (auto it = want.begin(); it != want.end();) {
        if (it->first.rfind(L"phone|", 0) == 0 && PhoneUserState(it->first) == -1)
            it = want.erase(it);
        else
            ++it;
    }
    const ULONGLONG now = GetTickCount64();
    std::vector<std::shared_ptr<Input>> toStop;
    std::vector<std::shared_ptr<Input>> toStart;
    std::vector<std::shared_ptr<Input>> phoneRestart;
    {
        std::lock_guard<std::mutex> lk(g_inMx);
        for (auto& kv : want) {
            auto f = g_inputs.find(kv.first);
            if (f == g_inputs.end()) {
                auto in = CreateInput(*kv.second.item, kv.first);
                if (in) {
                    in->lastWanted = now;
                    g_inputs[kv.first] = in;
                    toStart.push_back(in);
                }
                continue;
            }
            auto& in = f->second;
            in->lastWanted = now;
            if (auto* ph = dynamic_cast<PhoneInput*>(in.get())) {
                const Item& it = *kv.second.item;
                ph->wantSrc = it.phoneSrc;
                ph->wantRes = it.phoneRes;
                ph->wantFps = p.out.fps >= 50 ? 60 : 30;
                if (ph->wantCodec != it.phoneCodec) {  // a new transfer mode needs a new connection
                    ph->wantCodec = it.phoneCodec;
                    ph->forceJpeg = false;
                    phoneRestart.push_back(in);  // the socket is closed first, so this join is short
                    in->status = 3;
                    in->failedAt = 0;
                    continue;
                }
            }
        }
        for (auto it = g_inputs.begin(); it != g_inputs.end();) {
            if (now - it->second->lastWanted > 1500) {  // a short grace period (transitions, scene switches)
                toStop.push_back(it->second);
                it = g_inputs.erase(it);
            } else {
                ++it;
            }
        }
    }
    for (auto& in : toStop) ReapAsync(in);  // 0.18.2: never joined on the UI thread
    for (auto& in : phoneRestart) in->Halt();  // a phone (not a camera driver): the socket is closed, the thread ends
    for (auto& in : toStart) in->Start();
    ReapCheck();
    // retry failed inputs every 3 s; push phone settings
    std::vector<std::shared_ptr<Input>> all;
    {
        std::lock_guard<std::mutex> lk(g_inMx);
        for (auto& kv : g_inputs) all.push_back(kv.second);
    }
    std::vector<std::shared_ptr<Input>> abandon;
    for (auto& in : all) {
        // a camera taken over by another app may stop sending frames without any error: wake it up
        if (auto* wc = dynamic_cast<WebcamInput*>(in.get())) {
            const ULONGLONG t0 = wc->sessionAt, now2 = GetTickCount64(), lf = wc->lastFrameAt;
            const ULONGLONG since = (std::max)(t0, lf);
            if (t0 && (in->status == 1 || in->status == 2) && now2 > since + 5000) {
                LogMsg(L"Веб-камера: 5 с без кадров — переоткрываю");
                wc->sessionAt = 0;  // once per session
                wc->Kick(true);     // 0.18.2: Shutdown on a worker thread
            }
            // 0.18.2: one Media Foundation / driver call that does not return (0.18.1: the thread stayed inside the
            // camera after a mode change and the window hung on it later): 8 s → shut the device down (that makes most
            // calls return), 20 s → leave the thread behind and open the camera anew with a new one
            const wchar_t* st = wc->step;
            const ULONGLONG sa = wc->stepAt;
            if (wc->running && !wc->abandoned && st && sa && now2 > sa + 8000 && !wc->stepKicked.exchange(true)) {
                LogW(L"Веб-камера", L"Камера " + wc->Who() + L": «" + st + L"» не завершается " +
                                       std::to_wstring((now2 - sa) / 1000) + L" с — закрываю устройство, чтобы освободить поток");
                wc->Kick(true);
            }
            if (wc->running && !wc->abandoned && st && sa && now2 > sa + 20000) {
                wc->abandoned = true;
                LogE(L"Веб-камера", L"Камера " + wc->Who() + L" зависла в драйвере: «" + st + L"» не возвращается " +
                                       std::to_wstring((now2 - sa) / 1000) +
                                       L" с даже после закрытия устройства. WVC оставляет этот поток и открывает камеру заново "
                                       L"(окно не ждёт). Если картинки нет — переподключите USB-кабель камеры или перезапустите WVC");
                abandon.push_back(in);
                continue;
            }
        }
        // 0.18.2: restarted only when its thread has really ended (the join is then instant)
        if (in->status == 3 && !in->running && GetTickCount64() - in->failedAt >= 3000) {
            in->Halt();
            in->Start();
        } else if (in->status == 0 && !in->running && !in->th.joinable()) {
            in->Start();
        }
        if (auto* ph = dynamic_cast<PhoneInput*>(in.get())) ph->SyncWanted();
    }
    if (!abandon.empty()) {
        {
            std::lock_guard<std::mutex> lk(g_inMx);
            for (auto& in : abandon) {
                auto f = g_inputs.find(in->key);
                if (f != g_inputs.end() && f->second == in) g_inputs.erase(f);  // the next tick makes a new one
            }
        }
        for (auto& in : abandon) ReapAsync(in);
    }
}

// 0.18.1: a USB camera plugged into another port gets another symbolic link (the instance id in it changes:
// 7&5f735a0&0 / 7&18b0e645&1 / 7&2b6a96ea&0 …). A saved link that is not in the system any more is moved to the
// same camera (vid/pid + interface + name; with several identical cameras the first one no other source uses).
static std::wstring LinkIdPart(const std::wstring& link, const wchar_t* tag) {  // "vid_1b3f", "pid_1167", "mi_00"
    std::wstring l = link;
    for (auto& ch : l) ch = static_cast<wchar_t>(towlower(ch));
    const size_t p = l.find(tag);
    if (p == std::wstring::npos) return L"";
    size_t e = p;
    while (e < l.size() && l[e] != L'&' && l[e] != L'#' && l[e] != L'\\') ++e;
    return l.substr(p, e - p);
}

bool CamRelinkCheck(const std::vector<CamDevice>& cams) {  // 0.18.2: the list comes from the caller (worker thread)
    if (g_quitting) return false;
    Project p = ProjSnapshot();
    auto present = [&](const std::wstring& l) {
        for (const auto& c : cams)
            if (_wcsicmp(c.link.c_str(), l.c_str()) == 0) return true;
        return false;
    };
    // links of sources that are fine now = taken
    std::vector<std::wstring> taken;
    std::vector<std::pair<std::wstring, std::wstring>> stale;  // old link, name
    for (const auto& sc : p.scenes)
        for (const auto& it : sc.items) {
            if (it.type != IT_WEBCAM || it.camLink.empty()) continue;
            if (present(it.camLink)) taken.push_back(it.camLink);
            else {
                bool dup = false;
                for (const auto& x : stale) dup = dup || _wcsicmp(x.first.c_str(), it.camLink.c_str()) == 0;
                if (!dup) stale.push_back({it.camLink, it.camName});
            }
        }
    if (stale.empty()) return false;
    std::map<std::wstring, std::wstring> moveTo;  // old -> new
    for (const auto& st : stale) {
        const std::wstring vid = LinkIdPart(st.first, L"vid_"), pid = LinkIdPart(st.first, L"pid_"),
                           mi = LinkIdPart(st.first, L"mi_");
        const CamDevice* pick = nullptr;
        for (int pass = 0; pass < 2 && !pick; ++pass) {  // pass 0: a camera no source uses; pass 1: any
            for (const auto& c : cams) {
                bool idOk;
                if (!vid.empty() && !pid.empty())
                    idOk = LinkIdPart(c.link, L"vid_") == vid && LinkIdPart(c.link, L"pid_") == pid &&
                           LinkIdPart(c.link, L"mi_") == mi;
                else
                    idOk = false;  // not a USB link: only the name can tell (below, when it is unique)
                const bool nameOk = st.second.empty() || _wcsicmp(c.name.c_str(), st.second.c_str()) == 0;
                if (!idOk || !nameOk) continue;
                bool used = false;
                for (const auto& t : taken) used = used || _wcsicmp(t.c_str(), c.link.c_str()) == 0;
                if (pass == 0 && used) continue;
                pick = &c;
                break;
            }
        }
        if (!pick && LinkIdPart(st.first, L"vid_").empty() && !st.second.empty()) {
            int same = 0;
            for (const auto& c : cams)
                if (_wcsicmp(c.name.c_str(), st.second.c_str()) == 0) {
                    ++same;
                    pick = &c;
                }
            if (same != 1) pick = nullptr;
        }
        if (!pick) continue;
        moveTo[st.first] = pick->link;
        taken.push_back(pick->link);
        // the camera's own settings (mode, exposure …) follow it, unless the new link already has some
        {
            const std::wstring newSec = CamCtlSec(pick->link);
            if (!g_ini.HasSection(newSec)) CamCtlSet(pick->link, CamCtlGet(st.first));
        }
        LogI(L"Веб-камера", L"Камера «" + (st.second.empty() ? pick->name : st.second) +
                               L"» переехала на другой USB-порт — источник переключён на неё (новый адрес " +
                               pick->link.substr(0, 60) + L"…)");
    }
    if (moveTo.empty()) return false;
    ProjEdit([&](Project& pr) {
        for (auto& sc : pr.scenes)
            for (auto& it : sc.items) {
                if (it.type != IT_WEBCAM) continue;
                for (const auto& kv : moveTo)
                    if (_wcsicmp(kv.first.c_str(), it.camLink.c_str()) == 0) {
                        it.camLink = kv.second;
                        break;
                    }
            }
    });
    SaveProject();
    return true;
}

void WebcamRestart(const std::wstring& link) {
    if (auto in = GetInput(L"cam|" + link)) {
        if (auto* wc = dynamic_cast<WebcamInput*>(in.get())) {
            if (in->status == 3) in->failedAt = 0;  // failed: the next tick starts it again
            else wc->Kick(true);                     // 0.18.2: the device is shut down on a worker thread
        }
    }
}

void InputsShutdown() {
    std::vector<std::shared_ptr<Input>> all;
    {
        std::lock_guard<std::mutex> lk(g_inMx);
        for (auto& kv : g_inputs) all.push_back(kv.second);
        g_inputs.clear();
    }
    for (auto& in : all) in->stop = true;
    for (auto& in : all) in->Halt();
}

void MediaNextAll(const std::wstring& key) {
    std::lock_guard<std::mutex> lk(g_inMx);
    for (auto& kv : g_inputs)
        if (auto* m = dynamic_cast<MediaInput*>(kv.second.get()))
            if (key.empty() || kv.first == key) m->skip = true;
}

std::wstring MediaNowName(const std::wstring& key) {
    auto in = GetInput(key);
    if (auto* m = dynamic_cast<MediaInput*>(in.get())) {
        std::lock_guard<std::mutex> lk(m->nameMx);
        return m->now;
    }
    return L"";
}

PhoneInfo PhoneInfoFor(const std::wstring& key) {
    PhoneInfo pi;
    auto in = GetInput(key);
    auto* ph = dynamic_cast<PhoneInput*>(in.get());
    if (!ph) return pi;
    pi.exists = true;
    pi.status = ph->status;
    {
        std::lock_guard<std::mutex> lk(ph->pmx);
        pi.name = ph->name;
        pi.state = ph->state;
        pi.err = ph->err;
        pi.usbModel = ph->usbModel;
        pi.codec = ph->codec;
    }
    pi.recvFpsX10 = ph->recvFpsX10;
    pi.decFpsX10 = ph->decFpsX10;
    pi.kbps = ph->kbps;
    pi.res = ph->resRep;
    if (auto f = ph->Latest()) {
        pi.w = f->w;
        pi.h = f->h;
    }
    return pi;
}

InputStats InputStatsFor(const std::wstring& key) {
    InputStats st;
    auto in = GetInput(key);
    if (!in) return st;
    st.exists = true;
    st.status = in->status;
    st.fpsX10 = in->FpsX10();
    st.measuring = in->FpsMeasuring();
    if (auto f = in->Latest()) {
        st.w = f->w;
        st.h = f->h;
    }
    std::lock_guard<std::mutex> lk(in->mx);
    st.info = in->info;
    return st;
}

std::wstring InputMessage(const Item& it) {
    const std::wstring key = InputKeyOf(it);
    auto in = GetInput(key);
    const int st = in ? in->status.load() : 0;
    if (in && in->gating && (it.type == IT_WEBCAM || it.type == IT_PHONE)) return L" ";  // exposure settling: dark
    switch (it.type) {
    case IT_WEBCAM:
        if (it.camLink.empty()) return L"Веб-камера не выбрана";
        return st == 3 ? L"Веб-камера недоступна" : L"Включаю веб-камеру…";
    case IT_MEDIA:
        if (it.media.empty()) return L"Список медиафайлов пуст";
        return st == 3 ? L"Не удалось открыть файлы" : L"Открываю файл…";
    case IT_PHONE: {
        const bool usb = it.phoneConn == 1;
        if (!usb && Trim(it.phoneIp).empty()) return L"Телефон не выбран";
        if (!in) return PhoneUserState(key) == -1 ? L"Телефон отключён" : usb ? L"Телефон по USB" : L"Телефон";
        if (st == 1) return usb ? L"Подключаюсь к телефону по USB…" : L"Подключаюсь к телефону…";
        if (st == 2) {
            const PhoneInfo pi = PhoneInfoFor(key);
            return pi.state == L"need_consent" ? L"Подтвердите на телефоне запрос на запись экрана" : L"Телефон подключён, жду картинку…";
        }
        return usb ? L"Телефон по USB не подключён" : L"Телефон не подключён";
    }
    default: return L"Нет картинки";
    }
}

const wchar_t* PhoneStateName(const std::wstring& st) {
    if (st == L"back") return L"задняя камера";
    if (st == L"front") return L"передняя камера";
    if (st == L"screen") return L"экран телефона";
    if (st == L"need_consent") return L"подтвердите на телефоне запрос на запись экрана";
    if (st == L"camera_error") return L"камера недоступна";
    if (st == L"no_camera_permission") return L"нет разрешения на камеру";
    if (st == L"need_activity") return L"откройте WVC Phone на телефоне";
    return L"…";
}

// ---------------------------------------------------------------------------
// Discovery (UDP) and the USB list
// ---------------------------------------------------------------------------
static void PhoneDiscoverThread(HWND notify) {
    std::vector<PhoneFound> found;
    SOCKET u = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (u != INVALID_SOCKET) {
        BOOL yes = TRUE;
        setsockopt(u, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<const char*>(&yes), sizeof(yes));
        sockaddr_in me{};
        me.sin_family = AF_INET;
        bind(u, reinterpret_cast<sockaddr*>(&me), sizeof(me));
        std::vector<uint32_t> targets{0xFFFFFFFFu};
        ULONG size = 32 * 1024;
        std::vector<uint8_t> abuf(size);
        auto* aa = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(abuf.data());
        ULONG rc = GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER,
                                        nullptr, aa, &size);
        if (rc == ERROR_BUFFER_OVERFLOW) {
            abuf.resize(size);
            aa = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(abuf.data());
            rc = GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER,
                                      nullptr, aa, &size);
        }
        if (rc == NO_ERROR) {
            for (auto* a = aa; a; a = a->Next) {
                if (a->OperStatus != IfOperStatusUp || a->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;
                for (auto* ua = a->FirstUnicastAddress; ua; ua = ua->Next) {
                    if (!ua->Address.lpSockaddr || ua->Address.lpSockaddr->sa_family != AF_INET) continue;
                    const UINT8 pl = ua->OnLinkPrefixLength;
                    if (pl == 0 || pl >= 31) continue;
                    const uint32_t ipv4 = ntohl(reinterpret_cast<sockaddr_in*>(ua->Address.lpSockaddr)->sin_addr.s_addr);
                    const uint32_t mask = ~((1u << (32 - pl)) - 1u);
                    const uint32_t bc = ipv4 | ~mask;
                    if (std::find(targets.begin(), targets.end(), bc) == targets.end()) targets.push_back(bc);
                }
            }
        }
        const ULONGLONG t0 = GetTickCount64();
        int sentRounds = 0;
        while (GetTickCount64() - t0 < 2000) {
            if (sentRounds < 3 && GetTickCount64() - t0 >= static_cast<ULONGLONG>(sentRounds) * 500) {
                for (uint32_t t : targets) {
                    sockaddr_in to{};
                    to.sin_family = AF_INET;
                    to.sin_port = htons(kPhoneDiscPort);
                    to.sin_addr.s_addr = htonl(t);
                    sendto(u, "WVCP?", 5, 0, reinterpret_cast<sockaddr*>(&to), sizeof(to));
                }
                ++sentRounds;
            }
            fd_set r;
            FD_ZERO(&r);
            FD_SET(u, &r);
            timeval tv{0, 100000};
            if (select(0, &r, nullptr, nullptr, &tv) <= 0) continue;
            char buf[300];
            sockaddr_in from{};
            int fl = sizeof(from);
            const int n = recvfrom(u, buf, sizeof(buf) - 1, 0, reinterpret_cast<sockaddr*>(&from), &fl);
            if (n < 5 || std::memcmp(buf, "WVCP!", 5) != 0) continue;
            char ipText[64] = {};
            inet_ntop(AF_INET, &from.sin_addr, ipText, sizeof(ipText));
            PhoneFound pf;
            pf.name = PhoneW(std::string(buf + 5, buf + n));
            if (pf.name.empty()) pf.name = L"Телефон";
            pf.ip = PhoneW(ipText);
            bool dup = false;
            for (const auto& x : found) dup = dup || x.ip == pf.ip;
            if (!dup) found.push_back(pf);
        }
        closesocket(u);
    }
    {
        std::lock_guard<std::mutex> lk(g_foundMx);
        g_found = found;
    }
    g_phoneSearching = false;
    if (notify) PostMessageW(notify, WM_PHONE_FOUND, found.size(), 0);
}

void PhoneDiscover(HWND notify) {
    if (!g_wsaOk || g_phoneSearching.exchange(true)) return;
    std::thread(PhoneDiscoverThread, notify).detach();
}

std::vector<PhoneFound> PhoneFoundList() {
    std::lock_guard<std::mutex> lk(g_foundMx);
    return g_found;
}

static void PhoneUsbListThread(HWND notify) {
    int rc = 0;
    std::vector<AdbDev> devs = AdbDevices(nullptr, &rc);
    for (auto& d : devs)
        if (d.state == L"device" && d.model.empty()) d.model = AdbModel(d.serial, nullptr);
    if (rc == 0) {
        std::lock_guard<std::mutex> lk(g_adbMx);
        g_usbDevs = devs;
    }
    g_usbListing = false;
    if (notify) PostMessageW(notify, WM_PHONE_USBLIST, rc == 0 ? 1 : rc == -1 ? 2 : 3, 0);
}

void PhoneUsbList(HWND notify) {
    if (g_usbListing.exchange(true)) return;
    std::thread(PhoneUsbListThread, notify).detach();
}

std::vector<AdbDev> UsbDevices() {
    std::lock_guard<std::mutex> lk(g_adbMx);
    return g_usbDevs;
}

void AdbShutdown() {
    std::vector<std::wstring> serials;
    {
        std::lock_guard<std::mutex> lk(g_adbMx);
        for (auto& kv : g_adbForwards) serials.push_back(kv.first);
    }
    for (auto& s : serials) AdbRemoveForward(s, false);
    if (g_adbStartedServer) AdbRun(L"kill-server", nullptr, 3000, nullptr);
}
