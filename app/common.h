// WVC 0.18.2 — лёгкая виртуальная камера в стиле OBS: сцены, любое число источников, размещение мышью.
// Общие объявления для всех файлов приложения.
#pragma once

#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <windows.h>
#include <shellapi.h>
#include <commctrl.h>
#include <commdlg.h>
#include <shlobj.h>
#include <dwmapi.h>
#include <uxtheme.h>
#include <objbase.h>
#include <wincodec.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <mftransform.h>
#include <strmif.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <cwctype>
#include <deque>
#include <functional>
#include <initializer_list>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#define WVC_VERSION L"0.18.2"
#define WVC_VERSION_NUM 18  // minor number, for the update check
#define WVC_VERSION_PATCH 2  // 0.18.1+: fix number (0.18 and older clients read «0.18.x» as 0.18)
// 0.18: the camera DLL did not change in 0.18 — WVC expects WVCCam.dll 0.17 (no camera reinstall needed)
#define WVC_DLL_VERSION L"0.17"

template <class T> static inline void SafeRelease(T*& p) {
    if (p) {
        p->Release();
        p = nullptr;
    }
}

// ---------------------------------------------------------------------------
// util.cpp
// ---------------------------------------------------------------------------
std::string ToUtf8(const std::wstring& w);
std::wstring FromUtf8(const std::string& s);
std::wstring ExePath();
std::wstring ExeDir();
std::wstring IniPath();
std::wstring FileNameOf(const std::wstring& path);
std::wstring LowerExt(const std::wstring& f);
bool IsVideoFile(const std::wstring& f);
std::wstring Trim(const std::wstring& s);

// log.cpp: ring buffer of recent events + wvc.log next to the exe (rotated at ~1 MB).
// 0.17: every line has a level and a module («[Камера]», «[Веб-камера]», «[Звук]» …); the same line repeated within
// 10 s is folded into «… повторилось N раз за 10 с». «Подробно» is written only when switched on in the log window.
enum LogLevel { LV_ERR = 0, LV_WARN = 1, LV_INFO = 2, LV_DEBUG = 3 };
extern std::atomic<bool> g_logVerbose;
void LogAt(int level, const wchar_t* module, const std::wstring& m);
bool LogTryAt(int level, const wchar_t* module, const std::wstring& m, unsigned waitMs);  // 0.18.2: false = log busy
inline void LogE(const wchar_t* module, const std::wstring& m) { LogAt(LV_ERR, module, m); }
inline void LogW(const wchar_t* module, const std::wstring& m) { LogAt(LV_WARN, module, m); }
inline void LogI(const wchar_t* module, const std::wstring& m) { LogAt(LV_INFO, module, m); }
inline void LogD(const wchar_t* module, const std::wstring& m) {
    if (g_logVerbose) LogAt(LV_DEBUG, module, m);
}
std::wstring HrMsg(HRESULT hr);   // "0x80070005 «Отказано в доступе»" (FormatMessage, also Media Foundation texts)
std::wstring WinErrMsg(DWORD e);  // "ошибка 5 «Отказано в доступе»"
// "what: 0x… «text» — todo"
void LogHr(int level, const wchar_t* module, const std::wstring& what, HRESULT hr, const std::wstring& todo = L"");
void LogWinErr(int level, const wchar_t* module, const std::wstring& what, DWORD err, const std::wstring& todo = L"");
void LogMsg(const std::wstring& m);  // 0.12–0.16 calls: info / error, the module is taken from the text
void LogErr(const std::wstring& m);
std::vector<std::wstring> LogLines();
std::wstring LogFilePath();
std::wstring LogDir();
std::wstring CameraDllLogPath();  // %LOCALAPPDATA%\WVC\camera-dll.log, written by WVCCam.dll inside Zoom & co.
void LogTick();                   // UI timer (1 s): pending «повторилось N раз», new errors of the camera DLL
int LogNewErrors();               // errors since the log window was last looked at (status bar counter)
void LogLoadSettings();           // [Log] Verbose
void OpenLogWindow();
// crash.cpp (0.17): crash record + minidump, «last run ended badly» notice, UI hang watchdog
void CrashInstall();
std::wstring CrashStartupCheck();  // after the start line; non-empty = tell the user the last run crashed
extern std::wstring g_lastCrashText;  // 0.18.1: the last run's crash record (empty = none), set by CrashStartupCheck
void CrashSessionEnd();            // every exit WVC itself knows about
std::vector<std::wstring> CrashDumpFiles();  // newest first
void HangWatchStart(HWND main);
int HangDumpMain(const wchar_t* args);  // 0.18.2: «WVC.exe --hangdump <pid> <file>» (a helper process writes the dump)
void HangPong();
void HangExpect(bool on);  // around a known long wait on the UI thread (UAC prompt, report)
bool BusyWithUac();        // 0.18.1: inside HangExpect or < 5 s after it (GDI capture fails then: not worth a warning)
static const UINT WM_WVC_PING = WM_APP + 42;
static const UINT WM_WVC_CRASHNOTE = WM_APP + 43;
// report.cpp (0.17): «Собрать отчёт» — zip on the Desktop
bool BuildReport(HWND owner, std::wstring* path, std::wstring* err);
std::wstring CameraRegText();  // ui_settings.cpp: registered camera DLLs, for the report
// update.cpp
void CheckUpdates(bool manual);  // manual: always shows the result; startup: only when there is a newer one
static const UINT WM_UPDATE_RESULT = WM_APP + 20;
void OnUpdateResult(LPARAM lp);

