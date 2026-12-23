#pragma once
// Channel tables adapted from FFmpeg (LGPL-2.1-or-later),
// Copyright (c) 2007 Ian Caulfield; Copyright (C) 2016 foo86.
// See THIRD_PARTY.md. This project is distributed under GPL-3.0-or-later.
#include <array>
#include <cstdint>

namespace netaudio::pi::speaker {
// First 18 positions match WAVEFORMATEXTENSIBLE. Extra positions retain the
// distinctions made by DTS and TrueHD rather than guessing a Windows layout.
enum Position : unsigned {
    FL,
    FR,
    FC,
    LFE,
    BL,
    BR,
    FLC,
    FRC,
    BC,
    SL,
    SR,
    TC,
    TFL,
    TFC,
    TFR,
    TBL,
    TBC,
    TBR,
    LFE2,
    FHL,
    FHR,
    FHC,
    WL,
    WR,
    SSL,
    SSR,
    SHL,
    SHR,
    RHC,
    RHL,
    RHR,
    count
};
constexpr std::uint64_t
bit(Position p) noexcept
{
    return std::uint64_t{1} << p;
}
inline constexpr std::array<const char *, count> names{
    "FL", "FR",  "FC",  "LFE", "BL",  "BR",  "FLC", "FRC",  "BC",  "SL",  "SR",
    "TC", "TFL", "TFC", "TFR", "TBL", "TBC", "TBR", "LFE2", "FHL", "FHR", "FHC",
    "WL", "WR",  "SSL", "SSR", "SHL", "SHR", "RHC", "RHL",  "RHR"};
inline constexpr auto stereo = bit(FL) | bit(FR);
inline constexpr std::array<std::uint64_t, 8> acmod{0,
                                                    bit(FC),
                                                    stereo,
                                                    stereo | bit(FC),
                                                    stereo | bit(BC),
                                                    stereo | bit(FC) | bit(BC),
                                                    stereo | bit(SL) | bit(SR),
                                                    stereo | bit(FC) | bit(SL) | bit(SR)};
inline constexpr std::array<std::uint64_t, 13> truehd{stereo,
                                                      bit(FC),
                                                      bit(LFE),
                                                      bit(SL) | bit(SR),
                                                      bit(TFL) | bit(TFR),
                                                      bit(FLC) | bit(FRC),
                                                      bit(BL) | bit(BR),
                                                      bit(BC),
                                                      bit(TC),
                                                      bit(SSL) | bit(SSR),
                                                      bit(WL) | bit(WR),
                                                      bit(TFC),
                                                      bit(LFE2)};
inline constexpr std::array<std::uint64_t, 16> dts_pairs{bit(FC),
                                                         stereo,
                                                         bit(SL) | bit(SR),
                                                         bit(LFE),
                                                         bit(BC),
                                                         bit(FHL) | bit(FHR),
                                                         bit(BL) | bit(BR),
                                                         bit(FHC),
                                                         bit(TC),
                                                         bit(FLC) | bit(FRC),
                                                         bit(WL) | bit(WR),
                                                         bit(SSL) | bit(SSR),
                                                         bit(LFE2),
                                                         bit(SHL) | bit(SHR),
                                                         bit(RHC),
                                                         bit(RHL) | bit(RHR)};
inline constexpr std::array<std::uint64_t, 16> eac3_map{bit(FL),
                                                        bit(FC),
                                                        bit(FR),
                                                        bit(SL),
                                                        bit(SR),
                                                        bit(FLC) | bit(FRC),
                                                        bit(BL) | bit(BR),
                                                        bit(BC),
                                                        bit(TC),
                                                        bit(SSL) | bit(SSR),
                                                        bit(WL) | bit(WR),
                                                        bit(TFL) | bit(TFR),
                                                        bit(TFC),
                                                        bit(TBL) | bit(TBR),
                                                        bit(LFE2),
                                                        bit(LFE)};
template <std::size_t N>
constexpr std::uint64_t
expand(unsigned mask, const std::array<std::uint64_t, N> &table) noexcept
{
    std::uint64_t result{};
    for (unsigned i = 0; i < N; ++i)
        if (mask & (1U << i))
            result |= table[i];
    return result;
}
} // namespace netaudio::pi::speaker
