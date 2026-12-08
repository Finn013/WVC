// WVC 0.17: the log of the whole program.
// Every line: "2026-12-07 14:26:00.123 ИНФО     [Камера] text". Levels: ОШИБКА / ПРЕДУПР / ИНФО / ПОДРОБНО («Подробно» is
// written only when switched on in the log window). The same line repeated within 10 s is written once and then
// «… повторилось N раз за 10 с» (0.18.2: only for N ≥ 2; a single repeat is written as it was; indented list lines are
// never folded); 0.18.1: a line repeating for over a minute gets one summary per 5 min. Recent lines stay in memory for «Справка → Журнал»; the file is wvc.log next to
// WVC.exe (UTF-8, rotated to wvc.log.1 at ~1 MB; when the folder is read-only: %LOCALAPPDATA%\WVC\wvc.log).
// The camera DLL (inside Zoom / Telegram / browsers) writes %LOCALAPPDATA%\WVC\camera-dll.log in the same format;
// the log window shows both, merged by time.
#include "common.h"

std::atomic<bool> g_logVerbose{false};

namespace {
struct LogEntry {
    int lv = LV_INFO;
    std::wstring mod;
    std::wstring line;  // the whole formatted line
};
struct Rep {
    ULONGLONG first = 0;   // start of the current counting window
    ULONGLONG streak = 0;  // 0.18.1: when this line started repeating
    ULONGLONG last = 0;    // its last occurrence
    bool longMode = false; // repeating for over a minute: one summary per 5 min
    unsigned n = 0;
    SYSTEMTIME lastSt{};   // 0.18.2: local time of the last suppressed one (a single repeat is written as it was)
    int lv = LV_INFO;
    std::wstring mod, msg;
};

std::mutex g_logMx;
std::deque<LogEntry> g_lines;
std::map<std::wstring, Rep> g_reps;  // key: module + '\x1' + text
std::wstring g_logPath;
bool g_pathTried = false;
std::atomic<unsigned> g_logSeq{0};     // bumps with every line kept in memory
std::atomic<int> g_newErrors{0};        // errors since the log window was last looked at
const size_t kMaxLines = 5000;
const long long kMaxBytes = 1024 * 1024;
const ULONGLONG kRepeatMs = 10000;
const ULONGLONG kLongAfterMs = 60000;     // 0.18.1: after 1 min of the same line …
const ULONGLONG kLongRepeatMs = 300000;   // … a summary every 5 min instead of every 10 s
const ULONGLONG kStreakIdleMs = 120000;   // 2 min without it: the next one is written in full again

std::wstring ResolvePath() {
    std::wstring p = ExeDir() + L"\\wvc.log";
    HANDLE h = CreateFileW(p.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        CloseHandle(h);
        return p;
    }
    wchar_t buf[MAX_PATH] = {};
    if (GetEnvironmentVariableW(L"LOCALAPPDATA", buf, MAX_PATH)) {
        std::wstring d = std::wstring(buf) + L"\\WVC";
        CreateDirectoryW(d.c_str(), nullptr);
        return d + L"\\wvc.log";
    }
    return L"";
}

void EnsurePathLocked() {
    if (!g_pathTried) {
        g_pathTried = true;
        g_logPath = ResolvePath();
    }
}

void WriteLineLocked(const std::wstring& line) {
    EnsurePathLocked();
    if (g_logPath.empty()) return;
    WIN32_FILE_ATTRIBUTE_DATA fa{};
    if (GetFileAttributesExW(g_logPath.c_str(), GetFileExInfoStandard, &fa)) {
        const long long size = (static_cast<long long>(fa.nFileSizeHigh) << 32) | fa.nFileSizeLow;
        if (size > kMaxBytes) MoveFileExW(g_logPath.c_str(), (g_logPath + L".1").c_str(), MOVEFILE_REPLACE_EXISTING);
    }
    HANDLE h = CreateFileW(g_logPath.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    const std::string u = ToUtf8(line) + "\r\n";
    DWORD wr = 0;
    WriteFile(h, u.data(), static_cast<DWORD>(u.size()), &wr, nullptr);
    CloseHandle(h);
}

const wchar_t* LevelTag(int lv) {
    switch (lv) {
    case LV_ERR: return L"ОШИБКА  ";
    case LV_WARN: return L"ПРЕДУПР ";
    case LV_DEBUG: return L"ПОДРОБНО";
    default: return L"ИНФО    ";
    }
}

void EmitLocked(int lv, const std::wstring& mod, const std::wstring& m, const SYSTEMTIME* at = nullptr) {
    SYSTEMTIME st;
    if (at) st = *at;
    else GetLocalTime(&st);
    wchar_t ts[64];
    swprintf(ts, 64, L"%04u-%02u-%02u %02u:%02u:%02u.%03u %ls ", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute,
             st.wSecond, st.wMilliseconds, LevelTag(lv));
    LogEntry e;
    e.lv = lv;
    e.mod = mod;
    e.line = std::wstring(ts) + L"[" + mod + L"] " + m;
    WriteLineLocked(e.line);
    g_lines.push_back(std::move(e));
    while (g_lines.size() > kMaxLines) g_lines.pop_front();
    ++g_logSeq;
    if (lv == LV_ERR) ++g_newErrors;
}

std::wstring Short(const std::wstring& s, size_t n) { return s.size() > n ? s.substr(0, n) + L"…" : s; }

void FlushRepsLocked(ULONGLONG now, bool all) {
    for (auto it = g_reps.begin(); it != g_reps.end();) {
        Rep& r = it->second;
        const ULONGLONG window = r.longMode ? kLongRepeatMs : kRepeatMs;
        if (!all && now - r.first < window) {
            ++it;
            continue;
        }
        if (r.n == 1) {
            // 0.18.2: one repeat is not worth a summary («повторилось 1 раз»): the line itself, with its own time
            EmitLocked(r.lv, r.mod, r.msg, &r.lastSt);
        } else if (r.n >= 2) {
            const ULONGLONG span = (std::max<ULONGLONG>)(1000, (std::min)(now, r.last + 1) - r.first);
            if (r.longMode) {
                const unsigned mins = static_cast<unsigned>((now - r.streak + 30000) / 60000);
                EmitLocked(r.lv, r.mod, L"… повторяется уже " + std::to_wstring(mins) + L" мин: ещё " +
                                            std::to_wstring(r.n) + L" раз за " +
                                            std::to_wstring(static_cast<unsigned>((span + 30000) / 60000)) +
                                            L" мин (сводка раз в 5 мин): " + Short(r.msg, 140));
            } else {
                EmitLocked(r.lv, r.mod, L"… повторилось " + std::to_wstring(r.n) + L" раз за " +
                                            std::to_wstring(static_cast<unsigned>((span + 500) / 1000)) + L" с: " +
                                            Short(r.msg, 140));
            }
        }
        const ULONGLONG idle = (r.lv == LV_ERR || r.lv == LV_WARN) ? kStreakIdleMs : 30000;
        if (all || now - r.last > idle) {
            it = g_reps.erase(it);
            continue;
        }
        // still repeating: keep counting (the line itself is not written again)
        r.n = 0;
        r.first = now;
        if (now - r.streak >= kLongAfterMs) r.longMode = true;
        ++it;
    }
}

// 0.12–0.16 wrote «Звук в Zoom: …», «Веб-камера …» etc. without a module: name it from the text
const wchar_t* GuessModule(const std::wstring& m) {
    struct P {
        const wchar_t* prefix;
        const wchar_t* mod;
    };
    static const P table[] = {
        {L"Звук в Zoom", L"Звук"},          {L"Веб-камер", L"Веб-камера"},      {L"Источник «", L"Веб-камера"},
        {L"  MF поток", L"Веб-камера"},     {L"  DS:", L"Веб-камера"},           {L"Телефон", L"Телефон"},
        {L"Захват экрана", L"Экран"},        {L"Проверка обновлений", L"Обновление"}, {L"Переход", L"Сцены"},
        {L"Сейчас ⇄", L"Сцены"},             {L"Повтор (Ctrl", L"Правка"},        {L"Отмена (Ctrl", L"Правка"},
        {L"Камер", L"Камера"},               {L"Виртуальная камера", L"Камера"},  {L"WVCCam", L"Камера"},
        {L"Переустановк", L"Камера"},        {L"После переустановки", L"Камера"}, {L"Заставка камеры", L"Камера"},
        {L"Не удалось сделать заставку", L"Камера"}, {L"Перезапуск камеры", L"Камера"},
        {L"Не удалось создать виртуальную", L"Камера"}, {L"Не загрузился WVCCam", L"Камера"},
        {L"Не удалось открыть картинку паузы", L"Камера"}, {L"Вывод", L"Вывод"}, {L"  «", L"Вывод"},
    };
    for (const auto& p : table)
        if (m.compare(0, wcslen(p.prefix), p.prefix) == 0) return p.mod;
    return L"Программа";
}
}  // namespace

namespace {
void LogLocked(int lv, const std::wstring& md, const std::wstring& m) {
    const ULONGLONG now = GetTickCount64();
    FlushRepsLocked(now, false);
    // 0.18.2: lines of a list (indented: «  MF поток …», «  DS: …», «  «Веб-камера»: …») are never folded — a folded
    // list item came back later as «… повторилось 1 раз: DS: …» out of its place
    if (m.size() >= 2 && m[0] == L' ' && m[1] == L' ') {
        EmitLocked(lv, md, m);
        return;
    }
    std::wstring key = md;
    key += L'\x1';
    key += m;
    auto it = g_reps.find(key);
    if (it != g_reps.end()) {
        ++it->second.n;
        it->second.last = now;
        GetLocalTime(&it->second.lastSt);
        return;
    }
    if (g_reps.size() > 600) FlushRepsLocked(now, true);
    Rep r;
    r.first = now;
    r.streak = now;
    r.last = now;
    r.lv = lv;
    r.mod = md;
    r.msg = m;
    g_reps.emplace(std::move(key), std::move(r));
    EmitLocked(lv, md, m);
}
}  // namespace

void LogAt(int lv, const wchar_t* mod, const std::wstring& m) {
    if (lv == LV_DEBUG && !g_logVerbose) return;
    const std::wstring md = mod && *mod ? mod : L"Программа";
    std::lock_guard<std::mutex> lk(g_logMx);
    LogLocked(lv, md, m);
}

// 0.18.2: for the hang watchdog — never waits for the log lock longer than waitMs (the hung thread may hold it)
bool LogTryAt(int lv, const wchar_t* mod, const std::wstring& m, unsigned waitMs) {
    if (lv == LV_DEBUG && !g_logVerbose) return true;
    const std::wstring md = mod && *mod ? mod : L"Программа";
    const ULONGLONG end = GetTickCount64() + waitMs;
    for (;;) {
        if (g_logMx.try_lock()) break;
        if (GetTickCount64() >= end) return false;
        Sleep(10);
    }
    std::lock_guard<std::mutex> lk(g_logMx, std::adopt_lock);
    LogLocked(lv, md, m);
    return true;
}

void LogMsg(const std::wstring& m) { LogAt(LV_INFO, GuessModule(m), m); }
void LogErr(const std::wstring& m) { LogAt(LV_ERR, GuessModule(m), m); }

namespace {
std::wstring CleanSysText(wchar_t* buf) {
    std::wstring t = buf ? buf : L"";
    while (!t.empty() && (t.back() == L'\r' || t.back() == L'\n' || t.back() == L' ' || t.back() == L'.')) t.pop_back();
    for (auto& c : t)
        if (c == L'\r' || c == L'\n') c = L' ';
    return t;
}
std::wstring SysText(DWORD code, HMODULE from) {
    wchar_t* buf = nullptr;
    DWORD flags = FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_IGNORE_INSERTS |
                  (from ? FORMAT_MESSAGE_FROM_HMODULE : FORMAT_MESSAGE_FROM_SYSTEM);
    DWORD n = FormatMessageW(flags, from, code, 0, reinterpret_cast<LPWSTR>(&buf), 0, nullptr);
    std::wstring t;
    if (n && buf) t = CleanSysText(buf);
    if (buf) LocalFree(buf);
    return t;
}
}  // namespace

std::wstring HrMsg(HRESULT hr) {
    wchar_t code[16];
    swprintf(code, 16, L"0x%08X", static_cast<unsigned>(hr));
    std::wstring t = SysText(static_cast<DWORD>(hr), nullptr);
    if (t.empty()) {
        // Media Foundation (0xC00Dxxxx) and WinHTTP texts live in their own DLLs
        for (const wchar_t* dll : {L"mfplat.dll", L"mf.dll", L"winhttp.dll", L"dxgi.dll"}) {
            if (HMODULE m = GetModuleHandleW(dll)) t = SysText(static_cast<DWORD>(hr), m);
            if (!t.empty()) break;
        }
    }
    if (t.empty() && HRESULT_FACILITY(hr) == FACILITY_WIN32) t = SysText(HRESULT_CODE(hr), nullptr);
    return t.empty() ? std::wstring(code) : std::wstring(code) + L" «" + t + L"»";
}

std::wstring WinErrMsg(DWORD e) {
    std::wstring t = SysText(e, nullptr);
    if (t.empty() && e >= 12000 && e < 13000)
        if (HMODULE m = GetModuleHandleW(L"winhttp.dll")) t = SysText(e, m);
    return L"ошибка " + std::to_wstring(e) + (t.empty() ? std::wstring() : L" «" + t + L"»");
}

void LogHr(int lv, const wchar_t* mod, const std::wstring& what, HRESULT hr, const std::wstring& todo) {
    LogAt(lv, mod, what + L": " + HrMsg(hr) + (todo.empty() ? std::wstring() : L" — " + todo));
}

void LogWinErr(int lv, const wchar_t* mod, const std::wstring& what, DWORD err, const std::wstring& todo) {
    LogAt(lv, mod, what + L": " + WinErrMsg(err) + (todo.empty() ? std::wstring() : L" — " + todo));
}

std::vector<std::wstring> LogLines() {
    std::lock_guard<std::mutex> lk(g_logMx);
    std::vector<std::wstring> v;
    v.reserve(g_lines.size());
    for (const auto& e : g_lines) v.push_back(e.line);
    return v;
}

std::wstring LogFilePath() {
    std::lock_guard<std::mutex> lk(g_logMx);
    EnsurePathLocked();
    return g_logPath;
}

std::wstring LogDir() {
    const std::wstring f = LogFilePath();
    const size_t s = f.find_last_of(L"\\/");
    return s == std::wstring::npos ? ExeDir() : f.substr(0, s);
}

std::wstring CameraDllLogPath() {
    wchar_t buf[MAX_PATH] = {};
    if (!GetEnvironmentVariableW(L"LOCALAPPDATA", buf, MAX_PATH)) return L"";
    return std::wstring(buf) + L"\\WVC\\camera-dll.log";
}

void LogLoadSettings() { g_logVerbose = g_ini.Int(L"Log", L"Verbose", 0) != 0; }

// ---------------------------------------------------------------------------
// new errors: for the counter in the status bar (WVC's own and the camera DLL's)
// ---------------------------------------------------------------------------
namespace {
long long g_dllOffset = -1;
ULONGLONG g_dllCheckAt = 0;

long long FileSizeOf(const std::wstring& p) {
    WIN32_FILE_ATTRIBUTE_DATA fa{};
    if (!GetFileAttributesExW(p.c_str(), GetFileExInfoStandard, &fa)) return -1;
    return (static_cast<long long>(fa.nFileSizeHigh) << 32) | fa.nFileSizeLow;
}

std::string ReadFileRange(const std::wstring& p, long long from, long long maxBytes, long long* sizeOut) {
    std::string out;
    HANDLE h = CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return out;
    LARGE_INTEGER sz{};
    GetFileSizeEx(h, &sz);
    if (sizeOut) *sizeOut = sz.QuadPart;
    long long start = from < 0 ? (std::max)(0LL, sz.QuadPart - maxBytes) : from;
    if (start > sz.QuadPart) start = 0;
    const long long len = (std::min)(sz.QuadPart - start, maxBytes);
    if (len > 0) {
        LARGE_INTEGER li;
        li.QuadPart = start;
        SetFilePointerEx(h, li, nullptr, FILE_BEGIN);
        out.resize(static_cast<size_t>(len));
        DWORD got = 0;
        ReadFile(h, &out[0], static_cast<DWORD>(len), &got, nullptr);
        out.resize(got);
    }
    CloseHandle(h);
    return out;
}
}  // namespace

void LogTick() {
    {
        std::lock_guard<std::mutex> lk(g_logMx);
        FlushRepsLocked(GetTickCount64(), false);
    }
    const ULONGLONG now = GetTickCount64();
    if (now - g_dllCheckAt < 3000) return;
    g_dllCheckAt = now;
    const std::wstring p = CameraDllLogPath();
    const long long size = FileSizeOf(p);
    if (size < 0) return;
    if (g_dllOffset < 0 || size < g_dllOffset) {  // first look (older lines are not «new») / rotated
        g_dllOffset = g_dllOffset < 0 ? size : 0;
        if (g_dllOffset == size) return;
    }
    if (size == g_dllOffset) return;
    long long sz = 0;
    const std::string chunk = ReadFileRange(p, g_dllOffset, 256 * 1024, &sz);
    g_dllOffset += static_cast<long long>(chunk.size());
    const std::string tag = ToUtf8(L" ОШИБКА");
    for (size_t pos = chunk.find(tag); pos != std::string::npos; pos = chunk.find(tag, pos + 1)) ++g_newErrors;
}

int LogNewErrors() { return g_newErrors.load(); }

// ---------------------------------------------------------------------------
// «Справка → Журнал»
// ---------------------------------------------------------------------------
namespace {
HWND g_logWin = nullptr;
enum {
    IDL_TEXT = 10, IDL_COPY, IDL_FOLDER, IDL_CLOSE, IDL_LEVEL, IDL_MODULE, IDL_SEARCH, IDL_VERBOSE, IDL_DLL, IDL_SAVE,
    IDL_CLEAR, IDL_REPORT, IDL_INFO
};
const UINT_PTR kLogTimer = 1, kSearchTimer = 2;

struct ViewLine {
    std::wstring ts;  // "2026-12-07 14:26:00.123" (sorts as text)
    int lv = LV_INFO;
    std::wstring mod;
    const std::wstring* text = nullptr;
};

struct LogView {
    unsigned shownSeq = ~0u;
    long long shownDllSize = -2;
    bool dirty = true;
    std::wstring clearedAt;         // «Очистить вид»: lines up to this time are hidden
    std::vector<std::wstring> mods;  // module combo entries (after «Все модули»)
    std::vector<std::wstring> dllLines;
    long long dllSize = -1;
    FILETIME dllTime{};
} g_view;

const wchar_t* const kKnownMods[] = {L"Программа", L"Камера",  L"Zoom-DLL", L"Экран",     L"Веб-камера", L"Телефон",
                                     L"Медиа",     L"Окна",    L"Сцены",    L"Звук",      L"Настройки",  L"Обновление",
                                     L"Горячие клавиши", L"Трей", L"Интерфейс", L"Вывод", L"Правка"};

bool ParseLine(const std::wstring& l, ViewLine* v) {
    if (l.size() < 26 || l[4] != L'-' || l[10] != L' ') return false;
    v->ts = l.substr(0, 23);
    const std::wstring rest = l.substr(24);
    if (rest.compare(0, 6, L"ОШИБКА") == 0) v->lv = LV_ERR;
    else if (rest.compare(0, 7, L"ПРЕДУПР") == 0) v->lv = LV_WARN;
    else if (rest.compare(0, 8, L"ПОДРОБНО") == 0) v->lv = LV_DEBUG;
    else v->lv = LV_INFO;
    const size_t a = l.find(L'[', 24), b = a == std::wstring::npos ? a : l.find(L']', a);
    v->mod = (a != std::wstring::npos && b != std::wstring::npos && a < 40) ? l.substr(a + 1, b - a - 1) : L"";
    return true;
}

void ReloadDllLines() {
    const std::wstring p = CameraDllLogPath();
    WIN32_FILE_ATTRIBUTE_DATA fa{};
    if (p.empty() || !GetFileAttributesExW(p.c_str(), GetFileExInfoStandard, &fa)) {
        if (g_view.dllSize != -1) g_view.dirty = true;
        g_view.dllLines.clear();
        g_view.dllSize = -1;
        return;
    }
    const long long size = (static_cast<long long>(fa.nFileSizeHigh) << 32) | fa.nFileSizeLow;
    if (size == g_view.dllSize && CompareFileTime(&fa.ftLastWriteTime, &g_view.dllTime) == 0) return;
    g_view.dllSize = size;
    g_view.dllTime = fa.ftLastWriteTime;
    g_view.dirty = true;
    const std::string bytes = ReadFileRange(p, -1, 320 * 1024, nullptr);
    std::wstring all = FromUtf8(bytes);
    g_view.dllLines.clear();
    size_t pos = 0;
    // skip a partial first line when the file was read from the middle
    if (static_cast<long long>(bytes.size()) < size) {
        const size_t nl = all.find(L'\n');
        pos = nl == std::wstring::npos ? all.size() : nl + 1;
    }
    while (pos < all.size()) {
        size_t e = all.find(L'\n', pos);
        if (e == std::wstring::npos) e = all.size();
        std::wstring l = all.substr(pos, e - pos);
        while (!l.empty() && (l.back() == L'\r' || l.back() == L'\n')) l.pop_back();
        if (!l.empty()) g_view.dllLines.push_back(std::move(l));
        pos = e + 1;
    }
    if (g_view.dllLines.size() > 3000) g_view.dllLines.erase(g_view.dllLines.begin(), g_view.dllLines.end() - 3000);
}

std::wstring Lower(std::wstring s) {
    if (!s.empty()) CharLowerBuffW(&s[0], static_cast<DWORD>(s.size()));
    return s;
}

std::wstring GetText(HWND h) {
    const int n = GetWindowTextLengthW(h);
    std::wstring s(static_cast<size_t>(n) + 1, L'\0');
    GetWindowTextW(h, &s[0], n + 1);
    s.resize(static_cast<size_t>(n));
    return s;
}

// all lines (WVC + camera DLL) merged by time; filtered = what the window shows
std::wstring BuildText(HWND hwnd, bool filtered, int* shown, int* errs, int* warns) {
    std::vector<std::wstring> mine = LogLines();
    std::vector<ViewLine> v;
    v.reserve(mine.size() + g_view.dllLines.size());
    const bool withDll = !filtered || IsDlgButtonChecked(hwnd, IDL_DLL) == BST_CHECKED;
    for (const auto& l : mine) {
        ViewLine x;
        if (!ParseLine(l, &x)) x.ts = L"";
        x.text = &l;
        v.push_back(x);
    }
    const size_t nMine = v.size();
    if (withDll)
        for (const auto& l : g_view.dllLines) {
            ViewLine x;
            if (!ParseLine(l, &x)) continue;
            if (x.mod.empty()) x.mod = L"Zoom-DLL";
            x.text = &l;
            v.push_back(x);
        }
    if (v.size() > nMine)
        std::stable_sort(v.begin(), v.end(), [](const ViewLine& a, const ViewLine& b) { return a.ts < b.ts; });
    int lvSel = 0;
    std::wstring modSel, search;
    if (filtered) {
        lvSel = static_cast<int>(SendDlgItemMessageW(hwnd, IDL_LEVEL, CB_GETCURSEL, 0, 0));
        const int mi = static_cast<int>(SendDlgItemMessageW(hwnd, IDL_MODULE, CB_GETCURSEL, 0, 0));
        if (mi > 0 && mi - 1 < static_cast<int>(g_view.mods.size())) modSel = g_view.mods[static_cast<size_t>(mi - 1)];
        search = Lower(Trim(GetText(GetDlgItem(hwnd, IDL_SEARCH))));
    }
    std::wstring t;
    int n = 0, ne = 0, nw = 0;
    for (const auto& x : v) {
        if (filtered) {
            if (!g_view.clearedAt.empty() && x.ts <= g_view.clearedAt) continue;
            if (lvSel == 1 && x.lv != LV_ERR) continue;
            if (lvSel == 2 && x.lv > LV_WARN) continue;
            if (lvSel == 3 && x.lv == LV_DEBUG) continue;
            if (!modSel.empty() && x.mod != modSel) continue;
            if (!search.empty() && Lower(*x.text).find(search) == std::wstring::npos) continue;
        }
        t += *x.text;
        t += L"\r\n";
        ++n;
        if (x.lv == LV_ERR) ++ne;
        if (x.lv == LV_WARN) ++nw;
    }
    // modules seen: add to the combo
    if (filtered) {
        for (const auto& x : v) {
            if (x.mod.empty()) continue;
            if (std::find(g_view.mods.begin(), g_view.mods.end(), x.mod) == g_view.mods.end()) {
                g_view.mods.push_back(x.mod);
                SendDlgItemMessageW(hwnd, IDL_MODULE, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(x.mod.c_str()));
            }
        }
    }
    if (shown) *shown = n;
    if (errs) *errs = ne;
    if (warns) *warns = nw;
    return t;
}

void CopyText(HWND owner, const std::wstring& t) {
    if (!OpenClipboard(owner)) return;
    EmptyClipboard();
    const size_t bytes = (t.size() + 1) * sizeof(wchar_t);
    HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (g) {
        void* p = GlobalLock(g);
        std::memcpy(p, t.c_str(), bytes);
        GlobalUnlock(g);
        if (!SetClipboardData(CF_UNICODETEXT, g)) GlobalFree(g);
    }
    CloseClipboard();
}

std::wstring Header() {
    return L"WVC " WVC_VERSION L" — журнал (" + LogFilePath() + L"; камера в приложениях: " + CameraDllLogPath() + L")\r\n";
}

void LayoutLog(HWND hwnd) {
    RECT rc;
    GetClientRect(hwnd, &rc);
    const int m = S(8), bh = S(28), ch = S(24);
    int x = m;
    auto place = [&](int id, int w, int y, int h) {
        MoveWindow(GetDlgItem(hwnd, id), x, y, w, h, TRUE);
        x += w + S(6);
    };
    place(IDL_LEVEL, S(210), m, S(300));
    place(IDL_MODULE, S(150), m, S(400));
    const int searchW = (std::max)(S(120), static_cast<int>(rc.right) - x - m - S(170) - S(230) - S(12));
    place(IDL_SEARCH, searchW, m, ch);
    place(IDL_VERBOSE, S(170), m, ch);
    place(IDL_DLL, S(230), m, ch);
    const int top = m + ch + S(6);
    const int infoH = S(18);
    MoveWindow(GetDlgItem(hwnd, IDL_TEXT), m, top, rc.right - 2 * m, rc.bottom - top - 3 * m - bh - infoH, TRUE);
    MoveWindow(GetDlgItem(hwnd, IDL_INFO), m, rc.bottom - 2 * m - bh - infoH, rc.right - 2 * m, infoH, TRUE);
    const int y = rc.bottom - m - bh;
    x = m;
    place(IDL_COPY, S(130), y, bh);
    place(IDL_SAVE, S(110), y, bh);
    place(IDL_FOLDER, S(130), y, bh);
    place(IDL_CLEAR, S(120), y, bh);
    place(IDL_REPORT, S(150), y, bh);
    MoveWindow(GetDlgItem(hwnd, IDL_CLOSE), rc.right - m - S(100), y, S(100), bh, TRUE);
}

void RefreshLog(HWND hwnd, bool force) {
    ReloadDllLines();
    const unsigned seq = g_logSeq.load();
    if (!force && !g_view.dirty && seq == g_view.shownSeq) return;
    g_view.shownSeq = seq;
    g_view.dirty = false;
    g_newErrors = 0;  // the window is open: everything here is «seen»
    HWND ed = GetDlgItem(hwnd, IDL_TEXT);
    // keep the reader's place unless they are at the end
    SCROLLINFO si{sizeof(si), SIF_ALL};
    GetScrollInfo(ed, SB_VERT, &si);
    const bool atEnd = si.nMax <= 0 || si.nPos + static_cast<int>(si.nPage) >= si.nMax - 1;
    const int first = static_cast<int>(SendMessageW(ed, EM_GETFIRSTVISIBLELINE, 0, 0));
    int n = 0, ne = 0, nw = 0;
    const std::wstring t = BuildText(hwnd, true, &n, &ne, &nw);
    SendMessageW(ed, WM_SETREDRAW, FALSE, 0);
    SetWindowTextW(ed, t.c_str());
    if (atEnd) {
        SendMessageW(ed, EM_SETSEL, static_cast<WPARAM>(-1), -1);
        SendMessageW(ed, EM_SCROLLCARET, 0, 0);
    } else {
        SendMessageW(ed, EM_LINESCROLL, 0, first);
    }
    SendMessageW(ed, WM_SETREDRAW, TRUE, 0);
    InvalidateRect(ed, nullptr, TRUE);
    std::wstring info = L"Строк: " + std::to_wstring(n) + L" · ошибок: " + std::to_wstring(ne) + L" · предупреждений: " +
                        std::to_wstring(nw) + L"   ·   файл: " + LogFilePath();
    if (!g_view.clearedAt.empty()) info += L"   ·   вид очищен в " + g_view.clearedAt.substr(11, 8);
    SetWindowTextW(GetDlgItem(hwnd, IDL_INFO), info.c_str());
}

bool SaveTextFile(const std::wstring& path, const std::wstring& text) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    const std::string u = "\xEF\xBB\xBF" + ToUtf8(text);
    DWORD wr = 0;
    const BOOL ok = WriteFile(h, u.data(), static_cast<DWORD>(u.size()), &wr, nullptr);
    CloseHandle(h);
    return ok && wr == u.size();
}

void DoSave(HWND hwnd) {
    wchar_t file[MAX_PATH] = L"wvc-журнал.txt";
    OPENFILENAMEW of{sizeof(of)};
    of.hwndOwner = hwnd;
    of.lpstrFilter = L"Текст (*.txt)\0*.txt\0Все файлы\0*.*\0";
    of.lpstrFile = file;
    of.nMaxFile = MAX_PATH;
    of.lpstrDefExt = L"txt";
    of.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (!GetSaveFileNameW(&of)) return;
    if (SaveTextFile(file, Header() + BuildText(hwnd, false, nullptr, nullptr, nullptr))) {
        LogAt(LV_INFO, L"Интерфейс", std::wstring(L"Журнал сохранён в ") + file);
    } else {
        const DWORD e = GetLastError();
        LogWinErr(LV_ERR, L"Интерфейс", std::wstring(L"Не удалось сохранить журнал в ") + file, e,
                  L"выберите другую папку (например, «Документы»)");
        MessageBoxW(hwnd, (L"Не удалось сохранить файл: " + WinErrMsg(e)).c_str(), L"WVC", MB_ICONERROR);
    }
}

void DoReport(HWND hwnd) {
    SetWindowTextW(GetDlgItem(hwnd, IDL_REPORT), L"Собираю…");
    HCURSOR old = SetCursor(LoadCursor(nullptr, IDC_WAIT));
    std::wstring path, err;
    HangExpect(true);
    const bool ok = BuildReport(hwnd, &path, &err);
    HangExpect(false);
    SetCursor(old);
    SetWindowTextW(GetDlgItem(hwnd, IDL_REPORT), L"Собрать отчёт");
    if (ok) {
        const std::wstring args = L"/select,\"" + path + L"\"";
        ShellExecuteW(hwnd, nullptr, L"explorer.exe", args.c_str(), nullptr, SW_SHOWNORMAL);
        MessageBoxW(hwnd,
                    (L"Отчёт сохранён на рабочем столе:\n" + path +
                     L"\n\nПришлите этот файл. В нём журналы WVC и камеры, настройки (без паролей и путей к вашей папке "
                     L"пользователя), версия Windows, список камер и звуковых устройств и последние аварийные дампы.")
                        .c_str(),
                    L"WVC — отчёт", MB_ICONINFORMATION);
    } else {
        MessageBoxW(hwnd, (L"Отчёт не собран: " + err).c_str(), L"WVC — отчёт", MB_ICONERROR);
    }
}

LRESULT CALLBACK LogProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_SIZE: LayoutLog(hwnd); return 0;
    case WM_GETMINMAXINFO: {
        auto* mm = reinterpret_cast<MINMAXINFO*>(lp);
        mm->ptMinTrackSize.x = S(900);
        mm->ptMinTrackSize.y = S(320);
        return 0;
    }
    case WM_TIMER:
        if (wp == kSearchTimer) {
            KillTimer(hwnd, kSearchTimer);
            RefreshLog(hwnd, true);
        } else {
            RefreshLog(hwnd, false);
        }
        return 0;
    case WM_CTLCOLOREDIT:
    case WM_CTLCOLORLISTBOX:
    case WM_CTLCOLORSTATIC:
    case WM_CTLCOLORBTN: {
        HDC dc = reinterpret_cast<HDC>(wp);
        const bool info = reinterpret_cast<HWND>(lp) == GetDlgItem(hwnd, IDL_INFO);
        SetTextColor(dc, info ? kDarkDim : kDarkText);
        SetBkColor(dc, msg == WM_CTLCOLORSTATIC || msg == WM_CTLCOLORBTN ? kDarkBg : kDarkList);
        if (msg == WM_CTLCOLORSTATIC && reinterpret_cast<HWND>(lp) == GetDlgItem(hwnd, IDL_TEXT)) {
            SetBkColor(dc, kDarkList);
            return reinterpret_cast<LRESULT>(g_brList);
        }
        return reinterpret_cast<LRESULT>(msg == WM_CTLCOLORSTATIC || msg == WM_CTLCOLORBTN ? g_brDark : g_brList);
    }
    case WM_ERASEBKGND: {
        RECT rc;
        GetClientRect(hwnd, &rc);
        FillRect(reinterpret_cast<HDC>(wp), &rc, g_brDark);
        return 1;
    }
    case WM_COMMAND:
        switch (LOWORD(wp)) {
        case IDL_LEVEL:
        case IDL_MODULE:
            if (HIWORD(wp) == CBN_SELCHANGE) RefreshLog(hwnd, true);
            return 0;
        case IDL_SEARCH:
            if (HIWORD(wp) == EN_CHANGE) SetTimer(hwnd, kSearchTimer, 250, nullptr);
            return 0;
        case IDL_DLL:
            RefreshLog(hwnd, true);
            return 0;
        case IDL_VERBOSE: {
            const bool on = IsDlgButtonChecked(hwnd, IDL_VERBOSE) == BST_CHECKED;
            if (on) g_logVerbose = true;
            LogAt(LV_INFO, L"Программа", on ? L"Подробный журнал включён (уровень «Подробно»)" : L"Подробный журнал выключен");
            g_logVerbose = on;
            g_ini.SetInt(L"Log", L"Verbose", on ? 1 : 0);
            g_projDirty = true;
            return 0;
        }
        case IDL_COPY:
            CopyText(hwnd, Header() + BuildText(hwnd, false, nullptr, nullptr, nullptr));
            SetWindowTextW(GetDlgItem(hwnd, IDL_COPY), L"Скопировано ✓");
            return 0;
        case IDL_SAVE: DoSave(hwnd); return 0;
        case IDL_CLEAR: {
            SYSTEMTIME st;
            GetLocalTime(&st);
            wchar_t ts[40];
            swprintf(ts, 40, L"%04u-%02u-%02u %02u:%02u:%02u.%03u", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute,
                     st.wSecond, st.wMilliseconds);
            g_view.clearedAt = ts;
            RefreshLog(hwnd, true);
            return 0;
        }
        case IDL_REPORT: DoReport(hwnd); return 0;
        case IDL_FOLDER: {
            const std::wstring f = LogFilePath();
            if (!f.empty()) {
                const std::wstring args = L"/select,\"" + f + L"\"";
                ShellExecuteW(hwnd, nullptr, L"explorer.exe", args.c_str(), nullptr, SW_SHOWNORMAL);
            }
            return 0;
        }
        case IDL_CLOSE:
        case IDCANCEL: DestroyWindow(hwnd); return 0;
        }
        break;
    case WM_CLOSE: DestroyWindow(hwnd); return 0;
    case WM_DESTROY:
        KillTimer(hwnd, kLogTimer);
        KillTimer(hwnd, kSearchTimer);
        g_logWin = nullptr;
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

HWND LogChild(HWND parent, const wchar_t* cls, const wchar_t* text, DWORD style, int id, const wchar_t* theme) {
    HWND h = CreateWindowExW(0, cls, text, WS_CHILD | WS_VISIBLE | style, 0, 0, 10, 10, parent,
                             reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), g_hInst, nullptr);
    SendMessageW(h, WM_SETFONT, reinterpret_cast<WPARAM>(g_font), FALSE);
    if (theme) SetWindowTheme(h, theme, nullptr);
    return h;
}
}  // namespace