// Settings file (UTF-16 INI), kept in memory and written in one go.
struct IniDoc {
    typedef std::vector<std::pair<std::wstring, std::wstring>> Keys;
    std::vector<std::pair<std::wstring, Keys>> secs;
    const std::wstring* Find(const std::wstring& sec, const std::wstring& key) const;
    bool Has(const std::wstring& sec, const std::wstring& key) const { return Find(sec, key) != nullptr; }
    bool HasSection(const std::wstring& sec) const;
    std::wstring Str(const std::wstring& sec, const std::wstring& key, const std::wstring& def = L"") const;
    int Int(const std::wstring& sec, const std::wstring& key, int def) const;
    double Dbl(const std::wstring& sec, const std::wstring& key, double def) const;
    void Set(const std::wstring& sec, const std::wstring& key, const std::wstring& v);
    void SetInt(const std::wstring& sec, const std::wstring& key, int v);
    void SetDbl(const std::wstring& sec, const std::wstring& key, double v);
    void Remove(const std::wstring& sec, const std::wstring& key);
    void RemoveSection(const std::wstring& sec);
    std::vector<std::wstring> SectionNames() const;
    bool Load(const std::wstring& path);
    bool Save(const std::wstring& path) const;
    bool LoadText(const std::wstring& text);
};
std::wstring EscapeMultiline(const std::wstring& s);
std::wstring UnescapeMultiline(const std::wstring& s);

// JSON: {"app":"WVC","format":N,"version":"…","sections":{"sec":{"key":"value"}}}
bool IniToJsonFile(const IniDoc& doc, const std::wstring& path);
bool JsonFileToIni(const std::wstring& path, IniDoc* doc, std::wstring* err);

struct MonitorItem {
    RECT rc;
    bool primary;
    std::wstring device;
};
std::vector<MonitorItem> Monitors();
RECT PrimaryMonitorRect();
RECT VirtualScreen();
bool WindowRectOf(HWND hwnd, RECT* r);
struct WindowItem {
    HWND hwnd;
    std::wstring title;
};
std::vector<WindowItem> ListWindows();
HWND FindWindowByTitle(const std::wstring& title);
bool LoadImageScaled(const std::wstring& path, int maxW, int maxH, REFWICPixelFormatGUID fmt, std::vector<uint8_t>& out,
                     int* ow, int* oh);
bool ImageSize(const std::wstring& path, int* w, int* h);
struct CamDevice {
    std::wstring name, link;
};
std::vector<CamDevice> EnumWebcams();

// ---------------------------------------------------------------------------
// Model (model.cpp)
// ---------------------------------------------------------------------------
enum ItemType { IT_REGION = 0, IT_WINDOW, IT_MONITOR, IT_WEBCAM, IT_MEDIA, IT_PHONE, IT_TEXT, IT_IMAGE, IT_COUNT };
enum ShapeKind {
    SH_RECT = 0, SH_ROUND, SH_CIRCLE, SH_ELLIPSE, SH_HEX, SH_OCT, SH_DIAMOND, SH_STAR, SH_HEART, SH_BUBBLE, SH_MASK,
    SH_COUNT
};
extern const wchar_t* const kShapeNames[SH_COUNT];
extern const wchar_t* const kTypeNames[IT_COUNT];
extern const int kImageSecs[5];

struct ShapeDef {
    int kind = SH_RECT;
    int radius = 15;   // rounded rectangle: corner radius, % of the shorter side (0..50)
    int feather = 0;   // soft edge, % of the shorter side (0..30)
    std::wstring mask; // SH_MASK: PNG, white / opaque = visible
    bool Trivial() const { return kind == SH_RECT && feather == 0; }
    std::wstring Key() const;
};

struct Item {
    int uid = 0;
    int type = IT_REGION;
    std::wstring name;
    bool visible = true, locked = false;
    double x = 0, y = 0, w = 1, h = 1;  // box in the frame, fractions of the output size
    bool needFit = false;               // box not placed yet: fit to the frame once the size is known
    // frame
    int aspect = 0;          // box proportions: 0 as the source, 1 16:9, 2 4:3, 3 1:1, 4 9:16, 5 3:4
    int fit = 0;             // 0 fit (keep proportions), 1 fill (crop), 2 stretch
    int crop[4] = {0, 0, 0, 0};  // L T R B, per mille of the picture as shown (after rotation / mirror)
    int rot = 0;             // 0..3, x 90° clockwise
    bool mirror = false;
    int zoom = 100;          // %, centre zoom 100..400
    ShapeDef shape;
    int opacity = 100;
    bool border = false;     // thin white outline (the old small-window look)
    // screen sources
    RECT region{};
    std::wstring winTitle;
    HWND hwnd = nullptr;     // runtime
    int winCapture = 0;      // 0 = from the screen, 1 = straight from the window (PrintWindow)
    bool winFrame = true;    // thin coloured frame around the captured window on the screen
    std::wstring monDevice;
    RECT monRect{};          // last known monitor rectangle
    bool cursor = false;
    // webcam
    std::wstring camLink, camName;
    // media files
    std::vector<std::wstring> media;
    int imageSec = 1;        // index into kImageSecs
    // phone
    int phoneConn = 0;       // 0 Wi-Fi, 1 USB
    std::wstring phoneIp, phoneSerial;
    int phoneSrc = 0;        // 0 back, 1 front, 2 phone screen
    int phoneRes = 0;        // 0 720, 1 1080
    int phoneCodec = 0;      // 0 auto (H.264, JPEG fallback), 1 JPEG, 2 camera through the screen
    bool autoRotate = true;
    int phoneOrient = 0;     // last orientation seen: 0 unknown, 1 portrait, 2 landscape
    // text
    std::wstring text;
    int textPx = 64;         // font height at 1080p
    int textColor = 0;       // index into kTextColors
    bool textBg = true, textBold = true;
    // picture
    std::wstring image;
};

