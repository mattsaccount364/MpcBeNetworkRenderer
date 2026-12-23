#pragma once
#include <netaudio/protocol.hpp>
#include <span>

namespace netaudio::pi {
enum class BurstStatus { unrecognized, incomplete_header, invalid, valid };
struct Burst {
    BurstStatus status{BurstStatus::unrecognized};
    std::uint32_t bytes{};
};

inline bool
burst_preamble(std::span<const std::byte> bytes) noexcept
{
    return bytes.size() >= 4 && get<std::uint16_t>(bytes, 0) == 0xf872 &&
           get<std::uint16_t>(bytes, 2) == 0x4e1f;
}

inline bool
raw_dts_preamble(std::span<const std::byte> bytes) noexcept
{
    if (bytes.size() < 4)
        return false;
    const auto sync = get<std::uint32_t>(bytes, 0);
    return sync == 0x0180fe7fU || sync == 0x80017ffeU || sync == 0x00e8ff1fU || sync == 0xe8001fffU;
}

inline Burst
inspect_raw_dts(std::span<const std::byte> header) noexcept
{
    if (!raw_dts_preamble(header))
        return {};
    if (header.size() < 10)
        return {BurstStatus::incomplete_header, 0};
    const auto sync = get<std::uint32_t>(header, 0);
    const bool swapped = sync == 0x80017ffeU || sync == 0xe8001fffU;
    const bool packed = sync == 0x00e8ff1fU || sync == 0xe8001fffU;
    const auto byte = [&](std::size_t index) {
        return std::to_integer<unsigned>(header[index ^ static_cast<std::size_t>(swapped)]);
    };
    unsigned blocks{}, frame_bytes{};
    if (packed) {
        if (byte(4) != 0x07 || (byte(5) & 0xf0U) != 0xf0U)
            return {BurstStatus::invalid, 0};
        blocks = ((byte(5) & 7U) << 4 | (byte(6) & 0x3cU) >> 2) + 1;
        const auto size = ((byte(6) & 3U) << 12 | byte(7) << 4 | (byte(8) & 0x3cU) >> 2) + 1;
        frame_bytes = size * 16U / 14U;
    } else {
        blocks = ((byte(4) & 1U) << 7 | byte(5) >> 2) + 1;
        frame_bytes = ((byte(5) & 3U) << 12 | byte(6) << 4 | byte(7) >> 4) + 1;
    }
    if (blocks != 16 && blocks != 32 && blocks != 64)
        return {BurstStatus::invalid, 0};
    const auto period = blocks * 128U;
    if (frame_bytes != period)
        return {BurstStatus::invalid, 0};
    return {BurstStatus::valid, period};
}

inline Burst
inspect_burst(const Format &format, std::span<const std::byte> header) noexcept
{
    if (!burst_preamble(header))
        return {};
    if (header.size() < 8)
        return {BurstStatus::incomplete_header, 0};
    const auto type = get<std::uint16_t>(header, 4);
    const auto code = type & 0x1fU;
    const auto length = get<std::uint16_t>(header, 6);
    std::uint32_t period{}, payload{};
    if (code == 3) {
        period = ((format.encoding == Encoding::truehd || format.encoding == Encoding::eac3) ? 4U : 3U) *
                 format.frame_bytes();
        payload = (length + 7U) / 8U;
    } else if (format.encoding == Encoding::ac3_dts && code == 1) {
        period = 6144;
        payload = (length + 7U) / 8U;
    } else if (format.encoding == Encoding::ac3_dts && code >= 0x0b && code <= 0x0d) {
        period = 2048U << (code - 0x0b);
        payload = (length + 7U) / 8U;
    } else if (format.encoding == Encoding::eac3 && code == 0x15) {
        period = 24576;
        payload = length;
    } else if (format.encoding == Encoding::truehd && code == 0x16) {
        period = 61440;
        payload = length;
    } else if (format.encoding == Encoding::dtshd && code == 0x11) {
        const auto subtype = (type >> 8) & 7U;
        if (subtype > 5)
            return {BurstStatus::invalid, 0};
        period = 2048U << subtype;
        payload = length;
    } else
        return {};
    if (!payload || payload > period - 8 || period % format.frame_bytes() != 0)
        return {BurstStatus::invalid, 0};
    return {BurstStatus::valid, period};
}
} // namespace netaudio::pi