void OpenLogWindow() {
    g_newErrors = 0;
    if (g_logWin) {
        ShowWindow(g_logWin, SW_SHOWNORMAL);
        SetForegroundWindow(g_logWin);
        return;
    }
    static bool reg = false;
    if (!reg) {
        WNDCLASSW wc{};
        wc.lpfnWndProc = LogProc;
        wc.hInstance = g_hInst;
        wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
        wc.hIcon = LoadIconW(g_hInst, MAKEINTRESOURCEW(1));
        wc.lpszClassName = L"WVCLog";
        RegisterClassW(&wc);
        reg = true;
    }
    RECT mr{0, 0, 1280, 800};
    if (g_main) GetWindowRect(g_main, &mr);
    const int w = S(1060), h = S(600);
    g_logWin = CreateWindowExW(0, L"WVCLog", L"WVC — журнал", WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
                               mr.left + ((mr.right - mr.left) - w) / 2, mr.top + ((mr.bottom - mr.top) - h) / 2, w, h,
                               nullptr, nullptr, g_hInst, nullptr);
    if (g_logWin) ApplyCaptureExclusion();  // 0.18
    if (!g_logWin) {
        LogWinErr(LV_ERR, L"Интерфейс", L"Окно журнала не открылось", GetLastError());
        return;
    }
    DarkTitle(g_logWin);
    HWND lv = LogChild(g_logWin, L"COMBOBOX", L"", WS_TABSTOP | CBS_DROPDOWNLIST | WS_VSCROLL, IDL_LEVEL, L"DarkMode_CFD");
    for (const wchar_t* s : {L"Все уровни", L"Только ошибки", L"Ошибки и предупреждения", L"Без «Подробно»"})
        SendMessageW(lv, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(s));
    SendMessageW(lv, CB_SETCURSEL, 0, 0);
    HWND md = LogChild(g_logWin, L"COMBOBOX", L"", WS_TABSTOP | CBS_DROPDOWNLIST | WS_VSCROLL, IDL_MODULE, L"DarkMode_CFD");
    SendMessageW(md, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Все модули"));
    g_view = LogView();
    for (const wchar_t* m : kKnownMods) {
        g_view.mods.push_back(m);
        SendMessageW(md, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(m));
    }
    SendMessageW(md, CB_SETCURSEL, 0, 0);
    HWND se = LogChild(g_logWin, L"EDIT", L"", WS_TABSTOP | ES_AUTOHSCROLL | WS_BORDER, IDL_SEARCH, L"DarkMode_CFD");
    SendMessageW(se, EM_SETCUEBANNER, TRUE, reinterpret_cast<LPARAM>(L"Поиск…"));
    HWND vb = LogChild(g_logWin, L"BUTTON", L"Писать «Подробно»", WS_TABSTOP | BS_AUTOCHECKBOX, IDL_VERBOSE, L"");
    SendMessageW(vb, BM_SETCHECK, g_logVerbose ? BST_CHECKED : BST_UNCHECKED, 0);
    HWND dl = LogChild(g_logWin, L"BUTTON", L"Показывать камеру в Zoom ([Zoom-DLL])", WS_TABSTOP | BS_AUTOCHECKBOX, IDL_DLL, L"");
    SendMessageW(dl, BM_SETCHECK, BST_CHECKED, 0);
    HWND ed = LogChild(g_logWin, L"EDIT", L"",
                       WS_VSCROLL | WS_HSCROLL | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL | ES_AUTOHSCROLL, IDL_TEXT,
                       L"DarkMode_Explorer");
    HFONT mono = CreateFontW(-MulDiv(9, static_cast<int>(g_dpi), 72), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                             DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, FIXED_PITCH,
                             L"Consolas");
    SendMessageW(ed, WM_SETFONT, reinterpret_cast<WPARAM>(mono), FALSE);
    SendMessageW(ed, EM_SETLIMITTEXT, 0, 0);
    LogChild(g_logWin, L"STATIC", L"", SS_LEFT | SS_ENDELLIPSIS | SS_NOPREFIX, IDL_INFO, nullptr);
    struct B {
        int id;
        const wchar_t* text;
    };
    for (const B& b : {B{IDL_COPY, L"Копировать всё"}, B{IDL_SAVE, L"Сохранить…"}, B{IDL_FOLDER, L"Открыть папку"},
                       B{IDL_CLEAR, L"Очистить вид"}, B{IDL_REPORT, L"Собрать отчёт"}, B{IDL_CLOSE, L"Закрыть"}})
        LogChild(g_logWin, L"BUTTON", b.text, WS_TABSTOP | BS_PUSHBUTTON, b.id, L"DarkMode_Explorer");
    LayoutLog(g_logWin);
    RefreshLog(g_logWin, true);
    SetTimer(g_logWin, kLogTimer, 1000, nullptr);
    ShowWindow(g_logWin, SW_SHOWNORMAL);
}