struct Scene {
    std::wstring name;
    std::vector<Item> items;  // bottom -> top
};

struct OutputCfg {
    int quality = 1;    // 0 720p, 1 1080p
    int aspect = 0;     // 0 16:9, 1 4:3, 2 1:1, 3 9:16
    int fps = 30;
    bool native = false;  // «Как у источника»
    int nativeUid = 0;
    int nativeW = 1280, nativeH = 720;  // last known native size
    ShapeDef shape;
    int crop[4] = {0, 0, 0, 0};  // per mille
    int bgMode = 0;              // 0 colour, 1 blur, 2 picture
    COLORREF bgColor = RGB(0, 0, 0);
    std::wstring bgImage;
};

struct Project {
    std::vector<Scene> scenes;
    int cur = 0, next = -1;
    OutputCfg out;
    int transition = 1;   // TR_*
    int transMs = 500;    // 0 = cut
    int transDir = 0;     // 0 ←, 1 →, 2 ↑, 3 ↓ (wipes, push, slide, blinds)
    int transEase = 1;    // 0 linear, 1 smooth
    int pauseMode = 2;    // 0 last frame, 1 black, 2 text, 3 picture
    std::wstring pauseText = L"Скоро вернусь";
    std::wstring pauseImage;
    bool idleFrame = true, keepCamOn = false, liveWhenStopped = true, minToTray = true, closeToTray = false;
    int defPhoneConn = 0, defPhoneRes = 0, defPhoneCodec = 0;
    bool defAutoRotate = true;
    std::wstring lastPhoneIp;
    bool hideStartGlare = true;   // «Скрывать засвет при старте» (webcams / phone cameras)
    bool checkUpdates = false;    // check for a new version at start
    std::wstring placeholder;     // picture the camera shows while WVC is closed (empty = built in)
    bool nextFrame = true;        // dashed outline on the screen of what «Следующий» will capture
    int outPace = 0;              // 0 follow the webcam / phone when its rate matches, 1 steady timer
    int scaleMode = 0;            // 0 fast resampler (0.13), 1 GDI HALFTONE (as before)
    int captureMode = 0;          // 0 DXGI Desktop Duplication with GDI fallback, 1 GDI only
    int procMode = 0;             // 0.18 «Обработка»: 0 auto (GPU when possible), 1 GPU, 2 CPU
    bool hideSelf = true;         // 0.18 «Не показывать WVC в захвате» (WDA_EXCLUDEFROMCAPTURE on WVC's own windows)
    int nextUid = 1;
};

extern Project g_proj;
extern std::mutex g_projMx;
extern std::atomic<int> g_projVer;
extern std::atomic<bool> g_projDirty;
Project ProjSnapshot();
void ProjEdit(const std::function<void(Project&)>& f);  // locks, edits, bumps the version, marks dirty
Scene* CurScene(Project& p);
const Scene* CurSceneC(const Project& p);
Item* FindItem(Project& p, int uid, int* sceneIdx = nullptr);
const Item* FindItemC(const Project& p, int uid);
Item NewItem(Project& p, int type);  // defaults (uid taken)
std::wstring UniqueItemName(const Scene& sc, const std::wstring& base);
std::wstring UniqueSceneName(const Project& p, const std::wstring& base);
void OutSizeFor(const OutputCfg& o, int* w, int* h);
double AspectValue(int aspect);  // 0 = none
bool SaveProject();
bool LoadProjectFromIni(const IniDoc& doc, Project* p, std::wstring* note);  // migrates old formats
void ProjectToIni(const Project& p, IniDoc* doc);
extern IniDoc g_ini;  // what is on disk: app-wide keys + hotkeys + the project
void ItemFrameKeysToIni(const Item& it, IniDoc* doc, const std::wstring& sec);

// ---------------------------------------------------------------------------
// Inputs (inputs.cpp): webcams, media players and phones, shared by key
// ---------------------------------------------------------------------------
// one decoded picture (BGRA top-down); shared between the input thread and the renderer without copies
// 0.18: while the GPU path runs, a webcam may hand over its NV12 / YUY2 picture as it came (raw != 0); the GPU
// converts it. Anyone who needs BGRA in memory calls Bgra(): the conversion then happens once, on demand.
struct VFrame {
    std::vector<uint8_t> px;     // BGRA top-down (valid when raw == 0 or after Bgra())
    int w = 0, h = 0;
    int raw = 0;                 // 0 BGRA in px, 1 NV12 in yuv (Y w*h, then UV w*h/2), 2 YUY2 in yuv (2*w per row)
    std::vector<uint8_t> yuv;
    bool bt709 = false, full = false;
    std::mutex cvt;
    bool bgraOk = true;
    const uint8_t* Bgra();       // BGRA pixels (converts a raw picture the first time)
};
extern std::atomic<bool> g_gpuRawFrames;  // set by the render thread while the GPU path is on

