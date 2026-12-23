#pragma once
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <span>
#include <type_traits>

namespace netaudio {
inline constexpr std::uint32_t magic = 0x31414e4d;
inline constexpr std::uint16_t version = 3;
inline constexpr std::uint16_t default_port = 48200;
inline constexpr std::uint64_t control_timeout_ns = 1'500'000'000ULL;
inline constexpr std::uint64_t session_lease_ns = 60'000'000'000ULL;
inline constexpr std::size_t control_size = 384;
inline constexpr std::size_t data_header_size = 64;
inline constexpr std::size_t max_payload = 65536;
inline constexpr std::size_t payload_capacity = 512 * 1024 * 1024;
inline constexpr std::size_t descriptor_capacity = 1024 * 1024;
inline constexpr std::size_t stat_count = 38;
static_assert(80 + stat_count * sizeof(std::uint64_t) <= control_size);
inline constexpr std::uint64_t units_per_second = 10000000;
enum class Encoding : std::uint32_t {
    pcm_s16 = 1,
    pcm_s24,
    pcm_s32,
    pcm_f32,
    ac3_dts = 10,
    eac3,
    truehd,
    dtshd
};
enum class Backend : std::uint32_t { hdmi = 0, verification = 1 };
enum class State : std::uint32_t {
    idle,
    preparing,
    primed,
    playing,
    pausing,
    paused,
    seeking,
    draining,
    error,
    buffering,
    waiting_output
};
enum class Message : std::uint16_t {
    hello = 1,
    format,
    run,
    pause,
    flush,
    stop,
    eos,
    ping,
    stats,
    reply,
    shutdown_session,
    volume,
    probe_format,
    telemetry,
    drain
};
enum class Error : std::uint32_t {
    ok,
    protocol,
    unsupported,
    no_hdmi,
    busy,
    output,
    underrun,
    realtime,
    memory,
    cancelled,
    timeout,
    recovering,
    expired,
    version_mismatch
};

struct Format {
    Encoding encoding{Encoding::pcm_s16};
    std::uint32_t rate{48000};
    std::uint32_t channels{2};
    std::uint32_t bits{16};
    std::uint32_t valid_bits{16};
    std::uint32_t channel_mask{3};
    std::uint32_t encoded_rate{48000};
    [[nodiscard]] bool
    bitstream() const noexcept
    {
        return static_cast<std::uint32_t>(encoding) >= 10;
    }
    [[nodiscard]] std::uint32_t
    frame_bytes() const noexcept
    {
        return channels * (bits / 8);
    }
    [[nodiscard]] std::uint64_t
    bytes_per_second() const noexcept
    {
        return std::uint64_t(rate) * frame_bytes();
    }
    [[nodiscard]] std::uint64_t
    preroll_bytes() const noexcept
    {
        return bytes_per_second() * 2;
    }
    [[nodiscard]] std::uint64_t
    send_window_bytes() const noexcept
    {
        return bytes_per_second() / 10; // 100 ms of unconfirmed carrier data
    }
    [[nodiscard]] bool
    valid() const noexcept
    {
        if (channels == 0 || channels > 8 ||
            (rate != 32000 && rate != 44100 && rate != 48000 && rate != 88200 && rate != 96000 &&
             rate != 176400 && rate != 192000) ||
            valid_bits == 0 || valid_bits > bits)
            return false;
        switch (encoding) {
            case Encoding::pcm_s16:
                return bits == 16;
            case Encoding::pcm_s24:
                return bits == 24;
            case Encoding::pcm_s32:
                return bits == 32;
            case Encoding::pcm_f32:
                return bits == 32;
            case Encoding::ac3_dts:
                return bits == 16 && channels == 2 && (rate == 44100 || rate == 48000);
            case Encoding::eac3:
                return bits == 16 && channels == 2 && rate == 192000;
            case Encoding::truehd:
                return bits == 16 && channels == 8 && rate == 192000;
            case Encoding::dtshd:
                return bits == 16 && (channels == 2 || channels == 8) && rate == 192000;
        }
        return false;
    }
    bool operator==(const Format &) const = default;
};

template <class T>
inline void
put(std::span<std::byte> b, std::size_t at, T v) noexcept
{
    using U = std::make_unsigned_t<T>;
    const auto u = static_cast<U>(v);
    for (std::size_t i = 0; i < sizeof(T); ++i)
        b[at + i] = std::byte((u >> (i * 8)) & 255);
}
template <class T>
[[nodiscard]] inline T
get(std::span<const std::byte> b, std::size_t at) noexcept
{
    using U = std::make_unsigned_t<T>;
    U value{};
    for (std::size_t i = 0; i < sizeof(T); ++i)
        value = static_cast<U>(value |
                               (std::uint64_t(std::to_integer<unsigned char>(b[at + i])) << (i * 8)));
    return static_cast<T>(value);
}
struct Control {
    Message type{Message::hello};
    std::uint64_t id{};
    std::uint64_t session{};
    std::uint64_t generation{};
    Error error{Error::ok};
    Format format{};
    std::array<std::uint64_t, stat_count> value{};
    std::uint64_t connection{};
};
using ControlBytes = std::array<std::byte, control_size>;
[[nodiscard]] inline ControlBytes
encode(const Control &c) noexcept
{
    ControlBytes b{};
    put(b, 0, magic);
    put(b, 4, version);
    put(b, 6, static_cast<std::uint16_t>(c.type));
    put(b, 8, c.id);
    put(b, 16, c.session);
    put(b, 24, c.generation);
    put(b, 32, static_cast<std::uint32_t>(c.error));
    put(b, 72, c.connection);
    const std::array<std::uint32_t, 7> f{static_cast<std::uint32_t>(c.format.encoding),
                                         c.format.rate,
                                         c.format.channels,
                                         c.format.bits,
                                         c.format.valid_bits,
                                         c.format.channel_mask,
                                         c.format.encoded_rate};
    for (std::size_t i = 0; i < f.size(); ++i)
        put(b, 40 + i * 4, f[i]);
    for (std::size_t i = 0; i < c.value.size(); ++i)
        put(b, 80 + i * 8, c.value[i]);
    return b;
}
[[nodiscard]] inline bool
decode(std::span<const std::byte> b, Control &c) noexcept
{
    if (b.size() != control_size || get<std::uint32_t>(b, 0) != magic ||
        get<std::uint16_t>(b, 4) != version)
        return false;
    c.type = static_cast<Message>(get<std::uint16_t>(b, 6));
    c.id = get<std::uint64_t>(b, 8);
    c.session = get<std::uint64_t>(b, 16);
    c.generation = get<std::uint64_t>(b, 24);
    c.error = static_cast<Error>(get<std::uint32_t>(b, 32));
    c.connection = get<std::uint64_t>(b, 72);
    c.format = {static_cast<Encoding>(get<std::uint32_t>(b, 40)),
                get<std::uint32_t>(b, 44),
                get<std::uint32_t>(b, 48),
                get<std::uint32_t>(b, 52),
                get<std::uint32_t>(b, 56),
                get<std::uint32_t>(b, 60),
                get<std::uint32_t>(b, 64)};
    for (std::size_t i = 0; i < c.value.size(); ++i)
        c.value[i] = get<std::uint64_t>(b, 80 + i * 8);
    return true;
}
struct Data {
    std::uint64_t generation{};
    std::uint64_t offset{};
    std::int64_t pts{};
    std::uint32_t bytes{};
    std::uint32_t flags{};
    std::uint64_t connection{};
};
using DataBytes = std::array<std::byte, data_header_size>;
[[nodiscard]] inline DataBytes
encode(const Data &d) noexcept
{
    DataBytes b{};
    put(b, 0, magic);
    put(b, 4, version);
    put(b, 6, std::uint16_t(0x100));
    put(b, 8, d.generation);
    put(b, 16, d.offset);
    put(b, 24, d.pts);
    put(b, 32, d.bytes);
    put(b, 36, d.flags);
    put(b, 40, d.connection);
    return b;
}
[[nodiscard]] inline bool
decode(std::span<const std::byte> b, Data &d) noexcept
{
    if (b.size() != data_header_size || get<std::uint32_t>(b, 0) != magic ||
        get<std::uint16_t>(b, 4) != version || get<std::uint16_t>(b, 6) != 0x100)
        return false;
    d = {get<std::uint64_t>(b, 8),
         get<std::uint64_t>(b, 16),
         get<std::int64_t>(b, 24),
         get<std::uint32_t>(b, 32),
         get<std::uint32_t>(b, 36),
         get<std::uint64_t>(b, 40)};
    return d.bytes > 0 && d.bytes <= max_payload;
}
[[nodiscard]] inline std::int64_t
frame_time(std::uint64_t frames, std::uint32_t rate) noexcept
{
    return static_cast<std::int64_t>((frames / rate) * units_per_second +
                                     (frames % rate) * units_per_second / rate);
}
inline constexpr auto crc_table = [] {
    std::array<std::uint64_t, 256> result{};
    for (std::size_t n = 0; n < result.size(); ++n) {
        auto v = std::uint64_t(n);
        for (int i = 0; i < 8; ++i)
            v = (v >> 1) ^ ((0 - (v & 1)) & 0xc96c5795d7870f42ULL);
        result[n] = v;
    }
    return result;
}();
[[nodiscard]] inline std::uint64_t
crc64(std::uint64_t crc, std::span<const std::byte> bytes) noexcept
{
    for (auto b : bytes)
        crc = (crc >> 8) ^ crc_table[(crc ^ std::to_integer<unsigned char>(b)) & 255];
    return crc;
}
inline const char *
error_name(Error e) noexcept
{
    switch (e) {
        case Error::ok:
            return "ok";
        case Error::protocol:
            return "protocol error";
        case Error::unsupported:
            return "unsupported format";
        case Error::no_hdmi:
            return "HDMI disconnected";
        case Error::busy:
            return "endpoint busy";
        case Error::output:
            return "audio output error";
        case Error::underrun:
            return "audio underrun";
        case Error::realtime:
            return "real-time scheduling unavailable";
        case Error::memory:
            return "memory lock unavailable";
        case Error::cancelled:
            return "cancelled";
        case Error::timeout:
            return "timeout";
        case Error::recovering:
            return "recovering";
        case Error::expired:
            return "session expired; resync required";
        case Error::version_mismatch:
            return "protocol version mismatch; update both endpoints";
    }
    return "unknown error";
}
// stats slots are fixed on the wire; carrier frames include keepalive, movie PTS does not.
enum Stat : std::size_t {
    state = 0,
    carrier_frames,
    pi_nanoseconds,
    movie_pts,
    accepted_bytes,
    submitted_bytes,
    consumed_bytes,
    discarded_bytes,
    queue_bytes,
    capacity_bytes,
    hardware_pending_frames,
    underruns,
    late_wakes,
    max_wake_ns,
    input_crc,
    consumed_crc,
    allocations,
    realtime_enabled,
    memory_locked,
    verification_backend,
    first_frame,
    first_pts,
    start_pi_ns,
    generation_closed_accepted,
    generation_closed_consumed,
    generation_closed_discarded,
    descriptor_count,
    data_errors,
    media_records,
    keepalive_frames,
    elapsed_ns,
    ppm,
    allocation_guard_active,
    output_error,
    output_period_frames,
    output_buffer_frames,
    output_mode,
    resume_sequence
};
} // namespace netaudio
