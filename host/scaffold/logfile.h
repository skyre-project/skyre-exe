// logfile.h -- where the host's messages go when nobody is reading stderr. Thin scaffolding, NOT Bethesda code.
//
// boot.exe is a console program. Started from a terminal or by a test, its messages have a reader and nothing changes. Started
// from Explorer or a launcher, Windows opens a console for it alone, and that window closes together with the game: the crash
// report, "STUB HIT" and every other line would be lost. to_file_if_unread() then sends the messages to
// <exe folder>/boot_log.txt (or to the temp folder when that one can't be written) and closes the console. The log of the run
// before is kept as boot_log.old.txt, so that restarting after a crash does not lose the report.
#pragma once
#include <windows.h>
#include <io.h>
#include <stdio.h>
#include <string>

namespace hostlog {
inline bool has_reader() {
    int fd = _fileno(stderr);
    if (fd < 0) return false;                       // -2: the CRT found no handle at start-up
    HANDLE h = (HANDLE)_get_osfhandle(fd);
    if (!h || h == INVALID_HANDLE_VALUE || GetFileType(h) == FILE_TYPE_UNKNOWN) return false;
    DWORD mode, pid[2];
    if (!GetConsoleMode(h, &mode)) return true;     // a file or a pipe
    return GetConsoleProcessList(pid, 2) > 1;       // the console of a terminal, or one that was opened only for us
}
inline bool open_in(const std::wstring& dir) {
    std::wstring log = dir + L"boot_log.txt";
    MoveFileExW(log.c_str(), (dir + L"boot_log.old.txt").c_str(), MOVEFILE_REPLACE_EXISTING);
    FILE* f = nullptr;
    return _wfreopen_s(&f, log.c_str(), L"w", stderr) == 0 && f;
}
// Call first thing in main(), before anything is printed. Returns true when stderr now goes to the log file.
inline bool to_file_if_unread() {
    if (has_reader()) return false;
    FreeConsole();   // before the log is opened: it closes the console's handles by number, and the log could get one of those
    wchar_t buf[MAX_PATH * 4];
    DWORD n = GetModuleFileNameW(nullptr, buf, _countof(buf));
    bool open = false;
    if (n && n < _countof(buf)) {
        std::wstring p(buf, n);
        open = open_in(p.substr(0, p.find_last_of(L"\\/") + 1));
    }
    if (!open) {
        n = GetTempPathW(_countof(buf), buf);
        open = n && n < _countof(buf) && open_in(std::wstring(buf, n));
    }
    if (open && _fileno(stdout) >= 0) _dup2(_fileno(stderr), _fileno(stdout));
    // Only our own messages belong into the log, which players post with a bug report. Other libraries print to the process's
    // standard handles: Steam's writes the player's Steam ID there.
    SetStdHandle(STD_ERROR_HANDLE, nullptr);
    SetStdHandle(STD_OUTPUT_HANDLE, nullptr);
    return open;
}
}  // namespace hostlog
