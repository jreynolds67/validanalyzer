#include "valid/ingest.hpp"
#include "valid/utc.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>

#if defined(_WIN32)
#include <windows.h>
#elif defined(__APPLE__)
#include <sys/sysctl.h>
#else
#include <unistd.h>
#endif

namespace valid::ingest {

namespace {
constexpr std::size_t kFreePixels = 8;   // picture buffers kept for reuse
}

std::uint64_t physical_memory_bytes() {
#if defined(_WIN32)
    MEMORYSTATUSEX m{};
    m.dwLength = sizeof m;
    return GlobalMemoryStatusEx(&m) ? static_cast<std::uint64_t>(m.ullTotalPhys) : 0;
#elif defined(__APPLE__)
    std::uint64_t v = 0;
    std::size_t n = sizeof v;
    return sysctlbyname("hw.memsize", &v, &n, nullptr, 0) == 0 ? v : 0;
#else
    const long pages = sysconf(_SC_PHYS_PAGES), size = sysconf(_SC_PAGE_SIZE);
    return pages > 0 && size > 0 ? static_cast<std::uint64_t>(pages) * static_cast<std::uint64_t>(size) : 0;
#endif
}

std::size_t live_buffer_bytes(double seconds, double bytes_per_s, std::size_t inputs, std::uint64_t memory) {
    const bool chosen = seconds > 0;
    const double share = static_cast<double>(memory) / (chosen ? 2.0 : 8.0) / static_cast<double>(std::max<std::size_t>(inputs, 1));
    const double want = std::min((chosen ? seconds : kLiveBufferS) * bytes_per_s, share);
    return std::max(kMinBufferBytes, static_cast<std::size_t>(std::max(want, 0.0)));
}

source::Unit OwnedUnit::view() const {
    source::Unit u;
    u.kind = kind;
    u.t_s = t_s;
    u.text = text;
    u.clock_restarted = clock_restarted;
    u.signal_lost = signal_lost;
    u.caught_up = caught_up;
    u.format = format;
    if (kind == source::Unit::Kind::Frame) {
        u.frame.data = pixels.data();
        u.frame.width = width;
        u.frame.height = height;
        u.frame.stride = width;
    } else if (kind == source::Unit::Kind::Audio) {
        u.audio = audio;
        u.channels = channels;
        u.missing = missing;
    }
    return u;
}

Ingest::Ingest(source::Source& src, std::size_t max_bytes, UnitHook on_unit, bool cannot_wait)
    : src_(src), max_bytes_(max_bytes) {
    thread_ = std::thread([this, &src, hook = std::move(on_unit), cannot_wait] {
#if defined(_WIN32)
        if (cannot_wait) SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
#else
        (void)cannot_wait;
#endif
        run(src, hook);
    });
}

Ingest::~Ingest() {
    {
        std::lock_guard<std::mutex> lk(mu_);
        closed_ = true;
    }
    // The thread may be blocked in next() on a source with no input (a
    // capture card with no signal): wake it, or the join never returns.
    src_.interrupt();
    not_full_.notify_all();
    if (thread_.joinable()) thread_.join();
}

void Ingest::drop_waiting() {
    std::erase_if(q_, [&](OwnedUnit& u) {
        if (u.kind == source::Unit::Kind::Discontinuity) return false;
        if (u.pixels.capacity() && free_pixels_.size() < kFreePixels) free_pixels_.push_back(std::move(u.pixels));
        return true;
    });
    bytes_ = 0;
}

bool Ingest::push(OwnedUnit&& u) {
    std::unique_lock<std::mutex> lk(mu_);
    if (u.caught_up) drop_waiting();
    const std::size_t b = u.bytes();
    not_full_.wait(lk, [&] { return closed_ || q_.size() < 2 || bytes_ + b <= max_bytes_; });
    if (closed_) return false;
    bytes_ += b;
    q_.push_back(std::move(u));
    lk.unlock();
    not_empty_.notify_one();
    return true;
}

OwnedUnit Ingest::pop() {
    std::unique_lock<std::mutex> lk(mu_);
    not_empty_.wait(lk, [&] { return !q_.empty(); });
    OwnedUnit u = std::move(q_.front());
    q_.pop_front();
    bytes_ -= u.bytes();
    lk.unlock();
    not_full_.notify_one();
    return u;
}

bool Ingest::pop_for(double timeout_s, OwnedUnit& out) {
    std::unique_lock<std::mutex> lk(mu_);
    if (!not_empty_.wait_for(lk, std::chrono::duration<double>(timeout_s), [&] { return !q_.empty(); })) return false;
    out = std::move(q_.front());
    q_.pop_front();
    bytes_ -= out.bytes();
    lk.unlock();
    not_full_.notify_one();
    return true;
}

void Ingest::recycle(OwnedUnit&& u) {
    if (u.pixels.capacity() == 0) return;
    std::lock_guard<std::mutex> lk(mu_);
    if (free_pixels_.size() < kFreePixels) free_pixels_.push_back(std::move(u.pixels));
}

void Ingest::run(source::Source& src, const UnitHook& on_unit) {
    for (;;) {
        OwnedUnit o;
        try {
            const source::Unit u = src.next();
            o.arrived_ns = u.host_ns != 0 ? u.host_ns : utc::system_ns();
            o.kind = u.kind;
            o.t_s = u.t_s;
            o.text = u.text;
            o.clock_restarted = u.clock_restarted;
            o.signal_lost = u.signal_lost;
            o.caught_up = u.caught_up;
            o.format = u.format;
            if (on_unit && (u.kind == source::Unit::Kind::Frame || u.kind == source::Unit::Kind::Audio)) on_unit(u);
            if (u.kind == source::Unit::Kind::Frame) {
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    if (!free_pixels_.empty()) {
                        o.pixels = std::move(free_pixels_.back());
                        free_pixels_.pop_back();
                    }
                }
                o.width = u.frame.width;
                o.height = u.frame.height;
                o.pixels.resize(static_cast<std::size_t>(o.width) * static_cast<std::size_t>(o.height));
                for (int y = 0; y < o.height; ++y)
                    std::memcpy(o.pixels.data() + static_cast<std::size_t>(y) * o.width, u.frame.data + y * u.frame.stride,
                                static_cast<std::size_t>(o.width));
            } else if (u.kind == source::Unit::Kind::Audio) {
                o.audio.assign(u.audio.begin(), u.audio.end());
                o.channels = u.channels;
                o.missing = u.missing;
            }
        } catch (const std::exception& e) {
            o = OwnedUnit{};
            o.kind = source::Unit::Kind::End;
            o.error = e.what();
        }
        const bool end = o.kind == source::Unit::Kind::End;
        if (!push(std::move(o)) || end) return;
    }
}

}  // namespace valid::ingest
