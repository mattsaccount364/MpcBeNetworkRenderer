#include "iec61937.hpp"
#include <array>
#include <cstdio>
#include <cstdlib>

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

static std::array<std::byte, 10>
raw_dts(unsigned blocks, bool packed, bool swapped)
{
    std::array<std::byte, 10> header{};
    const auto period = blocks * 128U;
    const auto size = (packed ? period / 16U * 14U : period) - 1U;
    const auto count = blocks - 1U;
    auto byte = [&](unsigned index, unsigned value) {
        header[index ^ static_cast<unsigned>(swapped)] = std::byte(value);
    };
    if (packed) {
        byte(0, 0x1f);
        byte(1, 0xff);
        byte(2, 0xe8);
        byte(3, 0x00);
        byte(4, 0x07);
        byte(5, 0xf0U | (count >> 4));
        byte(6, ((count & 15U) << 2) | (size >> 12));
        byte(7, (size >> 4) & 255U);
        byte(8, (size & 15U) << 2);
        byte(9, 0x0d);
    } else {
        byte(0, 0x7f);
        byte(1, 0xfe);
        byte(2, 0x80);
        byte(3, 0x01);
        byte(4, 0xfcU | (count >> 7));
        byte(5, ((count & 0x7fU) << 2) | (size >> 12));
        byte(6, (size >> 4) & 255U);
        byte(7, (size & 15U) << 4);
        byte(8, 0x34);
    }
    return header;
}

int
main()
{
    std::array<std::byte, 8> header{};
    put(header, 0, std::uint16_t(0xf872));
    put(header, 2, std::uint16_t(0x4e1f));
    Format f{Encoding::ac3_dts, 48000, 2, 16, 16, 3, 48000};
    check(inspect_burst(f, std::span(header).first(4)).status == BurstStatus::incomplete_header,
          "fragmented preamble waits for the complete header");
    for (const auto &test : std::array<std::pair<std::uint16_t, std::uint32_t>, 4>{
             {{1, 6144}, {0x0b, 2048}, {0x0c, 4096}, {0x0d, 8192}}}) {
        put(header, 4, test.first);
        put(header, 6, std::uint16_t(1024));
        const auto result = inspect_burst(f, header);
        check(result.status == BurstStatus::valid && result.bytes == test.second,
              "AC3/DTS burst period");
    }
    f = {Encoding::eac3, 192000, 2, 16, 16, 3, 48000};
    put(header, 4, std::uint16_t(0x15));
    put(header, 6, std::uint16_t(128));
    check(inspect_burst(f, header).bytes == 24576, "EAC3 burst period");
    f = {Encoding::truehd, 192000, 8, 16, 16, 0x63f, 48000};
    put(header, 4, std::uint16_t(0x16));
    put(header, 6, std::uint16_t(61424));
    check(inspect_burst(f, header).bytes == 61440, "TrueHD burst period");
    f.encoding = Encoding::dtshd;
    for (unsigned subtype = 0; subtype <= 5; ++subtype) {
        put(header, 4, static_cast<std::uint16_t>(0x11 | (subtype << 8)));
        put(header, 6, std::uint16_t(128));
        const auto result = inspect_burst(f, header);
        check(result.status == BurstStatus::valid && result.bytes == (2048U << subtype),
              "DTS-HD burst subtype");
    }
    put(header, 4, std::uint16_t(0x0611));
    check(inspect_burst(f, header).status == BurstStatus::invalid, "unsupported DTS-HD subtype");
    put(header, 4, std::uint16_t(0x11));
    put(header, 6, std::uint16_t(65535));
    check(inspect_burst(f, header).status == BurstStatus::invalid, "oversized encoded payload");
    put(header, 4, std::uint16_t(3));
    put(header, 6, std::uint16_t(32));
    check(inspect_burst(f, header).bytes == 48, "DTS-HD pause period");
    header[0] = std::byte{};
    check(inspect_burst(f, header).status == BurstStatus::unrecognized,
          "opaque data remains unrecognized");
    for (const auto packed : {false, true})
        for (const auto swapped : {false, true})
            for (const auto blocks : {16U, 32U, 64U}) {
                const auto raw = raw_dts(blocks, packed, swapped);
                check(raw_dts_preamble(raw), "raw DTS sync");
                check(inspect_raw_dts(std::span(raw).first(4)).status == BurstStatus::incomplete_header,
                      "fragmented raw DTS header");
                const auto result = inspect_raw_dts(raw);
                check(result.status == BurstStatus::valid && result.bytes == blocks * 128,
                      "raw DTS frame period");
            }
    auto invalid_raw = raw_dts(16, false, false);
    invalid_raw[6] = std::byte{};
    check(inspect_raw_dts(invalid_raw).status == BurstStatus::invalid, "invalid raw DTS frame size");
    std::puts("IEC61937 and raw DTS periods and incomplete headers passed");
}
