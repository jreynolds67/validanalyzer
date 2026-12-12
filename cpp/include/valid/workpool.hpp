#pragma once
// A fixed set of threads that run one job on all of them and wait. The
// live analyzer runs a pass every second; creating and joining its helper
// threads every pass churned ~7 threads a second for the life of the
// service (audit 3). The threads start on first use and live as long as
// the pool.
#include <condition_variable>
#include <cstddef>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

namespace valid {

class WorkPool {
public:
    explicit WorkPool(std::size_t helpers) : helpers_(helpers) {}
    ~WorkPool() {
        {
            std::lock_guard lk(m_);
            quit_ = true;
        }
        cv_.notify_all();
        for (auto& t : threads_) t.join();
    }
    WorkPool(const WorkPool&) = delete;
    WorkPool& operator=(const WorkPool&) = delete;

    // Runs `job` on every helper and on the calling thread; returns when
    // all have returned. `job` must not throw.
    void run(const std::function<void()>& job) {
        if (helpers_ == 0) { job(); return; }
        {
            std::lock_guard lk(m_);
            if (threads_.empty())
                for (std::size_t k = 0; k < helpers_; ++k) threads_.emplace_back([this] { loop(); });
            job_ = &job;
            busy_ = helpers_;
            ++generation_;
        }
        cv_.notify_all();
        job();
        std::unique_lock lk(m_);
        done_.wait(lk, [&] { return busy_ == 0; });
        job_ = nullptr;
    }

private:
    void loop() {
        std::size_t seen = 0;
        for (;;) {
            const std::function<void()>* job;
            {
                std::unique_lock lk(m_);
                cv_.wait(lk, [&] { return quit_ || generation_ != seen; });
                if (quit_) return;
                seen = generation_;
                job = job_;
            }
            (*job)();
            std::lock_guard lk(m_);
            if (--busy_ == 0) done_.notify_one();
        }
    }

    std::size_t helpers_;
    std::vector<std::thread> threads_;
    std::mutex m_;
    std::condition_variable cv_, done_;
    const std::function<void()>* job_ = nullptr;
    std::size_t busy_ = 0, generation_ = 0;
    bool quit_ = false;
};

}  // namespace valid
