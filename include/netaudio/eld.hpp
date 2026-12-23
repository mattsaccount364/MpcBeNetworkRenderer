#pragma once
#include "protocol.hpp"
#include <charconv>
#include <string_view>

namespace netaudio {
// Linux /proc/asound/<card>/eld#0 SAD fields, read without stdio/heap allocation.
inline bool
eld_supports(std::string_view text, const Format &f) noexcept
{
    struct Sad {
        unsigned coding{}, channels{};
        std::string_view rates{};
    };
    std::array<Sad, 16> sad{};
    auto number = [](std::string_view v, unsigned &out, int base = 10) {
        while (!v.empty() && (v.front() == ' ' || v.front() == '\t'))
            v.remove_prefix(1);
        return std::from_chars(v.data(), v.data() + v.size(), out, base).ec == std::errc{};
    };
    while (!text.empty()) {
        const auto end = text.find('\n');
        auto line = text.substr(0, end);
        text = end == text.npos ? std::string_view{} : text.substr(end + 1);
        if (!line.starts_with("sad"))
            continue;
        line.remove_prefix(3);
        const auto split = line.find('_');
        unsigned index{};
        if (split == line.npos || !number(line.substr(0, split), index) || index >= sad.size())
            continue;
        line.remove_prefix(split + 1);
        if (line.starts_with("coding_type")) {
            const auto hex = line.find("0x");
            if (hex != line.npos)
                number(line.substr(hex + 2), sad[index].coding, 16);
        } else if (line.starts_with("channels"))
            number(line.substr(8), sad[index].channels);
        else if (line.starts_with("rates")) {
            const auto bracket = line.find(']');
            if (bracket != line.npos)
                sad[index].rates = line.substr(bracket + 1);
        }
    }
    for (const auto &s : sad) {
        const bool coding = f.encoding == Encoding::ac3_dts  ? s.coding == 2 || s.coding == 7
                            : f.encoding == Encoding::eac3   ? s.coding == 10
                            : f.encoding == Encoding::dtshd  ? s.coding == 11
                            : f.encoding == Encoding::truehd ? s.coding == 12
                                                             : s.coding == 1;
        if (!coding || (!f.bitstream() && s.channels < f.channels))
            continue;
        const unsigned wanted = f.bitstream() ? f.encoded_rate : f.rate;
        auto rates = s.rates;
        while (!rates.empty()) {
            while (!rates.empty() && (rates.front() == ' ' || rates.front() == '\t'))
                rates.remove_prefix(1);
            unsigned rate{};
            if (number(rates, rate) && rate == wanted)
                return true;
            const auto end = rates.find_first_of(" \t");
            if (end == rates.npos)
                break;
            rates.remove_prefix(end + 1);
        }
    }
    return false;
}
// A known receiver may advertise reduced standby capabilities. This overrides
// only the missing DTS-HD advertisement; callers still require a connected
// connector, a readable ELD and successful ALSA setup.
inline bool
hdmi_supports(std::string_view eld, const Format &f, bool dtshd_capable) noexcept
{
    return f.valid() && !eld.empty() &&
           (eld_supports(eld, f) || (dtshd_capable && f.encoding == Encoding::dtshd));
}
} // namespace netaudio
