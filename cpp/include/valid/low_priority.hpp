#pragma once

namespace valid {

// Puts the calling thread behind the others, for work that can wait (tone
// searches, building a new generator sequence): on Windows, where the
// appliance runs. Elsewhere it does nothing.
void this_thread_can_wait();

}  // namespace valid
