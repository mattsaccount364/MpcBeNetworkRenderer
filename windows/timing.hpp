#pragma once
#include <array>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <netaudio/protocol.hpp>
#include <string_view>
#include <thread>

namespace netaudio::win {
// Only the DirectShow renderer has a timing log. Names are string literals.
// Capture identities at the source, before Stop can replace the session.
struct TimingPoint {
    std::string_view event;
    const char *source{};
    std::uint64_t at{}, playback{}, session{}, generation{}, connection{};
    std::int64_t value{};
    std::uint16_t port{};
    bool held{}, paused{};
    std::uint64_t age{}, state{}, movie_pts{}, frames{}, consumed{}, pi_ns{}, first_frame{}, first_pts{};
    Format format{};
};

class TimingLog {
    std::array<TimingPoint, 128> queue_{};
    std::size_t read_{}, write_{};
    std::mutex mutex_;
    std::condition_variable ready_;
    bool closing_{};
    std::jthread worker_;
    void run() noexcept;

public:
    std::atomic<const char *> source{"unknown"};
    std::atomic<std::uint64_t> sample_until{};
    TimingLog() noexcept;
    ~TimingLog();

    // Only control events and existing client telemetry reach here. The writer
    // never holds this lock across display queries, formatting or file I/O.
    void
    push(const TimingPoint &point) noexcept
    {
        std::lock_guard lock(mutex_);
        if (write_ - read_ == queue_.size())
            return;
        queue_[write_++ % queue_.size()] = point;
        ready_.notify_one();
    }
};
} // namespace netaudio::win
