#pragma once
#include "diagnostics.hpp"
#include "hdmi.hpp"
#include "http_protocol.hpp"
#include <array>
#include <atomic>
#include <cstdint>

namespace netaudio::pi {
class Server;
class HttpMonitor {
    struct Client {
        int fd{-1};
        std::array<char, http_request_limit> request{};
        std::array<char, 512> header{};
        std::array<char, http_json_limit> response{};
        std::size_t received{}, header_size{}, header_sent{}, body_size{}, body_sent{};
        const char *body{};
        std::uint64_t deadline{};
        bool responding{}, head{}, finished{}, waiting_control{};
    };
    Server &server_;
    std::uint16_t port_, audio_port_;
    std::uint64_t started_, last_sample_{}, last_health_{}, rate_time_{}, rate_bytes_{},
        rate_generation_{}, rate_configuration_{}, rate_session_{};
    int listener_{-1}, wake_{-1};
    std::array<Client, 8> clients_{};
    HealthReader health_reader_;
    DenonMonitor denon_;
    DenonControl denon_control_;
    DashboardSample cached_{};
    IncidentHistory cached_incidents_{};
    HdmiSummary cached_hdmi_{};
    std::array<char, http_json_limit> json_{};
    std::size_t json_size_{};
    void update_sample(std::uint64_t) noexcept;
    void respond(Client &, HttpRequest) noexcept;
    void close_client(Client &) noexcept;
    void finish_response(Client &) noexcept;

public:
    HttpMonitor(Server &, std::uint16_t http_port, std::uint16_t audio_port);
    ~HttpMonitor();
    void run(const std::atomic<bool> &quitting) noexcept;
    void wake() noexcept;
};
} // namespace netaudio::pi
