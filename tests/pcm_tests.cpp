#include "pcm.hpp"
#include <array>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <vector>

using namespace netaudio;
using namespace netaudio::pi;

static void
check(bool condition, const char *message)
{
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", message);
        std::exit(1);
    }
}

int
main()
{
    constexpr std::array<std::int16_t, 8> s16{-32768, -1, 0, 32767, 123, -123, 16384, -16384};
    constexpr std::array<std::int32_t, 8> s24{-8388608, -1, 0, 8388607, 123, -123, 4194304, -4194304};
    constexpr std::array<std::int32_t, 8> s32{
        INT32_MIN, -1, 0, INT32_MAX, 123, -123, 1073741824, -1073741824};
    const std::array<float, 8> floats{-1.0F,
                                      -0.5F,
                                      0.0F,
                                      0.5F,
                                      1.0F,
                                      2.0F,
                                      std::numeric_limits<float>::quiet_NaN(),
                                      std::numeric_limits<float>::infinity()};
    constexpr std::array<std::int32_t, 8> float_expected{
        -2147483647, -1073741823, 0, 1073741823, 2147483647, 2147483647, 0, 0};
    for (unsigned channels = 1; channels <= 8; ++channels) {
        for (auto encoding :
             {Encoding::pcm_s16, Encoding::pcm_s24, Encoding::pcm_s32, Encoding::pcm_f32}) {
            const auto bits = encoding == Encoding::pcm_s16   ? 16U
                              : encoding == Encoding::pcm_s24 ? 24U
                                                              : 32U;
            Format f{encoding, 192000, channels, bits, bits, 0, 48000};
            std::vector<std::byte> input(8 * f.frame_bytes());
            std::vector<std::int32_t> output(8 * channels);
            std::array<unsigned, 8> map{};
            for (unsigned channel = 0; channel < channels; ++channel)
                map[channel] = channels - 1 - channel;
            for (unsigned i = 0; i < 8 * channels; ++i) {
                const auto at = std::size_t(i) * (bits / 8);
                const auto index = i % 8;
                if (encoding == Encoding::pcm_s16)
                    put(input, at, s16[index]);
                else if (encoding == Encoding::pcm_s24) {
                    const auto value = static_cast<std::uint32_t>(s24[index]);
                    for (unsigned b = 0; b < 3; ++b)
                        input[at + b] = std::byte((value >> (8 * b)) & 255);
                } else if (encoding == Encoding::pcm_s32)
                    put(input, at, s32[index]);
                else
                    put(input, at, std::bit_cast<std::uint32_t>(floats[index]));
            }
            const auto original = input;
            apply_gain(f, input, 0);
            check(input == original, "unity gain preserves input");
            check(convert_pcm(f, input, output, map, 8) == 8, "all PCM frames converted");
            for (unsigned frame = 0; frame < 8; ++frame)
                for (unsigned channel = 0; channel < channels; ++channel) {
                    const auto index = (frame * channels + map[channel]) % 8;
                    const auto expected =
                        encoding == Encoding::pcm_s16 ? static_cast<std::int32_t>(s16[index]) * 65536
                        : encoding == Encoding::pcm_s24
                            ? static_cast<std::int32_t>(static_cast<std::uint32_t>(s24[index]) << 8)
                        : encoding == Encoding::pcm_s32 ? s32[index]
                                                        : float_expected[index];
                    check(output[frame * channels + channel] == expected,
                          "PCM conversion and channel map");
                }
            apply_gain(f, input, -10000);
            convert_pcm(f, input, output, map, 8);
            for (const auto sample : output)
                check(sample == 0, "mute converts to silence");
            check(convert_pcm(f, original, std::span(output).first(channels * 2), map, 8) == 2,
                  "output capacity limits frames");
        }
    }
    Format stereo;
    std::array<std::byte, 4> data{};
    put(data, 0, std::int16_t(20000));
    put(data, 2, std::int16_t(-1000));
    apply_gain(stereo, data, -6000);
    check(get<std::int16_t>(data, 0) == 20 && get<std::int16_t>(data, 2) == -1,
          "attenuation preserves sample sign and scale");
    std::puts("PCM conversion, channel maps, gain and mute passed");
}
