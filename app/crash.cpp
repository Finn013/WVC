// WVC 0.17: crashes and hangs.
// - SetUnhandledExceptionFilter + a vectored handler for the exceptions no handler survives (stack overflow, heap
//   corruption), std::terminate, pure virtual calls, invalid CRT parameters, abort(): one line in wvc.log
//   («Программа упала: код, адрес, модуль+смещение» and the call stack as module+offset), a minidump
//   (dbghelp.dll, loaded at start) in <log folder>\dumps, and last-crash.txt so the next start says so.
// - wvc.running: written at start, removed on every exit WVC knows about; still there at the next start = the
//   process was ended from outside (Task Manager, power cut, Windows shutting down) without a crash record.
// - UI watchdog: a thread posts WM_WVC_PING every second; no answer for 5 s = «окно не отвечает» in the log with the
//   UI thread's call stack; at 15 s the stack again and one dump of the hang per session, written by a separate
//   WVC.exe process (0.18.2: the in-process dump could deadlock and leave a 0-byte file).
// The crash path uses no locks of the log and no heap where it can be avoided (stack buffers, WriteFile).
#include "common.h"

#include <dbghelp.h>
#include <csignal>
#include <exception>

namespace {
typedef BOOL(WINAPI* MiniDumpWriteDumpFn)(HANDLE, DWORD, HANDLE, MINIDUMP_TYPE, PMINIDUMP_EXCEPTION_INFORMATION,
                                          PMINIDUMP_USER_STREAM_INFORMATION, PMINIDUMP_CALLBACK_INFORMATION);
MiniDumpWriteDumpFn g_writeDump = nullptr;
wchar_t g_logFile[MAX_PATH + 16] = {};
wchar_t g_dumpDir[MAX_PATH + 16] = {};
wchar_t g_crashFile[MAX_PATH + 32] = {};
wchar_t g_runFile[MAX_PATH + 32] = {};
volatile LONG g_crashing = 0;

// --- raw writing (no CRT heap, no log mutex) ---
void RawAppend(const wchar_t* path, const wchar_t* text) {
    if (!path[0]) return;
    char u8[6000];
    const int n = WideCharToMultiByte(CP_UTF8, 0, text, -1, u8, sizeof(u8) - 3, nullptr, nullptr);
    if (n <= 1) return;
    int len = n - 1;
    u8[len++] = '\r';
    u8[len++] = '\n';
    HANDLE h = CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    DWORD wr = 0;
    WriteFile(h, u8, static_cast<DWORD>(len), &wr, nullptr);
    CloseHandle(h);
}

void RawLogLine(const wchar_t* level, const wchar_t* text) {
    SYSTEMTIME st;
    GetLocalTime(&st);
    wchar_t line[2600];
    swprintf(line, 2600, L"%04u-%02u-%02u %02u:%02u:%02u.%03u %ls[Программа] %ls", st.wYear, st.wMonth, st.wDay, st.wHour,
             st.wMinute, st.wSecond, st.wMilliseconds, level, text);
    RawAppend(g_logFile, line);
}

void ModuleOf(const void* addr, wchar_t* out, size_t outN) {
    HMODULE m = nullptr;
    if (addr && GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                   static_cast<LPCWSTR>(addr), &m) && m) {
        wchar_t path[MAX_PATH] = {};
        GetModuleFileNameW(m, path, MAX_PATH);
        const wchar_t* name = wcsrchr(path, L'\\');
        name = name ? name + 1 : path;
        swprintf(out, outN, L"%ls+0x%llX", name,
                 static_cast<unsigned long long>(reinterpret_cast<const uint8_t*>(addr) - reinterpret_cast<const uint8_t*>(m)));
    } else {
        swprintf(out, outN, L"0x%p (модуль не найден)", addr);
    }
}

