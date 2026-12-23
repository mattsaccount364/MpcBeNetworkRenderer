// clang-format off: DirectShow/Windows headers require this include order.
#include "diagnostics.hpp"
#include "http_protocol.hpp"
#include <array>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <thread>
#include <string>
#include <utility>
// clang-format on
using namespace netaudio;
using namespace netaudio::pi;
static void
check(bool ok, const char *label)
{
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", label);
        std::exit(1);
    }
}
int
main(int argc, char **)
{
    struct Pair {
        std::uint64_t a{}, inverse{};
    };
    AtomicSnapshot<Pair> concurrent;
    std::atomic<bool> finished{};
    std::thread writer([&] {
        for (std::uint64_t i = 1; i <= 100000; ++i)
            concurrent.publish({i, ~i});
        finished.store(true);
    });
    do {
        Pair value;
        if (concurrent.read(value) && value.a)
            check(value.inverse == ~value.a, "snapshot never tears across words");
    } while (!finished.load());
    writer.join();
    check(parse_http_request("GET / HTTP/1.1\r\nHost: pi\r\n\r\n").status == 200, "dashboard GET");
    auto request = parse_http_request("HEAD /api/v1/stats HTTP/1.0\r\n\r\n");
    check(request.status == 200 && request.head && request.json, "JSON HEAD HTTP/1.0");
    check(parse_http_request("GET / HTTP/1.1\r\nHost:").status == 0, "partial request");
    check(parse_http_request(std::string(http_request_limit, 'x')).status == 431, "bounded request");
    check(parse_http_request("POST / HTTP/1.1\r\nHost: pi\r\n\r\n").status == 405, "read only");
    const auto post = [](std::string_view body, std::string_view origin = "http://pi") {
        return "POST /api/v1/receiver/control HTTP/1.1\r\nHost: pi\r\nOrigin: " + std::string(origin) +
               "\r\nContent-Type: application/json\r\nContent-Length: " + std::to_string(body.size()) +
               "\r\n\r\n" + std::string(body);
    };
    auto volume = parse_http_request(post("{\"set_db\":-30}"));
    check(volume.status == 200 && volume.control && volume.command.action == DenonAction::set_volume &&
              volume.command.value == -30,
          "same-origin integer volume command");
    volume = parse_http_request(post("{\"step_db\":5}"));
    check(volume.control && volume.command.action == DenonAction::adjust_volume &&
              volume.command.value == 5,
          "relative volume command");
    volume = parse_http_request(post("{\"mute\":true}"));
    check(volume.control && volume.command.action == DenonAction::mute && volume.command.value == 1,
          "mute command");
    for (auto [body, target] : {std::pair{"{\"power\":true}", 1}, std::pair{"{\"power\":false}", 0}}) {
        const auto power = parse_http_request(post(body));
        check(power.status == 200 && power.control && power.command.action == DenonAction::power &&
                  power.command.value == target,
              "main-zone power command");
    }
    for (std::size_t i = 0; i < std::size(sound_modes); ++i) {
        const auto mode =
            parse_http_request(post("{\"sound_mode\":\"" + std::string(sound_modes[i].key) + "\"}"));
        check(mode.status == 200 && mode.control && mode.command.action == DenonAction::sound_mode &&
                  mode.command.value == static_cast<int>(i),
              "allowlisted sound mode");
    }
    for (const auto invalid : {R"({"sound_mode":""})",
                               R"({"sound_mode":"MSSTEREO"})",
                               R"({"sound_mode":"auto","power":true})",
                               R"({"sound_mode":0})",
                               R"({"sound_mode":"stereo\rZMOFF"})"})
        check(parse_http_request(post(invalid)).status == 400, "reject arbitrary sound commands");
    check(parse_http_request(post(R"({"sound_mode":"stereo"})", "http://other")).status == 403,
          "reject cross-origin mode command");
    check(parse_http_request(post("{\"set_db\":-80}")).status == 400 &&
              parse_http_request(post("{\"set_db\":19}")).status == 400 &&
              parse_http_request(post("{\"set_db\":1.5}")).status == 400 &&
              parse_http_request(post("{\"step_db\":2}")).status == 400 &&
              parse_http_request(post("{\"mute\":true,\"mute\":false}")).status == 400 &&
              parse_http_request(post("{\"power\":1}")).status == 400 &&
              parse_http_request(post("{\"power\":true,\"zone\":2}")).status == 400,
          "reject invalid control values");
    check(parse_http_request(post("{\"power\":false}", "http://other")).status == 403,
          "reject cross-origin control");
    auto partial = post("{\"mute\":true}");
    partial.pop_back();
    check(parse_http_request(partial).status == 0, "fragmented control body waits for completion");
    check(
        parse_http_request("POST /api/v1/receiver/control HTTP/1.1\r\nHost: pi\r\n"
                           "Origin: http://pi\r\nContent-Type: text/plain\r\nContent-Length: 1\r\n\r\nx")
                .status == 400,
        "reject simple content type");
    check(parse_http_request("GET / HTTP/1.1\r\n\r\n").status == 400, "required host");
    check(
        parse_http_request("GET / HTTP/1.1\r\nHost: pi\r\nTransfer-Encoding: chunked\r\n\r\n").status ==
            400,
        "no request bodies");
    check(parse_http_request("GET / HTTP/1.1\r\nHost: pi\r\nContent-Length: 1\r\n\r\nx").status == 400,
          "no content body");
    check(parse_http_request("GET /nope HTTP/1.1\r\nHost: pi\r\n\r\n").status == 404,
          "no filesystem serving");
    check(parse_http_request("GET / HTTP/9.9\r\nHost: pi\r\n\r\n").status == 505, "version validation");
    DashboardSample s;
    s.now = 4000000000;
    s.started = 1000000000;
    auto &d = s.diagnostics;
    d.format_known = true;
    d.format = {Encoding::truehd, 192000, 8, 16, 16, 0x63f, 48000};
    d.audio.session = d.audio.generation = std::numeric_limits<std::uint64_t>::max();
    d.audio.value[Stat::pi_nanoseconds] = s.now;
    d.audio.value[Stat::movie_pts] = static_cast<std::uint64_t>(std::int64_t(-123));
    d.audio.value[Stat::queue_bytes] = 3072000 * 12;
    d.audio.value[Stat::capacity_bytes] = payload_capacity;
    d.audio.value[Stat::input_crc] = 0xfedcba9876543210ULL;
    d.audio.value[Stat::ppm] = static_cast<std::uint64_t>(std::int64_t(-350));
    std::array<char, http_json_limit> json{};
    auto n = format_statistics(s, json);
    check(n > 0, "statistics fits bounded buffer");
    const std::string_view output(json.data(), n);
    check(output.find("\"session\":\"18446744073709551615\"") != output.npos, "lossless 64-bit JSON");
    check(output.find("\"movie_pts_100ns\":\"-123\"") != output.npos, "signed media timestamp");
    check(output.find("\"injected_drift_ppm\":-350") != output.npos, "signed test drift");
    check(output.find("\"input_crc\":\"fedcba9876543210\"") != output.npos, "hexadecimal CRC");
    check(output.find("\"heap_events\":null") != output.npos, "uninstrumented is not zero events");
    check(output.find("\"crc_match\":null") != output.npos, "no early CRC comparison");
    check(output.find("\"read_ahead_seconds\":12.000") != output.npos,
          "carrier read-ahead above ten seconds");
    check(output.find("\"capacity_bytes\":\"536870912\"") != output.npos,
          "full payload capacity advertised");
    check(output.find("\"capacity_seconds\":174.762") != output.npos,
          "carrier capacity derived from allocation and format");
    d.playback.active_mode = OutputMode::headless;
    d.playback.last.valid = d.playback.last.ended = d.playback.last.balanced = true;
    d.playback.last.mode = OutputMode::headless;
    d.playback.last.accepted = 100;
    d.playback.last.consumed = 60;
    d.playback.last.discarded = 40;
    d.codec = {d.audio.generation, 2, 0, Codec::truehd, true, false};
    for (unsigned i = 0; i < 20; ++i) {
        d.attempts.add(
            {s.now, d.audio.session, d.audio.generation, Stage::probe, Error::unsupported, d.format});
        d.playback.faults.add(
            {s.now, d.audio.session, d.audio.generation, Stage::playback, Error::underrun, d.format});
    }
    n = format_statistics(s, json);
    const std::string_view extended(json.data(), n);
    check(n > 0, "full bounded event histories and report fit JSON buffer");
    check(extended.find("\"output_mode\":\"headless\"") != extended.npos, "headless mode is explicit");
    check(extended.find("\"atmos\":true") != extended.npos, "Atmos requires encoded header evidence");
    check(extended.find("\"rejected\":\"20\"") != extended.npos,
          "rejections outlive bounded event history");
    check(extended.find("\"last_rejection\":{") != extended.npos, "last rejection retained separately");
    d.codec.codec = Codec::dtshd_ma;
    d.codec.atmos = false;
    d.codec.dtsx = d.codec.dtsx_imax = true;
    d.codec.sample_rate = 48000;
    d.codec.rate_is_maximum = true;
    d.codec.channels = 8;
    d.codec.speakers = 0x63f;
    d.codec.bit_depth = 24;
    s.hdmi_dtshd_capable = true;
    n = format_statistics(s, json);
    const std::string_view metadata(json.data(), n);
    check(metadata.find("\"dtsx\":true,\"dtsx_imax\":true") != metadata.npos,
          "DTS:X and IMAX are serialized");
    check(metadata.find("\"sample_rate_hz\":48000") != metadata.npos &&
              metadata.find("\"sample_rate_kind\":\"maximum\"") != metadata.npos,
          "descriptor rate is labelled maximum");
    check(metadata.find(
              "\"speaker_positions\":[\"FL\",\"FR\",\"FC\",\"LFE\",\"BL\",\"BR\",\"SL\",\"SR\"]") !=
              metadata.npos,
          "coded speaker layout serialized separately from carrier");
    check(metadata.find("\"hdmi_dtshd_capable\":true") != metadata.npos,
          "configured DTS-HD capability visible");
    ++d.codec.generation;
    n = format_statistics(s, json);
    const std::string_view stale_codec(json.data(), n);
    check(stale_codec.find("\"dtsx\":null") != stale_codec.npos &&
              stale_codec.find("\"speaker_positions\":null") != stale_codec.npos &&
              stale_codec.find("\"sample_rate_hz\":null") != stale_codec.npos,
          "stale generation cannot leak stream metadata");
    ReceiverStatus receiver;
    receiver.state = ReceiverState::ready;
    receiver.power_on = receiver.speakers_known = true;
    receiver.audio_requested = receiver.sampled = s.now;
    receiver.sample_rate = 48000;
    std::strcpy(receiver.input, "SAT/CBL");
    std::strcpy(receiver.input_format, "DTS:X");
    std::strcpy(receiver.sound_mode, "DTS:X");
    receiver.speakers[0] = {"SW", 2};
    receiver.speakers[1] = {"FL", 2};
    receiver.speakers[2] = {"SBL", 1};
    receiver.speaker_count = 3;
    s.receiver = &receiver;
    DenonControlStatus control;
    control.connected = true;
    control.volume_half = 101;
    control.mute = 1;
    control.power = 1;
    control.volume_at = control.mute_at = control.power_at = s.now;
    s.receiver_control = &control;
    s.denon = {"192.168.1.9", 8080, 2};
    n = format_statistics(s, json);
    const std::string_view avr(json.data(), n);
    check(avr.find("\"configured_speakers\":[\"SW\",\"FL\",\"SBL\"]") != avr.npos &&
              avr.find("\"active_speakers\":[\"SW\",\"FL\"]") != avr.npos,
          "receiver active outputs differ from configured speakers");
    check(avr.find("\"physical_subwoofers\":2,\"subwoofer_count_source\":\"configuration\"") != avr.npos,
          "two physical subs are configuration, not inferred from shared SW");
    check(avr.find("\"control_available\":true,\"volume_absolute_half\":101,\"muted\":true") != avr.npos,
          "fresh half-step volume and mute state");
    check(avr.find("\"power_control_available\":true,\"main_zone_power\":\"on\"") != avr.npos,
          "confirmed main-zone power");
    check(avr.find("\"sound_mode\":\"DTS:X\",\"sound_mode_key\":null,\"mode_control_available\":true") !=
              avr.npos,
          "native decoder is not a selected upmixer");
    control.mute_at = 0;
    std::strcpy(control.sound_mode, "DOLBY AUDIO-DSUR");
    control.mode_at = ++s.now;
    receiver.sampled = ++s.now; // The old speaker poll ended after the mode event.
    n = format_statistics(s, json);
    check(std::string_view(json.data(), n)
                  .find("\"sound_mode\":\"DOLBY "
                        "AUDIO-DSUR\",\"sound_mode_key\":\"dolby_surround\",\"mode_control_available\":"
                        "true") != avr.npos,
          "newer mode event wins independently of volume availability");
    control.mute_at = s.now;
    receiver.audio_requested = receiver.sampled = ++s.now;
    n = format_statistics(s, json);
    check(std::string_view(json.data(), n).find("\"sound_mode\":\"DTS:X\"") != avr.npos,
          "newer status poll supersedes a Telnet event");
    control.power = 0;
    n = format_statistics(s, json);
    check(std::string_view(json.data(), n)
                  .find("\"power_control_available\":true,\"main_zone_power\":\"off\","
                        "\"control_available\":false") != std::string_view::npos,
          "power control remains available with the main zone off");
    control.power = 1;
    receiver.state = ReceiverState::unavailable;
    n = format_statistics(s, json);
    check(std::string_view(json.data(), n)
                  .find("\"control_available\":false,\"volume_absolute_half\":null,\"muted\":null") !=
              std::string_view::npos,
          "receiver failure makes retained data explicitly stale");
    check(std::string_view(json.data(), n)
                  .find("\"power_control_available\":true,\"main_zone_power\":\"on\"") !=
              std::string_view::npos,
          "power control is independent of AppCommand polling");
    control.connected = false;
    n = format_statistics(s, json);
    check(std::string_view(json.data(), n)
                  .find("\"power_control_available\":false,\"main_zone_power\":null") !=
              std::string_view::npos,
          "disconnection clears live power state");
    check(format_statistics(s, std::span(json).first(20)) == 0, "no truncated JSON");
    check(parse_http_request("GET /api/v1/events?after=18446744073709551615 HTTP/1.0\r\n\r\n").after ==
              std::numeric_limits<std::uint64_t>::max(),
          "lossless event cursor");
    check(parse_http_request("GET /api/v1/events?after=-1 HTTP/1.0\r\n\r\n").status == 400,
          "invalid event cursor");
    IncidentHistory incidents;
    Incident event;
    event.cause = Cause::command_failed;
    event.native_error = std::numeric_limits<std::int64_t>::min();
    event.at = event.utc_ms = event.session = event.generation = event.connection = event.accepted =
        event.consumed = event.queued = event.pending = event.movie_pts = event.detail =
            std::numeric_limits<std::uint64_t>::max();
    event.state = static_cast<std::uint64_t>(State::waiting_output);
    for (unsigned i = 0; i < 300; ++i)
        incidents.add(event);
    auto event_size = format_events(incidents, 0, json);
    check(event_size > 0, "worst-case event page fits fixed buffer");
    check(std::string_view(json.data(), event_size).find("\"truncated\":true") != std::string_view::npos,
          "overwritten incident history identified");
    check(format_events(incidents, std::numeric_limits<std::uint64_t>::max(), json) > 0,
          "event cursor cannot overflow");
    n = format_statistics(s, json);
    if (argc > 1) {
        std::fwrite(json.data(), 1, n, stdout);
        return 0;
    }
    HealthReader health;
    auto system = health.sample(s.now);
    check(system.rss_bytes && *system.rss_bytes > 0 && system.locked_bytes, "process memory health");
    std::puts("dashboard parser, precision, bounds and health tests passed");
}
