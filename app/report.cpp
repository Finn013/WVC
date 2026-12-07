// WVC 0.17: «Собрать отчёт» — one zip on the Desktop to send when something does not work:
// wvc.log (+.1), camera-dll.log (+.1), settings.ini without secrets, system.txt (WVC, Windows, CPU / memory,
// monitors, video adapters, cameras (Media Foundation and DirectShow), sound devices, camera registration) and the
// newest crash / hang dumps. The user's profile folder is replaced with %USERPROFILE% in the text files.
// The zip is written by hand (stored, no compression): no extra libraries.
#include "common.h"

#include <dshow.h>
#include <mmdeviceapi.h>
#include <dxgi.h>

namespace {
// --- minimal zip writer (method 0 = stored, UTF-8 names) ---
uint32_t Crc32(const uint8_t* p, size_t n, uint32_t crc = 0) {
    static uint32_t table[256];
    static bool init = false;
    if (!init) {
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            table[i] = c;
        }
        init = true;
    }
    crc = ~crc;
    for (size_t i = 0; i < n; ++i) crc = table[(crc ^ p[i]) & 0xFF] ^ (crc >> 8);
    return ~crc;
}

struct ZipEntry {
    std::string name;
    uint32_t crc = 0, size = 0, offset = 0;
    uint16_t time = 0, date = 0;
};

class ZipWriter {
public:
    explicit ZipWriter(HANDLE h) : h_(h) {}
    bool Add(const std::wstring& name, const std::string& data) {
        if (data.size() > 0x7FFFFFFF || pos_ > 0x7FFFFFFF) return false;
        ZipEntry e;
        e.name = ToUtf8(name);
        e.crc = Crc32(reinterpret_cast<const uint8_t*>(data.data()), data.size());
        e.size = static_cast<uint32_t>(data.size());
        e.offset = pos_;
        SYSTEMTIME st;
        GetLocalTime(&st);
        e.time = static_cast<uint16_t>((st.wHour << 11) | (st.wMinute << 5) | (st.wSecond / 2));
        e.date = static_cast<uint16_t>(((st.wYear - 1980) << 9) | (st.wMonth << 5) | st.wDay);
        std::string hdr;
        Put32(hdr, 0x04034b50);
        Put16(hdr, 20);
        Put16(hdr, 0x0800);  // UTF-8 names
        Put16(hdr, 0);
        Put16(hdr, e.time);
        Put16(hdr, e.date);
        Put32(hdr, e.crc);
        Put32(hdr, e.size);
        Put32(hdr, e.size);
        Put16(hdr, static_cast<uint16_t>(e.name.size()));
        Put16(hdr, 0);
        hdr += e.name;
        if (!Write(hdr) || !Write(data)) return false;
        entries_.push_back(e);
        return true;
    }
    bool Finish() {
        const uint32_t cdStart = pos_;
        std::string cd;
        for (const auto& e : entries_) {
            Put32(cd, 0x02014b50);
            Put16(cd, 20);
            Put16(cd, 20);
            Put16(cd, 0x0800);
            Put16(cd, 0);
            Put16(cd, e.time);
            Put16(cd, e.date);
            Put32(cd, e.crc);
            Put32(cd, e.size);
            Put32(cd, e.size);
            Put16(cd, static_cast<uint16_t>(e.name.size()));
            Put16(cd, 0);
            Put16(cd, 0);
            Put16(cd, 0);
            Put16(cd, 0);
            Put32(cd, 0);
            Put32(cd, e.offset);
            cd += e.name;
        }
        if (!Write(cd)) return false;
        std::string end;
        Put32(end, 0x06054b50);
        Put16(end, 0);
        Put16(end, 0);
        Put16(end, static_cast<uint16_t>(entries_.size()));
        Put16(end, static_cast<uint16_t>(entries_.size()));
        Put32(end, static_cast<uint32_t>(cd.size()));
        Put32(end, cdStart);
        Put16(end, 0);
        return Write(end);
    }

private:
    static void Put16(std::string& s, uint16_t v) {
        s += static_cast<char>(v & 0xFF);
        s += static_cast<char>(v >> 8);
    }
    static void Put32(std::string& s, uint32_t v) {
        Put16(s, static_cast<uint16_t>(v & 0xFFFF));
        Put16(s, static_cast<uint16_t>(v >> 16));
    }
    bool Write(const std::string& s) {
        size_t done = 0;
        while (done < s.size()) {
            DWORD wr = 0;
            const DWORD chunk = static_cast<DWORD>((std::min)(s.size() - done, static_cast<size_t>(1 << 24)));
            if (!WriteFile(h_, s.data() + done, chunk, &wr, nullptr) || wr != chunk) return false;
            done += wr;
        }
        pos_ += static_cast<uint32_t>(s.size());
        return true;
    }
    HANDLE h_;
    uint32_t pos_ = 0;
    std::vector<ZipEntry> entries_;
};

