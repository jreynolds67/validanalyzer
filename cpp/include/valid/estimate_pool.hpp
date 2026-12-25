#pragma once
// Tone frequency estimates off the measurement thread. One estimate is a
// few hundred ms of FFTs; run inside an analysis pass, sixteen of them kept
// a live capture waiting for seconds and its queue overflowed. The live
// analyzer submits a copy of the audio here and picks the result up on a
// later pass.
#include "valid/audio.hpp"
#include "valid/low_priority.hpp"

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <limits>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace valid {

class EstimatePool {
public:
    struct Job {
        std::vector<double> audio;
        int fs = 48000;
        // Written by the pool, readable once done (NaN: no tone found).
        double f0_hz = std::numeric_limits<double>::quiet_NaN();
        std::atomic<bool> done{false};
    };

    explicit EstimatePool(std::size_t threads) {
        for (std::size_t k = 0; k < threads; ++k) threads_.emplace_back([this] {
            this_thread_can_wait();
            loop();
        });
    }
    ~EstimatePool() {
        {
            std::lock_guard lk(m_);
            quit_ = true;
        }
        cv_.notify_all();
        for (auto& t : threads_) t.join();
    }
    EstimatePool(const EstimatePool&) = delete;
    EstimatePool& operator=(const EstimatePool&) = delete;

    // The caller holds the only lasting reference: dropping it cancels a
    // job that has not started and discards the result of one that has.
    // Safe from any thread.
    std::shared_ptr<Job> submit(std::vector<double> audio, int fs) {
        auto job = std::make_shared<Job>();
        job->audio = std::move(audio);
        job->fs = fs;
        {
            std::lock_guard lk(m_);
            q_.push_back(job);
        }
        cv_.notify_one();
        return job;
    }

private:
    void loop() {
        for (;;) {
            std::shared_ptr<Job> job;
            {
                std::unique_lock lk(m_);
                cv_.wait(lk, [&] { return quit_ || !q_.empty(); });
                if (quit_) return;
                job = q_.front().lock();
                q_.pop_front();
            }
            if (!job) continue;
            try {
                job->f0_hz = audio::estimate_frequency(job->audio, job->fs).f0_hz;
            } catch (...) {
                // Left NaN: read as "no tone found", and tried again later.
            }
            job->done.store(true, std::memory_order_release);
        }
    }

    std::mutex m_;
    std::condition_variable cv_;
    std::deque<std::weak_ptr<Job>> q_;
    std::vector<std::thread> threads_;
    bool quit_ = false;
};

}  // namespace valid
