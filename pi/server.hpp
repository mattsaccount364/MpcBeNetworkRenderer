#pragma once
// clang-format off: DirectShow/Windows headers require this include order.
#include "output.hpp"
#include "diagnostics.hpp"
#include "codec.hpp"
#include "hdmi.hpp"
#include <netaudio/incident.hpp>
#include <atomic>
#include <netaudio/pause.hpp>
#include <netaudio/ring.hpp>
#include <thread>
#include <memory>
// clang-format on

namespace netaudio::pi {
class HttpMonitor;
struct Options {
    std::uint16_t port{default_port};
    std::uint16_t http_port{80};
    bool relaxed{};
    bool hdmi_dtshd_capable{};
    DenonSettings denon{};
    int ppm{};
    std::uint32_t partial{};
    const char *log_path{};
    VerifyFault fault{};
};
class Server {
    friend class HttpMonitor;
    struct Event {
        std::uint64_t time{};
        std::uint64_t a{}, b{};
        std::uint32_t code{};
    };
    struct Span {
        std::uint64_t hw{}, frames{}, offset{}, generation{}, done{};
        std::int64_t pts{};
        bool media{};
    };
    Options options_;
    Output *verification_output_{};
    AudioRing ring_;
    VerifyOutput verify_;
    VerifyOutput headless_;
    AlsaOutput alsa_;
    Spsc<Control, 64> commands_;
    Spsc<Control, 64> completions_;
    Spsc<Event, 4096> events_;
    std::array<std::atomic<std::uint64_t>, stat_count> stats_{};
    std::atomic<std::uint64_t> snapshot_version_{};
    std::atomic<std::uint64_t> published_generation_{};
    // Format and lifetime diagnostics share the audio snapshot's sequence, but
    // are never added to the existing TCP Control record.
    std::array<std::atomic<std::uint64_t>, 14> observed_{};
    AtomicSnapshot<PlaybackMonitor> playback_monitor_;
    AtomicSnapshot<RecentEvents> attempts_monitor_;
    AtomicSnapshot<CodecInfo> codec_monitor_;
    AtomicSnapshot<Control> urgent_;
    std::atomic<std::uint64_t> urgent_sequence_{}, connection_{}, resumed_{}, media_last_ns_{},
        media_max_gap_ns_{};
    std::atomic<std::uint64_t> event_drops_{}, output_native_{}, replay_requests_{};
    std::atomic<bool> control_connected_{}, worker_failed_{};
    Spsc<Incident, 256> control_incidents_, receive_incidents_, playback_incidents_;
    AtomicSnapshot<IncidentHistory> incident_history_;
    AtomicSnapshot<Control> client_telemetry_;
    AtomicSnapshot<Control> transport_monitor_;
    AtomicSnapshot<OutputFault> output_details_;
    Spsc<HdmiTrigger, 64> hdmi_control_, hdmi_playback_;
    std::atomic<std::uint64_t> hdmi_drops_{};
    std::atomic<std::uint64_t> partial_bytes_{}, media_rtt_us_{}, media_retransmissions_{};
    std::atomic<std::uint64_t> logical_playback_{};
    std::atomic<std::uint64_t> protocol_fault_generation_{};
    IncidentJournal journal_;
    HdmiMonitor hdmi_;
    std::atomic<bool> quitting_{}, receiver_idle_{true}, ingest_enabled_{}, memory_locked_{},
        realtime_{};
    std::atomic<int> pending_media_{-1};
    std::atomic<std::uint64_t> generation_{}, session_{}, input_crc_{}, data_errors_{}, records_{};
    std::atomic<std::int32_t> volume_{0};
    Format network_format_{};
    int playback_wake_{-1}, network_wake_{-1};
    std::unique_ptr<HttpMonitor> http_;
    std::jthread receiver_, playback_, maintenance_, observer_;
    void receive_loop();
    void playback_loop();
    void maintenance_loop();
    void quiesce_receiver() noexcept;
    void wake(int fd) noexcept;
    Control snapshot() const noexcept;
    bool try_diagnostics(Diagnostics &) const noexcept;

public:
    explicit Server(Options, Output *verification_output = nullptr);
    ~Server();
    int run();
    void quit() noexcept;
};
} // namespace netaudio::pi