struct Input {
    Input();
    virtual ~Input();
    std::wstring key;
    std::atomic<bool> stop{false};
    std::atomic<int> status{0};  // 0 off, 1 opening, 2 running, 3 failed
    std::atomic<uint64_t> seq{0};
    std::mutex mx;
    std::shared_ptr<VFrame> frame;               // newest picture (mx); null = none
    std::vector<std::shared_ptr<VFrame>> pool;   // reused buffers (mx)
    ULONGLONG failedAt = 0;
    std::thread th;
    std::atomic<bool> running{false};      // 0.18.2: the thread is still inside Run() (join would wait)
    std::atomic<ULONGLONG> fpsFrom{0};     // 0.18.2: start of the current measuring window (start / reopen)
    ULONGLONG lastWanted = 0;
    HANDLE newFrameEv = nullptr;  // auto-reset, set on every new picture (the renderer can follow the camera's pace)
    // frames per second actually delivered
    std::atomic<int> fpsX10{0};
    int fpsCount = 0;
    ULONGLONG fpsT0 = 0;
    std::atomic<ULONGLONG> lastFrameAt{0};
    std::wstring info;            // format text for the UI / log (mx)
    // «Скрывать засвет при старте»: after Arm(), frames are held back until the brightness settles
    // (mean luma changes < 2% over 3 frames) or 2 s pass; until then the last picture (or nothing) stays.
    std::atomic<bool> gateArm{false};
    std::atomic<bool> gating{false};
    int gateStable = 0;
    double gateLuma = -1;
    ULONGLONG gateStart = 0;
    std::shared_ptr<VFrame> NewFrame(int fw, int fh);  // a buffer of that size nobody else is reading
    void PublishFrame(const std::shared_ptr<VFrame>& f);
    void Publish(const uint8_t* bgra, int fw, int fh);  // copies
    std::shared_ptr<VFrame> Latest();
    int FpsX10() const;
    bool FpsMeasuring() const;  // 0.18.2: no rate measured yet since the start / reopen (show «измеряю…», not 0.0)
    void Clear();
    virtual void Start() = 0;
    virtual void Halt();
};

std::wstring InputKeyOf(const Item& it);
std::shared_ptr<Input> GetInput(const std::wstring& key);
void InputsSync();      // UI timer: start / stop what is needed
extern std::atomic<bool> g_hideGlare;
// webcam picture controls (IAMCameraControl / IAMVideoProcAmp of the Media Foundation source), per device
struct CamCtlCfg {
    std::wstring mode;            // native format "WxH@fps.ff/FOURCC"; empty = automatic
    bool rgb32 = false;           // «Совместимое преобразование» (MF converts to RGB32, as before 0.13)
    int expMode = 0, expVal = 0;  // 0 auto, 1 manual
    int brMode = 0, brVal = 0;    // 0 as the camera has it, 1 manual
    int wbMode = 0, wbVal = 0;    // 0 auto, 1 manual
};
struct CamCtlRange {
    bool has = false;
    long lo = 0, hi = 0, step = 1, def = 0, cur = 0;
};
struct CamCtlInfo {
    bool open = false;
    CamCtlRange exp, br, wb;
};
CamCtlCfg CamCtlGet(const std::wstring& link);
void CamCtlSet(const std::wstring& link, const CamCtlCfg& c);  // saved and applied at once (if the camera is open)
CamCtlInfo CamCtlInfoFor(const std::wstring& link);
struct CamMode {
    UINT32 w = 0, h = 0, num = 0, den = 1;
    double fpsMin = 0;     // MF_MT_FRAME_RATE_RANGE_MIN / DirectShow MaxFrameInterval (0 = not given)
    bool viaDs = false;    // reported only by DirectShow (IAMStreamConfig); WVC asks Media Foundation for this rate
    bool bad = false;      // 0.18.2: failed on this camera (0xC00D3704 / too few frames) — «Авто» skips it
    std::wstring fourcc;
    double Fps() const { return den ? static_cast<double>(num) / den : 0; }
    std::wstring Key() const;    // "1280x720@30.00/MJPG"
    std::wstring Label() const;  // "1280×720, 30 к/с, MJPG"
    std::wstring UiLabel() const;  // 0.18.2 «Формат камеры»: "1920×1080, 30 к/с — MJPG (сжатие, рекомендуется)"
};
std::vector<CamMode> CamModesFor(const std::wstring& link);  // seen when the camera was last opened
// what the camera says about its frame rate (known once it has been opened)
struct CamFpsInfo {
    bool known = false;
    double mfMax = 0;      // the fastest Media Foundation mode
    double dsMax = 0;      // the fastest DirectShow mode (0 = not asked: MF already gives more than 30)
    std::wstring best;     // label of the fastest (largest) mode
};
CamFpsInfo CamFpsFor(const std::wstring& link);
bool CamRelinkCheck(const std::vector<CamDevice>& cams);  // 0.18.1 (UI thread): sources whose camera moved follow it
// 0.18.2: the camera list is asked on a worker thread; the UI uses the last answer
std::vector<CamDevice> CamListCached(bool* known);
void CamListRefreshAsync(HWND notify, UINT msg);  // posts msg to notify when the new list is in the cache
static const UINT WM_WVC_CAMLIST = WM_APP + 45;
// 0.18.2: modes that failed on a camera (per vid/pid, settings.ini [CamBad …]); the webcam thread posts
// WM_WVC_CAMBAD to g_notify, the UI thread writes them (the ini is UI-only)
void CamBadSave();
static const UINT WM_WVC_CAMBAD = WM_APP + 44;
void WebcamRestart(const std::wstring& link);  // «Перезапустить камеру»: reopen the device (after Zoom & co.)
struct InputStats {
    bool exists = false;
    bool measuring = false;  // 0.18.2: the rate is not measured yet (fpsX10 = 0 means «unknown», not «no frames»)
    int status = 0, fpsX10 = 0, w = 0, h = 0;
    std::wstring info;
};
InputStats InputStatsFor(const std::wstring& key);
void InputsShutdown();
void MediaNextAll(const std::wstring& key);  // empty key = every player
std::wstring MediaNowName(const std::wstring& key);
std::wstring InputMessage(const Item& it);   // card text while there is no picture