const wchar_t* CodeName(DWORD c) {
    switch (c) {
    case EXCEPTION_ACCESS_VIOLATION: return L"нарушение доступа к памяти";
    case EXCEPTION_STACK_OVERFLOW: return L"переполнение стека";
    case 0xC0000374: return L"повреждение кучи (памяти)";
    case 0xC0000409: return L"переполнение буфера / быстрый отказ";
    case EXCEPTION_ILLEGAL_INSTRUCTION: return L"недопустимая инструкция процессора";
    case EXCEPTION_INT_DIVIDE_BY_ZERO: return L"деление на ноль";
    case EXCEPTION_IN_PAGE_ERROR: return L"ошибка чтения страницы (диск / сеть)";
    case 0xE06D7363: return L"необработанное исключение C++";
    case EXCEPTION_BREAKPOINT: return L"точка останова";
    case 0xE0575643: return L"аварийное завершение (abort / terminate)";
    default: return L"исключение";
    }
}

// call stack: x64 unwind of a context (the faulting one, or a suspended thread's); only return addresses are collected
// here — module names are looked up afterwards (GetModuleHandleEx takes the loader lock a suspended thread may hold)
int WalkStack(const CONTEXT* ctxIn, DWORD64* pcs, int maxN) {
    int got = 0;
#if defined(_M_X64) || defined(__x86_64__)
    if (!ctxIn) return 0;
    CONTEXT ctx = *ctxIn;
    for (int i = 0; i < maxN && ctx.Rip; ++i) {
        pcs[got++] = ctx.Rip;
        DWORD64 base = 0;
        PRUNTIME_FUNCTION fn = RtlLookupFunctionEntry(ctx.Rip, &base, nullptr);
        MEMORY_BASIC_INFORMATION mbi{};
        if (!ctx.Rsp || !VirtualQuery(reinterpret_cast<void*>(ctx.Rsp), &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT ||
            (mbi.Protect & (PAGE_READWRITE | PAGE_READONLY | PAGE_EXECUTE_READWRITE)) == 0 || (mbi.Protect & PAGE_GUARD))
            break;
        if (!fn) {  // leaf function: the return address is on the stack
            ctx.Rip = *reinterpret_cast<DWORD64*>(ctx.Rsp);
            ctx.Rsp += 8;
        } else {
            void* handlerData = nullptr;
            DWORD64 establisher = 0;
            RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, ctx.Rip, fn, &ctx, &handlerData, &establisher, nullptr);
        }
    }
#else
    (void)ctxIn;
    (void)pcs;
    (void)maxN;
#endif
    return got;
}

void StackFormat(const DWORD64* pcs, int n, wchar_t* out, size_t outN) {
    out[0] = 0;
    size_t used = 0;
    for (int i = 0; i < n; ++i) {
        wchar_t m[200];
        ModuleOf(reinterpret_cast<void*>(pcs[i]), m, 200);
        const int k = swprintf(out + used, outN - used, i ? L" ← %ls" : L"%ls", m);
        if (k <= 0) break;
        used += static_cast<size_t>(k);
    }
}

void StackText(const CONTEXT* ctxIn, wchar_t* out, size_t outN) {
    DWORD64 pcs[16];
    const int n = WalkStack(ctxIn, pcs, 16);
    StackFormat(pcs, n, out, outN);
}

struct DumpJob {
    EXCEPTION_POINTERS* ep;
    DWORD tid;
    wchar_t path[MAX_PATH + 64];
    BOOL ok;
    DWORD err;
};

DWORD WINAPI DumpThread(LPVOID p) {
    DumpJob* j = static_cast<DumpJob*>(p);
    j->ok = FALSE;
    if (!g_writeDump || !g_dumpDir[0]) {
        j->err = ERROR_PROC_NOT_FOUND;
        return 0;
    }
    CreateDirectoryW(g_dumpDir, nullptr);
    HANDLE f = CreateFileW(j->path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) {
        j->err = GetLastError();
        return 0;
    }
    MINIDUMP_EXCEPTION_INFORMATION mei{};
    mei.ThreadId = j->tid;
    mei.ExceptionPointers = j->ep;
    mei.ClientPointers = FALSE;
    const MINIDUMP_TYPE type = static_cast<MINIDUMP_TYPE>(MiniDumpNormal | MiniDumpWithThreadInfo |
                                                          MiniDumpWithUnloadedModules | MiniDumpWithIndirectlyReferencedMemory);
    j->ok = g_writeDump(GetCurrentProcess(), GetCurrentProcessId(), f, type, j->ep ? &mei : nullptr, nullptr, nullptr);
    j->err = j->ok ? 0 : GetLastError();
    CloseHandle(f);
    if (!j->ok) DeleteFileW(j->path);
    return 0;
}

