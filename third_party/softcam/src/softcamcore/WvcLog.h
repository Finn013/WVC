#pragma once
// WVC 0.17: the camera DLL's own log — %LOCALAPPDATA%\WVC\camera-dll.log (UTF-8, rotated to .1 at 512 KB).
// The DLL runs inside Zoom / Telegram / browsers (and in WVC.exe as the sender), so every line names the host
// process and its pid. Only state changes are logged (never per frame); the same line repeated within 10 s is
// folded into «… повторилось N раз за 10 с». The line format matches wvc.log, so WVC's log window shows both.
#include <windows.h>

namespace softcam {

enum { WL_ERR = 0, WL_WARN = 1, WL_INFO = 2 };

void wvcLog(int level, const wchar_t* fmt, ...);
void wvcLogFlush();  // write pending «повторилось N раз» lines

// GetLastError of the last OpenFileMapping / CreateFileMapping in this process (for the log)
extern volatile DWORD g_lastShmemError;

} // namespace softcam
