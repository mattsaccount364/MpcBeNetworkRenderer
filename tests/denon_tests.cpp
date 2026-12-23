#include "denon.hpp"
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <string>

extern "C" {
std::atomic<int> netaudio_playing{0};
}
extern "C" std::uint64_t netaudio_allocation_count() __attribute__((weak));
extern "C" bool netaudio_guard_active() __attribute__((weak));
using namespace netaudio::pi;
static void
check(bool value, const char *message)
{
    if (!value) {
        std::fprintf(stderr, "FAIL: %s\n", message);
        std::exit(1);
    }
}
constexpr std::string_view basic = R"(<?xml version="1.0" encoding="utf-8"?><rx>
<cmd><zone1>ON</zone1><zone2>OFF</zone2></cmd>
<cmd><zone1><source>SAT/CBL</source></zone1></cmd>
<cmd><surround>DTS:X </surround></cmd></rx>)";
constexpr std::string_view audio =
    R"(<?xml version="1.0" encoding="utf-8"?><rx><cmd><name>GetAudioInfo</name><list>
<param name="inputmode" control="1">HDMI</param><param name="output" control="1">Speaker</param>
<param name="signal" control="1">DTS:X </param><param name="sound" control="1">DTS:X</param>
<param name="fs" control="1">48 kHz</param></list></cmd></rx>)";
constexpr std::string_view speakers =
    R"(<?xml version="1.0" encoding="utf-8"?><rx><cmd><name>GetActiveSpeaker</name><list>
<param name="activespa1" control="0"></param><param name="activespb1" control="2">SW</param>
<param name="activespb2" control="2">FL</param><param name="activespc2" control="2">C</param>
<param name="activespd2" control="2">FR</param><param name="activespa3" control="2">TML</param>
<param name="activespb3" control="2">SL</param><param name="activespd3" control="2">SR</param>
<param name="activespe3" control="2">TMR</param><param name="activespb4" control="1">SBL</param>
</list></cmd></rx>)";
int
main()
{
    for (auto [report, key] : {std::pair{"AUTO", "auto"},
                               std::pair{"Stereo", "stereo"},
                               std::pair{"MULTI CH STEREO", "multi_ch_stereo"},
                               std::pair{"MCH STEREO", "multi_ch_stereo"},
                               std::pair{"Dolby Audio - Dolby Surround", "dolby_surround"},
                               std::pair{"DOLBY AUDIO-DD+DSUR", "dolby_surround"},
                               std::pair{"DOLBY AUDIO-DSUR", "dolby_surround"},
                               std::pair{"DTS Neural:X", "neural_x"},
                               std::pair{"DTS-HD MSTR+NEURAL:X", "neural_x"},
                               std::pair{"Auro-2D Surround", "auro_2d"},
                               std::pair{"AURO2DSURR", "auro_2d"},
                               std::pair{"DTS SURROUND", ""},
                               std::pair{"DOLBY AUDIO-DD", ""},
                               std::pair{"DTS:X", ""},
                               std::pair{"Dolby Atmos", ""},
                               std::pair{"Unknown", ""}}) {
        check(std::string_view(sound_mode_key(report)) == key, "match actual Denon sound modes");
    }
    check(valid_denon_host(nullptr) && valid_denon_host("") && valid_denon_host("192.168.1.9") &&
              valid_denon_host("127.0.0.1"),
          "explicit disabled and numeric receiver hosts");
    for (const auto bad : {"192.168.1.999",
                           "receiver.local",
                           "0.0.0.0",
                           "239.0.0.1",
                           "255.255.255.255",
                           "192.168.1.9/path"})
        check(!valid_denon_host(bad), "reject invalid receiver host");
    ReceiverStatus status;
    check(parse_denon_xml(DenonQuery::basic, basic, status) && status.power_on &&
              std::string_view(status.input) == "SAT/CBL",
          "basic read-only receiver state");
    check(parse_denon_xml(DenonQuery::audio, audio, status) && status.sample_rate == 48000 &&
              std::string_view(status.input_format) == "DTS:X",
          "padded DTS:X format and sample rate");
    check(parse_denon_xml(DenonQuery::speakers, speakers, status) && status.speakers_known &&
              status.speaker_count == 9 && status.speakers[0].control == 2 &&
              status.speakers[8].control == 1,
          "active speakers distinct from configured inactive speakers");
    const auto fortyfour = std::string(audio).replace(audio.find("48 kHz"), 6, "44.1 kHz");
    status = {};
    check(parse_denon_xml(DenonQuery::audio, fortyfour, status) && status.sample_rate == 44100,
          "fractional kHz without locale or allocation");
    const auto escaped = std::string(audio).replace(audio.find("DTS:X "), 6, "DTS&amp;X");
    status = {};
    check(parse_denon_xml(DenonQuery::audio, escaped, status) &&
              std::string_view(status.input_format) == "DTS&X",
          "bounded XML entity decoding");
    for (std::size_t n = 0; n < speakers.size(); ++n) {
        status = {};
        check(!parse_denon_xml(DenonQuery::speakers, speakers.substr(0, n), status),
              "every truncated speaker reply is rejected");
    }
    for (const auto bad : {"<?xml version=\"1.0\"?><rx></rx>",
                           "<!DOCTYPE rx><rx></rx>",
                           "<?xml version=\"1.0\"?><rx><error>NG</error></rx>"}) {
        status = {};
        check(!parse_denon_xml(DenonQuery::basic, bad, status),
              "empty/error replies are not fresh status");
    }
    for (const auto replacement : {"3", "-1", "x"}) {
        auto invalid = std::string(speakers);
        invalid.replace(invalid.find("control=\"2\"") + 9, 1, replacement);
        status = {};
        check(!parse_denon_xml(DenonQuery::speakers, invalid, status),
              "unknown control values are not guessed");
    }
    auto duplicate = std::string(speakers);
    duplicate.replace(duplicate.find(">C</param>"), 10, ">FL</param>");
    status = {};
    check(!parse_denon_xml(DenonQuery::speakers, duplicate, status), "duplicate speaker codes rejected");
    const auto before = netaudio_allocation_count ? netaudio_allocation_count() : 0;
    netaudio_playing.store(1);
    bool ok = true;
    for (unsigned i = 0; i < 100; ++i) {
        status = {};
        ok &= parse_denon_xml(DenonQuery::basic, basic, status);
        ok &= parse_denon_xml(DenonQuery::audio, audio, status);
        ok &= parse_denon_xml(DenonQuery::speakers, speakers, status);
    }
    netaudio_playing.store(0);
    check(ok && netaudio_guard_active && netaudio_guard_active(), "guarded read-only status parser");
    check(netaudio_allocation_count() == before, "receiver parsing allocates and frees nothing");
    std::puts(
        "Denon status XML: active/configured speakers, framing, names, bounds and allocation passed");
}
