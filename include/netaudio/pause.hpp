#pragma once
#include "protocol.hpp"
#include <algorithm>

namespace netaudio {
// IEC 61937 pause data uses the same carrier and non-audio channel status.
// Based on Kodi's AEPackIEC61937::PackPause, GPL-2.0-or-later, Team Kodi.
inline std::size_t
make_pause(const Format &f, std::span<std::byte> dest) noexcept
{
    if (!f.bitstream()) {
        std::fill(dest.begin(), dest.end(), std::byte{});
        return dest.size() / f.frame_bytes() * f.frame_bytes();
    }
    const auto repeat = (f.encoding == Encoding::truehd || f.encoding == Encoding::eac3) ? 4U : 3U;
    const auto stride = repeat * f.frame_bytes();
    const auto bytes = dest.size() / stride * stride;
    std::fill(dest.begin(), dest.begin() + static_cast<std::ptrdiff_t>(bytes), std::byte{});
    for (std::size_t i = 0; i < bytes; i += stride) {
        put(dest, i, std::uint16_t(0xf872));
        put(dest, i + 2, std::uint16_t(0x4e1f));
        put(dest, i + 4, std::uint16_t(3));
        put(dest, i + 6, std::uint16_t(32));
    }
    if (bytes >= 10)
        put(dest, 8, std::uint16_t(std::uint64_t(f.encoded_rate) * (bytes / f.frame_bytes()) / f.rate));
    return bytes;
}
} // namespace netaudio
