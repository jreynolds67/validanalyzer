// Windows: a test that crashes says where. Needs the program's symbols
// (a .pdb beside it) for names and lines; prints addresses otherwise.
#pragma once
#if defined(_WIN32)
#include <windows.h>
// after windows.h
#include <dbghelp.h>

#include <cstdio>
#pragma comment(lib, "dbghelp.lib")

namespace crash_trace {

inline LONG WINAPI print(EXCEPTION_POINTERS* e) {
    const auto* r = e->ExceptionRecord;
    std::printf("CRASH %08lx at %p, thread %lu", r->ExceptionCode, r->ExceptionAddress, GetCurrentThreadId());
    if (r->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && r->NumberParameters >= 2)
        std::printf(", %s %p", r->ExceptionInformation[0] ? "writing" : "reading", reinterpret_cast<void*>(r->ExceptionInformation[1]));
    std::printf("\n");
    std::fflush(stdout);
    const HANDLE process = GetCurrentProcess();
    SymSetOptions(SYMOPT_LOAD_LINES | SYMOPT_UNDNAME);
    SymInitialize(process, nullptr, TRUE);
    CONTEXT c = *e->ContextRecord;
    STACKFRAME64 f{};
    f.AddrPC.Offset = c.Rip;
    f.AddrFrame.Offset = c.Rbp;
    f.AddrStack.Offset = c.Rsp;
    f.AddrPC.Mode = f.AddrFrame.Mode = f.AddrStack.Mode = AddrModeFlat;
    for (int k = 0; k < 40; ++k) {
        if (!StackWalk64(IMAGE_FILE_MACHINE_AMD64, process, GetCurrentThread(), &f, &c, nullptr, SymFunctionTableAccess64,
                         SymGetModuleBase64, nullptr) || !f.AddrPC.Offset)
            break;
        alignas(SYMBOL_INFO) char room[sizeof(SYMBOL_INFO) + 512] = {};
        auto* s = reinterpret_cast<SYMBOL_INFO*>(room);
        s->SizeOfStruct = sizeof(SYMBOL_INFO);
        s->MaxNameLen = 511;
        DWORD64 past = 0;
        DWORD column = 0;
        IMAGEHLP_LINE64 line{};
        line.SizeOfStruct = sizeof line;
        const bool named = SymFromAddr(process, f.AddrPC.Offset, &past, s);
        const bool placed = SymGetLineFromAddr64(process, f.AddrPC.Offset, &column, &line);
        std::printf("  %016llx %s %s:%lu\n", f.AddrPC.Offset, named ? s->Name : "?", placed ? line.FileName : "", placed ? line.LineNumber : 0);
        std::fflush(stdout);
    }
    return EXCEPTION_EXECUTE_HANDLER;
}

inline void install() { SetUnhandledExceptionFilter(print); }

}  // namespace crash_trace
#else
namespace crash_trace {
inline void install() {}
}
#endif
