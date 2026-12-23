#pragma once
#include <array>
#include <cstdint>
#include <string_view>

namespace netaudio::pi {
struct DenonSettings {
    const char *host{}; // Numeric IPv4; empty disables monitoring, including ordinary tests.
    std::uint16_t port{8080};
    unsigned physical_subwoofers{}; // User configuration, never inferred from SW or LFE.
    std::uint16_t control_port{23};
};
enum class ReceiverState { disabled, unavailable, standby, ready };
inline bool
denon_status_fresh(std::uint64_t sampled, std::uint64_t now) noexcept
{
    return sampled && now >= sampled && now - sampled <= 15000000000ULL;
}
struct ReceiverSpeaker {
    char code[8]{};
    unsigned control{}; // Denon: 0 unavailable, 1 configured/inactive, 2 active.
};
struct ReceiverStatus {
    ReceiverState state{};
    std::uint64_t sampled{}, attempted{}, failures{}, audio_requested{};
    int error{};
    bool power_on{}, speakers_known{};
    char input[48]{}, input_format[96]{}, sound_mode[96]{};
    unsigned sample_rate{}, speaker_count{};
    std::array<ReceiverSpeaker, 32> speakers{};
};
enum class DenonQuery { basic, audio, speakers };
bool valid_denon_host(const char *) noexcept;
// Parses only the bounded AppCommand reply vocabulary used here, not general XML.
bool parse_denon_xml(DenonQuery, std::string_view, ReceiverStatus &) noexcept;

// Owned solely by the existing low-priority HTTP observer. No blocking calls,
// DNS, heap storage, worker threads, or receiver-changing commands.
class DenonMonitor {
    enum class Phase { idle, connecting, sending, receiving };
    DenonSettings settings_;
    ReceiverStatus status_{}, pending_{};
    std::uint32_t address_{};
    int fd_{-1};
    Phase phase_{};
    DenonQuery query_{};
    std::array<char, 2048> request_{};
    std::array<char, 16384> response_{};
    std::size_t request_size_{}, sent_{}, received_{}, read_budget_{4096};
    std::uint64_t next_{}, deadline_{}, window_{};
    void close() noexcept;
    void fail(int) noexcept;
    void start(std::uint64_t) noexcept;
    void complete(std::uint64_t) noexcept;

public:
    explicit DenonMonitor(DenonSettings) noexcept;
    ~DenonMonitor();
    DenonMonitor(const DenonMonitor &) = delete;
    DenonMonitor &operator=(const DenonMonitor &) = delete;
    void tick(std::uint64_t now) noexcept;
    short events() const noexcept;
    int
    fd() const noexcept
    {
        return events() ? fd_ : -1;
    }
    void process(short events, std::uint64_t now) noexcept;
    const ReceiverStatus &
    status() const noexcept
    {
        return status_;
    }
};

// X4800H MS selectors are not necessarily the names returned by MS?.
struct SoundMode {
    std::string_view key;
    const char *selector;
};
inline constexpr SoundMode sound_modes[]{{"auto", "MSAUTO\r"},
                                         {"dolby_surround", "MSDOLBY DIGITAL\r"},
                                         {"neural_x", "MSDTS SURROUND\r"},
                                         {"auro_2d", "MSAURO2DSURR\r"},
                                         {"stereo", "MSSTEREO\r"},
                                         {"multi_ch_stereo", "MSMCH STEREO\r"}};
const char *sound_mode_key(std::string_view report) noexcept;

struct DenonControlStatus {
    int volume_half{-1}, mute{-1}, power{-1};
    std::uint64_t volume_at{}, mute_at{}, power_at{}, mode_at{};
    char sound_mode[96]{};
    bool connected{};
    bool
    power_known(std::uint64_t now) const noexcept
    {
        return connected && denon_status_fresh(power_at, now);
    }
    bool
    mode_available(const ReceiverStatus &receiver, std::uint64_t now) const noexcept
    {
        return power_known(now) && power == 1 && receiver.state == ReceiverState::ready &&
               denon_status_fresh(receiver.sampled, now);
    }
    bool
    volume_available(const ReceiverStatus &receiver, std::uint64_t now) const noexcept
    {
        return mode_available(receiver, now) && denon_status_fresh(volume_at, now) &&
               denon_status_fresh(mute_at, now);
    }
};
enum class DenonAction { set_volume, adjust_volume, mute, power, sound_mode };
struct DenonCommand {
    DenonAction action{};
    int value{}; // For sound_mode, a checked index into sound_modes.
};
enum class DenonResult { none, success, reported, busy, unavailable, mismatch, uncertain };

// Like DenonMonitor, this is owned exclusively by the low-priority HTTP thread.
class DenonControl {
    enum class Work {
        none,
        poll_power,
        poll_volume,
        poll_mute,
        step_volume,
        send_command,
        confirm_volume,
        confirm_mute,
        confirm_power,
        confirm_mode
    };
    enum class CommandPhase { start, send, confirm };
    DenonSettings settings_;
    DenonControlStatus status_{};
    std::uint32_t address_{};
    int fd_{-1};
    bool connecting_{}, awaiting_{}, active_{}, command_sent_{}, result_ready_{};
    Work work_{}, next_poll_work_{Work::poll_power};
    CommandPhase command_phase_{};
    DenonCommand command_{};
    DenonResult result_{};
    int target_{};
    std::array<char, 32> outgoing_{};
    std::array<char, 136> line_{};
    std::size_t outgoing_size_{}, outgoing_sent_{}, line_size_{}, read_budget_{4096};
    std::uint64_t next_connect_{}, connect_deadline_{}, query_deadline_{}, command_deadline_{},
        next_poll_{}, next_check_{}, mode_sent_at_{}, last_sent_{}, window_{};
    void disconnect(std::uint64_t now) noexcept;
    void finish(DenonResult) noexcept;
    void prepare(Work, std::uint64_t now) noexcept;
    bool received_line(std::string_view, std::uint64_t now) noexcept;

public:
    explicit DenonControl(DenonSettings) noexcept;
    ~DenonControl();
    DenonControl(const DenonControl &) = delete;
    DenonControl &operator=(const DenonControl &) = delete;
    void tick(std::uint64_t now) noexcept;
    int
    fd() const noexcept
    {
        return fd_;
    }
    short events() const noexcept;
    void process(short events, std::uint64_t now) noexcept;
    DenonResult submit(DenonCommand, std::uint64_t now) noexcept;
    DenonResult take_result() noexcept;
    const DenonControlStatus &
    status() const noexcept
    {
        return status_;
    }
};
} // namespace netaudio::pi
