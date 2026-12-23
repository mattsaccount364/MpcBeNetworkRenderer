#include "hdmi.hpp"
#include "http_protocol.hpp"
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <unistd.h>

extern "C" {
std::atomic<int> netaudio_playing{0};
}
extern "C" std::uint64_t netaudio_allocation_count() __attribute__((weak));
extern "C" bool netaudio_guard_active() __attribute__((weak));

using namespace netaudio;
using namespace netaudio::pi;
static void
check(bool value, const char *message)
{
    if (!value) {
        std::fprintf(stderr, "FAIL: %s\n", message);
        std::exit(1);
    }
}
static void
put_file(const std::filesystem::path &path, std::string_view data)
{
    std::filesystem::create_directories(path.parent_path());
    std::ofstream file(path, std::ios::binary);
    file.write(data.data(), static_cast<std::streamsize>(data.size()));
    check(bool(file), "write fixture");
}
int
main()
{
    char temporary[] = "/tmp/mpcna-hdmi-tests-XXXXXX";
    check(mkdtemp(temporary) != nullptr, "temporary directory");
    const std::filesystem::path home(temporary);
    setenv("HOME", temporary, 1);
    const auto drm = (home / "drm").string(), asound = (home / "asound").string(),
               boot = (home / "boot").string();
    put_file(boot, "native-test-boot\n");
    const auto primary = std::filesystem::path(drm) / "card1-HDMI-A-1";
    const auto secondary = std::filesystem::path(drm) / "card1-HDMI-A-2";
    for (const auto &p : {primary, secondary}) {
        put_file(p / "status", p == primary ? "connected\n" : "disconnected\n");
        put_file(p / "enabled", p == primary ? "enabled\n" : "disabled\n");
        put_file(p / "dpms", "On\n");
        put_file(p / "modes", "1920x1080\n");
        put_file(p / "edid", "EDID");
        put_file(p / "connector_id", p == primary ? "35\n" : "44\n");
    }
    put_file(std::filesystem::path(asound) / "vc4hdmi0/eld#0",
             "monitor_name\tDENON<\"test\">\nsad_count\t4\n");
    put_file(std::filesystem::path(asound) / "vc4hdmi1/eld#0", "monitor_name\t\nsad_count\t0\n");
    const HdmiPaths paths{drm.c_str(), asound.c_str(), boot.c_str(), false};
    HdmiContext context;
    context.audio.session = 12;
    context.audio.generation = 3;
    context.audio.value[Stat::state] = static_cast<std::uint64_t>(State::playing);
    context.audio.value[Stat::output_mode] = static_cast<std::uint64_t>(OutputMode::hdmi);
    context.output.port = 0;
    std::array<char, http_json_limit> json{};
    std::uint64_t preserved{}, total{};
    {
        HdmiMonitor monitor(49111, paths);
        monitor.tick(1000000000, context);
        HdmiSummary s;
        monitor.summary(s);
        check(s.current.ports[0].status.value == 1 && s.current.ports[1].status.value == 0,
              "both connector observations");
        check(s.counters[1].disconnects == 0 && s.counters[0].disconnects == 0,
              "startup is a baseline, not a disconnect");
        check(std::string_view(s.current.ports[0].receiver).starts_with("DENON"), "receiver identity");
        put_file(primary / "status", "disconnected\n");
        constexpr char message[] =
            "change@/devices/drm/card1\0SUBSYSTEM=drm\0HOTPLUG=1\0CONNECTOR=35\0SEQNUM=10\0";
        monitor.notification({message, sizeof(message) - 1}, context, 1200000000);
        const auto heap_before = netaudio_allocation_count ? netaudio_allocation_count() : 0;
        netaudio_playing.store(1);
        monitor.tick(1200000000, context);
        netaudio_playing.store(0);
        check(netaudio_guard_active && netaudio_guard_active(),
              "allocation guard loaded for HDMI monitoring");
        check(netaudio_allocation_count() == heap_before,
              "connector monitoring and persistence allocate nothing during playback");
        monitor.summary(s);
        preserved = s.total;
        check(s.counters[0].disconnects == 1 && s.counters[0].hotplugs == 1,
              "notification and confirmed transition tracked separately");
        put_file(primary / "status", "");
        monitor.tick(1400000000, context);
        monitor.summary(s);
        check(s.current.ports[0].status.value == -1 && s.current.ports[0].status.error == ENODATA,
              "empty sysfs read is unknown with errno");
        put_file(primary / "status", "disconnected\n");
        monitor.tick(1600000000, context);
        monitor.summary(s);
        check(s.counters[0].disconnects == 1 && s.counters[0].reconnects == 0,
              "read failure does not invent a cable transition");
        put_file(primary / "status", "connected\n");
        monitor.tick(1800000000, context);
        monitor.tick(3000000000, context);
        monitor.summary(s);
        check(s.counters[0].reconnects == 1, "reconnect tracked");
        const auto size = monitor.details(preserved, json);
        const std::string_view detail(json.data(), size);
        check(size && detail.find("\"after\":{") != detail.npos &&
                  detail.find("\"boot_id\"") != detail.npos,
              "before/event/one-second follow-up and boot provenance retained");
        check(detail.find("\\\"test\\\"") != detail.npos, "raw receiver text safely escaped");
        HdmiTrigger fault;
        fault.kind = HdmiKind::output_fault;
        fault.error = Error::no_hdmi;
        fault.context = context;
        fault.context.output.at = 3100000000;
        fault.context.output.operation = OutputOperation::state;
        fault.context.output.error = Error::no_hdmi;
        fault.context.output.pcm_state = 8; // ALSA DISCONNECTED, without inventing a native errno.
        monitor.trigger(fault, 3200000000);
        monitor.summary(s);
        check(s.counters[0].output_losses == 1, "ALSA device loss counted separately");
        auto n = monitor.details(s.total, json);
        const std::string_view loss(json.data(), n);
        check(loss.find("DISCONNECTED") != loss.npos && loss.find("\"native_error\":0") != loss.npos,
              "state-only error retained without invented errno");
        // Each raw byte can require six JSON bytes; test the fixed response bound.
        put_file(primary / "edid", std::string(3000, '\1'));
        put_file(primary / "modes", std::string(2000, '\2'));
        put_file(std::filesystem::path(asound) / "vc4hdmi0/eld#0", std::string(5000, '\3'));
        monitor.tick(4400000000, context);
        monitor.tick(5500000000, context);
        monitor.summary(s);
        n = monitor.details(s.total, json);
        check(n && std::string_view(json.data(), n).find("\"eld_truncated\":true") !=
                       std::string_view::npos,
              "bounded raw data and worst-case JSON escaping");
        for (unsigned i = 0; i < 140; ++i) {
            fault.context.audio.generation = i + 100;
            monitor.trigger(fault, 6000000000ULL + i * 100000000ULL);
        }
        monitor.summary(s);
        total = s.total;
        check(s.retained == 128 && !monitor.details(1, json), "bounded detailed retention");
        check(monitor.events(UINT64_MAX, json) && monitor.events(0, json),
              "bounded event pagination and maximum cursor");
        check(s.persistence_errors == 0 && s.persistence_available, "journal writes succeeded");
    }
    {
        HdmiMonitor restored(49111, paths);
        HdmiSummary s;
        restored.summary(s);
        check(s.total == total && s.retained == 128 && s.counters[0].disconnects == 1 &&
                  s.counters[0].reconnects == 1,
              "counters and details survive service restart");
        check(restored.details(total, json) > 0, "last original fault survives reload");
        const auto journal = home / ".local/state/mpc-network-audio/diagnostics/49111/hdmi-history.bin";
        check(std::filesystem::file_size(journal) < 9 * 1024 * 1024, "bounded disk size");
    }
    check(parse_http_request("GET /api/v1/hdmi/events?after=42 HTTP/1.0\r\n\r\n").hdmi,
          "HDMI event route");
    {
        const auto journal = home / ".local/state/mpc-network-audio/diagnostics/49111/hdmi-history.bin";
        std::fstream file(journal, std::ios::binary | std::ios::in | std::ios::out);
        file.seekp(static_cast<std::streamoff>(std::filesystem::file_size(journal) - 65536 + 20));
        file.put('\xff');
        file.close();
        HdmiMonitor damaged(49111, paths);
        HdmiSummary s;
        damaged.summary(s);
        check(s.invalid_records == 1 && s.retained == 127,
              "damaged journal record rejected without losing healthy history");
    }
    check(parse_http_request("HEAD /api/v1/hdmi/events/42 HTTP/1.0\r\n\r\n").detail == 42,
          "HDMI detail route");
    check(parse_http_request("GET /api/v1/hdmi/events/0 HTTP/1.0\r\n\r\n").status == 400,
          "zero incident ID rejected");
    check(parse_http_request("GET /api/v1/hdmi/events?after=-1 HTTP/1.0\r\n\r\n").status == 400,
          "invalid HDMI cursor rejected");
    std::filesystem::remove_all(home);
    std::puts(
        "HDMI observations, errors, bounded evidence, follow-ups, persistence and HTTP routes passed");
}