// writes a dump from another thread (the crashing one may have no stack left); returns the path or empty
bool WriteDump(EXCEPTION_POINTERS* ep, const wchar_t* kind, wchar_t* pathOut, size_t pathN, DWORD* err) {
    SYSTEMTIME st;
    GetLocalTime(&st);
    static DumpJob job;  // static: no heap, no big stack use
    job.ep = ep;
    job.tid = GetCurrentThreadId();
    job.ok = FALSE;
    job.err = 0;
    swprintf(job.path, MAX_PATH + 64, L"%ls\\WVC-%ls-%04u%02u%02u-%02u%02u%02u.dmp", g_dumpDir, kind, st.wYear, st.wMonth,
             st.wDay, st.wHour, st.wMinute, st.wSecond);
    HANDLE t = CreateThread(nullptr, 256 * 1024, DumpThread, &job, 0, nullptr);
    if (t) {
        WaitForSingleObject(t, 30000);
        CloseHandle(t);
    } else {
        DumpThread(&job);
    }
    if (err) *err = job.err;
    if (job.ok) wcsncpy(pathOut, job.path, pathN - 1);
    return job.ok != FALSE;
}

void HandleCrash(EXCEPTION_POINTERS* ep, const wchar_t* what) {
    if (InterlockedExchange(&g_crashing, 1)) {
        Sleep(20000);  // another thread is writing the record; the process ends there
        return;
    }
    static wchar_t text[2400];
    static wchar_t mod[260];
    static wchar_t stack[1800];
    static wchar_t dump[MAX_PATH + 64];
    DWORD code = 0;
    void* addr = nullptr;
    wchar_t extra[160] = L"";
    if (ep && ep->ExceptionRecord) {
        code = ep->ExceptionRecord->ExceptionCode;
        addr = ep->ExceptionRecord->ExceptionAddress;
        if (code == EXCEPTION_ACCESS_VIOLATION && ep->ExceptionRecord->NumberParameters >= 2) {
            const ULONG_PTR kind = ep->ExceptionRecord->ExceptionInformation[0];
            swprintf(extra, 160, L", %ls по адресу 0x%llX", kind == 0 ? L"чтение" : kind == 1 ? L"запись" : L"выполнение",
                     static_cast<unsigned long long>(ep->ExceptionRecord->ExceptionInformation[1]));
        }
    }
    ModuleOf(addr, mod, 260);
    StackText(ep ? ep->ContextRecord : nullptr, stack, 1800);
    swprintf(text, 2400, L"Программа упала: %ls — код 0x%08lX (%ls)%ls, адрес %ls, поток %lu. Стек: %ls", what,
             static_cast<unsigned long>(code), CodeName(code), extra, mod, GetCurrentThreadId(), stack[0] ? stack : L"—");
    RawLogLine(L"ОШИБКА  ", text);
    DWORD derr = 0;
    dump[0] = 0;
    if (WriteDump(ep, L"crash", dump, MAX_PATH + 64, &derr)) {
        wchar_t l[MAX_PATH + 120];
        swprintf(l, MAX_PATH + 120, L"Аварийный дамп сохранён: %ls", dump);
        RawLogLine(L"ИНФО    ", l);
    } else {
        wchar_t l[200];
        swprintf(l, 200, L"Аварийный дамп не записан (ошибка %lu)", derr);
        RawLogLine(L"ПРЕДУПР ", l);
    }
    // for the next start
    DeleteFileW(g_crashFile);
    RawAppend(g_crashFile, text);
    if (dump[0]) RawAppend(g_crashFile, dump);
    DeleteFileW(g_runFile);
}

LONG WINAPI TopFilter(EXCEPTION_POINTERS* ep) {
    HandleCrash(ep, L"необработанное исключение");
    TerminateProcess(GetCurrentProcess(), 0xDEAD);
    return EXCEPTION_EXECUTE_HANDLER;
}

