#include "denon.hpp"
#include <algorithm>
#include <arpa/inet.h>
#include <cerrno>
#include <charconv>
#include <cstdio>
#include <cstring>
#include <poll.h>
#include <span>
#include <sys/socket.h>
#include <unistd.h>

namespace netaudio::pi {
namespace {
std::string_view
trim(std::string_view s) noexcept
{
    constexpr std::string_view space = " \r\n\t";
    const auto begin = s.find_first_not_of(space);
    return begin == s.npos ? std::string_view{} : s.substr(begin, s.find_last_not_of(space) - begin + 1);
}
bool
take(std::string_view &s, std::string_view prefix) noexcept
{
    s = trim(s);
    if (!s.starts_with(prefix))
        return false;
    s.remove_prefix(prefix.size());
    return true;
}
bool
element(std::string_view &s, std::string_view tag, std::string_view &value) noexcept
{
    s = trim(s);
    if (s.size() < tag.size() + 2 || s.front() != '<' || s.substr(1, tag.size()) != tag ||
        s[tag.size() + 1] != '>')
        return false;
    s.remove_prefix(tag.size() + 2);
    // Exact closing tag, without constructing a temporary string.
    std::size_t at{};
    while ((at = s.find("</", at)) != s.npos) {
        if (s.substr(at + 2, tag.size()) == tag && at + tag.size() + 2 < s.size() &&
            s[at + tag.size() + 2] == '>') {
            value = s.substr(0, at);
            s.remove_prefix(at + tag.size() + 3);
            return true;
        }
        at += 2;
    }
    return false;
}
template <std::size_t N>
bool
text(std::string_view s, char (&out)[N]) noexcept
{
    s = trim(s);
    if (s == "-" || s == "--" || s == "---" || s == "N/A")
        s = {};
    std::size_t used{};
    while (!s.empty()) {
        char c = s.front();
        s.remove_prefix(1);
        if (c == '<' || static_cast<unsigned char>(c) < 32)
            return false;
        if (c == '&') {
            constexpr std::string_view entities[]{"amp;", "lt;", "gt;", "quot;", "apos;"};
            constexpr char values[]{'&', '<', '>', '"', '\''};
            bool found{};
            for (unsigned i = 0; i < std::size(entities); ++i)
                if (s.starts_with(entities[i])) {
                    c = values[i];
                    s.remove_prefix(entities[i].size());
                    found = true;
                    break;
                }
            if (!found)
                return false;
        }
        if (used + 1 >= N)
            return false;
        out[used++] = c;
    }
    out[used] = 0;
    return true;
}
unsigned
sample_rate(std::string_view s) noexcept
{
    s = trim(s);
    if (s.empty())
        return 0;
    unsigned whole{};
    const auto r = std::from_chars(s.data(), s.data() + s.size(), whole);
    if (r.ec != std::errc{} || whole > 768000)
        return 0;
    s.remove_prefix(static_cast<std::size_t>(r.ptr - s.data()));
    unsigned fraction{}, scale = 100;
    if (s.starts_with('.')) {
        s.remove_prefix(1);
        if (s.empty() || s.front() < '0' || s.front() > '9')
            return 0;
        while (!s.empty() && s.front() >= '0' && s.front() <= '9') {
            if (!scale)
                return 0;
            fraction += unsigned(s.front() - '0') * scale;
            scale /= 10;
            s.remove_prefix(1);
        }
    }
    s = trim(s);
    const auto rate = s == "kHz" ? whole * 1000 + fraction : s == "Hz" && !fraction ? whole : 0;
    return rate <= 768000 ? rate : 0;
}
bool
http_body(std::string_view reply, std::string_view &body) noexcept
{
    if (!reply.starts_with("HTTP/1.0 200 ") && !reply.starts_with("HTTP/1.1 200 "))
        return false;
    const auto end = reply.find("\r\n\r\n");
    if (end == reply.npos || end > 4096)
        return false;
    body = reply.substr(end + 4);
    auto headers = reply.substr(0, end);
    while (!headers.empty()) {
        const auto line_end = headers.find("\r\n");
        auto line = headers.substr(0, line_end);
        headers = line_end == headers.npos ? std::string_view{} : headers.substr(line_end + 2);
        const auto split = line.find(':');
        if (split == line.npos)
            continue;
        auto name = line.substr(0, split);
        auto equal = [&](std::string_view expected) {
            return name.size() == expected.size() &&
                   std::equal(name.begin(), name.end(), expected.begin(), [](char a, char b) {
                       return (a >= 'A' && a <= 'Z' ? char(a + 32) : a) == b;
                   });
        };
        auto value = trim(line.substr(split + 1));
        if (equal("transfer-encoding") && value != "identity")
            return false;
        if (equal("content-length")) {
            std::size_t size{};
            const auto r = std::from_chars(value.data(), value.data() + value.size(), size);
            if (r.ec != std::errc{} || r.ptr != value.data() + value.size() || size != body.size())
                return false;
        }
    }
    return !body.empty();
}
constexpr std::string_view basic_body =
    "<?xml version=\"1.0\" encoding=\"utf-8\"?>\r\n<tx>"
    "<cmd id=\"1\">GetAllZonePowerStatus</cmd><cmd id=\"1\">GetAllZoneSource</cmd>"
    "<cmd id=\"1\">GetSurroundModeStatus</cmd></tx>\r\n";
constexpr std::string_view audio_body =
    "<?xml version=\"1.0\" encoding=\"utf-8\"?>\r\n<tx><cmd id=\"3\"><name>GetAudioInfo</name><list>"
    "<param name=\"inputmode\" /><param name=\"output\" /><param name=\"signal\" />"
    "<param name=\"sound\" /><param name=\"fs\" /></list></cmd></tx>\r\n";
constexpr std::string_view speakers_body =
    "<?xml version=\"1.0\" encoding=\"utf-8\"?>\r\n<tx><cmd id=\"3\"><name>GetActiveSpeaker</name>"
    "<list><param name=\"activespall\" /></list></cmd></tx>\r\n";
} // namespace

bool
valid_denon_host(const char *host) noexcept
{
    if (!host || !*host)
        return true;
    in_addr address{};
    if (inet_pton(AF_INET, host, &address) != 1)
        return false;
    const auto ip = ntohl(address.s_addr);
    return ip && ip != 0xffffffff && (ip >> 24) < 224;
}
bool
parse_denon_xml(DenonQuery query, std::string_view xml, ReceiverStatus &out) noexcept
{
    // Denon emits flat scalar text and param attributes. DTDs, nested scalar
    // markup, unknown entities and truncated replies are deliberately rejected.
    if (xml.size() > 16384 || !take(xml, "<?xml "))
        return false;
    const auto decl = xml.find("?>");
    if (decl == xml.npos || decl > 128)
        return false;
    xml.remove_prefix(decl + 2);
    std::string_view rx;
    if (!element(xml, "rx", rx) || !trim(xml).empty())
        return false;
    std::string_view cmd;
    if (!element(rx, "cmd", cmd))
        return false;
    if (query == DenonQuery::basic) {
        std::string_view power;
        if (!element(cmd, "zone1", power))
            return false;
        power = trim(power);
        if (power != "ON" && power != "OFF" && power != "STANDBY")
            return false;
        out.power_on = power == "ON";
        std::string_view source, zone, surround;
        if (!element(rx, "cmd", cmd) || !element(cmd, "zone1", zone) ||
            !element(zone, "source", source) || !text(source, out.input) || !element(rx, "cmd", cmd) ||
            !element(cmd, "surround", surround) || !text(surround, out.sound_mode) || !trim(rx).empty())
            return false;
        return true;
    }
    if (!trim(rx).empty())
        return false;
    std::string_view name, params;
    if (!element(cmd, "name", name) ||
        trim(name) != (query == DenonQuery::audio ? "GetAudioInfo" : "GetActiveSpeaker") ||
        !element(cmd, "list", params) || !trim(cmd).empty())
        return false;
    unsigned seen{};
    while (!trim(params).empty()) {
        if (!take(params, "<param "))
            return false;
        const auto end = params.find('>');
        if (end == params.npos)
            return false;
        auto attrs = params.substr(0, end);
        params.remove_prefix(end + 1);
        std::string_view key;
        unsigned control = 3;
        while (!trim(attrs).empty()) {
            attrs = trim(attrs);
            const auto equals = attrs.find('=');
            if (equals == attrs.npos)
                return false;
            const auto attr = trim(attrs.substr(0, equals));
            attrs.remove_prefix(equals + 1);
            attrs = trim(attrs);
            if (attrs.empty() || (attrs.front() != '"' && attrs.front() != '\''))
                return false;
            const char quote = attrs.front();
            attrs.remove_prefix(1);
            const auto close = attrs.find(quote);
            if (close == attrs.npos)
                return false;
            const auto value = attrs.substr(0, close);
            attrs.remove_prefix(close + 1);
            if (attr == "name") {
                if (!key.empty())
                    return false;
                key = value;
            } else if (attr == "control") {
                if (control != 3 || value.size() != 1 || value[0] < '0' || value[0] > '2')
                    return false;
                control = unsigned(value[0] - '0');
            } else
                return false;
        }
        const auto close = params.find("</param>");
        if (close == params.npos || key.empty() || control == 3)
            return false;
        const auto value = params.substr(0, close);
        params.remove_prefix(close + 8);
        if (query == DenonQuery::audio) {
            unsigned flag{};
            if (key == "signal") {
                flag = 1;
                if (!text(value, out.input_format))
                    return false;
            } else if (key == "sound") {
                flag = 2;
                if (!text(value, out.sound_mode))
                    return false;
            } else if (key == "fs") {
                flag = 4;
                out.sample_rate = sample_rate(value);
            } else if (key == "inputmode")
                flag = 8;
            else if (key == "output")
                flag = 16;
            else
                return false;
            if (seen & flag)
                return false;
            seen |= flag;
        } else {
            if (!key.starts_with("activesp") || ++seen > 32)
                return false;
            auto code = trim(value);
            if (code.empty()) {
                if (control)
                    return false;
                continue;
            }
            if (out.speaker_count >= out.speakers.size())
                return false;
            for (const char c : code)
                if ((c < 'A' || c > 'Z') && (c < '0' || c > '9'))
                    return false;
            for (unsigned i = 0; i < out.speaker_count; ++i)
                if (code == out.speakers[i].code)
                    return false;
            auto &speaker = out.speakers[out.speaker_count++];
            if (!text(code, speaker.code))
                return false;
            speaker.control = control;
        }
    }
    if (query == DenonQuery::audio)
        return seen == 31;
    out.speakers_known = seen != 0;
    return out.speakers_known;
}

DenonMonitor::DenonMonitor(DenonSettings settings) noexcept : settings_(settings)
{
    if (settings.host && *settings.host) {
        in_addr address{};
        if (valid_denon_host(settings.host) && inet_pton(AF_INET, settings.host, &address) == 1) {
            address_ = address.s_addr;
            status_.state = ReceiverState::unavailable;
        }
    }
}
DenonMonitor::~DenonMonitor() { close(); }
void
DenonMonitor::close() noexcept
{
    if (fd_ >= 0)
        ::close(fd_);
    fd_ = -1;
    phase_ = Phase::idle;
}
void
DenonMonitor::fail(int error) noexcept
{
    close();
    status_.state = ReceiverState::unavailable;
    status_.error = error;
    ++status_.failures;
}
void
DenonMonitor::start(std::uint64_t now) noexcept
{
    if (query_ == DenonQuery::audio)
        pending_.audio_requested = now;
    constexpr std::string_view bodies[]{basic_body, audio_body, speakers_body};
    const auto body = bodies[static_cast<unsigned>(query_)];
    const auto size = std::snprintf(
        request_.data(),
        request_.size(),
        "POST /goform/%s HTTP/1.0\r\nHost: %s:%u\r\nContent-Type: text/xml; charset=utf-8\r\n"
        "Content-Length: %zu\r\nConnection: close\r\n\r\n%.*s",
        query_ == DenonQuery::basic ? "AppCommand.xml" : "AppCommand0300.xml",
        settings_.host,
        unsigned(settings_.port),
        body.size(),
        int(body.size()),
        body.data());
    if (size < 0 || static_cast<std::size_t>(size) >= request_.size()) {
        fail(EOVERFLOW);
        return;
    }
    request_size_ = static_cast<std::size_t>(size);
    sent_ = received_ = 0;
    deadline_ = now + 1000000000;
    fd_ = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd_ < 0) {
        fail(errno);
        return;
    }
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(settings_.port);
    address.sin_addr.s_addr = address_;
    const auto result = connect(fd_, reinterpret_cast<sockaddr *>(&address), sizeof(address));
    if (result < 0 && errno != EINPROGRESS) {
        fail(errno);
        return;
    }
    phase_ = result == 0 ? Phase::sending : Phase::connecting;
}
void
DenonMonitor::complete(std::uint64_t now) noexcept
{
    std::string_view body;
    if (!http_body({response_.data(), received_}, body) || !parse_denon_xml(query_, body, pending_)) {
        fail(EPROTO);
        return;
    }
    close();
    if (query_ == DenonQuery::basic && !pending_.power_on) {
        pending_.state = ReceiverState::standby;
        pending_.speaker_count = status_.speaker_count;
        pending_.speakers = status_.speakers;
        pending_.speakers_known = status_.speakers_known;
        for (auto &speaker : pending_.speakers)
            speaker.control = std::min(speaker.control, 1U);
    } else if (query_ != DenonQuery::speakers) {
        query_ = query_ == DenonQuery::basic ? DenonQuery::audio : DenonQuery::speakers;
        start(now);
        return;
    } else
        pending_.state = ReceiverState::ready;
    pending_.sampled = now;
    pending_.attempted = status_.attempted;
    pending_.failures = status_.failures;
    status_ = pending_;
}
void
DenonMonitor::tick(std::uint64_t now) noexcept
{
    if (now - window_ >= 20000000) {
        window_ = now;
        read_budget_ = 4096;
    }
    if (!address_)
        return;
    if (fd_ >= 0 && now >= deadline_)
        fail(ETIMEDOUT);
    if (fd_ < 0 && now >= next_) {
        pending_ = {};
        query_ = DenonQuery::basic;
        status_.attempted = now;
        next_ = now + 5000000000;
        start(now);
    }
}
short
DenonMonitor::events() const noexcept
{
    if (fd_ < 0)
        return 0;
    return phase_ == Phase::receiving ? (read_budget_ ? POLLIN : 0) : POLLOUT;
}
void
DenonMonitor::process(short events, std::uint64_t now) noexcept
{
    if (fd_ < 0)
        return;
    if (events & (POLLERR | POLLNVAL)) {
        fail(EIO);
        return;
    }
    if (phase_ == Phase::connecting && (events & POLLOUT)) {
        int error{};
        socklen_t size = sizeof(error);
        if (getsockopt(fd_, SOL_SOCKET, SO_ERROR, &error, &size) < 0 || error) {
            fail(error ? error : errno);
            return;
        }
        phase_ = Phase::sending;
    }
    if (phase_ == Phase::sending && (events & POLLOUT)) {
        const auto count = send(fd_, request_.data() + sent_, request_size_ - sent_, MSG_NOSIGNAL);
        if (count > 0) {
            sent_ += static_cast<std::size_t>(count);
            if (sent_ == request_size_)
                phase_ = Phase::receiving;
        } else if (!count || (errno != EAGAIN && errno != EINTR)) {
            fail(count ? errno : EIO);
            return;
        }
    }
    if (phase_ == Phase::receiving && (events & (POLLIN | POLLHUP)) && read_budget_) {
        if (received_ == response_.size()) {
            fail(EOVERFLOW);
            return;
        }
        const auto count = recv(
            fd_, response_.data() + received_, std::min(read_budget_, response_.size() - received_), 0);
        if (count > 0) {
            received_ += static_cast<std::size_t>(count);
            read_budget_ -= static_cast<std::size_t>(count);
        } else if (!count)
            complete(now);
        else if (errno != EAGAIN && errno != EINTR)
            fail(errno);
    } else if (phase_ != Phase::receiving && (events & POLLHUP))
        fail(EIO);
}

