#pragma once
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <netaudio/protocol.hpp>
#include <span>

namespace netaudio::pi {
inline void
apply_gain(const Format &f, std::span<std::byte> data, std::int32_t volume) noexcept
{
    if (f.bitstream() || volume == 0)
        return;
    const double factor = volume <= -10000 ? 0 : std::pow(10.0, static_cast<double>(volume) / 2000.0);
    const auto stride = f.bits / 8;
    for (std::size_t at = 0; at + stride <= data.size(); at += stride) {
        if (f.encoding == Encoding::pcm_f32) {
            auto x = std::bit_cast<float>(get<std::uint32_t>(data, at));
            put(data, at, std::bit_cast<std::uint32_t>(static_cast<float>(x * factor)));
        } else if (f.bits == 16) {
            put(data, at, static_cast<std::int16_t>(get<std::int16_t>(data, at) * factor));
        } else if (f.bits == 32) {
            put(data, at, static_cast<std::int32_t>(get<std::int32_t>(data, at) * factor));
        } else {
            std::uint32_t u = std::to_integer<unsigned char>(data[at]) |
                              (std::uint32_t(std::to_integer<unsigned char>(data[at + 1])) << 8) |
                              (std::uint32_t(std::to_integer<unsigned char>(data[at + 2])) << 16);
            auto v = static_cast<std::int32_t>(u << 8) / 256;
            v = static_cast<std::int32_t>(v * factor);
            for (unsigned b = 0; b < 3; ++b)
                data[at + b] = std::byte((static_cast<std::uint32_t>(v) >> (8 * b)) & 255);
        }
    }
}

inline std::uint32_t
convert_pcm(const Format &format,
            std::span<const std::byte> data,
            std::span<std::int32_t> output,
            const std::array<unsigned, 8> &channel_map,
            std::uint32_t frames) noexcept
{
    frames =
        std::min<std::uint32_t>(frames, static_cast<std::uint32_t>(output.size() / format.channels));
    for (unsigned frame = 0; frame < frames; ++frame)
        for (unsigned out = 0; out < format.channels; ++out) {
            const auto at =
                (std::size_t(frame) * format.channels + channel_map[out]) * (format.bits / 8);
            std::int32_t v{};
            switch (format.encoding) {
                case Encoding::pcm_s16:
                    v = std::int32_t(get<std::int16_t>(data, at)) * 65536;
                    break;
                case Encoding::pcm_s24: {
                    std::uint32_t u =
                        std::to_integer<unsigned char>(data[at]) |
                        (std::uint32_t(std::to_integer<unsigned char>(data[at + 1])) << 8) |
                        (std::uint32_t(std::to_integer<unsigned char>(data[at + 2])) << 16);
                    v = static_cast<std::int32_t>(u << 8);
                    break;
                }
                case Encoding::pcm_s32:
                    v = get<std::int32_t>(data, at);
                    break;
                case Encoding::pcm_f32: {
                    const auto bits = get<std::uint32_t>(data, at);
                    const float x = std::bit_cast<float>(bits);
                    v = std::isfinite(x)
                            ? static_cast<std::int32_t>(std::clamp(static_cast<double>(x), -1.0, 1.0) *
                                                        2147483647.0)
                            : 0;
                    break;
                }
                default:
                    break;
            }
            output[std::size_t(frame) * format.channels + out] = v;
        }
    return frames;
}
} // namespace netaudio::pi
