#include "codec.hpp"
#include "speakers.hpp"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <vector>
extern "C" {
std::atomic<int> netaudio_playing{0};
}
#ifndef _WIN32
extern "C" std::uint64_t netaudio_allocation_count() __attribute__((weak));
extern "C" bool netaudio_guard_active() __attribute__((weak));
#endif
using namespace netaudio;
using namespace netaudio::pi;
static void
check(bool ok, const char *name)
{
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", name);
        std::exit(1);
    }
}
struct Writer {
    std::vector<unsigned char> bytes;
    std::size_t bit{};
    explicit Writer(std::size_t n) : bytes(n) {}
    void
    put(unsigned n, unsigned value)
    {
        for (unsigned i = n; i; --i, ++bit)
            bytes[bit / 8] |= static_cast<unsigned char>(((value >> (i - 1)) & 1) << (7 - bit % 8));
    }
};
static std::vector<std::byte>
burst(unsigned type, std::vector<unsigned char> payload)
{
    const auto size = payload.size();
    if (payload.size() & 1)
        payload.push_back(0);
    std::vector<std::byte> bytes(8 + payload.size());
    put<std::uint16_t>(bytes, 0, 0xf872);
    put<std::uint16_t>(bytes, 2, 0x4e1f);
    put<std::uint16_t>(bytes, 4, static_cast<std::uint16_t>(type));
    put<std::uint16_t>(
        bytes,
        6,
        static_cast<std::uint16_t>(type == 1 || (type >= 0x0b && type <= 0x0d) ? size * 8 : size));
    for (std::size_t i = 0; i < payload.size(); ++i)
        bytes[8 + (i ^ 1)] = std::byte(payload[i]);
    return bytes;
}
static std::vector<std::byte>
truehd(bool atmos)
{
    std::vector<unsigned char> payload(61424);
    payload[0] = 7;
    payload[1] = 0x9e;
    payload[3] = 3;
    // A major-sync header split by the fixed MAT middle marker.
    unsigned char header[22]{};
    header[1] = 16;
    header[4] = 0xf8;
    header[5] = 0x72;
    header[6] = 0x6f;
    header[7] = 0xba;
    header[11] = 0x4f; // LR, C, LFE, sides and rears: 7.1 coded presentation.
    header[20] = atmos ? 0x40 : 0x30;
    header[21] = atmos ? 0x80 : 0;
    for (unsigned i = 0; i < 22; ++i) {
        auto at = 30700U + i;
        if (at >= 30708)
            at += 12;
        payload[at] = header[i];
    }
    return burst(0x16, payload);
}
static std::vector<std::byte>
dtshd(bool lossless, unsigned signature = 0, unsigned extension = 0)
{
    Writer w(64);
    w.put(32, 0x64582025);
    w.put(8, 0);
    w.put(2, 0);
    w.put(1, 0);
    w.put(8, 63);
    w.put(16, 127); // 64-byte header, 128-byte EXSS frame
    w.put(1, 1);    // static fields
    w.put(2, 0);
    w.put(3, 0);
    w.put(1, 0);
    w.put(3, 0);
    w.put(3, 0); // one presentation, one asset
    w.put(1, 1);
    w.put(8, 1);   // active substream and asset
    w.put(1, 0);   // no mixing
    w.put(16, 63); // 64 bytes of asset data
    w.put(9, 31);
    w.put(3, 0); // descriptor size, asset index
    w.put(1, 0);
    w.put(1, 0);
    w.put(1, 0);
    w.put(5, 23);
    w.put(4, 12);
    w.put(8, 7); // 24 bit, maximum 48 kHz, 8 channels
    w.put(1, 1); // one-to-one mapping
    w.put(1, 0);
    w.put(1, 0); // embedded stereo / six channel
    w.put(1, 1);
    w.put(2, 1);
    w.put(8, 0x4f); // 7.1 speaker mask
    w.put(3, 0);    // no remaps
    w.put(1, 0);
    w.put(1, 0); // no DRC / dialog normalization
    w.put(2, lossless && !extension ? 1 : 0);
    if (!lossless || extension)
        w.put(12, extension ? extension : 0x20);
    std::vector<unsigned char> payload{1, 0, 0, 0, 0, 0, 0, 0, 0xfe, 0xfe, 0, 128};
    payload.insert(payload.end(), w.bytes.begin(), w.bytes.end());
    payload.resize(payload.size() + 64);
    for (unsigned i = 0; i < 4; ++i)
        payload[12 + 64 + i] = static_cast<unsigned char>(signature >> (24 - i * 8));
    return burst(0x11, payload);
}
static std::vector<std::byte>
eac3(bool atmos,
     unsigned type = 0,
     unsigned map = 0,
     bool ex = false,
     unsigned id = 0,
     unsigned rate = 0,
     unsigned mode = 7)
{
    Writer w(64);
    w.put(16, 0x0b77);
    w.put(2, type);
    w.put(3, id);
    w.put(11, 31);
    w.put(2, rate);
    w.put(2, 3);
    w.put(3, mode);
    w.put(1, 1);
    w.put(5, 16);
    w.put(5, 0);
    w.put(1, 0); // dialog normalization / compression
    if (type == 1) {
        w.put(1, map != 0);
        if (map)
            w.put(16, map);
    }
    w.put(1, 0); // mixing metadata
    w.put(1, ex);
    if (ex) {
        w.put(5, 0);
        if (mode == 2)
            w.put(4, 0);
        if (mode >= 6)
            w.put(2, 2);
        w.put(1, 0);
        w.put(1, 0); // production information / source rate
    }
    w.put(1, 1);
    w.put(6, 0);
    w.put(8, atmos ? 1 : 0);
    return burst(0x15, w.bytes);
}
static std::vector<std::byte>
ac3(bool ex)
{
    Writer w(128);
    w.put(16, 0x0b77);
    w.put(16, 0);
    w.put(2, 0);
    w.put(6, 0);
    w.put(5, 6);
    w.put(3, 0);
    w.put(3, 7);
    w.put(2, 0);
    w.put(2, 0);
    w.put(1, 1);
    w.put(5, 0);
    w.put(1, 0);
    w.put(1, 0);
    w.put(1, 0);
    w.put(2, 0);
    w.put(1, 0);
    w.put(1, 1);
    w.put(2, ex ? 2 : 1);
    w.put(12, 0);
    w.put(1, 0);
    return burst(1, w.bytes);
}
static std::vector<std::byte>
dts(unsigned extension = 7, bool matrix = false, bool packed = false, bool swapped = false)
{
    const unsigned size = packed ? 1792 : 2048;
    Writer w(size);
    w.put(32, 0x7ffe8001);
    w.put(1, 1);
    w.put(5, 31);
    w.put(1, 0);
    w.put(7, 15);
    w.put(14, size - 1);
    w.put(6, 9);
    w.put(4, 13);
    w.put(5, 10);
    w.put(1, 0);
    w.put(4, 0);
    w.put(3, extension == 7 ? 0 : extension);
    w.put(1, extension != 7);
    w.put(1, 0);
    w.put(2, 1);
    w.put(1, 0);
    w.put(7, 0);
    w.put(3, matrix ? 1 : 0);
    w.put(6, 0);
    if (extension == 0 || extension == 2) {
        const auto at = size - 128;
        const unsigned sync = extension == 0 ? 0x5a5a5a5a : 0x1d95f262;
        const unsigned next = extension == 0 ? (127U << 22) | (8U << 15) : 127U << 20;
        for (unsigned i = 0; i < 4; ++i) {
            w.bytes[at + i] = static_cast<unsigned char>(sync >> (24 - i * 8));
            w.bytes[at + 4 + i] = static_cast<unsigned char>(next >> (24 - i * 8));
        }
    }
    std::vector<unsigned char> data;
    if (packed) {
        unsigned accumulator{}, bits{};
        for (const auto c : w.bytes) {
            accumulator = (accumulator << 8) | c;
            bits += 8;
            if (bits >= 14) {
                bits -= 14;
                auto word = (accumulator >> bits) & 0x3fffU;
                if (data.size() == 2)
                    word |= 0xc000;
                data.push_back(static_cast<unsigned char>(word >> 8));
                data.push_back(static_cast<unsigned char>(word));
            }
        }
    } else
        data = w.bytes;
    if (swapped)
        for (std::size_t at = 0; at < data.size(); at += 2)
            std::swap(data[at], data[at + 1]);
    std::vector<std::byte> result(data.size());
    for (std::size_t at = 0; at < data.size(); ++at)
        result[at] = std::byte(data[at]);
    return result;
}
static std::vector<unsigned char>
payload_of(const std::vector<std::byte> &burst)
{
    std::vector<unsigned char> result(burst.size() - 8);
    for (std::size_t at = 0; at < result.size(); ++at)
        result[at] = std::to_integer<unsigned char>(burst[8 + (at ^ 1)]);
    return result;
}
int
main()
{
    CodecInspector inspector;
    Format f{Encoding::truehd, 192000, 8, 16, 16, 0x63f, 48000};
    inspector.reset(f, 7);
    auto bytes = truehd(true), copy = bytes;
    for (const auto b : bytes)
        inspector.feed({&b, 1});
    check(inspector.info().codec == Codec::truehd && inspector.info().atmos,
          "fragmented TrueHD Atmos through MAT marker");
    check(bytes == copy, "inspector never modifies payload");
    check(inspector.info().sample_rate == 48000 && inspector.info().channels == 8 &&
              inspector.info().speakers == 0x63f && !inspector.info().bit_depth,
          "TrueHD coded 7.1 layout and rate; source depth is unproven");
    inspector.reset(f, 8);
    inspector.feed(truehd(false));
    check(inspector.info().codec == Codec::truehd && !inspector.info().atmos,
          "plain TrueHD and generation reset");
    inspector.reset(f, 9);
    auto malformed = truehd(true);
    malformed[8] = std::byte{0};
    inspector.feed(malformed);
    check(inspector.info().codec == Codec::unknown && inspector.info().malformed,
          "malformed MAT stays unknown");
    f.encoding = Encoding::dtshd;
    inspector.reset(f, 10);
    inspector.feed(dtshd(true));
    check(inspector.info().codec == Codec::dtshd_ma, "DTS-HD MA from EXSS lossless coding mode");
    check(inspector.info().channels == 8 && inspector.info().speakers == 0x63f &&
              inspector.info().sample_rate == 48000 && inspector.info().rate_is_maximum &&
              inspector.info().bit_depth == 24,
          "DTS-HD descriptor layout, maximum rate and depth");
    for (const auto signature : {0x02000850U, 0xf14000d1U, 0xf14000d4U, 0xf14000d0U}) {
        inspector.reset(f, 10);
        auto x = dtshd(true, signature);
        for (const auto c : x)
            inspector.feed({&c, 1});
        check(inspector.info().dtsx && inspector.info().dtsx_imax == (signature == 0xf14000d0),
              "fragmented DTS:X and IMAX positive signatures");
        inspector.feed(dtshd(true));
        check(inspector.info().dtsx, "positive DTS:X retained in generation");
    }
    inspector.reset(f, 10);
    inspector.feed(dtshd(true, 0, 0x220));
    check(inspector.info().codec == Codec::dtshd_ma, "XLL takes priority over HRA flags");
    auto outside = payload_of(dtshd(true));
    outside.insert(outside.end(), {0x02, 0x00, 0x08, 0x50});
    inspector.reset(f, 10);
    inspector.feed(burst(0x11, outside));
    check(!inspector.info().dtsx, "DTS:X signature outside EXSS frame is ignored");
    auto bad_exss = payload_of(dtshd(true, 0x02000850));
    bad_exss[12 + 6] = 0xff;
    bad_exss[12 + 7] = 0xff; // impossible declared frame size
    inspector.reset(f, 10);
    inspector.feed(burst(0x11, bad_exss));
    check(!inspector.info().dtsx && inspector.info().codec == Codec::unknown,
          "invalid EXSS cannot establish DTS:X");
    inspector.reset(f, 11);
    inspector.feed(dtshd(false));
    check(inspector.info().codec == Codec::dtshd_hra, "DTS-HD HRA from extension mask");
    auto truncated = dtshd(true);
    truncated.resize(35);
    inspector.reset(f, 12);
    inspector.feed(truncated);
    check(inspector.info().codec == Codec::unknown, "truncated DTS-HD stays unknown");
    f.encoding = Encoding::eac3;
    f.channels = 2;
    inspector.reset(f, 13);
    inspector.feed(eac3(true));
    check(inspector.info().codec == Codec::eac3 && inspector.info().atmos,
          "EAC3 Atmos additional bitstream information");
    check(inspector.info().sample_rate == 48000 && inspector.info().channels == 6 &&
              inspector.info().speakers == 0x60f && !inspector.info().bit_depth,
          "DD+ coded 5.1; no invented lossy bit depth");
    auto combined = payload_of(eac3(true));
    auto dependent = payload_of(eac3(false, 1, 0x0200)); // rear surround pair
    combined.insert(combined.end(), dependent.begin(), dependent.end());
    inspector.reset(f, 13);
    inspector.feed(burst(0x15, combined));
    check(inspector.info().channels == 8 && inspector.info().speakers == 0x63f && inspector.info().atmos,
          "matching DD+ dependent stream contributes rear channels");
    combined = payload_of(eac3(true));
    dependent = payload_of(eac3(false, 1, 0x0200, false, 1));
    combined.insert(combined.end(), dependent.begin(), dependent.end());
    inspector.reset(f, 13);
    inspector.feed(burst(0x15, combined));
    check(inspector.info().codec == Codec::unknown && inspector.info().malformed,
          "mismatched dependent presentation does not invent a layout");
    inspector.reset(f, 13);
    inspector.feed(eac3(false, 0, 0, true));
    check(inspector.info().surround_ex, "DD+ Surround EX indication");
    inspector.reset(f, 14);
    inspector.feed(eac3(false));
    check(inspector.info().codec == Codec::eac3 && !inspector.info().atmos,
          "EAC3 without Atmos indication");
    f.encoding = Encoding::pcm_s16;
    f.rate = 48000;
    f.channel_mask = 3;
    f.encoded_rate = 48000;
    inspector.reset(f, 15);
    inspector.feed(truehd(true));
    check(inspector.info().codec == Codec::pcm && !inspector.info().atmos,
          "PCM is never scanned for encoded markers");
    check(inspector.info().sample_rate == 48000 && inspector.info().bit_depth == 16 &&
              inspector.info().channels == 2 && inspector.info().speakers == 3,
          "PCM source media type");
    f.encoding = Encoding::ac3_dts;
    inspector.reset(f, 15);
    inspector.feed(ac3(true));
    check(inspector.info().codec == Codec::ac3 && inspector.info().surround_ex &&
              inspector.info().channels == 6 && inspector.info().sample_rate == 48000,
          "Dolby Digital EX alternate BSI, layout and rate");
    inspector.reset(f, 15);
    inspector.feed(ac3(false));
    check(!inspector.info().surround_ex, "EX is positive evidence, reset with generation");
    for (const bool packed : {false, true})
        for (const bool swapped : {false, true}) {
            const auto raw = dts(7, false, packed, swapped), original = raw;
            inspector.reset(f, 15);
            for (const auto c : raw)
                inspector.feed({&c, 1});
            check(inspector.info().codec == Codec::dts && inspector.info().channels == 6 &&
                      inspector.info().sample_rate == 48000 && inspector.info().speakers == 0x60f,
                  "fragmented raw DTS 14/16 bits, either byte order");
            std::vector<unsigned char> canonical;
            for (const auto c : raw)
                canonical.push_back(std::to_integer<unsigned char>(c));
            inspector.reset(f, 15);
            inspector.feed(burst(0x0b, canonical));
            check(inspector.info().codec == Codec::dts && inspector.info().bit_depth == 16,
                  "IEC DTS accepts all supported source word forms");
            check(raw == original, "raw DTS observer does not modify caller bytes");
        }
    inspector.reset(f, 15);
    inspector.feed(dts(7, true));
    check(inspector.info().dts_es_matrix && inspector.info().channels == 6,
          "ES Matrix indication does not add a discrete channel");
    inspector.reset(f, 15);
    inspector.feed(dts(0));
    check(inspector.info().dts_es_discrete && inspector.info().channels == 7 &&
              (inspector.info().speakers & speaker::bit(speaker::BC)),
          "validated XCH discrete center rear");
    inspector.reset(f, 15);
    inspector.feed(dts(2));
    check(inspector.info().dts_96_24 && inspector.info().sample_rate == 96000 &&
              inspector.info().bit_depth == 24,
          "validated X96 extension identifies 96/24");
    auto bad_dts = dts(2);
    bad_dts[1920] = std::byte{};
    inspector.reset(f, 15);
    inspector.feed(bad_dts);
    check(!inspector.info().dts_96_24 && inspector.info().sample_rate == 48000,
          "missing X96 sync does not double the core sample rate");
    // Arbitrary bytes and incomplete headers must be bounded and harmless.
    std::vector<std::byte> garbage(65536, std::byte{0x72});
    f.encoding = Encoding::dtshd;
    inspector.reset(f, 16);
    for (unsigned i = 0; i < 20; ++i)
        inspector.feed(garbage);
    check(inspector.info().codec == Codec::unknown, "garbage remains unknown");
#ifndef _WIN32
    const auto fixture_hd = dtshd(true, 0x02000850), fixture_dd = eac3(true), fixture_core = dts(0);
    const auto heap_before = netaudio_allocation_count ? netaudio_allocation_count() : 0;
    netaudio_playing.store(1);
    for (unsigned i = 0; i < 100; ++i) {
        f.encoding = Encoding::dtshd;
        inspector.reset(f, i);
        inspector.feed(fixture_hd);
        f.encoding = Encoding::eac3;
        inspector.reset(f, i);
        inspector.feed(fixture_dd);
        f.encoding = Encoding::ac3_dts;
        inspector.reset(f, i);
        inspector.feed(fixture_core);
    }
    netaudio_playing.store(0);
    check(netaudio_guard_active && netaudio_guard_active(), "codec allocation guard loaded");
    check(netaudio_allocation_count() == heap_before,
          "metadata observation allocates and frees nothing");
#endif
    std::puts(
        "IEC61937 header inspection: TrueHD/Atmos, EAC3/Atmos, DTS-HD MA/HRA, fragmentation and bounds "
        "passed");
}
