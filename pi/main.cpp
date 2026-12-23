// clang-format off: DirectShow/Windows headers require this include order.
#include "server.hpp"
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <charconv>
#include <signal.h>
#include "build_identity.h"
// clang-format on

static std::atomic<netaudio::pi::Server *> active_server{};
static_assert(std::atomic<netaudio::pi::Server *>::is_always_lock_free);
static void
on_signal(int)
{
    const int saved = errno;
    if (auto *server = active_server.load(std::memory_order_relaxed))
        server->quit();
    errno = saved;
}
int
main(int argc, char **argv)
{
    if (argc == 2 && !std::strcmp(argv[1], "--version")) {
        std::printf("MPC Network Audio %s\nRelease: %s\nRevision: %s\nSource SHA256: %s\n",
                    MPCNA_VERSION,
                    MPCNA_RELEASE_ID,
                    MPCNA_REVISION,
                    MPCNA_SOURCE_SHA256);
        return 0;
    }
    netaudio::pi::Options options;
    for (int i = 1; i < argc; ++i) {
        if (!std::strcmp(argv[i], "--relaxed"))
            options.relaxed = true;
        else if (!std::strcmp(argv[i], "--hdmi-dtshd-capable"))
            options.hdmi_dtshd_capable = true;
        else if (!std::strcmp(argv[i], "--denon-host") && i + 1 < argc)
            options.denon.host = argv[++i];
        else if ((!std::strcmp(argv[i], "--denon-port") ||
                  !std::strcmp(argv[i], "--denon-control-port") ||
                  !std::strcmp(argv[i], "--denon-subwoofers")) &&
                 i + 1 < argc) {
            const bool control_port = !std::strcmp(argv[i], "--denon-control-port");
            const bool port = control_port || !std::strcmp(argv[i], "--denon-port");
            const char *value = argv[++i];
            unsigned parsed{};
            const auto r = std::from_chars(value, value + std::strlen(value), parsed);
            if (r.ec != std::errc{} || r.ptr != value + std::strlen(value) ||
                (port ? (!parsed || parsed > 65535) : parsed > 4)) {
                std::fputs("Invalid Denon port (1..65535) or subwoofer count (0..4)\n", stderr);
                return 2;
            }
            if (control_port)
                options.denon.control_port = static_cast<std::uint16_t>(parsed);
            else if (port)
                options.denon.port = static_cast<std::uint16_t>(parsed);
            else
                options.denon.physical_subwoofers = parsed;
        } else if (!std::strcmp(argv[i], "--verify-fault") && i + 1 < argc) {
            const auto *fault = argv[++i];
            if (!std::strcmp(fault, "eagain"))
                options.fault = netaudio::pi::VerifyFault::again;
            else if (!std::strcmp(fault, "eintr"))
                options.fault = netaudio::pi::VerifyFault::interrupted;
            else if (!std::strcmp(fault, "suspend"))
                options.fault = netaudio::pi::VerifyFault::suspended;
            else if (!std::strcmp(fault, "xrun"))
                options.fault = netaudio::pi::VerifyFault::xrun;
            else if (!std::strcmp(fault, "disconnect"))
                options.fault = netaudio::pi::VerifyFault::disconnected;
            else {
                std::fputs("Invalid verification fault\n", stderr);
                return 2;
            }
        } else if (!std::strcmp(argv[i], "--port") && i + 1 < argc)
            options.port = static_cast<std::uint16_t>(std::strtoul(argv[++i], nullptr, 10));
        else if (!std::strcmp(argv[i], "--http-port") && i + 1 < argc) {
            const char *value = argv[++i];
            unsigned port{};
            const auto r = std::from_chars(value, value + std::strlen(value), port);
            if (r.ec != std::errc{} || *r.ptr != '\0' || port > 65535) {
                std::fputs("Invalid --http-port (expected 0..65535)\n", stderr);
                return 2;
            }
            options.http_port = static_cast<std::uint16_t>(port);
        } else if (!std::strcmp(argv[i], "--verify-ppm") && i + 1 < argc)
            options.ppm = std::atoi(argv[++i]);
        else if (!std::strcmp(argv[i], "--partial-write") && i + 1 < argc)
            options.partial = static_cast<std::uint32_t>(std::strtoul(argv[++i], nullptr, 10));
        else if (!std::strcmp(argv[i], "--log") && i + 1 < argc)
            options.log_path = argv[++i];
        else {
            std::fprintf(
                stderr,
                "Usage: mpc-network-audio [--port 48200] [--log FILE] [--relaxed] "
                "[--http-port 80|0] [--hdmi-dtshd-capable] [--verify-ppm N] [--partial-write FRAMES] "
                "[--denon-host IPV4] [--denon-port 8080] [--denon-control-port 23] "
                "[--denon-subwoofers 0..4] "
                "[--verify-fault eagain|eintr|suspend|xrun|disconnect]\n");
            return 2;
        }
    }
    if (!netaudio::pi::valid_denon_host(options.denon.host)) {
        std::fputs("--denon-host must be a unicast IPv4 address (or empty to disable)\n", stderr);
        return 2;
    }
    if (options.http_port && options.http_port == options.port) {
        std::fputs("Audio and HTTP ports must differ\n", stderr);
        return 2;
    }
    signal(SIGPIPE, SIG_IGN);
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    auto server = std::make_unique<netaudio::pi::Server>(options);
    active_server.store(server.get());
    const int result = server->run();
    active_server.store(nullptr);
    return result;
}
