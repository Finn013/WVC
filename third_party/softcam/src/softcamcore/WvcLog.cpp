#include "WvcLog.h"

#include <cstdarg>
#include <cstdio>
#include <cwchar>
#include <string>

namespace softcam {

volatile DWORD g_lastShmemError = 0;

namespace {

SRWLOCK s_lock = SRWLOCK_INIT;
bool s_init = false;
wchar_t s_path[MAX_PATH + 32] = {};
wchar_t s_proc[160] = {};

struct Rep
{
    wchar_t text[256];
    int level;
    ULONGLONG first;
    unsigned n;
};
Rep s_reps[12] = {};

const unsigned long kMaxBytes = 512 * 1024;
const ULONGLONG kWindowMs = 10000;

void initOnce()
{
    if (s_init) return;
    s_init = true;
    wchar_t buf[MAX_PATH] = {};
    DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", buf, MAX_PATH);
    if (n > 0 && n < MAX_PATH - 40)
    {
        std::wstring d = std::wstring(buf) + L"\\WVC";
        CreateDirectoryW(d.c_str(), nullptr);
        swprintf(s_path, sizeof(s_path) / sizeof(s_path[0]), L"%ls\\camera-dll.log", d.c_str());
    }
    wchar_t exe[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    const wchar_t* name = wcsrchr(exe, L'\\');
    name = name ? name + 1 : exe;
    swprintf(s_proc, sizeof(s_proc) / sizeof(s_proc[0]), L"%ls pid %lu %ls", name[0] ? name : L"?",
             (unsigned long)GetCurrentProcessId(), sizeof(void*) == 8 ? L"x64" : L"x86");
}

const wchar_t* levelName(int level)
{
    switch (level)
    {
    case WL_ERR: return L"ОШИБКА  ";
    case WL_WARN: return L"ПРЕДУПР ";
    default: return L"ИНФО    ";
    }
}

void writeRaw(int level, const wchar_t* text)
{
    if (!s_path[0]) return;
    SYSTEMTIME st;
    GetLocalTime(&st);
    wchar_t line[1024];
    int n = swprintf(line, 1024, L"%04u-%02u-%02u %02u:%02u:%02u.%03u %ls[Zoom-DLL] %ls: %ls\r\n", st.wYear, st.wMonth,
                     st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, levelName(level), s_proc, text);
    if (n <= 0)
    {
        n = (int)wcslen(line);
        if (n < 2) return;
    }
    char u8[3200];
    const int b = WideCharToMultiByte(CP_UTF8, 0, line, n, u8, (int)sizeof(u8), nullptr, nullptr);
    if (b <= 0) return;
    WIN32_FILE_ATTRIBUTE_DATA fa{};
    if (GetFileAttributesExW(s_path, GetFileExInfoStandard, &fa) && (fa.nFileSizeHigh || fa.nFileSizeLow > kMaxBytes))
    {
        wchar_t old[MAX_PATH + 40];
        swprintf(old, MAX_PATH + 40, L"%ls.1", s_path);
        MoveFileExW(s_path, old, MOVEFILE_REPLACE_EXISTING);
    }
    HANDLE h = CreateFileW(s_path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    DWORD wr = 0;
    WriteFile(h, u8, (DWORD)b, &wr, nullptr);
    CloseHandle(h);
}

void flushLocked(ULONGLONG now, bool all)
{
    for (auto& r : s_reps)
    {
        if (!r.text[0]) continue;
        if (!all && now - r.first < kWindowMs) continue;
        if (r.n)
        {
            wchar_t t[400];
            swprintf(t, 400, L"… повторилось %u раз за %u с: %ls", r.n, (unsigned)((now - r.first) / 1000), r.text);
            writeRaw(r.level, t);
        }
        r.text[0] = 0;
    }
}

} // namespace

void wvcLog(int level, const wchar_t* fmt, ...)
{
    const DWORD savedErr = GetLastError();
    wchar_t text[256];
    va_list ap;
    va_start(ap, fmt);
    int n = vswprintf(text, 256, fmt, ap);
    va_end(ap);
    if (n < 0) text[255] = 0;
    AcquireSRWLockExclusive(&s_lock);
    initOnce();
    const ULONGLONG now = GetTickCount64();
    flushLocked(now, false);
    Rep* free_slot = nullptr;
    Rep* oldest = &s_reps[0];
    bool repeated = false;
    for (auto& r : s_reps)
    {
        if (r.text[0] && wcscmp(r.text, text) == 0)
        {
            ++r.n;
            repeated = true;
            break;
        }
        if (!r.text[0] && !free_slot) free_slot = &r;
        if (r.text[0] && r.first < oldest->first) oldest = &r;
    }
    if (!repeated)
    {
        Rep* slot = free_slot;
        if (!slot)
        {
            slot = oldest;
            if (slot->n)
            {
                wchar_t t[400];
                swprintf(t, 400, L"… повторилось %u раз: %ls", slot->n, slot->text);
                writeRaw(slot->level, t);
            }
        }
        wcsncpy(slot->text, text, 255);
        slot->text[255] = 0;
        slot->level = level;
        slot->first = now;
        slot->n = 0;
        writeRaw(level, text);
    }
    ReleaseSRWLockExclusive(&s_lock);
    SetLastError(savedErr);
}

void wvcLogFlush()
{
    AcquireSRWLockExclusive(&s_lock);
    initOnce();
    flushLocked(GetTickCount64(), true);
    ReleaseSRWLockExclusive(&s_lock);
}

} // namespace softcam
