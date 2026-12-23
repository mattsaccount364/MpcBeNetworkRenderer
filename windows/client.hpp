#pragma once
// clang-format off: DirectShow/Windows headers require this include order.
#include <atomic>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <netaudio/protocol.hpp>
#include <string>
#include <thread>
#include <vector>
#include <winsock2.h>
#include <windows.h>
#include <ws2tcpip.h>
#include <netaudio/incident.hpp>
#include "timing.hpp"
#ifdef NETAUDIO_INTEGRITY
#include "../tests/integrity_capture.hpp"
// clang-format on
#endif

namespace netaudio::win {
std::uint64_t counter_ns() noexcept;
struct Settings {
    wchar_t host[256]{L"192.168.1.42"};
    std::uint16_t port{default_port};
    bool verification{};
};
Settings load_settings();
bool save_settings(const Settings &);
class ClockBridge {
    struct Model {
        double frame{}, pi_ns{}, rate{48000}, pi_minus_win{};
        double anchor_frame{}, anchor_ref{};
        double received_win{};
        bool anchored{};
        double nominal_rate{48000};
        double max_frame{};
    };
    std::array<std::atomic<std::uint64_t>, 10> words_{};
    std::atomic<std::uint64_t> sequence_{}, last_time_{};
    std::atomic<bool> held_{};
    std::atomic<std::uint64_t> held_time_{};
    std::mutex writer_;
    Model working_{};
    double rate_frame_{}, rate_pi_{}, min_rtt_{1e30};
    void publish() noexcept;

public:
    void reset(std::uint32_t rate);
    void timing(std::uint64_t sent_win, std::uint64_t received_win, std::uint64_t pi);
    void status(const Control &, std::uint64_t received_win = counter_ns());
    void anchor(const Control &, std::int64_t graph_start);
    void disconnected(std::uint64_t detected_win, std::uint64_t last_ping_pi);
    void hold(bool enabled) noexcept;
    std::int64_t now() noexcept;
    std::int64_t now_at(std::uint64_t win) noexcept;
    std::int64_t
    rate_error_milli_ppm() const noexcept
    {
        const auto rate = std::bit_cast<double>(words_[2].load()),
                   nominal = std::bit_cast<double>(words_[8].load());
        return nominal > 0 ? static_cast<std::int64_t>((rate / nominal - 1) * 1000000000.0) : 0;
    }
    bool
    held() const noexcept
    {
        return held_.load();
    }
};

class Client {
public:
    struct PlaybackIntent {
        std::uint64_t serial{}, generation{};
        bool operator==(const PlaybackIntent &) const = default;
    };

private:
    struct Frame {
        Data header;
        std::vector<std::byte> bytes;
    };
    Settings settings_;
    std::jthread worker_;
    mutable std::mutex queue_mutex_, status_mutex_, response_mutex_, format_mutex_;
    std::mutex request_mutex_;
    std::mutex endpoint_mutex_;
    std::condition_variable endpoint_cv_;
    Settings endpoint_settings_{};
    bool endpoint_pending_{};
    Error endpoint_result_{};
    std::atomic<bool> endpoint_changing_{}, interrupt_io_{};
    std::condition_variable queue_cv_, response_cv_;
    std::deque<std::shared_ptr<Frame>> queue_;
    std::size_t queued_bytes_{};
    std::uint64_t enqueued_{};
    std::atomic<std::uint64_t> session_{}, generation_{1}, connection_{}, next_id_{}, reset_serial_{};
    std::atomic<bool> closing_{}, failed_{}, configured_{}, flushing_{}, want_connected_{}, linked_{},
        recovering_{}, needs_seek_{}, paused_{true}, need_media_{}, eos_requested_{}, kick_{},
        fresh_connection_{};
    std::atomic<std::uint64_t> eos_end_{}, status_received_{}, graph_start_{}, retry_count_{},
        replayed_{};
    std::atomic<std::int64_t> checkpoint_{}, last_native_{};
    std::atomic<std::uint64_t> pinned_mode_{};
    std::atomic<std::uint64_t> logical_playback_{};
    std::atomic<std::uint64_t> cancel_requests_{};
    std::atomic<Error> terminal_error_{Error::output};
    std::mutex notes_mutex_;
    std::array<Incident, 32> notes_{};
    std::size_t note_read_{}, note_write_{};
    Control status_{}, response_{}, pending_{};
    bool response_ready_{}, pending_valid_{};
    // Protected by response_mutex_. Playback does not wait behind an ordinary RPC.
    std::uint64_t intent_serial_{1}, playback_serial_{}, confirmed_intent_{};
    Control playback_{}, playback_response_{};
    bool playback_valid_{}, playback_ready_{};
    Format format_{};
    ClockBridge own_clock_;
    ClockBridge *clock_{};
    TimingLog *timing_{};
    std::unique_ptr<IncidentJournal> journal_;
#ifdef NETAUDIO_INTEGRITY
    std::unique_ptr<test::Capture> capture_;
    std::atomic<std::uint64_t> capture_input_{};
#endif
    static SOCKET connect_socket(const Settings &, const std::atomic<bool> &);
    static bool send_all(SOCKET, std::span<const std::byte>, const std::atomic<bool> &);
    static bool receive_all(SOCKET, std::span<std::byte>, const std::atomic<bool> &);
    Error enqueue_impl(std::span<const std::byte>, std::int64_t, std::uint32_t, bool, std::uint64_t);
    void io_loop();
    void clear_queue();
    void invalidate_playback(bool new_generation = false);
    void queue_playback(Message);
    bool current_intent(PlaybackIntent) const noexcept;
    Error playback_request(Message, PlaybackIntent, std::int64_t start = 0);

public:
    explicit Client(Settings, ClockBridge *clock = nullptr, TimingLog *timing = nullptr);
    ~Client();
    void record_timing(std::string_view event,
                       std::int64_t value = 0,
                       const Control *snapshot = nullptr,
                       std::uint16_t port = 0) noexcept;
    Error set_endpoint(const Settings &);
    PlaybackIntent set_playback_intent(bool paused);
    PlaybackIntent playback_intent();
    Error connect();
    Error request(Control &, DWORD timeout = 5000, std::uint64_t expected_generation = 0);
    Error configure(const Format &);
    Error probe(const Format &);
    Error enqueue(std::span<const std::byte>, std::int64_t pts, std::uint32_t flags);
    Error try_enqueue(std::span<const std::byte>,
                      std::int64_t pts,
                      std::uint32_t flags,
                      std::uint64_t generation);
    Error run(std::int64_t graph_start, PlaybackIntent);
    Error pause(PlaybackIntent);
    Error flush();
    Error eos();
    void stop();
    void
    kick() noexcept
    {
        kick_.store(true);
    }
    void recreate();
    void
    note(Cause cause, std::int64_t native = 0, std::uint64_t detail = 0)
    {
        std::lock_guard lock(notes_mutex_);
        notes_[note_write_++ % notes_.size()] = {};
        auto &e = notes_[(note_write_ - 1) % notes_.size()];
        e.cause = cause;
        e.native_error = native;
        e.detail = detail;
        if (note_write_ - note_read_ > notes_.size())
            note_read_ = note_write_ - notes_.size();
    }
    Control status() const;
    bool primed() const;
    bool drained() const;
    bool
    failed() const noexcept
    {
        return failed_.load();
    }
    Error
    error() const noexcept
    {
        return terminal_error_.load();
    }
    bool
    recovering() const noexcept
    {
        return recovering_.load();
    }
    bool
    needs_seek() const noexcept
    {
        return needs_seek_.load();
    }
    bool
    linked() const noexcept
    {
        return linked_.load();
    }
    bool
    configured() const noexcept
    {
        return configured_.load();
    }
    std::int64_t
    checkpoint() const noexcept
    {
        return checkpoint_.load();
    }
    Format
    format() const noexcept
    {
        std::lock_guard lock(format_mutex_);
        return format_;
    }
    ClockBridge &
    clock() noexcept
    {
        return *clock_;
    }
    std::uint64_t
    generation() const noexcept
    {
        return generation_.load();
    }
};
} // namespace netaudio::win
