#pragma once
// clang-format off: DirectShow/Windows headers require this include order.
#include <netaudio/protocol.hpp>
#include "monitor.hpp"
#include "denon.hpp"
#include "output_fault.hpp"
#include <netaudio/incident.hpp>
#include <array>
#include <optional>
#include <span>
#include <string_view>
// clang-format on

namespace netaudio::pi {
// Internal observer data only; this does not change the audio wire protocol.
struct Diagnostics {
    Control audio{};
    Format format{};
    bool format_known{}, eos{};
    std::uint64_t configuration{}, errors_total{}, underruns_total{}, last_fault_ns{};
    Error last_fault{};
    PlaybackMonitor playback{};
    RecentEvents attempts{};
    CodecInfo codec{};
    Control client{};
    Control transport_health{};
    std::uint64_t partial_bytes{}, media_rtt_us{}, media_retransmissions{};
    std::uint64_t connection{}, resumed{}, receive_age_ns{}, max_receive_gap_ns{}, event_drops{},
        output_native{};
    bool control_connected{};
    OutputFault output{};
};
struct SystemHealth {
    std::optional<std::uint64_t> rss_bytes, locked_bytes, available_bytes;
    // 100000 = 100%; process CPU uses one core as 100%.
    std::optional<std::uint64_t> process_cpu_milli_percent, system_cpu_milli_percent;
    std::optional<std::int32_t> temperature_millicelsius;
    std::array<std::optional<bool>, 2> hdmi_connected{}, hdmi_enabled{};
};
class HealthReader {
    std::array<int, 9> files_{};
    std::uint64_t previous_time_{}, previous_ticks_{}, previous_total_{}, previous_idle_{};
    long ticks_per_second_{};

public:
    HealthReader();
    ~HealthReader();
    HealthReader(const HealthReader &) = delete;
    HealthReader &operator=(const HealthReader &) = delete;
    SystemHealth sample(std::uint64_t now) noexcept;
};
struct HdmiSummary;
struct DashboardSample {
    Diagnostics diagnostics{};
    SystemHealth health{};
    std::uint64_t now{}, started{};
    std::uint16_t audio_port{}, http_port{};
    std::optional<std::uint64_t> receive_bytes_per_second;
    const HdmiSummary *hdmi{};
    bool hdmi_dtshd_capable{};
    const ReceiverStatus *receiver{};
    const DenonControlStatus *receiver_control{};
    DenonSettings denon{};
};
const char *state_name(State) noexcept;
const char *encoding_name(Encoding) noexcept;
// Returns zero on overflow; never emits truncated JSON, allocates or uses locale formatting.
std::size_t format_statistics(const DashboardSample &, std::span<char>) noexcept;
std::size_t format_events(const IncidentHistory &, std::uint64_t after, std::span<char>) noexcept;
} // namespace netaudio::pi
