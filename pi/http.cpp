// clang-format off: DirectShow/Windows headers require this include order.
#include "http.hpp"
#include "server.hpp"
#include "dashboard.hpp"
#include "output.hpp"
#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <sys/eventfd.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
// clang-format on

namespace netaudio::pi {
HttpMonitor::HttpMonitor(Server &server, std::uint16_t http_port, std::uint16_t audio_port)
    : server_(server), port_(http_port), audio_port_(audio_port), started_(monotonic_ns()),
      denon_(server.options_.denon), denon_control_(server.options_.denon)
{
    if (!port_)
        return;
    wake_ = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    listener_ = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    int one = 1;
    if (listener_ >= 0)
        setsockopt(listener_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(port_);
    address.sin_addr.s_addr = htonl(INADDR_ANY);
    if (wake_ < 0 || listener_ < 0 ||
        bind(listener_, reinterpret_cast<sockaddr *>(&address), sizeof(address)) < 0 ||
        listen(listener_, 8) < 0) {
        std::fprintf(stderr,
                     "HTTP dashboard disabled on port %u: %s (audio remains available)\n",
                     port_,
                     std::strerror(errno));
        if (listener_ >= 0)
            close(listener_);
        listener_ = -1;
        return;
    }
    // Warm libc timestamp/health/JSON paths before audio threads can play.
    time_t utc = time(nullptr);
    tm broken{};
    gmtime_r(&utc, &broken);
    update_sample(started_);
    std::fprintf(stderr, "Dashboard listening on port %u\n", port_);
}
HttpMonitor::~HttpMonitor()
{
    for (auto &client : clients_)
        close_client(client);
    if (listener_ >= 0)
        close(listener_);
    if (wake_ >= 0)
        close(wake_);
}
void
HttpMonitor::wake() noexcept
{
    if (wake_ >= 0) {
        std::uint64_t one = 1;
        const auto ignored = write(wake_, &one, sizeof(one));
        (void)ignored;
    }
}
void
HttpMonitor::close_client(Client &client) noexcept
{
    if (client.fd >= 0)
        close(client.fd);
    client.fd = -1;
    client.waiting_control = false;
}
void
HttpMonitor::finish_response(Client &client) noexcept
{
    // Half-close, then drain bounded input until peer close/deadline. Closing
    // with unread oversized/pipelined input would send RST and erase the reply.
    shutdown(client.fd, SHUT_WR);
    client.responding = false;
    client.finished = true;
}
void
HttpMonitor::update_sample(std::uint64_t now) noexcept
{
    Diagnostics d;
    if (server_.try_diagnostics(d))
        cached_.diagnostics = d;
    server_.incident_history_.read(cached_incidents_);
    server_.hdmi_.summary(cached_hdmi_);
    cached_.hdmi = &cached_hdmi_;
    now = monotonic_ns(); // Must be after the audio snapshot's timestamp.
    cached_.now = now;
    cached_.started = started_;
    cached_.audio_port = audio_port_;
    cached_.http_port = port_;
    cached_.hdmi_dtshd_capable = server_.options_.hdmi_dtshd_capable;
    cached_.receiver = &denon_.status();
    cached_.receiver_control = &denon_control_.status();
    cached_.denon = server_.options_.denon;
    if (!last_health_ || now - last_health_ >= 1000000000) {
        cached_.health = health_reader_.sample(now);
        last_health_ = now;
    }
    if (cached_hdmi_.current.at) {
        for (unsigned i = 0; i < 2; ++i) {
            const auto &port = cached_hdmi_.current.ports[i];
            cached_.health.hdmi_connected[i] =
                port.status.value < 0 ? std::nullopt : std::optional(port.status.value == 1);
            cached_.health.hdmi_enabled[i] =
                port.enabled < 0 ? std::nullopt : std::optional(port.enabled == 1);
        }
    }
    cached_.receive_bytes_per_second.reset();
    const auto &a = cached_.diagnostics.audio;
    const auto bytes = a.value[Stat::accepted_bytes];
    if (rate_time_ && now > rate_time_ && a.session == rate_session_ &&
        a.generation == rate_generation_ && cached_.diagnostics.configuration == rate_configuration_ &&
        bytes >= rate_bytes_)
        cached_.receive_bytes_per_second = (bytes - rate_bytes_) * 1000000000 / (now - rate_time_);
    rate_time_ = now;
    rate_bytes_ = bytes;
    rate_session_ = a.session;
    rate_generation_ = a.generation;
    rate_configuration_ = cached_.diagnostics.configuration;
    json_size_ = format_statistics(cached_, json_);
    last_sample_ = now;
}
void
HttpMonitor::respond(Client &client, HttpRequest request) noexcept
{
    client.head = request.head;
    client.body_sent = client.header_sent = 0;
    client.responding = true;
    bool json = request.json;
    if (request.status == 200 && request.hdmi) {
        client.body_size = request.detail ? server_.hdmi_.details(request.detail, client.response)
                                          : server_.hdmi_.events(request.after, client.response);
        client.body = client.response.data();
        if (!client.body_size)
            request.status = request.detail ? 404 : 503;
    } else if (request.status == 200 && request.events) {
        client.body_size = format_events(cached_incidents_, request.after, client.response);
        client.body = client.response.data();
        if (!client.body_size)
            request.status = 503;
    } else if (request.status == 200 && request.json && json_size_) {
        std::memcpy(client.response.data(), json_.data(), json_size_);
        client.body = client.response.data();
        client.body_size = json_size_;
    } else if (request.status == 200 && !request.json) {
        client.body = dashboard_html.data();
        client.body_size = dashboard_html.size();
    } else if (request.status == 204 || request.status == 202) {
        client.body = "";
        client.body_size = 0;
    } else if (request.status == 200)
        request.status = 503;
    if (request.status != 200 && request.status != 204 && request.status != 202) {
        json = false;
        client.body = http_reason(request.status);
        client.body_size = std::strlen(client.body);
    }
    time_t utc = time(nullptr);
    tm t{};
    gmtime_r(&utc, &t);
    constexpr const char *days[]{"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
    constexpr const char *months[]{
        "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    const auto n = std::snprintf(
        client.header.data(),
        client.header.size(),
        "HTTP/1.1 %u %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\nConnection: close\r\n"
        "Cache-Control: no-store\r\nX-Content-Type-Options: nosniff\r\n"
        "Date: %s, %02d %s %04d %02d:%02d:%02d GMT\r\n%s\r\n",
        request.status,
        http_reason(request.status),
        request.status == 200 && !json ? "text/html; charset=utf-8"
        : json                         ? "application/json"
                                       : "text/plain; charset=utf-8",
        client.body_size,
        days[t.tm_wday],
        t.tm_mday,
        months[t.tm_mon],
        t.tm_year + 1900,
        t.tm_hour,
        t.tm_min,
        t.tm_sec,
        request.status == 405 ? "Allow: GET, HEAD\r\n" : "");
    if (n <= 0 || static_cast<std::size_t>(n) >= client.header.size()) {
        close_client(client);
        return;
    }
    client.header_size = static_cast<std::size_t>(n);
}
void
HttpMonitor::run(const std::atomic<bool> &quitting) noexcept
{
    if (listener_ < 0)
        return;
    pthread_setname_np(pthread_self(), "audio-http");
    cpu_set_t cpus;
    CPU_ZERO(&cpus);
    const auto cores = sysconf(_SC_NPROCESSORS_ONLN);
    for (int i = 0; i < cores; ++i)
        if (i < cores - 1 || cores == 1)
            CPU_SET(i, &cpus);
    pthread_setaffinity_np(pthread_self(), sizeof(cpus), &cpus);
    setpriority(PRIO_PROCESS, 0, 10);
    std::uint64_t window = monotonic_ns();
    unsigned accepts = 8;
    std::size_t send_budget = 65536, read_budget = 32768, rotate{};
    while (!quitting.load()) {
        auto now = monotonic_ns();
        if (now - window >= 20000000) {
            window = now;
            accepts = 8;
            send_budget = 65536;
            read_budget = 32768;
        }
        denon_.tick(now);
        denon_control_.tick(now);
        if (now - last_sample_ >= 500000000)
            update_sample(now);
        std::array<pollfd, 12> fds{};
        fds[0] = {wake_, POLLIN, 0};
        fds[1] = {listener_, static_cast<short>(accepts ? POLLIN : 0), 0};
        fds[10] = {denon_.fd(), denon_.events(), 0};
        const auto control_events = denon_control_.events();
        fds[11] = {control_events ? denon_control_.fd() : -1, control_events, 0};
        for (std::size_t i = 0; i < clients_.size(); ++i) {
            auto &c = clients_[i];
            if (c.fd >= 0 && now >= c.deadline)
                close_client(c);
            fds[i + 2] = {c.fd,
                          static_cast<short>(c.responding ? (send_budget ? POLLOUT : 0)
                                                          : (read_budget ? POLLIN : 0)),
                          0};
            // A socket with events=0 can still report HUP; do not repeatedly
            // poll an exhausted budget and busy-spin until the next window.
            if (!fds[i + 2].events)
                fds[i + 2].fd = -1;
        }
        if (!accepts)
            fds[1].fd = -1;
        const auto remain = window + 20000000 > now ? window + 20000000 - now : 0;
        const int timeout = static_cast<int>((remain + 999999) / 1000000);
        if (poll(fds.data(), fds.size(), timeout) < 0 && errno != EINTR)
            break;
        if (quitting.load())
            break;
        if (fds[10].fd >= 0)
            denon_.process(fds[10].revents, monotonic_ns());
        if (fds[11].fd >= 0)
            denon_control_.process(fds[11].revents, monotonic_ns());
        const auto result = denon_control_.take_result();
        if (result != DenonResult::none) {
            for (auto &client : clients_) {
                if (!client.waiting_control)
                    continue;
                client.waiting_control = false;
                const unsigned status = result == DenonResult::success     ? 204
                                        : result == DenonResult::reported  ? 202
                                        : result == DenonResult::mismatch  ? 422
                                        : result == DenonResult::uncertain ? 504
                                                                           : 503;
                respond(client, {status});
            }
            update_sample(monotonic_ns());
        }
        if (fds[0].revents & POLLIN) {
            std::uint64_t value;
            while (read(wake_, &value, sizeof(value)) > 0) {
            }
        }
        if (fds[1].revents & POLLIN) {
            while (accepts) {
                const int fd = accept4(listener_, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
                if (fd < 0)
                    break;
                --accepts;
                auto slot = std::find_if(
                    clients_.begin(), clients_.end(), [](const Client &c) { return c.fd < 0; });
                if (slot == clients_.end()) {
                    close(fd);
                    continue;
                }
                int one = 1, size = 32768;
                setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
                setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &size, sizeof(size));
                setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &size, sizeof(size));
                slot->fd = fd;
                slot->received = 0;
                slot->responding = false;
                slot->finished = false;
                slot->waiting_control = false;
                slot->deadline = monotonic_ns() + 5000000000ULL;
            }
        }
        // Round-robin service prevents a partial reader from monopolizing slots.
        for (std::size_t n = 0; n < clients_.size(); ++n) {
            const auto i = (rotate + n) % clients_.size();
            auto &c = clients_[i];
            if (c.fd < 0 || fds[i + 2].fd != c.fd)
                continue;
            const auto events = fds[i + 2].revents;
            if ((events & (POLLERR | POLLNVAL)) || ((events & POLLHUP) && !(events & POLLIN))) {
                close_client(c);
                continue;
            }
            if (!c.responding && (events & POLLIN) && read_budget) {
                const auto at = c.finished || c.waiting_control ? 0 : c.received;
                const auto capacity = std::min(read_budget, c.request.size() - at);
                const auto received = recv(c.fd, c.request.data() + at, capacity, 0);
                if (received > 0) {
                    read_budget -= static_cast<std::size_t>(received);
                    if (!c.finished && !c.waiting_control) {
                        c.received += static_cast<std::size_t>(received);
                        const auto request = parse_http_request({c.request.data(), c.received});
                        if (request.status && request.control) {
                            const auto now_control = monotonic_ns();
                            const auto &control = denon_control_.status();
                            const bool mode = request.command.action == DenonAction::sound_mode;
                            const bool ready =
                                request.command.action == DenonAction::power ||
                                (mode ? control.mode_available(denon_.status(), now_control)
                                      : control.volume_available(denon_.status(), now_control));
                            const auto accepted =
                                ready ? denon_control_.submit(request.command, now_control)
                                      : DenonResult::unavailable;
                            if (accepted == DenonResult::success) {
                                c.waiting_control = true;
                                c.deadline = now_control + (mode ? 7500000000ULL : 5000000000ULL);
                            } else
                                respond(c, {accepted == DenonResult::busy ? 409U : 503U});
                        } else if (request.status)
                            respond(c, request);
                    }
                } else if (!received || (errno != EAGAIN && errno != EINTR))
                    close_client(c);
            }
            if (c.fd >= 0 && c.responding && (events & POLLOUT) && send_budget) {
                const bool header = c.header_sent < c.header_size;
                const auto at = header ? c.header_sent : c.body_sent;
                const auto size = header ? c.header_size : c.head ? 0 : c.body_size;
                if (at >= size) {
                    finish_response(c);
                    continue;
                }
                const auto count = std::min(size - at, send_budget);
                const auto sent =
                    send(c.fd, (header ? c.header.data() : c.body) + at, count, MSG_NOSIGNAL);
                if (sent > 0) {
                    send_budget -= static_cast<std::size_t>(sent);
                    (header ? c.header_sent : c.body_sent) += static_cast<std::size_t>(sent);
                    if (c.header_sent == c.header_size && (c.head || c.body_sent == c.body_size))
                        finish_response(c);
                } else if (!sent || (errno != EAGAIN && errno != EINTR))
                    close_client(c);
            }
        }
        rotate = (rotate + 1) % clients_.size();
    }
    for (auto &client : clients_)
        close_client(client);
}
} // namespace netaudio::pi
