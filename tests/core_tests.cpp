#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <netaudio/eld.hpp>
#include <netaudio/pause.hpp>
#include <netaudio/protocol.hpp>
#include <netaudio/ring.hpp>
#include <string_view>
#include <thread>

using namespace netaudio;
static void
check(bool value, const char *label)
{
    if (!value) {
        std::fprintf(stderr, "FAIL: %s\n", label);
        std::exit(1);
    }
}
int
main()
{
    Control c;
    c.type = Message::format;
    c.id = 0x123456789abcdef0;
    c.session = 17;
    c.generation = 99;
    c.connection = 123;
    c.format = {Encoding::truehd, 192000, 8, 16, 16, 0x63f, 48000};
    c.value[31] = 0xfedcba9876543210;
    c.value[35] = 12345;
    const auto wire = encode(c);
    Control d;
    check(decode(wire, d), "control decode");
    check(d.id == c.id && d.value == c.value && d.format == c.format && d.generation == 99 &&
              d.connection == 123,
          "control roundtrip");
    auto corrupt = wire;
    corrupt[4] = std::byte{static_cast<unsigned char>(version + 1)};
    check(!decode(corrupt, d), "reject incompatible protocol");
    Data data{99, 0x100000001, 123456, 61440, 1}, decoded;
    data.connection = 456;
    check(decode(encode(data), decoded) && decoded.offset == data.offset && decoded.pts == data.pts &&
              decoded.connection == 456,
          "64-bit data offsets");
    check(c.format.valid(), "TrueHD carrier");
    constexpr std::string_view eld =
        "sad0_coding_type [0x1] LPCM\nsad0_channels 8\nsad0_rates [0x14e0] 32000 44100 48000 96000 "
        "192000\n"
        "sad1_coding_type [0xc] MLP (Dolby TrueHD)\nsad1_channels 8\nsad1_rates [0x14e0] 48000 96000 "
        "192000\n";
    check(eld_supports(eld, c.format), "TrueHD advertised by ELD");
    auto unsupported = c.format;
    unsupported.encoding = Encoding::dtshd;
    check(!eld_supports(eld, unsupported), "DTS-HD absent from ELD");
    check(hdmi_supports(eld, unsupported, true), "configured DTS-HD survives reduced standby ELD");
    check(!hdmi_supports(eld, unsupported, false), "live ELD policy still rejects absent DTS-HD");
    check(!hdmi_supports({}, unsupported, true), "DTS-HD override does not hide unreadable ELD");
    auto invalid_hd = unsupported;
    invalid_hd.channels = 3;
    check(!hdmi_supports(eld, invalid_hd, true), "DTS-HD override requires a valid carrier");
    check(hdmi_supports(eld, c.format, true), "TrueHD remains supported by standby ELD");
    check(eld_supports(eld, Format{}), "PCM advertised by ELD");
    unsupported = Format{};
    unsupported.rate = 88200;
    check(!eld_supports(eld, unsupported), "reject absent ELD sample rate");
    check(!hdmi_supports(eld, unsupported, true), "DTS-HD override does not widen PCM capabilities");
    auto bad = c.format;
    bad.channels = 2;
    check(!bad.valid(), "reject invalid TrueHD carrier");
    constexpr std::string_view text = "123456789";
    auto bytes = std::as_bytes(std::span{text.data(), text.size()});
    check(~crc64(~std::uint64_t{}, bytes) == 0x995dc9bbdf1939faULL, "CRC-64/XZ standard vector");
    check(frame_time(192000ULL * 7200, 192000) == 7200LL * 10000000,
          "two-hour rational frame conversion");
    std::array<std::byte, 61440> pause{};
    const auto n = make_pause(c.format, pause);
    check(n == 61440, "pause burst size");
    for (std::size_t at = 0; at < n; at += 64)
        check(get<std::uint16_t>(pause, at) == 0xf872 && get<std::uint16_t>(pause, at + 4) == 3,
              "continuous HBR pause bursts");
    auto ring = std::make_unique<AudioRing>();
    Format pcm{Encoding::pcm_s32, 192000, 8, 32, 24, 0x63f, 48000};
    check(ring->capacity() == 512ULL * 1024 * 1024, "512 MiB payload capacity");
    check(descriptor_capacity * sizeof(Data) == 40ULL * 1024 * 1024, "40 MiB preallocated descriptors");
    std::array<std::byte, max_payload> source{}, dest{};
    const auto pattern = [&](std::uint64_t offset) {
        std::fill(source.begin(), source.end(), std::byte((offset / max_payload) % 251));
        put<std::uint64_t>(source, 0, offset);
    };
    std::uint64_t offset{};
    for (; offset < ring->capacity(); offset += source.size()) {
        pattern(offset);
        Data record{1, offset, frame_time(offset / 32, 192000), max_payload, 0};
        check(ring->push(record, source), "fill entire payload allocation");
    }
    check(ring->queued() == ring->capacity() && ring->queued() > pcm.bytes_per_second() * 10,
          "read-ahead exceeds ten seconds at maximum PCM rate");
    const auto full_descriptors = ring->descriptors();
    Data extra{1, offset, 0, max_payload, 0};
    check(!ring->push(extra, source) && ring->accepted() == offset && ring->released() == 0 &&
              ring->descriptors() == full_descriptors,
          "full payload rejects without changing accounting");
    Data first;
    check(ring->pop(first) && first.offset == 0, "first full-buffer descriptor");
    check(!ring->push(extra, source), "popping descriptor does not release payload");
    ring->copy(first.offset, dest);
    pattern(first.offset);
    check(source == dest, "oldest full-buffer payload remains intact");
    ring->release(first.bytes);
    pattern(offset);
    check(ring->push(extra, source), "released payload space accepts refill");
    offset += source.size();
    Data got;
    while (ring->pop(got)) {
        check(got.offset == ring->released(), "full-buffer descriptors stay ordered");
        ring->copy(got.offset, dest);
        pattern(got.offset);
        check(source == dest, "refill does not overwrite unread audio");
        ring->release(got.offset + got.bytes);
    }
    check(ring->accepted() == offset && ring->released() == offset && ring->queued() == 0,
          "full payload retired exactly once");
    // An uneven record size makes a single copy cross the physical boundary.
    constexpr std::uint32_t chunk = max_payload - 32;
    for (std::size_t i = 0; i < payload_capacity / chunk + 2; ++i) {
        pattern(offset);
        Data record{1, offset, frame_time(offset / 32, 192000), chunk, 0};
        check(ring->push(record, std::span(source).first(chunk)), "ring commit across wrap");
        check(ring->pop(got) && got.offset == offset, "ring descriptor across wrap");
        ring->copy(got.offset, std::span(dest).first(chunk));
        check(std::equal(source.begin(), source.begin() + chunk, dest.begin()),
              "payload across physical ring wrap");
        offset += chunk;
        ring->release(offset);
    }
    check(ring->accepted() == ring->released(), "all bytes retired exactly once");
    ring->reset_quiescent();
    const auto tiny = std::span(source).first(2);
    for (std::size_t i = 0; i < descriptor_capacity; ++i) {
        Data record{2, i * tiny.size(), 0, 2, 0};
        check(ring->push(record, tiny), "fill descriptor allocation with small packets");
    }
    const auto descriptor_bytes = ring->accepted();
    Data overflow{2, descriptor_bytes, 0, 2, 0};
    check(descriptor_bytes < ring->capacity() && !ring->push(overflow, tiny) &&
              ring->accepted() == descriptor_bytes && ring->descriptors() == descriptor_capacity,
          "descriptor exhaustion applies backpressure without accepting bytes");
    check(ring->pop(got) && got.offset == 0, "descriptor queue oldest record");
    ring->release(got.bytes);
    check(ring->push(overflow, tiny), "released descriptor slot can be reused");
    ring->reset_quiescent();
    check(ring->accepted() == 0 && ring->released() == 0 && ring->descriptors() == 0 &&
              ring->capacity() == payload_capacity,
          "generation reset clears full queues and preserves physical capacity");
    check(!ring->pop(got), "reset discards old-generation descriptors");
    check(ring->push(Data{3, 0, 0, 2, 0}, tiny) && ring->pop(got) && got.generation == 3,
          "new generation starts at offset zero");
    Spsc<std::uint64_t, 1024> queue;
    std::atomic<bool> failed{};
    std::jthread producer([&] {
        for (std::uint64_t i = 0; i < 200000; ++i)
            while (!queue.push(i))
                std::this_thread::yield();
    });
    for (std::uint64_t i = 0; i < 200000; ++i) {
        std::uint64_t value;
        while (!queue.pop(value))
            std::this_thread::yield();
        if (value != i)
            failed = true;
    }
    producer.join();
    check(!failed.load(), "SPSC concurrent ordering");
    std::puts("core tests passed");
    return 0;
}