const char *
sound_mode_key(std::string_view report) noexcept
{
    // AppCommand uses friendly labels, Telnet uses abbreviations and +suffixes.
    // A native Dolby/DTS decoder alone does not confirm an upmixer.
    char buffer[96];
    std::size_t used{};
    for (char c : report) {
        if (c == ' ' || c == '-' || c == ':')
            continue;
        if (used == sizeof(buffer))
            return "";
        buffer[used++] = c >= 'a' && c <= 'z' ? static_cast<char>(c - 'a' + 'A') : c;
    }
    const std::string_view value(buffer, used);
    if (value == "AUTO")
        return "auto";
    if (value == "DOLBYAUDIODSUR" || value == "DOLBYSURROUND" || value == "DOLBYAUDIODOLBYSURROUND" ||
        value == "DSUR" || value.ends_with("+DSUR") || value.ends_with("+DOLBYSURROUND"))
        return "dolby_surround";
    if (value == "NEURALX" || value == "DTSNEURALX" || value.ends_with("+NEURALX"))
        return "neural_x";
    if (value == "AURO2DSURR" || value == "AURO2DSURROUND")
        return "auro_2d";
    if (value == "STEREO")
        return "stereo";
    if (value == "MCHSTEREO" || value == "MULTICHSTEREO")
        return "multi_ch_stereo";
    return "";
}

