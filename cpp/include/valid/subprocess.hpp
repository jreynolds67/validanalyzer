// One-way pipe to or from a child process (ffmpeg, ffprobe).
//
// POSIX: popen/pclose through /bin/sh. Windows: CreateProcess with the
// command line as given (no cmd.exe in between, so no cmd quoting rules);
// the child's other standard stream is NUL and its stderr is ours. The child
// inherits only those three handles, so two pipes open at once (audio and
// video) never keep each other's ends alive. Quote arguments with double
// quotes on Windows and single quotes on POSIX.
#pragma once

#include <cstdio>
#include <string>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#include <windows.h>

#include <map>
#include <mutex>
#include <vector>
#endif

namespace valid::proc {

#ifdef _WIN32
namespace detail {
inline std::mutex& mu() { static std::mutex m; return m; }
inline std::map<std::FILE*, HANDLE>& children() { static std::map<std::FILE*, HANDLE> c; return c; }
inline HANDLE nul(bool write) {
    SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
    return CreateFileA("NUL", write ? GENERIC_WRITE : GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                       OPEN_EXISTING, 0, nullptr);
}
}  // namespace detail
#endif

// Starts `cmd`; returns the parent's end (read the child's stdout, or write
// its stdin), or nullptr if it could not be started.
inline std::FILE* open(const std::string& cmd, bool write) {
#ifdef _WIN32
    SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
    HANDLE rd = nullptr, wr = nullptr;
    if (!CreatePipe(&rd, &wr, &sa, 1 << 20)) return nullptr;
    HANDLE parent = write ? wr : rd, child = write ? rd : wr;
    SetHandleInformation(parent, HANDLE_FLAG_INHERIT, 0);
    HANDLE other = detail::nul(!write);  // stdout when we write, stdin when we read
    HANDLE err = INVALID_HANDLE_VALUE;
    const HANDLE our_err = GetStdHandle(STD_ERROR_HANDLE);
    if (our_err && our_err != INVALID_HANDLE_VALUE)
        DuplicateHandle(GetCurrentProcess(), our_err, GetCurrentProcess(), &err, 0, TRUE, DUPLICATE_SAME_ACCESS);
    if (err == INVALID_HANDLE_VALUE || !err) err = detail::nul(true);

    STARTUPINFOEXA si{};
    si.StartupInfo.cb = sizeof si;
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdInput = write ? child : other;
    si.StartupInfo.hStdOutput = write ? other : child;
    si.StartupInfo.hStdError = err;
    HANDLE list[3] = {child, other, err};
    SIZE_T size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
    std::vector<char> attrs(size);
    si.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attrs.data());
    bool ok = InitializeProcThreadAttributeList(si.lpAttributeList, 1, 0, &size) &&
              UpdateProcThreadAttribute(si.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, list, sizeof list,
                                        nullptr, nullptr);
    PROCESS_INFORMATION pi{};
    std::vector<char> line(cmd.begin(), cmd.end());
    line.push_back('\0');
    ok = ok && CreateProcessA(nullptr, line.data(), nullptr, nullptr, TRUE,
                              EXTENDED_STARTUPINFO_PRESENT | CREATE_NO_WINDOW, nullptr, nullptr,
                              &si.StartupInfo, &pi);
    if (si.lpAttributeList) DeleteProcThreadAttributeList(si.lpAttributeList);
    CloseHandle(child);
    CloseHandle(other);
    CloseHandle(err);
    if (!ok) { CloseHandle(parent); return nullptr; }
    CloseHandle(pi.hThread);
    const int fd = _open_osfhandle(reinterpret_cast<intptr_t>(parent), (write ? 0 : _O_RDONLY) | _O_BINARY);
    std::FILE* f = fd < 0 ? nullptr : _fdopen(fd, write ? "wb" : "rb");
    if (!f) {
        if (fd >= 0) _close(fd); else CloseHandle(parent);
        TerminateProcess(pi.hProcess, 1);
        CloseHandle(pi.hProcess);
        return nullptr;
    }
    std::lock_guard<std::mutex> lock(detail::mu());
    detail::children()[f] = pi.hProcess;
    return f;
#else
    return ::popen(cmd.c_str(), write ? "w" : "r");
#endif
}

// Closes the pipe, waits for the child and returns its exit code (-1 if
// unknown).
inline int close(std::FILE* f) {
    if (!f) return -1;
#ifdef _WIN32
    HANDLE h = nullptr;
    {
        std::lock_guard<std::mutex> lock(detail::mu());
        auto it = detail::children().find(f);
        if (it != detail::children().end()) { h = it->second; detail::children().erase(it); }
    }
    std::fclose(f);
    if (!h) return -1;
    WaitForSingleObject(h, INFINITE);
    DWORD code = DWORD(-1);
    GetExitCodeProcess(h, &code);
    CloseHandle(h);
    return int(code);
#else
    return ::pclose(f);
#endif
}

}  // namespace valid::proc
