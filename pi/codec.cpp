// Header interpretation adapted from MPC-BE AudioParser.cpp (GPL-3.0-or-later),
// Copyright (C) 2011-2026 MPC-BE contributors (see upstream Authors.txt).
// See THIRD_PARTY.md for provenance.
// Additional header fields/tables adapted from FFmpeg (LGPL-2.1-or-later):
// Copyright (c) 2003 Fabrice Bellard, 2003 Michael Niedermayer,
// 2007 Ian Caulfield; Copyright (C) 2004 Gildas Bazin, 2004 Benjamin Zores,
// 2006 Benjamin Larsson, 2007 Konstantin Shishkov, 2016 foo86.
#include "codec.hpp"
#include "iec61937.hpp"
#include "speakers.hpp"
#include <algorithm>
#include <bit>

namespace netaudio::pi {
namespace {
class Bits {
    std::span<const unsigned char> bytes_;
    std::size_t bit_{};

public:
    bool valid{true};
    explicit Bits(std::span<const unsigned char> bytes) : bytes_(bytes) {}
    std::size_t
    position() const noexcept
    {
        return bit_;
    }
    std::uint32_t
    get(unsigned n) noexcept
    {
        if (n > 32 || bit_ + n > bytes_.size() * 8) {
            valid = false;
            return 0;
        }
        std::uint32_t v{};
        for (unsigned i = 0; i < n; ++i, ++bit_)
            v = (v << 1) | ((bytes_[bit_ / 8] >> (7 - bit_ % 8)) & 1U);
        return v;
    }
    void
    skip(std::size_t n) noexcept
    {
        if (n > bytes_.size() * 8 - std::min(bit_, bytes_.size() * 8))
            valid = false;
        else
            bit_ += n;
    }
};
constexpr unsigned dolby_rates[]{48000, 44100, 32000};
constexpr unsigned dolby_channels[]{2, 1, 2, 3, 3, 4, 4, 5};
void
dolby_layout(CodecInfo &info, unsigned acmod, bool lfe) noexcept
{
    info.channels = dolby_channels[acmod] + unsigned(lfe);
    info.speakers = speaker::acmod[acmod] | (lfe ? speaker::bit(speaker::LFE) : 0);
    if (!acmod)
        info.speakers = 0; // Dual mono has no declared speaker assignment.
}
bool
ac3_info(std::span<const unsigned char> bytes, CodecInfo &info) noexcept
{
    Bits b(bytes);
    if (b.get(16) != 0x0b77)
        return false;
    b.skip(16);
    const auto rate = b.get(2), size_code = b.get(6), bsid = b.get(5);
    b.skip(3);
    const auto mode = b.get(3);
    if (rate == 3 || size_code > 37 || bsid > 10)
        return false;
    if ((mode & 1) && mode != 1)
        b.skip(2);
    if (mode & 4)
        b.skip(2);
    if (mode == 2)
        b.skip(2);
    dolby_layout(info, mode, b.get(1));
    info.codec = Codec::ac3;
    info.sample_rate = dolby_rates[rate] >> (bsid > 8 ? bsid - 8 : 0);
    for (unsigned i = 0; i < (mode ? 1U : 2U); ++i) {
        b.skip(5);
        if (b.get(1))
            b.skip(8);
        if (b.get(1))
            b.skip(8);
        if (b.get(1))
            b.skip(7);
    }
    b.skip(2);
    if (bsid == 6) {
        if (b.get(1))
            b.skip(14);
        if (b.get(1)) {
            info.surround_ex = b.get(2) == 2;
            b.skip(12);
        }
    } else {
        if (b.get(1))
            b.skip(14);
        if (b.get(1))
            b.skip(14);
    }
    if (b.get(1)) {
        const auto n = b.get(6) + 1;
        b.skip(n * 8);
    }
    return b.valid;
}
struct Eac3Info {
    CodecInfo codec{};
    unsigned type{}, id{}, blocks{};
    bool mapped{};
};
bool
eac3_info(std::span<const unsigned char> bytes, Eac3Info &result) noexcept
{
    Bits b(bytes);
    if (b.get(16) != 0x0b77) {
        return false;
    }
    const auto type = b.get(2);
    result.type = type;
    result.id = b.get(3);
    const auto size = (b.get(11) + 1) * 2;
    if (size > bytes.size() || type > 2) {
        return false;
    }
    const auto fscod = b.get(2);
    const auto blocks_code = b.get(2);
    constexpr unsigned blocks_table[]{1, 2, 3, 6};
    const auto blocks = fscod == 3 ? 6 : blocks_table[blocks_code];
    if (fscod == 3 && blocks_code == 3)
        return false;
    result.blocks = blocks;
    const auto acmod = b.get(3), lfe = b.get(1), bsid = b.get(5);
    if (bsid < 11 || bsid > 16) {
        return false;
    }
    auto &info = result.codec;
    info.codec = Codec::eac3;
    info.sample_rate = fscod == 3 ? dolby_rates[blocks_code] / 2 : dolby_rates[fscod];
    dolby_layout(info, acmod, lfe);
    for (unsigned i = 0; i < (acmod ? 1U : 2U); ++i) {
        b.skip(5);
        if (b.get(1))
            b.skip(8);
    }
    if (type == 1 && b.get(1)) {
        const auto mask = b.get(16);
        unsigned reversed{};
        for (unsigned i = 0; i < 16; ++i)
            if (mask & (1U << (15 - i)))
                reversed |= 1U << i;
        info.speakers = speaker::expand(reversed, speaker::eac3_map);
        info.channels = static_cast<unsigned>(std::popcount(info.speakers));
        result.mapped = true;
    }
    if (b.get(1)) {
        if (acmod > 2) {
            b.skip(2);
            if (acmod & 1)
                b.skip(6);
            if (acmod & 4)
                b.skip(6);
        }
        if (lfe && b.get(1))
            b.skip(5);
        if (type == 0) {
            for (unsigned i = 0; i < (acmod ? 1U : 2U); ++i)
                if (b.get(1))
                    b.skip(6);
            if (b.get(1))
                b.skip(6);
            switch (b.get(2)) {
                case 1:
                    b.skip(5);
                    break;
                case 2:
                    b.skip(12);
                    break;
                case 3: {
                    const auto n = b.get(5);
                    b.skip((n + 2) * 8);
                    break;
                }
                default:
                    break;
            }
            if (acmod < 2)
                for (unsigned i = 0; i < (acmod ? 1U : 2U); ++i)
                    if (b.get(1))
                        b.skip(14);
            if (b.get(1))
                for (unsigned i = 0; i < blocks; ++i)
                    if (blocks == 1 || b.get(1))
                        b.skip(5);
        }
    }
    if (b.get(1)) {
        b.skip(5);
        if (acmod == 2)
            b.skip(4);
        if (acmod >= 6)
            info.surround_ex = b.get(2) == 2;
        for (unsigned i = 0; i < (acmod ? 1U : 2U); ++i)
            if (b.get(1))
                b.skip(8);
        if (fscod != 3)
            b.skip(1);
    }
    if (type == 0 && blocks != 6)
        b.skip(1);
    if (type == 2 && (blocks == 6 || b.get(1)))
        b.skip(6);
    if (b.get(1)) {
        const auto extra = b.get(6) + 1;
        const auto flags = b.get(8);
        info.atmos = !result.id && type != 1 && (flags & 1) != 0;
        b.skip((extra - 1) * 8);
    }
    return b.valid;
}
bool
dts_profile(std::span<const unsigned char> bytes, CodecInfo &info, std::size_t &frame_size) noexcept
{
    // DTS-HD EXSS asset descriptor: inspect the first asset, as MPC-BE does.
    if (bytes.size() < 12)
        return false;
    Bits b(bytes.subspan(4));
    b.skip(8);
    const auto index = b.get(2), wide = b.get(1);
    const auto header_size = b.get(8 + 4 * wide) + 1;
    frame_size = b.get(16 + 4 * wide) + 1;
    if (header_size > bytes.size() || frame_size > bytes.size() || header_size < 12 ||
        frame_size < header_size)
        return false;
    b = Bits(bytes.subspan(4, header_size - 4));
    b.skip(8 + 2 + 1 + 8 + 4 * wide + 16 + 4 * wide);
    const bool fields = b.get(1);
    if (!fields)
        return false; // Wait for a self-contained header.
    b.skip(5);
    if (b.get(1))
        b.skip(36);
    const auto presentations = b.get(3) + 1, assets = b.get(3) + 1;
    std::array<unsigned, 8> masks{};
    for (unsigned i = 0; i < presentations; ++i)
        masks[i] = b.get(index + 1);
    for (unsigned i = 0; i < presentations; ++i)
        for (unsigned j = 0; j <= index; ++j)
            if (masks[i] & (1U << j))
                b.skip(8);
    const bool mixing = b.get(1);
    std::array<unsigned, 4> mix_channels{};
    unsigned mix_count{};
    if (mixing) {
        b.skip(2);
        const auto bits = (b.get(2) + 1) * 4;
        mix_count = b.get(2) + 1;
        // DTS speaker-pair mask from MPC-BE AudioParser.cpp.
        for (unsigned i = 0; i < mix_count; ++i) {
            const auto mask = b.get(bits);
            mix_channels[i] = std::popcount(mask) + std::popcount(mask & 0xae66U);
        }
    }
    for (unsigned i = 0; i < assets; ++i)
        b.skip(16 + 4 * wide);
    const auto descriptor_start = b.position();
    const auto descriptor_size = b.get(9) + 1;
    b.skip(3);
    if (descriptor_start + descriptor_size * 8 > (header_size - 4) * 8)
        return false;
    if (b.get(1))
        b.skip(4);
    if (b.get(1))
        b.skip(24);
    if (b.get(1)) {
        const auto n = b.get(10) + 1;
        b.skip(n * 8);
    }
    info.bit_depth = b.get(5) + 1;
    constexpr unsigned rates[]{8000,
                               16000,
                               32000,
                               64000,
                               128000,
                               22050,
                               44100,
                               88200,
                               176400,
                               352800,
                               12000,
                               24000,
                               48000,
                               96000,
                               192000,
                               384000};
    info.sample_rate = rates[b.get(4)];
    info.rate_is_maximum = true;
    const auto channels = b.get(8) + 1;
    info.channels = channels;
    bool stereo{}, six{};
    if (b.get(1)) {
        if (channels > 2)
            stereo = b.get(1);
        if (channels > 6)
            six = b.get(1);
        unsigned mask_bits{};
        if (b.get(1)) {
            mask_bits = (b.get(2) + 1) * 4;
            info.speakers = speaker::expand(b.get(mask_bits), speaker::dts_pairs);
            if (std::popcount(info.speakers) != static_cast<int>(channels))
                info.speakers = 0;
        }
        const auto remaps = b.get(3);
        std::array<unsigned, 8> speakers{};
        for (unsigned i = 0; i < remaps; ++i)
            speakers[i] = static_cast<unsigned>(std::popcount(b.get(mask_bits)));
        for (unsigned i = 0; i < remaps; ++i) {
            const auto n = b.get(5) + 1;
            // Defensive work bound for malformed masks; unusual headers stay unknown.
            if (speakers[i] > 32)
                return false;
            for (unsigned j = 0; j < speakers[i]; ++j)
                b.skip(std::popcount(b.get(n)) * 5U);
        }
    } else
        b.skip(3);
    const auto drc = b.get(1);
    if (drc)
        b.skip(8);
    if (b.get(1))
        b.skip(5);
    if (drc && stereo)
        b.skip(8);
    if (mixing && b.get(1)) {
        b.skip(7);
        if (b.get(2) == 3)
            b.skip(8);
        else
            b.skip(3);
        if (b.get(1))
            for (unsigned i = 0; i < mix_count; ++i)
                b.skip(6 * mix_channels[i]);
        else
            b.skip(6 * mix_count);
        const auto count = channels + (six ? 6U : 0U) + (stereo ? 2U : 0U);
        for (unsigned i = 0; i < mix_count; ++i) {
            if (!mix_channels[i] || mix_channels[i] > 32)
                return false;
            for (unsigned j = 0; j < count; ++j)
                b.skip(std::popcount(b.get(mix_channels[i])) * 6U);
        }
    }
    unsigned extension{};
    switch (b.get(2)) {
        case 0:
            extension = b.get(12);
            break;
        case 1:
            extension = 0x200;
            break; // XLL: lossless
        case 2:
            extension = 0x100;
            break; // LBR
        default:
            return false;
    }
    if (!b.valid || b.position() > descriptor_start + descriptor_size * 8)
        return false;
    if (extension & 0x200)
        info.codec = Codec::dtshd_ma;
    else if (extension & 0x0e0)
        info.codec = Codec::dtshd_hra;
    else if (extension & 0x100)
        info.codec = Codec::dts_express;
    else
        return false;
    // MPC-BE's positive DTS:X signatures, restricted to this complete EXSS
    // frame's data area. Never inspect IEC padding or a following frame.
    if (info.codec != Codec::dts_express)
        for (std::size_t at = header_size; at + 4 <= frame_size; ++at) {
            const auto sync = (unsigned(bytes[at]) << 24) | (unsigned(bytes[at + 1]) << 16) |
                              (unsigned(bytes[at + 2]) << 8) | bytes[at + 3];
            if (sync == 0x02000850 || sync == 0xf14000d1 || sync == 0xf14000d4)
                info.dtsx = true;
            if (sync == 0xf14000d0)
                info.dtsx = info.dtsx_imax = true;
        }
    return true;
}
bool
dts_info(std::span<unsigned char> bytes, CodecInfo &info) noexcept
{
    if (bytes.size() < 18)
        return false;
    const bool swapped = bytes[0] == 0xfe || bytes[0] == 0xff;
    const bool packed = bytes[0] == 0x1f || bytes[0] == 0xff;
    if (packed) {
        unsigned accumulator{}, bits{};
        std::size_t out{};
        for (std::size_t at = 0; at + 1 < bytes.size(); at += 2) {
            const auto word =
                ((unsigned(bytes[at + unsigned(swapped)]) << 8) | bytes[at + unsigned(!swapped)]) &
                0x3fffU;
            accumulator = (accumulator << 14) | word;
            bits += 14;
            while (bits >= 8) {
                bits -= 8;
                bytes[out++] = static_cast<unsigned char>(accumulator >> bits);
            }
        }
        bytes = bytes.first(out);
    } else if (swapped) {
        for (std::size_t at = 0; at + 1 < bytes.size(); at += 2)
            std::swap(bytes[at], bytes[at + 1]);
    }
    Bits b(bytes);
    if (b.get(32) != 0x7ffe8001)
        return false;
    b.skip(1);
    if (b.get(5) != 31)
        return false;
    const auto crc = b.get(1), blocks = b.get(7) + 1, size = b.get(14) + 1;
    const auto mode = b.get(6), rate = b.get(4);
    constexpr unsigned rates[]{
        0, 8000, 16000, 32000, 0, 0, 11025, 22050, 44100, 0, 0, 12000, 24000, 48000, 96000, 192000};
    constexpr unsigned channels[]{1, 2, 2, 2, 2, 3, 3, 4, 4, 5, 6, 6, 6, 7, 8, 8};
    constexpr std::uint64_t layouts[]{
        speaker::bit(speaker::FC),
        0,
        speaker::stereo,
        0,
        0,
        speaker::stereo | speaker::bit(speaker::FC),
        speaker::stereo | speaker::bit(speaker::BC),
        speaker::stereo | speaker::bit(speaker::FC) | speaker::bit(speaker::BC),
        speaker::stereo | speaker::bit(speaker::SL) | speaker::bit(speaker::SR),
        speaker::stereo | speaker::bit(speaker::FC) | speaker::bit(speaker::SL) |
            speaker::bit(speaker::SR)};
    if (mode >= 16 || !rates[rate] || size < 96 || size > bytes.size() || blocks < 6)
        return false;
    b.skip(5);
    if (b.get(1))
        return false;
    b.skip(4);
    const auto extension = b.get(3), extended = b.get(1);
    b.skip(1);
    const auto lfe = b.get(2);
    b.skip(1);
    if (crc)
        b.skip(16);
    b.skip(7);
    const auto resolution = b.get(3);
    constexpr unsigned depths[]{16, 16, 20, 20, 0, 24, 24, 0};
    if (!b.valid || lfe == 3 || !depths[resolution])
        return false;
    info.codec = Codec::dts;
    info.sample_rate = rates[rate];
    info.bit_depth = depths[resolution];
    info.channels = channels[mode] + unsigned(lfe != 0);
    info.speakers = mode < std::size(layouts) ? layouts[mode] : 0;
    if (info.speakers && lfe)
        info.speakers |= speaker::bit(speaker::LFE);
    info.dts_es_matrix = (resolution & 1) != 0;
    info.dts_es_discrete = extended && (extension == 0 || extension == 6);
    if (info.dts_es_discrete) {
        // The core arrangement excludes discrete extension channels. Do not
        // present the core layout as the complete stream's layout.
        info.channels = 0;
        info.speakers = 0;
    }
    for (std::size_t at = (size - 8) & ~std::size_t{3}; at >= 20; at -= 4) {
        const auto sync = (unsigned(bytes[at]) << 24) | (unsigned(bytes[at + 1]) << 16) |
                          (unsigned(bytes[at + 2]) << 8) | bytes[at + 3];
        const auto next = (unsigned(bytes[at + 4]) << 24) | (unsigned(bytes[at + 5]) << 16) |
                          (unsigned(bytes[at + 6]) << 8) | bytes[at + 7];
        const auto distance = size - at;
        if (extended && extension == 2 && sync == 0x1d95f262 && (next >> 20) + 1 == distance &&
            distance >= 96) {
            info.dts_96_24 = true;
            info.sample_rate *= 2;
            info.bit_depth = 24;
            break;
        }
        if (extended && extension == 0 && sync == 0x5a5a5a5a && distance >= 96 &&
            ((next >> 22) + 1 == distance || (next >> 22) == distance) && ((next >> 15) & 0x7f) == 8) {
            info.channels = channels[mode] + unsigned(lfe != 0) + 1;
            info.speakers = mode < std::size(layouts) ? layouts[mode] | speaker::bit(speaker::BC) : 0;
            if (info.speakers && lfe)
                info.speakers |= speaker::bit(speaker::LFE);
            break;
        }
    }
    return true;
}
} // namespace
void
CodecInspector::observe(CodecInfo value) noexcept
{
    value.generation = info_.generation;
    value.headers = info_.headers + 1;
    value.malformed = info_.malformed;
    if (value.codec == info_.codec) {
        value.atmos |= info_.atmos;
        value.dtsx |= info_.dtsx;
        value.dtsx_imax |= info_.dtsx_imax;
        value.dts_es_matrix |= info_.dts_es_matrix;
        value.dts_es_discrete |= info_.dts_es_discrete;
        value.dts_96_24 |= info_.dts_96_24;
        value.surround_ex |= info_.surround_ex;
    }
    info_ = value;
}
void
CodecInspector::reset(Format f, std::uint64_t generation) noexcept
{
    format_ = f;
    info_ = {};
    info_.generation = generation;
    if (!f.bitstream()) {
        info_.codec = Codec::pcm;
        info_.channels = f.channels;
        info_.sample_rate = f.rate;
        info_.bit_depth = f.valid_bits;
        if (std::popcount(f.channel_mask) == static_cast<int>(f.channels) && !(f.channel_mask >> 18))
            info_.speakers = f.channel_mask;
    }
    header_size_ = payload_size_ = payload_done_ = truehd_size_ = raw_done_ = raw_size_ = 0;
}
void
CodecInspector::truehd_byte(unsigned char c) noexcept
{
    if (truehd_size_ < truehd_.size())
        truehd_[truehd_size_++] = c;
    else {
        std::move(truehd_.begin() + 1, truehd_.end(), truehd_.begin());
        truehd_.back() = c;
    }
    const auto &b = truehd_;
    if (truehd_size_ != b.size() || b[4] != 0xf8 || b[5] != 0x72 || b[6] != 0x6f || b[7] != 0xba)
        return;
    const auto size = ((unsigned(b[0]) << 8 | b[1]) & 0xfffU) * 2;
    const auto rate = b[8] >> 4, streams = b[20] >> 4;
    if (size < 22 || (rate != 0 && rate != 1 && rate != 2 && rate != 8 && rate != 9 && rate != 10) ||
        streams < 1 || streams > 4)
        return;
    CodecInfo value;
    value.codec = Codec::truehd;
    value.atmos = streams == 4 && (b[21] & 0x80);
    value.sample_rate = (rate & 8 ? 44100U : 48000U) << (rate & 7);
    const auto map2 = ((unsigned(b[10]) & 0x1f) << 8) | b[11];
    const auto map1 = ((unsigned(b[9]) & 15) << 1) | (b[10] >> 7);
    value.speakers = speaker::expand(map2 ? map2 : map1, speaker::truehd);
    value.channels = static_cast<unsigned>(std::popcount(value.speakers));
    observe(value);
}
void
CodecInspector::inspect() noexcept
{
    auto bytes = std::span(payload_).first(payload_size_);
    if (type_ == 0x16 && format_.encoding == Encoding::truehd) {
        if (bytes.size() != 61424 || bytes[0] != 0x07 || bytes[1] != 0x9e || bytes[2] || bytes[3] != 3) {
            ++info_.malformed;
            return;
        }
        for (std::size_t i = 20; i < 61408; ++i) {
            if (i == 30708)
                i += 12; // MAT middle marker, not elementary stream data.
            truehd_byte(bytes[i]);
        }
    } else if (type_ == 0x15 && format_.encoding == Encoding::eac3) {
        Eac3Info presentation;
        bool have_presentation{};
        auto publish = [&] {
            if (have_presentation)
                observe(presentation.codec);
            have_presentation = false;
        };
        for (std::size_t at = 0; at < bytes.size();) {
            if (std::all_of(bytes.begin() + static_cast<std::ptrdiff_t>(at),
                            bytes.end(),
                            [](unsigned char c) { return c == 0; }))
                break; // burst padding
            if (bytes.size() - at < 8) {
                have_presentation = false;
                ++info_.malformed;
                break;
            }
            const auto size = ((unsigned(bytes[at + 2] & 7) << 8) | bytes[at + 3]) * 2 + 2;
            if (size < 8 || size > bytes.size() - at) {
                have_presentation = false;
                ++info_.malformed;
                break;
            }
            Eac3Info frame;
            if (!eac3_info(bytes.subspan(at, size), frame)) {
                have_presentation = false;
                ++info_.malformed;
                break;
            }
            if (frame.type != 1) {
                publish();
                if (!frame.id) {
                    presentation = frame;
                    have_presentation = true;
                }
            } else if (have_presentation && frame.id == presentation.id &&
                       frame.blocks == presentation.blocks &&
                       frame.codec.sample_rate == presentation.codec.sample_rate) {
                if (frame.mapped && presentation.codec.speakers) {
                    presentation.codec.speakers |= frame.codec.speakers;
                    presentation.codec.channels =
                        static_cast<unsigned>(std::popcount(presentation.codec.speakers));
                } else {
                    presentation.codec.channels = 0;
                    presentation.codec.speakers = 0;
                }
            } else {
                have_presentation = false;
                ++info_.malformed;
            }
            at += size;
        }
        publish();
    } else if (type_ == 0x11 && format_.encoding == Encoding::dtshd) {
        for (std::size_t i = 0; i + 12 <= bytes.size(); ++i) {
            if (bytes[i] != 0x64 || bytes[i + 1] != 0x58 || bytes[i + 2] != 0x20 || bytes[i + 3] != 0x25)
                continue;
            CodecInfo value;
            std::size_t frame_size{};
            if (dts_profile(bytes.subspan(i), value, frame_size)) {
                observe(value);
                i += frame_size - 1;
            }
        }
    } else if (format_.encoding == Encoding::ac3_dts) {
        CodecInfo value;
        if ((type_ == 1 && ac3_info(bytes, value)) ||
            ((type_ == 0 || (type_ >= 0x0b && type_ <= 0x0d)) && dts_info(bytes, value)))
            observe(value);
    }
}
bool
CodecInspector::feed(std::span<const std::byte> bytes) noexcept
{
    if (!format_.bitstream())
        return false;
    const auto before = info_;
    for (const auto value : bytes) {
        const auto c = std::to_integer<unsigned char>(value);
        if (raw_done_) {
            payload_[raw_done_++] = c;
            if (raw_done_ == 10) {
                const auto frame = inspect_raw_dts(std::as_bytes(std::span(payload_).first(10)));
                if (frame.status != BurstStatus::valid) {
                    ++info_.malformed;
                    raw_done_ = header_size_ = 0;
                    continue;
                }
                raw_size_ = frame.bytes;
            }
            if (raw_size_ && raw_done_ == raw_size_) {
                type_ = 0;
                payload_size_ = raw_size_;
                inspect();
                raw_done_ = raw_size_ = payload_size_ = header_size_ = 0;
            }
            continue;
        }
        if (payload_size_) {
            payload_[payload_done_ ^ 1U] = c;
            if (++payload_done_ == payload_size_) {
                inspect();
                payload_size_ = payload_done_ = header_size_ = 0;
            }
            continue;
        }
        if (header_size_ < header_.size())
            header_[header_size_++] = c;
        else {
            std::move(header_.begin() + 1, header_.end(), header_.begin());
            header_.back() = c;
        }
        if (format_.encoding == Encoding::ac3_dts && header_size_ >= 4 &&
            raw_dts_preamble(std::as_bytes(std::span(header_).subspan(header_size_ - 4, 4)))) {
            std::copy_n(
                header_.begin() + static_cast<std::ptrdiff_t>(header_size_ - 4), 4, payload_.begin());
            raw_done_ = 4;
            raw_size_ = 0;
            continue;
        }
        if (header_size_ != 8 || header_[0] != 0x72 || header_[1] != 0xf8 || header_[2] != 0x1f ||
            header_[3] != 0x4e)
            continue;
        type_ = header_[4] & 0x1f;
        auto size = unsigned(header_[6]) | unsigned(header_[7]) << 8;
        if (type_ == 1 || (type_ >= 0x0b && type_ <= 0x0d))
            size = (size + 7) / 8;
        else if (type_ != 0x11 && type_ != 0x15 && type_ != 0x16) {
            header_size_ = 0;
            continue;
        }
        size = (size + 1) & ~1U;
        if (size < 8 || size > payload_.size()) {
            ++info_.malformed;
            header_size_ = 0;
            continue;
        }
        payload_size_ = size;
        payload_done_ = 0;
    }
    return before.headers != info_.headers || before.malformed != info_.malformed;
}
} // namespace netaudio::pi
