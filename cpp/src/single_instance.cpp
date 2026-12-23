#include "valid/single_instance.hpp"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

namespace valid {

#ifdef _WIN32

// Only whether the mutex exists matters; nobody waits on it. "Global\" makes
// it one name for the whole PC: a copy started at boot by Task Scheduler is
// in another session than one started from the desktop. Access denied means
// it exists and belongs to another user.
SingleInstance::SingleInstance(const char* name) {
    handle_ = CreateMutexA(nullptr, FALSE, name);
    const DWORD err = GetLastError();
    taken_ = handle_ ? err == ERROR_ALREADY_EXISTS : err == ERROR_ACCESS_DENIED;
    if (taken_ && handle_) { CloseHandle(handle_); handle_ = nullptr; }
}

SingleInstance::~SingleInstance() {
    if (handle_) CloseHandle(handle_);
}

#else

SingleInstance::SingleInstance(const char*) {}
SingleInstance::~SingleInstance() = default;

#endif

}  // namespace valid
