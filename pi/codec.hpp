#pragma once
#include "monitor.hpp"
#include <span>

namespace netaudio::pi {
// Observes a copy of encoded headers, never changes the audio or gates playback.
class CodecInspector {
    CodecInfo info_{};
    Format format_{};
    std::array<unsigned char, 8> header_{};
    std::array<unsigned char, 65536> payload_{};
    std::array<unsigned char, 22> truehd_{};
    std::size_t header_size_{}, payload_size_{}, payload_done_{}, truehd_size_{};
    std::size_t raw_size_{}, raw_done_{};
    unsigned type_{};
    void inspect() noexcept;
    void truehd_byte(unsigned char) noexcept;
    void observe(CodecInfo) noexcept;

public:
    void reset(Format, std::uint64_t generation) noexcept;
    bool feed(std::span<const std::byte>) noexcept;
    CodecInfo
    info() const noexcept
    {
        return info_;
    }
};
} // namespace netaudio::pi