// only what no handler can survive: everything else (C++ exceptions, access violations some libraries catch on
// purpose) is left to the normal handlers and the top-level filter
LONG WINAPI Vectored(EXCEPTION_POINTERS* ep) {
    const DWORD c = ep && ep->ExceptionRecord ? ep->ExceptionRecord->ExceptionCode : 0;
    if (c == EXCEPTION_STACK_OVERFLOW || c == 0xC0000374 || c == 0xC0000409) {
        HandleCrash(ep, c == EXCEPTION_STACK_OVERFLOW ? L"переполнение стека" : L"критическое исключение");
        TerminateProcess(GetCurrentProcess(), 0xDEAD);
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

void CrashHere(const wchar_t* what) {
    CONTEXT ctx{};
    RtlCaptureContext(&ctx);
    EXCEPTION_RECORD rec{};
    rec.ExceptionCode = 0xE0575643;  // 'WVC' + E
#if defined(_M_X64) || defined(__x86_64__)
    rec.ExceptionAddress = reinterpret_cast<void*>(ctx.Rip);
#endif
    EXCEPTION_POINTERS ep{&rec, &ctx};
    HandleCrash(&ep, what);
    TerminateProcess(GetCurrentProcess(), 0xDEAD);
}

void OnTerminate() { CrashHere(L"std::terminate (исключение C++ никто не поймал)"); }
void OnPurecall() { CrashHere(L"вызов чисто виртуальной функции"); }
void OnInvalidParam(const wchar_t*, const wchar_t*, const wchar_t*, unsigned, uintptr_t) {
    CrashHere(L"недопустимый параметр функции библиотеки C");
}
void OnAbort(int) { CrashHere(L"abort()"); }

std::wstring ReadSmallUtf8(const std::wstring& p) {
    HANDLE h = CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return L"";
    std::string b(16384, '\0');
    DWORD got = 0;
    ReadFile(h, &b[0], static_cast<DWORD>(b.size()), &got, nullptr);
    CloseHandle(h);
    b.resize(got);
    return FromUtf8(b);
}

// --- UI watchdog ---
std::atomic<ULONGLONG> g_pong{0};
HWND g_watchWnd = nullptr;
}  // namespace

void CrashInstall() {
    const std::wstring log = LogFilePath();
    const std::wstring dir = LogDir();
    wcsncpy(g_logFile, log.c_str(), MAX_PATH);
    wcsncpy(g_dumpDir, (dir + L"\\dumps").c_str(), MAX_PATH);
    wcsncpy(g_crashFile, (dir + L"\\last-crash.txt").c_str(), MAX_PATH + 16);
    wcsncpy(g_runFile, (dir + L"\\wvc.running").c_str(), MAX_PATH + 16);
    // dbghelp from System32 now, so a crash does not need LoadLibrary
    wchar_t sys[MAX_PATH] = {};
    GetSystemDirectoryW(sys, MAX_PATH);
    HMODULE dh = LoadLibraryW((std::wstring(sys) + L"\\dbghelp.dll").c_str());
    if (dh) g_writeDump = reinterpret_cast<MiniDumpWriteDumpFn>(GetProcAddress(dh, "MiniDumpWriteDump"));
    SetUnhandledExceptionFilter(TopFilter);
    AddVectoredExceptionHandler(1, Vectored);
    ULONG guarantee = 64 * 1024;  // stack left for the handler after a stack overflow
    SetThreadStackGuarantee(&guarantee);
    std::set_terminate(OnTerminate);
    _set_purecall_handler(OnPurecall);
    _set_invalid_parameter_handler(OnInvalidParam);
    signal(SIGABRT, OnAbort);
#if defined(_MSC_VER)
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
#endif
}

std::wstring g_lastCrashText;

std::wstring CrashStartupCheck() {
    std::wstring notice;
    const std::wstring crash = ReadSmallUtf8(g_crashFile);
    const bool wasRunning = GetFileAttributesW(g_runFile) != INVALID_FILE_ATTRIBUTES;
    if (!crash.empty()) {
        g_lastCrashText = crash;
        std::wstring first = crash, dumpPath;
        const size_t nl = crash.find(L'\n');
        if (nl != std::wstring::npos) {
            first = Trim(crash.substr(0, nl));
            dumpPath = Trim(crash.substr(nl + 1));
        }
        LogAt(LV_ERR, L"Программа", L"В прошлый раз WVC закрылась аварийно. " + first +
                                        (dumpPath.empty() ? std::wstring() : L" Дамп: " + dumpPath));
        notice = L"В прошлый раз WVC закрылась аварийно, подробности в журнале.";
        const std::wstring done = std::wstring(g_crashFile) + L".seen";
        MoveFileExW(g_crashFile, done.c_str(), MOVEFILE_REPLACE_EXISTING);
    } else if (wasRunning) {
        LogAt(LV_WARN, L"Программа",
              L"Прошлый запуск WVC не завершился штатно и не оставил записи о падении: процесс был снят снаружи "
              L"(диспетчер задач, выключение или перезагрузка Windows, сбой питания) или завис намертво");
    }
    // this run
    DeleteFileW(g_runFile);
    {
        wchar_t t[64];
        swprintf(t, 64, L"pid %lu", GetCurrentProcessId());
        RawAppend(g_runFile, t);
    }
    // keep the 5 newest dumps
    std::vector<std::wstring> d = CrashDumpFiles();
    for (size_t i = 5; i < d.size(); ++i) DeleteFileW(d[i].c_str());
    if (!g_writeDump) LogAt(LV_WARN, L"Программа", L"dbghelp.dll не загрузилась — при падении дамп не будет записан");
    return notice;
}

void CrashSessionEnd() { DeleteFileW(g_runFile); }

std::vector<std::wstring> CrashDumpFiles() {
    struct F {
        std::wstring path;
        FILETIME t;
    };
    std::vector<F> fs;
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW((std::wstring(g_dumpDir) + L"\\*.dmp").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) fs.push_back({std::wstring(g_dumpDir) + L"\\" + fd.cFileName, fd.ftLastWriteTime});
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    std::sort(fs.begin(), fs.end(), [](const F& a, const F& b) { return CompareFileTime(&a.t, &b.t) > 0; });
    std::vector<std::wstring> out;
    for (const auto& f : fs) out.push_back(f.path);
    return out;
}

void HangPong() { g_pong = GetTickCount64(); }

// a known long wait on the UI thread (UAC prompt, building the report): not a hang
static std::atomic<int> g_expectBusy{0};
static std::atomic<ULONGLONG> g_expectEnd{0};
void HangExpect(bool on) {
    if (on) ++g_expectBusy;
    else {
        --g_expectBusy;
        g_pong = GetTickCount64();
        g_expectEnd = GetTickCount64();
    }
}

// 0.18.1: a UAC prompt / camera reinstall is going on or ended < 5 s ago (the secure desktop breaks GDI capture)
bool BusyWithUac() { return g_expectBusy > 0 || GetTickCount64() - g_expectEnd < 5000; }

// --- 0.18.2: hang diagnostics ---
// The 0.18.1 hang dump was written by MiniDumpWriteDump on the watchdog thread of the hung process itself: it
// suspends every other thread, and one of them holding the heap / loader lock deadlocks it (the file stays 0 bytes).
// Now a second WVC.exe («--hangdump <pid> <file>») writes it from outside — the way Microsoft recommends; only when
// that process cannot start, a separate thread here tries (with a time limit), and the result is checked.
namespace {
HANDLE g_uiThread = nullptr;
DWORD g_uiTid = 0;

// the log line without waiting for the log lock (the hung UI thread might hold it)
void HangLog(int lv, const std::wstring& m) {
    if (LogTryAt(lv, L"Интерфейс", m, 300)) return;
    const wchar_t* tag = lv == LV_ERR ? L"ОШИБКА  " : lv == LV_WARN ? L"ПРЕДУПР " : L"ИНФО    ";
    SYSTEMTIME st;
    GetLocalTime(&st);
    static wchar_t line[2600];
    swprintf(line, 2600, L"%04u-%02u-%02u %02u:%02u:%02u.%03u %ls[Интерфейс] %ls", st.wYear, st.wMonth, st.wDay, st.wHour,
             st.wMinute, st.wSecond, st.wMilliseconds, tag, m.c_str());
    RawAppend(g_logFile, line);
}

// where the UI thread is now: suspend it, read its registers, unwind, resume — names are looked up after the resume
std::wstring UiThreadStack() {
    if (!g_uiThread) return L"";
    DWORD64 pcs[32];
    int n = 0;
    if (SuspendThread(g_uiThread) == static_cast<DWORD>(-1)) return L"(поток не остановить: ошибка " + std::to_wstring(GetLastError()) + L")";
    CONTEXT ctx{};
    ctx.ContextFlags = CONTEXT_FULL;
    const BOOL got = GetThreadContext(g_uiThread, &ctx);
    if (got) n = WalkStack(&ctx, pcs, 32);
    ResumeThread(g_uiThread);
    if (!got) return L"(регистры потока не прочитаны: ошибка " + std::to_wstring(GetLastError()) + L")";
    static wchar_t text[6000];
    StackFormat(pcs, n, text, 6000);
    return text[0] ? std::wstring(text) : std::wstring(L"—");
}

long long FileBytes(const wchar_t* p) {
    WIN32_FILE_ATTRIBUTE_DATA fa{};
    if (!GetFileAttributesExW(p, GetFileExInfoStandard, &fa)) return -1;
    return (static_cast<long long>(fa.nFileSizeHigh) << 32) | fa.nFileSizeLow;
}

const MINIDUMP_TYPE kHangDumpType =
    static_cast<MINIDUMP_TYPE>(MiniDumpNormal | MiniDumpWithThreadInfo | MiniDumpWithUnloadedModules |
                               MiniDumpWithIndirectlyReferencedMemory | MiniDumpWithHandleData | MiniDumpWithProcessThreadData);

// the dump of the hung process, written by a helper WVC.exe; returns true when a non-empty file is there
bool HangDump(const wchar_t* path, std::wstring* how) {
    CreateDirectoryW(g_dumpDir, nullptr);
    wchar_t exe[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring cmd = L"\"" + std::wstring(exe) + L"\" --hangdump " + std::to_wstring(GetCurrentProcessId()) + L" \"" + path + L"\"";
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (CreateProcessW(exe, &cmd[0], nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        CloseHandle(pi.hThread);
        const DWORD w = WaitForSingleObject(pi.hProcess, 90000);
        DWORD code = 0;
        GetExitCodeProcess(pi.hProcess, &code);
        if (w == WAIT_TIMEOUT) TerminateProcess(pi.hProcess, 1);
        CloseHandle(pi.hProcess);
        const long long sz = FileBytes(path);
        if (w == WAIT_OBJECT_0 && code == 0 && sz > 0) {
            *how = L"отдельным процессом, " + std::to_wstring(sz / 1024) + L" КБ";
            return true;
        }
        *how = w == WAIT_TIMEOUT ? L"процесс записи дампа не уложился в 90 с"
                                 : L"процесс записи дампа вернул ошибку " + std::to_wstring(code) + L" (" +
                                       WinErrMsg(code) + L"), файл " + std::to_wstring(sz < 0 ? 0 : sz) + L" Б";
        DeleteFileW(path);
    } else {
        *how = L"процесс записи дампа не запустился (" + WinErrMsg(GetLastError()) + L")";
    }
    // fallback: in this process, on a thread of its own, with a time limit
    static DumpJob job;
    job.ep = nullptr;
    job.tid = 0;
    job.ok = FALSE;
    job.err = 0;
    wcsncpy(job.path, path, MAX_PATH + 63);
    HANDLE t = CreateThread(nullptr, 256 * 1024, DumpThread, &job, 0, nullptr);
    if (!t) {
        *how += L"; поток записи не создан (" + WinErrMsg(GetLastError()) + L")";
        return false;
    }
    const DWORD w = WaitForSingleObject(t, 30000);
    CloseHandle(t);
    const long long sz = FileBytes(path);
    if (w == WAIT_OBJECT_0 && job.ok && sz > 0) {
        *how += L"; записан в самом WVC, " + std::to_wstring(sz / 1024) + L" КБ";
        return true;
    }
    *how += w == WAIT_TIMEOUT ? L"; запись в самом WVC зависла (30 с)"
                              : L"; запись в самом WVC: " + WinErrMsg(job.err) + L", файл " + std::to_wstring(sz < 0 ? 0 : sz) + L" Б";
    if (w != WAIT_TIMEOUT && sz <= 0) DeleteFileW(path);
    return false;
}
}  // namespace

// «WVC.exe --hangdump <pid> "<file>"»: runs in a separate process, writes the dump of the hung WVC and exits
int HangDumpMain(const wchar_t* args) {
    if (!g_writeDump) return ERROR_PROC_NOT_FOUND;
    while (*args == L' ') ++args;
    wchar_t* end = nullptr;
    const DWORD pid = static_cast<DWORD>(wcstoul(args, &end, 10));
    if (!pid || !end) return ERROR_INVALID_PARAMETER;
    std::wstring path = end;
    while (!path.empty() && (path.front() == L' ' || path.front() == L'"')) path.erase(path.begin());
    while (!path.empty() && (path.back() == L' ' || path.back() == L'"')) path.pop_back();
    if (path.empty()) return ERROR_INVALID_PARAMETER;
    HANDLE proc = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ | PROCESS_DUP_HANDLE, FALSE, pid);
    if (!proc) return GetLastError() ? GetLastError() : 1;
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) {
        const DWORD e = GetLastError();
        CloseHandle(proc);
        return e ? e : 1;
    }
    const BOOL ok = g_writeDump(proc, pid, f, kHangDumpType, nullptr, nullptr, nullptr);
    DWORD e = ok ? 0 : GetLastError();
    if (ok) {
        LARGE_INTEGER sz{};
        if (!GetFileSizeEx(f, &sz) || sz.QuadPart == 0) e = ERROR_WRITE_FAULT;
    }
    if (ok && !e) FlushFileBuffers(f);
    CloseHandle(f);
    CloseHandle(proc);
    if (e) {
        DeleteFileW(path.c_str());
        // MiniDumpWriteDump reports an HRESULT in GetLastError: keep it whole for the log
        return e ? e : 1;
    }
    return 0;
}

void HangWatchStart(HWND main) {
    g_watchWnd = main;
    g_pong = GetTickCount64();
    g_uiTid = GetCurrentThreadId();  // called on the UI thread
    g_uiThread = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, g_uiTid);
    std::thread([] {
        bool hung = false, dumped = false;
        ULONGLONG hangFrom = 0;
        ULONGLONG lastLoop = GetTickCount64();
        for (;;) {
            Sleep(1000);
            if (g_quitting) return;
            const ULONGLONG now = GetTickCount64();
            if (now - lastLoop > 4000 || g_expectBusy.load() > 0) g_pong = now;  // slept / a known wait: not a hang
            lastLoop = now;
            PostMessageW(g_watchWnd, WM_WVC_PING, 0, 0);
            const ULONGLONG since = now - g_pong.load();
            if (!hung && since > 5000) {
                hung = true;
                hangFrom = g_pong.load();
                HangLog(LV_WARN,
                        L"Окно WVC не отвечает уже 5 с (поток интерфейса занят или завис). Камера и захват работают в "
                        L"своих потоках; если окно не оживёт — закройте WVC через трей или диспетчер задач");
                HangLog(LV_WARN, L"Где стоит поток интерфейса (" + std::to_wstring(g_uiTid) + L"): " + UiThreadStack());
            }
            if (hung && !dumped && since > 15000) {
                dumped = true;
                HangLog(LV_WARN, L"Окно не отвечает 15 с. Стек потока интерфейса сейчас: " + UiThreadStack());
                if (!g_writeDump || !g_dumpDir[0]) {
                    HangLog(LV_WARN, L"Дамп зависания не записан: dbghelp.dll не загрузилась");
                } else {
                    HangLog(LV_WARN, L"Пишу дамп зависания (отдельным процессом; не закрывайте WVC ещё ~10 с)…");
                    SYSTEMTIME st;
                    GetLocalTime(&st);
                    wchar_t path[MAX_PATH + 64] = {};
                    swprintf(path, MAX_PATH + 64, L"%ls\\WVC-hang-%04u%02u%02u-%02u%02u%02u.dmp", g_dumpDir, st.wYear,
                             st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
                    std::wstring how;
                    if (HangDump(path, &how))
                        HangLog(LV_WARN, std::wstring(L"Дамп зависания сохранён: ") + path + L" (" + how + L")");
                    else
                        HangLog(LV_WARN, L"Дамп зависания не записан: " + how);
                }
            }
            if (hung && since < 2000) {
                hung = false;
                wchar_t b[32];
                swprintf(b, 32, L"%.0f", (g_pong.load() - hangFrom) / 1000.0);
                HangLog(LV_INFO, std::wstring(L"Окно WVC снова отвечает (не отвечало около ") + b + L" с)");
            }
        }
    }).detach();
}