// phone
struct PhoneFound {
    std::wstring name, ip;
};
struct PhoneInfo {
    bool exists = false;
    int status = 0;
    std::wstring name, state, err, usbModel, codec;
    int recvFpsX10 = 0, decFpsX10 = 0, kbps = 0, res = -1;
    int w = 0, h = 0;
};
PhoneInfo PhoneInfoFor(const std::wstring& key);
void PhoneUserConnect(const std::wstring& key, int v);  // 1 connect, -1 disconnect, 0 auto
int PhoneUserState(const std::wstring& key);
void PhoneDiscover(HWND notify);
void PhoneUsbList(HWND notify);
std::vector<PhoneFound> PhoneFoundList();
struct AdbDev {
    std::wstring serial, state, model;
};
std::vector<AdbDev> UsbDevices();
void AdbShutdown();
const wchar_t* PhoneStateName(const std::wstring& st);
extern bool g_wsaOk;
extern HWND g_notify;  // main window: WM_PHONE_* messages
static const UINT WM_PHONE_FOUND = WM_APP + 10;
static const UINT WM_PHONE_STATE = WM_APP + 11;
static const UINT WM_PHONE_USBLIST = WM_APP + 12;
extern std::atomic<bool> g_streaming, g_paused;
extern std::atomic<bool> g_uiVisible;  // main window shown (the preview wants live sources)
extern std::atomic<int> g_soloUid;     // item whose Properties are open (its source must run), 0 = none
extern std::atomic<bool> g_quitting;

// H.264 decoder (h264.cpp)
class H264Decoder {
public:
    H264Decoder();
    ~H264Decoder();
    bool Init();  // false = no Media Foundation H.264 decoder
    // Feeds one access unit (Annex-B). Returns true when a new picture came out (BGRA top-down in *out).
    bool Decode(const uint8_t* data, size_t n, int64_t pts100ns, std::vector<uint8_t>* out, int* w, int* h,
                bool wantPicture);
    void Reset();
    int errors = 0;
    bool broken = false;     // 0.18.1: the decoder faulted (access violation caught) — use JPEG
    int streamChanges = 0;   // MF_E_TRANSFORM_STREAM_CHANGE count (resolution / orientation changes)

private:
    struct Impl;
    Impl* d;
};

// ---------------------------------------------------------------------------
// fastimg.cpp: per-frame picture work (thread pool, resampler, blending, YUV)
// ---------------------------------------------------------------------------
void ParallelFor(int n, const std::function<void(int, int)>& fn, int minChunk = 16);
// source rect [sx0,sx1)x[sy0,sy1) (source px, may be fractional) -> outW x outH, antialiased; mirror = flip left-right
void ResampleBgra(const uint8_t* src, int srcStride, int srcW, int srcH, double sx0, double sy0, double sx1, double sy1,
                  uint8_t* dst, int dstStride, int outW, int outH, bool mirror);
void TransformCopy(const uint8_t* cv, int CW, int CH, uint8_t* dst, int dstStride, int TW, int TH, int rot, bool mirror);
void BuildMaskSpans(const uint8_t* m, int w, int h, std::vector<int>& spans);
void BlendMaskedRows(uint8_t* dst, int dstStride, const uint8_t* src, int srcStride, int w, int h, const uint8_t* mask,
                     int mstride, const int* spans, int spanX0, int opacity);
void Nv12ToBgraFast(const uint8_t* y, int yPitch, const uint8_t* uv, int uvPitch, int w, int h, uint8_t* out, int outStride,
                    bool bt709, bool fullRange);
void Yuy2ToBgra(const uint8_t* src, int pitch, int w, int h, uint8_t* out, int outStride, bool bt709, bool fullRange);
void CopyBgrxOpaque(const uint8_t* src, int pitch, int w, int h, uint8_t* out, int outStride);
void PackBgraToBgr(const uint8_t* p, uint8_t* dst, int w, int h);

// capture.cpp: screen capture through DXGI Desktop Duplication (render thread only; GDI is the fallback)
class ScreenCapture {
public:
    ScreenCapture();
    ~ScreenCapture();
    void NewFrame();  // call once per rendered frame
    // pixels of r (screen coordinates) when r lies on one duplicated monitor; null = use GDI
    const uint8_t* View(const RECT& r, int* stride);
    // for the log; skip = monitors another path handles (not listed). Empty when nothing is left to list.
    std::wstring Status(const std::vector<RECT>* skip = nullptr) const;
    bool Settled(const RECT& r) const;    // 0.18.1: DXGI for r was tried (opened, or failed with a reason)
    std::wstring WhyFor(const RECT& r) const;  // why r is not on DXGI now
private:
    struct Impl;
    Impl* d;
};