bool ReadAll(const std::wstring& path, std::string* out, size_t maxBytes = 64u << 20) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz{};
    GetFileSizeEx(h, &sz);
    if (sz.QuadPart < 0 || static_cast<unsigned long long>(sz.QuadPart) > maxBytes) {
        CloseHandle(h);
        return false;
    }
    out->resize(static_cast<size_t>(sz.QuadPart));
    DWORD got = 0;
    const BOOL ok = out->empty() || ReadFile(h, &(*out)[0], static_cast<DWORD>(out->size()), &got, nullptr);
    CloseHandle(h);
    if (!ok) return false;
    out->resize(got);
    return true;
}

std::wstring g_profile;  // C:\Users\name

std::wstring Anon(std::wstring t) {
    if (g_profile.size() < 4) return t;
    for (size_t p = 0;;) {
        // case-insensitive search
        size_t found = std::wstring::npos;
        for (size_t i = p; i + g_profile.size() <= t.size(); ++i)
            if (_wcsnicmp(t.c_str() + i, g_profile.c_str(), g_profile.size()) == 0) {
                found = i;
                break;
            }
        if (found == std::wstring::npos) break;
        t.replace(found, g_profile.size(), L"%USERPROFILE%");
        p = found + 13;
    }
    return t;
}

std::string AnonUtf8(const std::string& u8) { return ToUtf8(Anon(FromUtf8(u8))); }

// settings.ini: values of keys that look secret are replaced; the user's folder is hidden
std::string SanitizedIni() {
    std::string raw;
    if (!ReadAll(IniPath(), &raw)) return "(settings.ini не прочитан)\r\n";
    IniDoc d;
    if (!d.LoadText(raw.size() >= 2 && static_cast<unsigned char>(raw[0]) == 0xFF
                        ? std::wstring(reinterpret_cast<const wchar_t*>(raw.data() + 2), (raw.size() - 2) / 2)
                        : FromUtf8(raw)))
        return "(settings.ini не разобран)\r\n";
    std::wstring t;
    for (const auto& s : d.secs) {
        t += L"[" + s.first + L"]\r\n";
        for (const auto& kv : s.second) {
            std::wstring k = kv.first, lk = k;
            for (auto& c : lk) c = static_cast<wchar_t>(towlower(c));
            const bool secret = lk.find(L"pass") != std::wstring::npos || lk.find(L"token") != std::wstring::npos ||
                                lk.find(L"secret") != std::wstring::npos || lk.find(L"pin") != std::wstring::npos ||
                                lk.find(L"key") != std::wstring::npos || lk.find(L"пароль") != std::wstring::npos;
            t += k + L"=" + (secret && !kv.second.empty() ? std::wstring(L"***") : kv.second) + L"\r\n";
        }
        t += L"\r\n";
    }
    return ToUtf8(Anon(t));
}

std::wstring RegStr(HKEY root, const wchar_t* key, const wchar_t* name) {
    wchar_t buf[512] = {};
    DWORD size = sizeof(buf) - sizeof(wchar_t), type = 0;
    if (RegGetValueW(root, key, name, RRF_RT_REG_SZ, &type, buf, &size) != ERROR_SUCCESS) return L"";
    return buf;
}
DWORD RegDword(HKEY root, const wchar_t* key, const wchar_t* name) {
    DWORD v = 0, size = sizeof(v), type = 0;
    if (RegGetValueW(root, key, name, RRF_RT_REG_DWORD, &type, &v, &size) != ERROR_SUCCESS) return 0;
    return v;
}

