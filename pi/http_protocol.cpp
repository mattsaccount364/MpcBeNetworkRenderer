#include "http_protocol.hpp"
#include <charconv>
#include <cstdint>
namespace netaudio::pi {
namespace {
bool
equal_ci(std::string_view a, std::string_view b) noexcept
{
    if (a.size() != b.size())
        return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        char c = a[i];
        if (c >= 'A' && c <= 'Z')
            c = static_cast<char>(c + ('a' - 'A'));
        if (c != b[i])
            return false;
    }
    return true;
}
std::string_view
trim(std::string_view v) noexcept
{
    while (!v.empty() && (v.front() == ' ' || v.front() == '\t'))
        v.remove_prefix(1);
    while (!v.empty() && (v.back() == ' ' || v.back() == '\t'))
        v.remove_suffix(1);
    return v;
}
} // namespace
HttpRequest
parse_http_request(std::string_view input) noexcept
{
    if (input.size() > http_request_limit)
        return {431};
    for (char c : input)
        if ((static_cast<unsigned char>(c) < 32 && c != '\r' && c != '\n' && c != '\t') || c == 127)
            return {400};
    const auto end = input.find("\r\n\r\n");
    if (end == input.npos)
        return {input.size() == http_request_limit ? 431U : 0U};
    const auto first_end = input.find("\r\n");
    auto line = input.substr(0, first_end);
    const auto a = line.find(' '), b = a == line.npos ? line.npos : line.find(' ', a + 1);
    if (a == line.npos || b == line.npos || line.find(' ', b + 1) != line.npos)
        return {400};
    const auto method = line.substr(0, a), version = line.substr(b + 1);
    auto target = line.substr(a + 1, b - a - 1);
    const bool head = method == "HEAD", post = method == "POST";
    if (version != "HTTP/1.1" && version != "HTTP/1.0")
        return {505, head};
    if (method != "GET" && !head && !post)
        return {405};
    if (target.empty() || target.front() != '/')
        return {400, head};
    if (post && target != "/api/v1/receiver/control")
        return {405};
    bool host{}, length{}, origin{}, content_type{};
    std::string_view host_value, origin_value;
    std::uint64_t content_length{};
    auto headers = input.substr(first_end + 2, end + 2 - (first_end + 2));
    while (!headers.empty()) {
        const auto next = headers.find("\r\n");
        if (next == headers.npos)
            return {400, head};
        const auto header = headers.substr(0, next);
        headers.remove_prefix(next + 2);
        const auto colon = header.find(':');
        if (colon == header.npos || colon == 0)
            return {400, head};
        const auto key = header.substr(0, colon), value = trim(header.substr(colon + 1));
        for (char c : key)
            if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                  c == '-'))
                return {400, head};
        if (equal_ci(key, "host")) {
            if (host || value.empty())
                return {400, head};
            host = true;
            host_value = value;
        }
        if (equal_ci(key, "origin")) {
            if (origin)
                return {400, head};
            origin = true;
            origin_value = value;
        }
        if (equal_ci(key, "content-type")) {
            if (content_type)
                return {400, head};
            content_type = true;
            if (post && !equal_ci(value, "application/json"))
                return {400, head};
        }
        if (equal_ci(key, "transfer-encoding"))
            return {400, head};
        if (equal_ci(key, "content-length")) {
            const auto r = std::from_chars(value.data(), value.data() + value.size(), content_length);
            if (length || r.ec != std::errc{} || r.ptr != value.data() + value.size())
                return {400, head};
            length = true;
        }
    }
    if (version == "HTTP/1.1" && !host)
        return {400, head};
    if (post) {
        if (!host || !origin || !origin_value.starts_with("http://") ||
            !equal_ci(origin_value.substr(7), host_value))
            return {403};
        if (!content_type || !length || !content_length)
            return {400};
        if (content_length > 128)
            return {413};
        const auto body = input.substr(end + 4);
        if (body.size() < content_length)
            return {0};
        if (body.size() != content_length)
            return {400};
        HttpRequest request{200};
        request.control = true;
        constexpr std::string_view mode_prefix = "{\"sound_mode\":\"";
        if (body.starts_with(mode_prefix) && body.ends_with("\"}")) {
            const auto key = body.substr(mode_prefix.size(), body.size() - mode_prefix.size() - 2);
            for (std::size_t i = 0; i < std::size(sound_modes); ++i) {
                if (key == sound_modes[i].key) {
                    request.command = {DenonAction::sound_mode, static_cast<int>(i)};
                    return request;
                }
            }
            return {400};
        }
        if (body == "{\"mute\":true}")
            request.command = {DenonAction::mute, 1};
        else if (body == "{\"mute\":false}")
            request.command = {DenonAction::mute, 0};
        else if (body == "{\"power\":true}")
            request.command = {DenonAction::power, 1};
        else if (body == "{\"power\":false}")
            request.command = {DenonAction::power, 0};
        else {
            const bool set = body.starts_with("{\"set_db\":");
            const bool step = body.starts_with("{\"step_db\":");
            if ((!set && !step) || !body.ends_with('}'))
                return {400};
            const auto value = body.substr(set ? 10 : 11, body.size() - (set ? 11 : 12));
            int parsed{};
            const auto r = std::from_chars(value.data(), value.data() + value.size(), parsed);
            if (value.empty() || r.ec != std::errc{} || r.ptr != value.data() + value.size() ||
                (value.size() > 1 && value.front() == '0') ||
                (value.size() > 2 && value[0] == '-' && value[1] == '0') ||
                (set && (parsed < -79 || parsed > 18)) ||
                (step && parsed != -5 && parsed != -1 && parsed != 1 && parsed != 5))
                return {400};
            request.command = {set ? DenonAction::set_volume : DenonAction::adjust_volume, parsed};
        }
        return request;
    }
    if (content_length)
        return {400, head};
    const bool hdmi = target.starts_with("/api/v1/hdmi/events");
    if (hdmi && target.starts_with("/api/v1/hdmi/events/")) {
        const auto value = target.substr(std::string_view("/api/v1/hdmi/events/").size());
        std::uint64_t id{};
        const auto r = std::from_chars(value.data(), value.data() + value.size(), id);
        if (value.empty() || !id || r.ec != std::errc{} || r.ptr != value.data() + value.size())
            return {400, head};
        return {200, head, true, false, 0, true, id};
    }
    if (hdmi || target.starts_with("/api/v1/events")) {
        std::uint64_t after{};
        const std::string_view base = hdmi ? "/api/v1/hdmi/events" : "/api/v1/events";
        if (target != base) {
            const std::string_view prefix =
                hdmi ? "/api/v1/hdmi/events?after=" : "/api/v1/events?after=";
            if (!target.starts_with(prefix))
                return {400, head};
            const auto value = target.substr(prefix.size());
            const auto r = std::from_chars(value.data(), value.data() + value.size(), after);
            if (value.empty() || r.ec != std::errc{} || r.ptr != value.data() + value.size())
                return {400, head};
        }
        return {200, head, true, !hdmi, after, hdmi};
    }
    target = target.substr(0, target.find('?'));
    if (target == "/api/v1/stats")
        return {200, head, true};
    if (target == "/")
        return {200, head, false};
    if (target == "/favicon.ico")
        return {204, head};
    return {404, head};
}
const char *
http_reason(unsigned status) noexcept
{
    switch (status) {
        case 200:
            return "OK";
        case 202:
            return "Accepted";
        case 204:
            return "No Content";
        case 400:
            return "Bad Request";
        case 403:
            return "Forbidden";
        case 404:
            return "Not Found";
        case 405:
            return "Method Not Allowed";
        case 409:
            return "Conflict";
        case 413:
            return "Payload Too Large";
        case 422:
            return "Unprocessable Content";
        case 431:
            return "Request Header Fields Too Large";
        case 503:
            return "Service Unavailable";
        case 504:
            return "Gateway Timeout";
        case 505:
            return "HTTP Version Not Supported";
        default:
            return "Internal Server Error";
    }
}
} // namespace netaudio::pi
