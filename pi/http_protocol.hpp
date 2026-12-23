#pragma once
#include "denon.hpp"
#include <cstddef>
#include <cstdint>
#include <string_view>
namespace netaudio::pi {
inline constexpr std::size_t http_request_limit = 4096;
inline constexpr std::size_t http_json_limit = 256 * 1024;
struct HttpRequest {
    unsigned status{}; // 0 = incomplete, otherwise HTTP status
    bool head{};
    bool json{};
    bool events{};
    std::uint64_t after{};
    bool hdmi{};
    std::uint64_t detail{};
    bool control{};
    DenonCommand command{};
};
HttpRequest parse_http_request(std::string_view) noexcept;
const char *http_reason(unsigned) noexcept;
} // namespace netaudio::pi