std::wstring WindowsText() {
    typedef LONG(WINAPI * RtlGetVersionFn)(OSVERSIONINFOW*);
    OSVERSIONINFOW vi{};
    vi.dwOSVersionInfoSize = sizeof(vi);
    HMODULE nt = GetModuleHandleW(L"ntdll.dll");
    auto fn = nt ? reinterpret_cast<RtlGetVersionFn>(reinterpret_cast<void*>(GetProcAddress(nt, "RtlGetVersion"))) : nullptr;
    if (fn) fn(&vi);
    const wchar_t* cv = L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion";
    std::wstring prod = RegStr(HKEY_LOCAL_MACHINE, cv, L"ProductName");
    if (vi.dwBuildNumber >= 22000 && prod.find(L"Windows 10") != std::wstring::npos)
        prod.replace(prod.find(L"Windows 10"), 10, L"Windows 11");  // the registry still says 10 on 11
    wchar_t b[200];
    swprintf(b, 200, L"%lu.%lu.%lu.%lu", vi.dwMajorVersion, vi.dwMinorVersion, vi.dwBuildNumber,
             RegDword(HKEY_LOCAL_MACHINE, cv, L"UBR"));
    return prod + L" " + RegStr(HKEY_LOCAL_MACHINE, cv, L"DisplayVersion") + L", сборка " + b;
}

std::wstring AudioDevicesText() {
    std::wstring t;
    IMMDeviceEnumerator* en = nullptr;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator),
                                reinterpret_cast<void**>(&en))))
        return L"  (IMMDeviceEnumerator недоступен)\r\n";
    static const PROPERTYKEY kName = {{0xa45c254e, 0xdf1c, 0x4efd, {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}}, 14};
    for (int flow = 0; flow < 2; ++flow) {
        t += flow == 0 ? L"Вывод звука:\r\n" : L"Микрофоны / запись:\r\n";
        std::wstring defId;
        IMMDevice* def = nullptr;
        if (SUCCEEDED(en->GetDefaultAudioEndpoint(flow == 0 ? eRender : eCapture, eConsole, &def)) && def) {
            LPWSTR id = nullptr;
            if (SUCCEEDED(def->GetId(&id)) && id) {
                defId = id;
                CoTaskMemFree(id);
            }
            def->Release();
        }
        IMMDeviceCollection* col = nullptr;
        if (SUCCEEDED(en->EnumAudioEndpoints(flow == 0 ? eRender : eCapture, DEVICE_STATE_ACTIVE, &col)) && col) {
            UINT n = 0;
            col->GetCount(&n);
            for (UINT i = 0; i < n; ++i) {
                IMMDevice* d = nullptr;
                if (FAILED(col->Item(i, &d)) || !d) continue;
                std::wstring name = L"?", id;
                LPWSTR pid = nullptr;
                if (SUCCEEDED(d->GetId(&pid)) && pid) {
                    id = pid;
                    CoTaskMemFree(pid);
                }
                IPropertyStore* ps = nullptr;
                if (SUCCEEDED(d->OpenPropertyStore(STGM_READ, &ps)) && ps) {
                    PROPVARIANT v;
                    PropVariantInit(&v);
                    if (SUCCEEDED(ps->GetValue(kName, &v)) && v.vt == VT_LPWSTR && v.pwszVal) name = v.pwszVal;
                    PropVariantClear(&v);
                    ps->Release();
                }
                t += L"  " + name + (id == defId ? L"  [по умолчанию]" : L"") + L"\r\n";
                d->Release();
            }
            if (!n) t += L"  (нет)\r\n";
            col->Release();
        }
    }
    en->Release();
    return t;
}