// ---------------------------------------------------------------------------
// Rendering (render.cpp)
// ---------------------------------------------------------------------------
struct Surface {
    HDC dc = nullptr;
    HBITMAP bmp = nullptr;
    HGDIOBJ old = nullptr;
    uint8_t* bits = nullptr;
    int w = 0, h = 0;
    bool Ensure(HDC ref, int cw, int ch);
    void Clear(uint32_t v = 0);
    void Free();
    ~Surface();
};
void TextNativeSize(const Item& it, int* w, int* h);  // at 1080p
void BuildShapeMask(int w, int h, const ShapeDef& sd, std::vector<uint8_t>& m);
void ShapeOutline(double w, double h, const ShapeDef& sd, std::vector<std::vector<POINT>>* polys);  // for previews
void DrawCheckerboard(HDC dc, const RECT& r, int cell);
// 0.18: shared by the CPU renderer and the GPU path
void DrawCardRect(HDC dc, const RECT& rc, const wchar_t* text, std::map<int, HFONT>& fonts);  // «no picture» card
void RasterText(const Item& it, double scale, std::vector<uint8_t>& out, int* ow, int* oh);   // premultiplied BGRA

enum TransKind {
    TR_NONE = 0, TR_DISSOLVE, TR_BLACK, TR_WIPE, TR_PUSH, TR_SOFTWIPE, TR_CIRCLE, TR_CLOCK, TR_ZOOM, TR_BLUR, TR_SLIDE,
    TR_BLINDS, TR_DIAMOND, TR_FLASH, TR_COUNT
};
extern const wchar_t* const kTransNames[TR_COUNT];
bool TransUsesDir(int kind);
class TransEngine {
public:
    void Begin(const uint8_t* cur, int W, int H, int kind, int ms, int dir, int ease);  // cur = shown now (null = black)
    const uint8_t* Step(const uint8_t* to, int W, int H, bool targetReady, HDC ref);   // what to show this frame
    void Reset();
    bool Active() const { return active; }

private:
    void MaskBlend(const uint8_t* a, const uint8_t* b, uint8_t* o, int W, int H,
                   const std::function<double(double, double)>& f);
    int kind = 0, ms = 0, dir = 0, ease = 1, fw = 0, fh = 0;
    bool active = false, started = false;
    ULONGLONG begun = 0, t0 = 0;
    std::vector<uint8_t> from, scratch;
    std::vector<uint16_t> grid;
    Surface out, sa, sb, tiny;
};

// ---------------------------------------------------------------------------
// gpu.cpp (0.18): the same compositor on the video card (Direct3D 11). Screen / window pictures stay on the GPU
// (DXGI Desktop Duplication, Windows Graphics Capture), webcam / phone / media pictures are uploaded once per new
// frame; crop, scale, rotation, mirror, shapes, opacity, output shape and background are drawn by shaders into one
// output texture, read back once per frame (double-buffered, one frame late, no stall) for the camera.
// Transitions, pause and the camera channel keep working on that read-back picture, exactly as on the CPU path.
// Every method runs on the render thread. Any failure -> the caller deletes it and uses the CPU renderer.
// ---------------------------------------------------------------------------
struct Published;
class GpuRenderer {
public:
    GpuRenderer();
    ~GpuRenderer();
    bool Init(int W, int H, std::wstring* why);  // false: no usable video card (why says what)
    std::wstring Adapter() const;                // «NVIDIA GeForce …» (for the status line and the log)
    bool Lost(std::wstring* why);                // device removed / reset: delete this object, make a new one
    void NewFrame();
    // the scene as the camera sees it (output crop + shape), W x H BGRA. The pointer stays valid until the next Program().
    bool Program(const Scene* sc, const OutputCfg& o, bool canvasPv, bool programPv, const uint8_t** frame, std::wstring* why);
    void PublishProgramPreview(Published& pub);  // the last read-back preview of the program (scene + output shape)
    bool Next(const Scene* sc, int w, int h, Published& pub);
    bool Solo(const Item& it, int w, int h, Published& pub);
    std::wstring Status() const;  // screen capture / window capture state, for the log
    void ResetCapture();          // monitors changed (WM_DISPLAYCHANGE, sleep): duplicate them again
    int captureMode = 0;          // Project::captureMode (1 = GDI only)

private:
    struct Impl;
    Impl* d;
};
extern std::atomic<bool> g_gpuOn;                // the render thread composes on the video card right now
std::wstring GpuPathText();                      // «Видеокарта: NVIDIA …» / «Процессор: причина» (Settings → Общие)
void GpuSetPathText(const std::wstring& t);      // render thread
// wgc.cpp (0.18): Windows Graphics Capture of one window into a texture of the GPU renderer's device
struct WgcCap;
bool WgcAvailable(std::wstring* why);
WgcCap* WgcOpen(void* d3dDevice, HWND hwnd, std::wstring* why);  // ID3D11Device*
void WgcClose(WgcCap* c);
// newest picture of the window: *srv (ID3D11ShaderResourceView*, owned by the capture) valid until the next call.
// false + *failed: the capture broke (window closed …) — close it and use PrintWindow.
bool WgcFrame(WgcCap* c, void** srv, int* w, int* h, bool* failed, std::wstring* why);
// ui_main.cpp (0.18): «Не показывать WVC в захвате» for every WVC window (the frames are always hidden)
void ApplyCaptureExclusion();