DenonControl::DenonControl(DenonSettings settings) noexcept : settings_(settings)
{
    in_addr address{};
    if (settings.host && *settings.host && valid_denon_host(settings.host) &&
        inet_pton(AF_INET, settings.host, &address) == 1)
        address_ = address.s_addr;
}
DenonControl::~DenonControl()
{
    if (fd_ >= 0)
        ::close(fd_);
}
void
DenonControl::finish(DenonResult result) noexcept
{
    active_ = false;
    result_ = result;
    result_ready_ = true;
}
void
DenonControl::disconnect(std::uint64_t now) noexcept
{
    if (fd_ >= 0)
        ::close(fd_);
    fd_ = -1;
    status_ = {};
    connecting_ = awaiting_ = false;
    work_ = Work::none;
    next_poll_work_ = Work::poll_power;
    outgoing_size_ = outgoing_sent_ = line_size_ = 0;
    next_connect_ = now + 5000000000ULL;
    if (active_)
        finish(command_sent_ ? DenonResult::uncertain : DenonResult::unavailable);
}
DenonResult
DenonControl::submit(DenonCommand command, std::uint64_t now) noexcept
{
    if (active_ || result_ready_)
        return DenonResult::busy;
    if (!status_.connected)
        return DenonResult::unavailable;
    if ((command.action == DenonAction::sound_mode &&
         (command.value < 0 || static_cast<std::size_t>(command.value) >= std::size(sound_modes))) ||
        (command.action == DenonAction::set_volume && (command.value < -79 || command.value > 18)) ||
        (command.action == DenonAction::adjust_volume && command.value != -5 && command.value != -1 &&
         command.value != 1 && command.value != 5) ||
        ((command.action == DenonAction::mute || command.action == DenonAction::power) &&
         command.value != 0 && command.value != 1))
        return DenonResult::unavailable;
    command_ = command;
    target_ = command.action == DenonAction::set_volume ? (command.value + 80) * 2 : command.value;
    command_phase_ = CommandPhase::start;
    command_sent_ = false;
    active_ = true;
    next_check_ = now;
    command_deadline_ = now + 4000000000ULL;
    return DenonResult::success;
}
DenonResult
DenonControl::take_result() noexcept
{
    if (!result_ready_)
        return DenonResult::none;
    result_ready_ = false;
    return result_;
}
void
DenonControl::prepare(Work work, std::uint64_t now) noexcept
{
    int size{};
    if (work == Work::poll_volume || work == Work::step_volume || work == Work::confirm_volume)
        size = std::snprintf(outgoing_.data(), outgoing_.size(), "MV?\r");
    else if (work == Work::poll_mute || work == Work::confirm_mute)
        size = std::snprintf(outgoing_.data(), outgoing_.size(), "MU?\r");
    else if (work == Work::poll_power || work == Work::confirm_power)
        size = std::snprintf(outgoing_.data(), outgoing_.size(), "ZM?\r");
    else if (work == Work::confirm_mode)
        size = std::snprintf(outgoing_.data(), outgoing_.size(), "MS?\r");
    else if (command_.action == DenonAction::sound_mode)
        size = std::snprintf(outgoing_.data(), outgoing_.size(), "%s", sound_modes[target_].selector);
    else if (command_.action == DenonAction::power)
        size = std::snprintf(outgoing_.data(), outgoing_.size(), "ZM%s\r", target_ ? "ON" : "OFF");
    else if (command_.action == DenonAction::mute)
        size = std::snprintf(outgoing_.data(), outgoing_.size(), "MU%s\r", target_ ? "ON" : "OFF");
    else
        size = std::snprintf(
            outgoing_.data(), outgoing_.size(), "MV%02d%s\r", target_ / 2, target_ % 2 ? "5" : "");
    if (size <= 0 || static_cast<std::size_t>(size) >= outgoing_.size()) {
        disconnect(now);
        return;
    }
    work_ = work;
    outgoing_size_ = static_cast<std::size_t>(size);
    outgoing_sent_ = 0;
}
void
DenonControl::tick(std::uint64_t now) noexcept
{
    if (now - window_ >= 20000000ULL) {
        window_ = now;
        read_budget_ = 4096;
    }
    if (!address_)
        return;
    if ((connecting_ && now >= connect_deadline_) || (awaiting_ && now >= query_deadline_) ||
        (active_ && now >= command_deadline_)) {
        disconnect(now);
        return;
    }
    if (fd_ < 0 && now >= next_connect_) {
        fd_ = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        if (fd_ < 0) {
            disconnect(now);
            return;
        }
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_port = htons(settings_.control_port);
        address.sin_addr.s_addr = address_;
        const auto result = connect(fd_, reinterpret_cast<sockaddr *>(&address), sizeof(address));
        if (result < 0 && errno != EINPROGRESS) {
            disconnect(now);
            return;
        }
        connecting_ = result != 0;
        status_.connected = !connecting_;
        connect_deadline_ = now + 1000000000ULL;
        next_poll_ = now;
    }
    if (!status_.connected || work_ != Work::none || now < last_sent_ + 50000000ULL)
        return;
    if (active_) {
        if (command_phase_ == CommandPhase::start && command_.action == DenonAction::adjust_volume)
            prepare(Work::step_volume, now);
        else if (command_phase_ != CommandPhase::confirm)
            prepare(Work::send_command, now);
        else if (command_.action == DenonAction::power || command_.action == DenonAction::sound_mode) {
            if (now >= next_check_)
                prepare(command_.action == DenonAction::power ? Work::confirm_power : Work::confirm_mode,
                        now);
        } else
            prepare(command_.action == DenonAction::mute ? Work::confirm_mute : Work::confirm_volume,
                    now);
    } else if (now >= next_poll_)
        prepare(next_poll_work_, now);
}
short
DenonControl::events() const noexcept
{
    if (fd_ < 0)
        return 0;
    if (connecting_)
        return POLLOUT;
    return static_cast<short>((read_budget_ ? POLLIN : 0) | (outgoing_size_ ? POLLOUT : 0));
}
bool
DenonControl::received_line(std::string_view line, std::uint64_t now) noexcept
{
    enum class Reply { volume, mute, power, mode };
    Reply reply;
    if (line.starts_with("MVMAX"))
        return true;
    if (line.starts_with("MV")) {
        auto value = line.substr(2);
        if ((value.size() != 2 && value.size() != 3) || value[0] < '0' || value[0] > '9' ||
            value[1] < '0' || value[1] > '9' || (value.size() == 3 && value[2] != '5'))
            return false;
        const int half = ((value[0] - '0') * 10 + value[1] - '0') * 2 + (value.size() == 3 ? 1 : 0);
        if (half > 196)
            return false;
        status_.volume_half = half;
        status_.volume_at = now;
        reply = Reply::volume;
    } else if (line == "MUON" || line == "MUOFF") {
        status_.mute = line == "MUON" ? 1 : 0;
        status_.mute_at = now;
        reply = Reply::mute;
    } else if (line.starts_with("MS")) {
        const auto value = trim(line.substr(2));
        if (value.empty() || value == "?" || value.size() >= sizeof(status_.sound_mode))
            return false;
        std::memcpy(status_.sound_mode, value.data(), value.size());
        status_.sound_mode[value.size()] = '\0';
        status_.mode_at = now;
        reply = Reply::mode;
    } else if (line == "ZMON" || line == "ZMOFF") {
        const int power = line == "ZMON" ? 1 : 0;
        if (status_.power != power) {
            status_.volume_at = status_.mute_at = status_.mode_at = 0;
            next_poll_work_ = Work::poll_power;
            next_poll_ = now;
        }
        status_.power = power;
        status_.power_at = now;
        reply = Reply::power;
    } else if (line.starts_with("MU") || line.starts_with("ZM"))
        return false;
    else
        return true;
    if (!awaiting_)
        return true;
    const auto work = work_;
    const auto expected = work == Work::confirm_mode                                ? Reply::mode
                          : work == Work::poll_power || work == Work::confirm_power ? Reply::power
                          : work == Work::poll_mute || work == Work::confirm_mute   ? Reply::mute
                                                                                    : Reply::volume;
    if (reply != expected)
        return true;
    awaiting_ = false;
    work_ = Work::none;
    if (work == Work::poll_power) {
        next_poll_work_ = status_.power == 1 ? Work::poll_volume : Work::poll_power;
        next_poll_ = status_.power == 1 ? now : now + 5000000000ULL;
    } else if (work == Work::poll_volume && status_.power == 1) {
        next_poll_work_ = Work::poll_mute;
        next_poll_ = now;
    } else if (work == Work::poll_mute && status_.power == 1) {
        next_poll_work_ = Work::poll_power;
        next_poll_ = now + 5000000000ULL;
    } else if (work == Work::step_volume) {
        target_ = std::clamp(status_.volume_half + command_.value * 2, 0, 196);
        command_phase_ = CommandPhase::send;
    } else if (work == Work::confirm_volume)
        finish(status_.volume_half == target_ ? DenonResult::success : DenonResult::mismatch);
    else if (work == Work::confirm_mute)
        finish(status_.mute == target_ ? DenonResult::success : DenonResult::mismatch);
    else if (work == Work::confirm_power) {
        next_check_ = now + 250000000ULL;
        if (status_.power == target_)
            finish(DenonResult::success);
        else if (next_check_ >= command_deadline_)
            finish(DenonResult::uncertain);
    } else if (work == Work::confirm_mode) {
        // Denon emits the previous mode first. Only re-query, never re-send
        // a selector. Allow the full five-second event window for a change.
        const auto wanted = sound_modes[target_].key;
        if (wanted == sound_mode_key(status_.sound_mode))
            finish(DenonResult::success);
        else if (wanted == "auto")
            finish(DenonResult::reported); // The AVR can report the effective decoder instead.
        else if (now - mode_sent_at_ >= 5000000000ULL)
            finish(DenonResult::mismatch);
        else
            next_check_ = now + 500000000ULL;
    }
    return true;
}
void
DenonControl::process(short events, std::uint64_t now) noexcept
{
    if (fd_ < 0)
        return;
    if (events & (POLLERR | POLLNVAL)) {
        disconnect(now);
        return;
    }
    if (connecting_ && (events & POLLOUT)) {
        int error{};
        socklen_t size = sizeof(error);
        if (getsockopt(fd_, SOL_SOCKET, SO_ERROR, &error, &size) < 0 || error) {
            disconnect(now);
            return;
        }
        connecting_ = false;
        status_.connected = true;
    }
    if (!connecting_ && read_budget_ && (events & (POLLIN | POLLHUP))) {
        std::array<char, 1024> buffer{};
        const auto count = recv(fd_, buffer.data(), std::min(buffer.size(), read_budget_), 0);
        if (count > 0) {
            read_budget_ -= static_cast<std::size_t>(count);
            for (std::size_t i = 0; i < static_cast<std::size_t>(count); ++i) {
                const char c = buffer[i];
                if (c == '\r') {
                    if (line_size_ && !received_line({line_.data(), line_size_}, now)) {
                        disconnect(now);
                        return;
                    }
                    line_size_ = 0;
                } else if (c == '\n' && !line_size_) {
                    continue;
                } else if (c < 32 || c > 126 || line_size_ == line_.size()) {
                    disconnect(now);
                    return;
                } else
                    line_[line_size_++] = c;
            }
        } else if (!count || (errno != EAGAIN && errno != EINTR)) {
            disconnect(now);
            return;
        }
    } else if (events & POLLHUP) {
        disconnect(now);
        return;
    }
    if (!connecting_ && outgoing_size_ && (events & POLLOUT)) {
        const auto sent =
            send(fd_, outgoing_.data() + outgoing_sent_, outgoing_size_ - outgoing_sent_, MSG_NOSIGNAL);
        if (sent > 0) {
            if (work_ == Work::send_command)
                command_sent_ = true;
            outgoing_sent_ += static_cast<std::size_t>(sent);
            if (outgoing_sent_ == outgoing_size_) {
                last_sent_ = now;
                outgoing_size_ = outgoing_sent_ = 0;
                if (work_ == Work::send_command) {
                    work_ = Work::none;
                    command_phase_ = CommandPhase::confirm;
                    if (command_.action == DenonAction::sound_mode) {
                        mode_sent_at_ = now;
                        next_check_ = now + 250000000ULL;
                        command_deadline_ = now + 6000000000ULL;
                    } else if (command_.action == DenonAction::power) {
                        status_.volume_at = status_.mute_at = 0;
                        next_poll_work_ = Work::poll_power;
                        next_poll_ = now;
                    }
                } else {
                    awaiting_ = true;
                    query_deadline_ = now + 1000000000ULL;
                }
            }
        } else if (!sent || (errno != EAGAIN && errno != EINTR)) {
            disconnect(now);
            return;
        }
    }
}
} // namespace netaudio::pi
