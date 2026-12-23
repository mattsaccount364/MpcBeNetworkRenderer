#pragma once
#include <netaudio/protocol.hpp>

namespace netaudio::pi {
// Captured on the output owner thread using values from existing ALSA calls.
// No strings are formatted, files read, or additional ALSA queries made there.
enum class OutputOperation : std::uint32_t {
    none,
    connector,
    eld,
    open,
    hardware_parameters,
    period,
    software_parameters,
    channel_map,
    poll_count,
    poll_descriptors,
    prepare,
    available,
    write,
    state,
    delay,
    resume
};
inline const char *
output_operation_name(OutputOperation op) noexcept
{
    constexpr const char *names[]{"none",
                                  "DRM connector probe",
                                  "ELD format probe",
                                  "snd_pcm_open",
                                  "ALSA hardware parameters",
                                  "ALSA period/buffer sizes",
                                  "ALSA software parameters",
                                  "ALSA channel map",
                                  "snd_pcm_poll_descriptors_count",
                                  "snd_pcm_poll_descriptors",
                                  "snd_pcm_prepare",
                                  "snd_pcm_avail_update",
                                  "snd_pcm_writei",
                                  "snd_pcm_state",
                                  "snd_pcm_delay",
                                  "snd_pcm_resume"};
    const auto i = static_cast<std::size_t>(op);
    return i < std::size(names) ? names[i] : "unknown";
}
struct OutputFault {
    std::uint64_t at{};
    OutputOperation operation{};
    Error error{};
    std::int32_t native{}, pcm_state{-1}, port{-1};
    std::int64_t available{}, delay{};
    std::array<int, 2> connector_status{{-1, -1}}, connector_errno{};
    char device[160]{}, call[64]{};
};
} // namespace netaudio::pi
