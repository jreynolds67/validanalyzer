#include "valid/low_priority.hpp"

#if defined(_WIN32)
#include <windows.h>
#endif

namespace valid {

void this_thread_can_wait() {
#if defined(_WIN32)
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
#endif
}

}  // namespace valid