struct Published {
    std::mutex mx;
    std::vector<uint8_t> px;  // BGRA top-down
    int w = 0, h = 0;
    uint64_t seq = 0;
    std::atomic<int> wantW{0}, wantH{0};  // size the UI wants (0 = not wanted)
};
extern Published g_pubProgram;  // scene canvas with the output shape applied (main preview)
extern Published g_pubNext;     // «Следующий»
extern Published g_pubSolo;     // one source for its Properties (whole picture, rotation / mirror applied)
extern Published g_pubCanvas;   // scene canvas before the output shape (Settings → Видео)
extern std::mutex g_soloMx;
extern Item g_soloItem;         // the copy being edited in Properties
extern std::atomic<int> g_fpsX10;
extern std::atomic<int> g_composeAvgX10, g_composeMaxX10;  // ms x 10 per frame (last second)
extern std::atomic<bool> g_pacedByInput;                   // the output follows a camera right now
std::wstring RenderStatsLine();                            // «Вывод 30.0 к/с · кадр 4.1 мс (макс. 7) · …»
extern std::atomic<bool> g_resetCapture, g_pauseDirty;
extern std::atomic<int> g_transGen;
extern std::atomic<bool> g_editingNext;  // «Следующий» is being edited: its preview is drawn at full rate
struct NativeInfo {
    int w = 0, h = 0;  // as shown: after rotation, before crop
};
bool NativeSize(int uid, int* w, int* h);  // last native size seen by the renderer
void SetNativeSize(int uid, int w, int h);
void RenderStart();
void RenderStop();
extern std::atomic<int> g_camW, g_camH, g_camFps;  // the camera actually created (set only when scCreateCamera worked)
extern int g_outW, g_outH, g_outFps;               // the format the render thread works in (what the camera should be)
bool IsValidFps(int f);  // 24 / 30 / 50 / 60
extern std::atomic<bool> g_camOk;
bool CameraDllLoaded();
bool LoadCameraDll();
// 0.15: who reads the camera — from the time stamp the camera DLL in Zoom etc. writes on every frame it takes
struct CamReaderInfo {
    bool known = false;       // the DLL next to WVC.exe answers (0.15+) and the camera exists
    bool reading = false;     // an application took a frame within the last ~1.5 s
    bool connected = false;   // some receiver is attached (also an old DLL that writes no stamp)
    bool oldReader = false;   // attached, but no stamp: the application loaded an older WVC Camera DLL
    unsigned msSinceRead = 0xFFFFFFFFu, readerVersion = 0, generation = 0;
};
CamReaderInfo CameraReaderInfo();
struct RectD {
    double x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    double W() const { return x1 - x0; }
    double H() const { return y1 - y0; }
};
// Item geometry. DW x DH = the source as shown (after rotation). D1 = after crop + zoom (display space).
RectD ItemSourceRect(const Item& it, double DW, double DH);
// C = where the picture lands in the frame (output px), D = the part of the source (display space) drawn there
void ItemLayout(const Item& it, double W, double H, double DW, double DH, RectD* C, RectD* D);
RectD ItemBox(const Item& it, double W, double H);
// display-space rect -> rect in the unrotated source (NW x NH)
RectD DispToSrc(const RectD& d, int rot, bool mirror, double NW, double NH);
// output crop: the part of the scene canvas the camera shows (aspect of the frame)
RectD OutputVisibleRect(const OutputCfg& o, double W, double H);

// ---------------------------------------------------------------------------
// UI (ui_*.cpp)
// ---------------------------------------------------------------------------
extern HINSTANCE g_hInst;
extern HWND g_main;
extern HFONT g_font, g_fontBold, g_fontSym, g_fontBig;
extern UINT g_dpi;
int S(int v);
HWND MakeChild(HWND parent, const wchar_t* cls, const wchar_t* text, DWORD style, int id, int x, int y, int w, int h,
               DWORD ex = 0);
bool RunModal(HWND dlg, const bool* done);
bool InputBox(HWND owner, const wchar_t* title, const wchar_t* prompt, std::wstring* value);
void UiRefresh();          // lists, combos, status after a project change
int UiSelected();
void UiSelect(int uid);
void UiOutputSize(int* W, int* H);  // size of the frame the scene is composed in
void SetProgramScene(int idx);
void ShowMain();
extern COLORREF kDarkBg, kDarkPanel, kDarkList, kDarkText, kDarkDim, kDarkSel, kDarkBtn;
extern HBRUSH g_brDark, g_brPanel, g_brList;
void DarkTitle(HWND hwnd);
void PaintPublished(HDC dc, Published& pub, const RECT& area, RECT* drawn);  // fit, keep proportions
void ApplyItemTransform(Item& it, int cmd, int W, int H);  // menu commands of «Трансформация»
void UiStatus();
void SetNote(const std::wstring& n);
bool SelectRegion(HINSTANCE hInst, RECT* out);
bool PickFile(HWND owner, const wchar_t* filter, std::wstring* out, bool multi = false,
              std::vector<std::wstring>* many = nullptr);
const wchar_t* kImageFilter();
const wchar_t* kMediaFilter();