std::wstring DirectShowCamerasText() {
    std::wstring t;
    ICreateDevEnum* de = nullptr;
    if (FAILED(CoCreateInstance(CLSID_SystemDeviceEnum, nullptr, CLSCTX_INPROC_SERVER, IID_ICreateDevEnum,
                                reinterpret_cast<void**>(&de))))
        return L"  (DirectShow недоступен)\r\n";
    IEnumMoniker* em = nullptr;
    if (de->CreateClassEnumerator(CLSID_VideoInputDeviceCategory, &em, 0) == S_OK && em) {
        IMoniker* m = nullptr;
        while (em->Next(1, &m, nullptr) == S_OK) {
            IPropertyBag* bag = nullptr;
            if (SUCCEEDED(m->BindToStorage(nullptr, nullptr, IID_IPropertyBag, reinterpret_cast<void**>(&bag))) && bag) {
                VARIANT v;
                VariantInit(&v);
                if (SUCCEEDED(bag->Read(L"FriendlyName", &v, nullptr)) && v.vt == VT_BSTR) t += L"  " + std::wstring(v.bstrVal) + L"\r\n";
                VariantClear(&v);
                bag->Release();
            }
            m->Release();
        }
        em->Release();
    }
    de->Release();
    return t.empty() ? L"  (нет)\r\n" : t;
}

std::wstring AdaptersText() {
    std::wstring t;
    IDXGIFactory1* f = nullptr;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&f)))) return L"  (DXGI недоступен)\r\n";
    for (UINT a = 0;; ++a) {
        IDXGIAdapter1* ad = nullptr;
        if (f->EnumAdapters1(a, &ad) == DXGI_ERROR_NOT_FOUND) break;
        DXGI_ADAPTER_DESC1 d{};
        ad->GetDesc1(&d);
        wchar_t b[300];
        swprintf(b, 300, L"  %ls, %llu МБ видеопамяти%ls\r\n", d.Description,
                 static_cast<unsigned long long>(d.DedicatedVideoMemory >> 20),
                 (d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) ? L" (программный)" : L"");
        t += b;
        ad->Release();
    }
    f->Release();
    return t;
}

std::wstring SystemText() {
    std::wstring t;
    t += L"WVC " WVC_VERSION L" (сборка от " + FromUtf8(__DATE__) + L")\r\n";
    t += L"Программа: " + ExePath() + L"\r\nНастройки: " + IniPath() + L"\r\nЖурнал: " + LogFilePath() +
         L"\r\nЖурнал камеры: " + CameraDllLogPath() + L"\r\n";
    SYSTEMTIME st;
    GetLocalTime(&st);
    wchar_t b[256];
    swprintf(b, 256, L"Отчёт собран: %04u-%02u-%02u %02u:%02u:%02u\r\n\r\n", st.wYear, st.wMonth, st.wDay, st.wHour,
             st.wMinute, st.wSecond);
    t += b;
    t += L"Windows: " + WindowsText() + L"\r\n";
    t += L"Процессор: " + Trim(RegStr(HKEY_LOCAL_MACHINE, L"HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0",
                                       L"ProcessorNameString")) + L"\r\n";
    MEMORYSTATUSEX ms{sizeof(ms)};
    GlobalMemoryStatusEx(&ms);
    swprintf(b, 256, L"Память: %.1f ГБ, свободно %.1f ГБ; ядер: %lu\r\n", ms.ullTotalPhys / 1073741824.0,
             ms.ullAvailPhys / 1073741824.0, static_cast<unsigned long>(std::thread::hardware_concurrency()));
    t += b;
    swprintf(b, 256, L"Масштаб экрана (DPI): %u\r\n\r\n", GetDpiForSystem());
    t += b;
    t += L"Мониторы:\r\n";
    for (const auto& m : Monitors()) {
        swprintf(b, 256, L"  %ls: %ldx%ld в точке (%ld,%ld)%ls\r\n", m.device.c_str(), m.rc.right - m.rc.left,
                 m.rc.bottom - m.rc.top, m.rc.left, m.rc.top, m.primary ? L" — основной" : L"");
        t += b;
    }
    t += L"Видеоадаптеры:\r\n" + AdaptersText() + L"\r\n";
    t += L"Камеры (Media Foundation, без WVC Camera):\r\n";
    const auto cams = EnumWebcams();
    for (const auto& c : cams) t += L"  " + c.name + L"\r\n";
    if (cams.empty()) t += L"  (нет)\r\n";
    t += L"Камеры (DirectShow — как их видит Zoom):\r\n" + DirectShowCamerasText() + L"\r\n";
    t += AudioDevicesText() + L"\r\n";
    t += L"Регистрация камеры:\r\n" + CameraRegText() + L"\r\n";
    swprintf(b, 256, L"Камера WVC сейчас: %ls, %dx%d, %d к/с; трансляция: %ls\r\n", g_camOk ? L"создана" : L"не создана",
             g_camW.load(), g_camH.load(), g_camFps.load(), g_streaming ? (g_paused ? L"пауза" : L"идёт") : L"остановлена");
    t += b;
    const CamReaderInfo ri = CameraReaderInfo();
    if (ri.known) {
        swprintf(b, 256, L"Камеру читает приложение: %ls (последний кадр %u мс назад, версия DLL %u, поколение %u)\r\n",
                 ri.reading ? L"да" : ri.oldReader ? L"да, старая DLL" : L"нет", ri.msSinceRead, ri.readerVersion, ri.generation);
        t += b;
    }
    return Anon(t);
}

