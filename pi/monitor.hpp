#pragma once
// clang-format off: DirectShow/Windows headers require this include order.
#include <netaudio/protocol.hpp>
#include <array>
#include <atomic>
#include <cstring>
#include <limits>
#include <type_traits>
// clang-format on

namespace netaudio::pi {
// One writer per snapshot; atomic words make bounded reader retries data-race free.
template <class T> class AtomicSnapshot {
    static_assert(std::is_trivially_copyable_v<T>);
    static_assert(std::atomic<std::uint64_t>::is_always_lock_free);
    static constexpr auto words = (sizeof(T) + 7) / 8;
    std::atomic<std::uint64_t> sequence_{};
    std::array<std::atomic<std::uint64_t>, words> data_{};

public:
    void
    publish(const T &value) noexcept
    {
        std::array<std::uint64_t, words> copy{};
        std::memcpy(copy.data(), &value, sizeof(T));
        sequence_.fetch_add(1, std::memory_order_acq_rel);
        for (std::size_t i = 0; i < words; ++i)
            data_[i].store(copy[i], std::memory_order_relaxed);
        sequence_.fetch_add(1, std::memory_order_release);
    }
    bool
    read(T &value) const noexcept
    {
        for (unsigned attempt = 0; attempt < 8; ++attempt) {
            const auto before = sequence_.load(std::memory_order_acquire);
            if (before & 1)
                continue;
            std::array<std::uint64_t, words> copy{};
            for (std::size_t i = 0; i < words; ++i)
                copy[i] = data_[i].load(std::memory_order_relaxed);
            std::atomic_thread_fence(std::memory_order_acq_rel);
            if (before != sequence_.load(std::memory_order_acquire))
                continue;
            std::memcpy(static_cast<void *>(&value), copy.data(), sizeof(T));
            return true;
        }
        return false;
    }
};
enum class OutputMode : std::uint64_t { none, hdmi, headless, verification };
enum class Stage : std::uint64_t { probe, configure, connection, disconnect, protocol, playback };
struct DiagnosticEvent {
    std::uint64_t at{}, session{}, generation{};
    Stage stage{};
    Error error{};
    Format format{};
};
struct RecentEvents {
    std::uint64_t total{}, rejected{};
    DiagnosticEvent last_rejection{};
    std::array<DiagnosticEvent, 8> entries{};
    void
    add(DiagnosticEvent e) noexcept
    {
        entries[total % entries.size()] = e;
        ++total;
        if (e.error != Error::ok &&
            (e.stage == Stage::probe || e.stage == Stage::configure || e.stage == Stage::connection)) {
            ++rejected;
            last_rejection = e;
        }
    }
};
enum class Codec : std::uint64_t {
    unknown,
    pcm,
    ac3,
    dts,
    eac3,
    truehd,
    dtshd_ma,
    dtshd_hra,
    dts_express
};
struct CodecInfo {
    std::uint64_t generation{}, headers{}, malformed{};
    Codec codec{};
    bool atmos{}, dtsx{};
    bool dtsx_imax{}, dts_es_matrix{}, dts_es_discrete{}, dts_96_24{}, surround_ex{};
    std::uint32_t sample_rate{}, channels{}, bit_depth{};
    std::uint64_t speakers{};
    bool rate_is_maximum{};
};
struct PlaybackReport {
    bool valid{}, ended{}, eos{}, balanced{true};
    OutputMode mode{};
    Error error{};
    std::uint64_t session{}, started{}, ended_at{}, played_ns{}, accepted{}, consumed{}, discarded{},
        underruns{}, data_errors{}, disconnects{}, late_wakes{}, max_wake_ns{}, min_buffer_ns{},
        generations{};
    std::uint64_t starvations{}, buffering_ns{}, unconfirmed_output_bytes{};
    std::uint64_t final_input_crc{}, final_consumed_crc{};
    bool final_crc_valid{};
};
struct PlaybackMonitor {
    OutputMode active_mode{}, last_mode{};
    PlaybackReport current{}, last{};
    RecentEvents faults{};
};
inline const char *
output_mode_name(OutputMode mode) noexcept
{
    switch (mode) {
        case OutputMode::hdmi:
            return "hdmi";
        case OutputMode::headless:
            return "headless";
        case OutputMode::verification:
            return "verification";
        default:
            return "none";
    }
}
inline const char *
stage_name(Stage s) noexcept
{
    switch (s) {
        case Stage::probe:
            return "probe";
        case Stage::configure:
            return "configure";
        case Stage::connection:
            return "connection";
        case Stage::disconnect:
            return "disconnect";
        case Stage::protocol:
            return "protocol";
        default:
            return "playback";
    }
}
inline const char *
codec_name(Codec c) noexcept
{
    switch (c) {
        case Codec::pcm:
            return "PCM";
        case Codec::ac3:
            return "Dolby Digital";
        case Codec::dts:
            return "DTS";
        case Codec::eac3:
            return "Dolby Digital Plus";
        case Codec::truehd:
            return "Dolby TrueHD";
        case Codec::dtshd_ma:
            return "DTS-HD MA";
        case Codec::dtshd_hra:
            return "DTS-HD HRA";
        case Codec::dts_express:
            return "DTS Express";
        default:
            return "Not yet detected";
    }
}
} // namespace netaudio::pi