Scene* UiEditScene(Project& p);              // the scene being edited: «Сейчас» or «Следующий»
const Scene* UiEditSceneC(const Project& p);
// undo.cpp
void UndoPoll(bool userBusy);
bool UndoStep(bool redo);
bool UndoAvailable(bool redo);
// docks.cpp: panels under the preview
enum { DOCK_NEXT = 0, DOCK_SCENES, DOCK_SOURCES, DOCK_TRANS, DOCK_CONTROLS, DOCK_AUDIO, DOCK_COUNT };
struct DockState {
    int order[DOCK_COUNT];
    bool vis[DOCK_COUNT];
    bool coll[DOCK_COUNT];
    int weight[DOCK_COUNT];  // width share, px at 96 dpi
    int height;              // px at 96 dpi
};
extern DockState g_docks;
void DocksLoad();
void DocksSave();
void DocksReset();

// properties (ui_props.cpp)
bool OpenProperties(int uid, bool isNew);
void AddSourceMenu(HWND owner, POINT pt);
void AddSourceOfType(int type);
void FitItemToScreen(Item& it, int W, int H, bool stretch);
void ToggleHideWindow(int uid);
void RestoreHiddenWindow();

// settings (ui_settings.cpp)
void OpenSettings(int page);
enum HotkeyAction {
    HA_TOGGLE = 0, HA_SELECT, HA_MONITOR, HA_CURSOR, HA_SWAPNEXT, HA_ITEMVIS, HA_TEXT, HA_SCENE1, HA_SCENE2, HA_SCENE3,
    HA_SCENE4, HA_SWAPTOP, HA_MEDIA_NEXT, HA_HIDE_WINDOW, HA_PAUSE, HA_AUDIO_MUTE, HA_COUNT
};
struct HotkeyDef {
    const wchar_t* name;
    UINT defMods, defVk;
};
extern const HotkeyDef kHotkeys[HA_COUNT];
extern UINT g_hk[HA_COUNT];
extern std::wstring g_hotkeyNote;
void LoadHotkeys();
void SaveHotkeysToIni();
void RegisterHotkeys(HWND hwnd);
void UnregisterHotkeys(HWND hwnd);
std::wstring HotkeyName(UINT v);
UINT HkPack(UINT mods, UINT vk);
bool AutostartOn();
bool SetAutostart(bool on);
void DoInstall(bool install);
int CameraInstallState();
void CheckCameraRegistration();  // 0.14: at startup — log the registered DLLs, offer to re-register
void DoExportJson(HWND owner);
void DoImportJson(HWND owner);
void ReloadAfterImport();
void RestartCameraForFormat(const wchar_t* note);
void RestartCamera();  // 0.15: «Перезапустить камеру» — a new shared memory block / generation
bool WritePlaceholder(const std::wstring& image);  // for the camera DLL while WVC is closed (empty = built in)

// ---------------------------------------------------------------------------
// audio.cpp (0.16): «Звук в Zoom» — the sound of one program (process loopback, Windows 10 2004+) is played into
// VB-CABLE «CABLE Input»; Zoom takes «CABLE Output» as its microphone. The real microphone can be mixed in.
// One worker thread does everything; nothing here blocks the UI.
// ---------------------------------------------------------------------------
struct AudioCfg {
    bool on = false;          // «Передавать звук в Zoom»
    std::wstring exe;         // program to capture, by exe name ("chrome.exe"); empty = only the microphone
    int vol = 100;            // %, 0..200
    bool muted = false;       // «Выкл звук» (the program only)
    bool micOn = false;       // «Подмешивать мой микрофон»
    std::wstring micId;       // IMMDevice id; empty = the default microphone
    std::wstring micName;
    int micVol = 100;         // %, 0..200
};
enum { AU_OFF = 0, AU_WAIT_PROC, AU_CAPTURING, AU_ERROR, AU_OS_OLD, AU_NO_EXE };
struct AudioStatus {
    bool running = false;
    int cable = -1;              // -1 not looked yet, 0 not found, 1 found
    std::wstring cableName;
    int cap = AU_OFF;            // AU_*
    std::wstring exe, err;       // target / last capture error (with HRESULT)
    DWORD pid = 0;
    int mic = 0;                 // 0 off, 1 open, 2 error
    std::wstring micName, micErr;
    std::wstring renderErr;
    DWORD osBuild = 0;
};
void AudioSetConfig(const AudioCfg& c);   // starts / stops / reconfigures the worker
AudioCfg AudioGetConfig();
AudioStatus AudioGetStatus();
void AudioTakeLevels(float* prog, float* mic);  // peaks (0..1, after the volume) since the last call
bool AudioProcessLoopbackOk(DWORD* build);      // Windows 10 2004 (19041) or newer
struct AudioApp {
    DWORD pid = 0;
    std::wstring exe, title;
    bool session = false, active = false;  // has an audio session / is playing right now
};
std::vector<AudioApp> AudioListApps();    // programs with audio sessions first, then other programs with windows
struct AudioDev {
    std::wstring id, name;
};
std::vector<AudioDev> AudioListMics();    // active microphones (VB-CABLE «CABLE Output» left out)
struct AudioCableInfo {
    bool found = false;        // «CABLE Input» (render) present
    bool isDefault = false;    // it is the Windows default output: the program would go to Zoom twice / not be heard
    std::wstring name;
};
AudioCableInfo AudioCableCheck();         // UI thread, cached for 3 s
void AudioShutdown(DWORD waitMs);         // exit: stop the worker, wait up to waitMs
void AudioUiReload();                     // ui_main.cpp: settings imported from JSON