std::wstring DesktopDir() {
    PWSTR p = nullptr;
    std::wstring d;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Desktop, 0, nullptr, &p)) && p) d = p;
    if (p) CoTaskMemFree(p);
    return d;
}
}  // namespace

bool BuildReport(HWND owner, std::wstring* path, std::wstring* err) {
    (void)owner;
    {
        wchar_t prof[MAX_PATH] = {};
        if (GetEnvironmentVariableW(L"USERPROFILE", prof, MAX_PATH)) g_profile = prof;
    }
    LogTick();  // pending «повторилось N раз» into the file first
    std::wstring dir = DesktopDir();
    if (dir.empty() || GetFileAttributesW(dir.c_str()) == INVALID_FILE_ATTRIBUTES) dir = LogDir();
    SYSTEMTIME st;
    GetLocalTime(&st);
    wchar_t name[80];
    swprintf(name, 80, L"\\WVC-отчёт-%04u-%02u-%02u_%02u%02u%02u.zip", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute,
             st.wSecond);
    *path = dir + name;
    HANDLE h = CreateFileW(path->c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        const DWORD e = GetLastError();
        *err = L"не удалось создать " + *path + L": " + WinErrMsg(e);
        LogWinErr(LV_ERR, L"Интерфейс", L"Отчёт: не удалось создать файл " + *path, e, L"проверьте, что рабочий стол доступен для записи");
        return false;
    }
    ZipWriter z(h);
    bool ok = true;
    int files = 0;
    auto addFile = [&](const std::wstring& src, const std::wstring& as, bool text) {
        std::string data;
        if (src.empty() || !ReadAll(src, &data)) return;
        if (text) data = AnonUtf8(data);
        ok = ok && z.Add(as, data);
        ++files;
    };
    ok = ok && z.Add(L"system.txt", "\xEF\xBB\xBF" + ToUtf8(SystemText()));
    ok = ok && z.Add(L"settings.ini", "\xEF\xBB\xBF" + SanitizedIni());
    const std::wstring lf = LogFilePath(), cf = CameraDllLogPath();
    addFile(lf, L"wvc.log", true);
    addFile(lf + L".1", L"wvc.log.1", true);
    addFile(cf, L"camera-dll.log", true);
    addFile(cf + L".1", L"camera-dll.log.1", true);
    const auto dumps = CrashDumpFiles();
    for (size_t i = 0; i < dumps.size() && i < 3; ++i) addFile(dumps[i], L"dumps/" + FileNameOf(dumps[i]), false);
    std::string seen;
    if (ReadAll(LogDir() + L"\\last-crash.txt.seen", &seen)) ok = ok && z.Add(L"last-crash.txt", AnonUtf8(seen));
    ok = ok && z.Finish();
    CloseHandle(h);
    if (!ok) {
        const DWORD e = GetLastError();
        DeleteFileW(path->c_str());
        *err = L"ошибка записи zip: " + WinErrMsg(e);
        LogWinErr(LV_ERR, L"Интерфейс", L"Отчёт: ошибка записи " + *path, e, L"освободите место на диске");
        return false;
    }
    LogAt(LV_INFO, L"Интерфейс", L"Отчёт собран: " + *path + L" (" + std::to_wstring(files + 2) + L" файлов, дампов: " +
                                     std::to_wstring((std::min)(dumps.size(), static_cast<size_t>(3))) + L")");
    return true;
}
