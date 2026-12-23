#include "diagnostics.hpp"
#include "build_identity.h"
#include "hdmi.hpp"
#include "json.hpp"
#include "speakers.hpp"
#include <algorithm>
#include <charconv>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <unistd.h>

namespace netaudio::pi {
namespace {
std::string_view
read_text(int fd, std::span<char> buffer) noexcept
{
    if (fd < 0 || lseek(fd, 0, SEEK_SET) < 0)
        return {};
    const auto n = read(fd, buffer.data(), buffer.size());
    return n > 0 ? std::string_view(buffer.data(), static_cast<std::size_t>(n)) : std::string_view{};
}
std::string_view
token(std::string_view &v) noexcept
{
    const auto start = v.find_first_not_of(" \t\r\n");
    if (start == v.npos) {
        v = {};
        return {};
    }
    v.remove_prefix(start);
    const auto end = v.find_first_of(" \t\r\n");
    const auto t = v.substr(0, end);
    v = end == v.npos ? std::string_view{} : v.substr(end);
    return t;
}
std::optional<std::uint64_t>
number(std::string_view v) noexcept
{
    std::uint64_t n{};
    const auto r = std::from_chars(v.data(), v.data() + v.size(), n);
    return r.ec == std::errc{} && r.ptr == v.data() + v.size() ? std::optional(n) : std::nullopt;
}
std::optional<std::uint64_t>
kib_field(std::string_view text, std::string_view name) noexcept
{
    const auto at = text.find(name);
    if (at == text.npos || (at && text[at - 1] != '\n'))
        return {};
    auto v = text.substr(at + name.size());
    auto n = number(token(v));
    return n ? std::optional(*n * 1024) : std::nullopt;
}
} // namespace
HealthReader::HealthReader()
{
    files_.fill(-1);
    const char *paths[]{"/proc/stat",
                        "/proc/self/stat",
                        "/proc/self/status",
                        "/proc/meminfo",
                        "/sys/class/thermal/thermal_zone0/temp"};
    for (std::size_t i = 0; i < 5; ++i)
        files_[i] = open(paths[i], O_RDONLY | O_CLOEXEC);
    for (unsigned port = 0; port < 2; ++port)
        for (unsigned card = 0; card < 4; ++card) {
            char path[128];
            std::snprintf(path, sizeof(path), "/sys/class/drm/card%u-HDMI-A-%u/status", card, port + 1);
            const auto fd = open(path, O_RDONLY | O_CLOEXEC);
            if (fd < 0)
                continue;
            files_[5 + port * 2] = fd;
            std::snprintf(path, sizeof(path), "/sys/class/drm/card%u-HDMI-A-%u/enabled", card, port + 1);
            files_[6 + port * 2] = open(path, O_RDONLY | O_CLOEXEC);
            break;
        }
    ticks_per_second_ = sysconf(_SC_CLK_TCK);
}
HealthReader::~HealthReader()
{
    for (int fd : files_)
        if (fd >= 0)
            close(fd);
}
SystemHealth
HealthReader::sample(std::uint64_t now) noexcept
{
    SystemHealth result;
    std::array<char, 16384> buffer{};
    auto v = read_text(files_[0], buffer);
    const auto cpu_line = v.substr(0, v.find('\n'));
    v = cpu_line;
    bool cpu_valid = token(v) == "cpu";
    std::uint64_t total{}, idle{};
    for (unsigned i = 0; i < 8; ++i) {
        auto n = number(token(v));
        cpu_valid &= n.has_value();
        total += n.value_or(0);
        if (i == 3 || i == 4)
            idle += n.value_or(0);
    }
    if (cpu_valid && previous_total_ && total > previous_total_ && idle >= previous_idle_) {
        const auto delta = total - previous_total_, inactive = std::min(delta, idle - previous_idle_);
        result.system_cpu_milli_percent = (delta - inactive) * 100000 / delta;
    }
    if (cpu_valid) {
        previous_total_ = total;
        previous_idle_ = idle;
    }
    v = read_text(files_[1], buffer);
    const auto comm_end = v.rfind(')');
    if (comm_end != v.npos) {
        v.remove_prefix(comm_end + 1);
        std::optional<std::uint64_t> user, system;
        for (unsigned i = 0; i <= 12; ++i) {
            auto t = token(v);
            if (i == 11)
                user = number(t);
            if (i == 12)
                system = number(t);
        }
        if (user && system && ticks_per_second_ > 0) {
            const auto ticks = *user + *system;
            if (previous_time_ && now > previous_time_ && ticks >= previous_ticks_)
                result.process_cpu_milli_percent =
                    (ticks - previous_ticks_) * 100000000000000ULL /
                    (std::uint64_t(ticks_per_second_) * (now - previous_time_));
            previous_time_ = now;
            previous_ticks_ = ticks;
        }
    }
    v = read_text(files_[2], buffer);
    result.rss_bytes = kib_field(v, "VmRSS:");
    result.locked_bytes = kib_field(v, "VmLck:");
    result.available_bytes = kib_field(read_text(files_[3], buffer), "MemAvailable:");
    v = read_text(files_[4], buffer);
    const auto temp = number(token(v));
    if (temp && *temp < 200000)
        result.temperature_millicelsius = static_cast<std::int32_t>(*temp);
    for (std::size_t port = 0; port < 2; ++port) {
        v = read_text(files_[5 + port * 2], buffer);
        if (v.starts_with("connected"))
            result.hdmi_connected[port] = true;
        else if (v.starts_with("disconnected"))
            result.hdmi_connected[port] = false;
        v = read_text(files_[6 + port * 2], buffer);
        if (v.starts_with("enabled"))
            result.hdmi_enabled[port] = true;
        else if (v.starts_with("disabled"))
            result.hdmi_enabled[port] = false;
    }
    return result;
}
const char *
state_name(State state) noexcept
{
    switch (state) {
        case State::idle:
            return "idle";
        case State::preparing:
            return "preparing";
        case State::primed:
            return "primed";
        case State::playing:
            return "playing";
        case State::pausing:
            return "pausing";
        case State::paused:
            return "paused";
        case State::seeking:
            return "seeking";
        case State::draining:
            return "draining";
        case State::error:
            return "error";
        case State::buffering:
            return "buffering";
        case State::waiting_output:
            return "waiting for output";
    }
    return "unknown";
}
const char *
encoding_name(Encoding e) noexcept
{
    switch (e) {
        case Encoding::pcm_s16:
            return "PCM S16";
        case Encoding::pcm_s24:
            return "PCM S24";
        case Encoding::pcm_s32:
            return "PCM S32";
        case Encoding::pcm_f32:
            return "PCM float32";
        case Encoding::ac3_dts:
            return "AC3/DTS IEC61937";
        case Encoding::eac3:
            return "EAC3 IEC61937";
        case Encoding::truehd:
            return "TrueHD IEC61937";
        case Encoding::dtshd:
            return "DTS-HD IEC61937";
    }
    return "unknown";
}
std::size_t
format_statistics(const DashboardSample &sample, std::span<char> buffer) noexcept
{
    Json j(buffer);
    const auto &d = sample.diagnostics;
    const auto &s = d.audio.value;
    const auto &f = d.format;
    auto count = [&](const char *name, std::uint64_t v) {
        j.quoted(name);
        j.text(":");
        j.counter(v);
    };
    auto stat = [&](const char *name, Stat field) { count(name, s[field]); };
    const bool timestamp = s[Stat::pi_nanoseconds] && sample.now >= s[Stat::pi_nanoseconds];
    const auto age = timestamp ? sample.now - s[Stat::pi_nanoseconds] : 0;
    const bool stale = !timestamp || age > 1500000000ULL;
    j.text("{\"api_version\":1,\"service\":{");
    j.text("\"version\":");
    j.quoted(MPCNA_VERSION);
    j.text(",\"release_id\":");
    j.quoted(MPCNA_RELEASE_ID);
    j.text(",\"revision\":");
    j.quoted(MPCNA_REVISION);
    j.text(",\"source_sha256\":");
    j.quoted(MPCNA_SOURCE_SHA256);
    j.text(",");
    count("uptime_seconds", (sample.now - std::min(sample.now, sample.started)) / 1000000000);
    j.text(",");
    count("sampled_monotonic_ns", sample.now);
    j.text(",");
    count("instance_id", sample.started);
    j.text(",\"audio_snapshot_age_ms\":");
    if (timestamp)
        j.fixed(age / 1000);
    else
        j.text("null");
    j.text(",\"audio_port\":");
    j.numeric(sample.audio_port);
    j.text(",\"http_port\":");
    j.numeric(sample.http_port);
    j.text("},\"stream\":{\"state\":");
    j.quoted(state_name(static_cast<State>(s[Stat::state])));
    j.text(",\"connected\":");
    j.boolean(d.control_connected);
    j.text(",\"control_connected\":");
    j.boolean(d.control_connected);
    j.text(",\"connection_epoch\":");
    j.counter(d.connection);
    j.text(",\"resumptions\":");
    j.counter(d.resumed);
    j.text(",\"snapshot_stale\":");
    j.boolean(stale);
    j.text(",");
    count("session", d.audio.session);
    j.text(",");
    count("generation", d.audio.generation);
    j.text(",");
    count("configuration", d.configuration);
    j.text(",\"backend\":");
    j.quoted(!d.format_known ? "none" : s[Stat::verification_backend] ? "verification" : "hdmi");
    j.text(",\"output_mode\":");
    j.quoted(output_mode_name(d.playback.active_mode));
    j.text(",\"last_output_mode\":");
    j.quoted(output_mode_name(d.playback.last_mode));
    j.text(",\"format\":");
    if (!d.format_known)
        j.text("null");
    else {
        j.text("{\"encoding\":");
        j.quoted(encoding_name(f.encoding));
        j.text(",\"carrier\":");
        j.boolean(f.bitstream());
        j.text(",\"rate_hz\":");
        j.numeric(f.rate);
        j.text(",\"channels\":");
        j.numeric(f.channels);
        j.text(",\"bits\":");
        j.numeric(f.bits);
        j.text(",\"valid_bits\":");
        j.numeric(f.valid_bits);
        j.text(",\"channel_mask\":");
        j.numeric(f.channel_mask);
        j.text(",\"encoded_rate_hz\":");
        j.numeric(f.encoded_rate);
        j.text("}");
    }
    j.text(",\"movie_pts_100ns\":");
    j.counter(static_cast<std::int64_t>(s[Stat::movie_pts]));
    j.text(",");
    stat("elapsed_since_run_ns", Stat::elapsed_ns);
    j.text(",\"eos_received\":");
    j.boolean(d.eos);
    j.text(",\"codec\":{\"name\":");
    const bool same_codec = d.codec.generation == d.audio.generation;
    j.quoted(codec_name(same_codec ? d.codec.codec : Codec::unknown));
    j.text(",\"evidence\":");
    j.quoted(same_codec && d.codec.codec == Codec::pcm ? "media_type"
             : same_codec && d.codec.headers           ? "encoded_headers"
                                                       : "unknown");
    j.text(",\"atmos\":");
    if (same_codec && d.codec.atmos)
        j.boolean(true);
    else
        j.text("null");
    auto positive = [&](const char *name, bool value) {
        j.text(",");
        j.quoted(name);
        j.text(":");
        if (same_codec && value)
            j.boolean(true);
        else
            j.text("null");
    };
    positive("dtsx", d.codec.dtsx);
    positive("dtsx_imax", d.codec.dtsx_imax);
    positive("dts_es_matrix", d.codec.dts_es_matrix);
    positive("dts_es_discrete", d.codec.dts_es_discrete);
    positive("dts_96_24", d.codec.dts_96_24);
    positive("surround_ex", d.codec.surround_ex);
    auto measurement = [&](const char *name, std::uint32_t value) {
        j.text(",");
        j.quoted(name);
        j.text(":");
        if (same_codec && value)
            j.numeric(value);
        else
            j.text("null");
    };
    measurement("sample_rate_hz", d.codec.sample_rate);
    measurement("channels", d.codec.channels);
    measurement("bit_depth", d.codec.bit_depth);
    j.text(",\"sample_rate_kind\":");
    if (same_codec && d.codec.sample_rate)
        j.quoted(d.codec.rate_is_maximum ? "maximum" : "actual");
    else
        j.text("null");
    j.text(",\"speaker_positions\":");
    if (same_codec && d.codec.speakers) {
        j.text("[");
        bool first = true;
        for (unsigned i = 0; i < speaker::count; ++i)
            if (d.codec.speakers & (std::uint64_t{1} << i)) {
                if (!first)
                    j.text(",");
                j.quoted(speaker::names[i]);
                first = false;
            }
        j.text("]");
    } else
        j.text("null");
    j.text(",");
    count("headers_inspected", same_codec ? d.codec.headers : 0);
    j.text(",");
    count("unrecognized_or_malformed", same_codec ? d.codec.malformed : 0);
    j.text("}");
    j.text("},\"receiver\":{");
    const ReceiverStatus empty_receiver{};
    const auto &receiver = sample.receiver ? *sample.receiver : empty_receiver;
    const bool receiver_fresh =
        (receiver.state == ReceiverState::ready || receiver.state == ReceiverState::standby) &&
        denon_status_fresh(receiver.sampled, sample.now);
    j.text("\"status\":");
    j.quoted(receiver.state == ReceiverState::disabled      ? "disabled"
             : receiver.state == ReceiverState::unavailable ? "unavailable"
             : !receiver_fresh                              ? "stale"
             : receiver.state == ReceiverState::standby     ? "standby"
                                                            : "ready");
    j.text(",\"host\":");
    if (sample.denon.host && *sample.denon.host)
        j.quoted(sample.denon.host);
    else
        j.text("null");
    j.text(",\"fresh\":");
    j.boolean(receiver_fresh);
    const auto *control = sample.receiver_control;
    const bool control_fresh = control && control->volume_available(receiver, sample.now);
    j.text(",\"power_control_available\":");
    j.boolean(control && control->connected);
    j.text(",\"main_zone_power\":");
    if (control && control->power_known(sample.now))
        j.quoted(control->power == 1 ? "on" : "off");
    else
        j.text("null");
    j.text(",\"control_available\":");
    j.boolean(control_fresh);
    j.text(",\"volume_absolute_half\":");
    if (control_fresh)
        j.numeric(control->volume_half);
    else
        j.text("null");
    j.text(",\"muted\":");
    if (control_fresh)
        j.boolean(control->mute != 0);
    else
        j.text("null");
    j.text(",\"power\":");
    if (receiver_fresh)
        j.quoted(receiver.power_on ? "on" : "standby");
    else
        j.text("null");
    j.text(",\"sample_age_ms\":");
    if (receiver.sampled && sample.now >= receiver.sampled)
        j.fixed((sample.now - receiver.sampled) / 1000);
    else
        j.text("null");
    auto receiver_text = [&](const char *key, const char *value) {
        j.text(",");
        j.quoted(key);
        j.text(":");
        if (*value)
            j.quoted(value);
        else
            j.text("null");
    };
    receiver_text("input", receiver.input);
    receiver_text("input_format", receiver.input_format);
    const bool mode_available = control && control->mode_available(receiver, sample.now);
    // An MS event can arrive while the slower speaker query is still pending.
    const auto *mode = mode_available && control->mode_at > receiver.audio_requested
                           ? control->sound_mode
                           : receiver.sound_mode;
    receiver_text("sound_mode", mode);
    const bool off = control && control->power_known(sample.now) && control->power == 0;
    receiver_text("sound_mode_key",
                  receiver_fresh && receiver.power_on && !off ? sound_mode_key(mode) : "");
    j.text(",\"mode_control_available\":");
    j.boolean(mode_available);
    j.text(",\"sample_rate_hz\":");
    if (receiver.sample_rate)
        j.numeric(receiver.sample_rate);
    else
        j.text("null");
    j.text(",\"physical_subwoofers\":");
    if (sample.denon.physical_subwoofers)
        j.numeric(sample.denon.physical_subwoofers);
    else
        j.text("null");
    j.text(",\"subwoofer_count_source\":");
    if (sample.denon.physical_subwoofers)
        j.quoted("configuration");
    else
        j.text("null");
    auto receiver_speakers = [&](const char *key, unsigned minimum) {
        j.text(",");
        j.quoted(key);
        j.text(":");
        if (!receiver.speakers_known) {
            j.text("null");
            return;
        }
        j.text("[");
        bool first = true;
        for (unsigned i = 0; i < receiver.speaker_count; ++i)
            if (receiver.speakers[i].control >= minimum) {
                if (!first)
                    j.text(",");
                first = false;
                j.quoted(receiver.speakers[i].code);
            }
        j.text("]");
    };
    receiver_speakers("configured_speakers", 1);
    receiver_speakers("active_speakers", 2);
    j.text(",");
    count("failures", receiver.failures);
    j.text(",\"native_error\":");
    j.numeric(receiver.error);
    j.text("},\"buffers\":{");
    stat("read_ahead_bytes", Stat::queue_bytes);
    j.text(",");
    stat("capacity_bytes", Stat::capacity_bytes);
    j.text(",\"read_ahead_seconds\":");
    if (d.format_known && f.bytes_per_second())
        j.fixed(s[Stat::queue_bytes] * 1000 / f.bytes_per_second());
    else
        j.text("null");
    j.text(",\"capacity_seconds\":");
    if (d.format_known && f.bytes_per_second())
        j.fixed(s[Stat::capacity_bytes] * 1000 / f.bytes_per_second());
    else
        j.text("null");
    j.text(",");
    stat("hardware_pending_frames", Stat::hardware_pending_frames);
    j.text(",\"hardware_pending_ms\":");
    if (d.format_known && f.rate)
        j.fixed(s[Stat::hardware_pending_frames] * 1000000 / f.rate);
    else
        j.text("null");
    j.text(",");
    stat("period_frames", Stat::output_period_frames);
    j.text(",");
    stat("hardware_buffer_frames", Stat::output_buffer_frames);
    j.text("},\"transport\":{");
    stat("accepted_bytes", Stat::accepted_bytes);
    j.text(",");
    stat("submitted_bytes", Stat::submitted_bytes);
    j.text(",");
    stat("consumed_bytes", Stat::consumed_bytes);
    j.text(",");
    stat("discarded_bytes", Stat::discarded_bytes);
    j.text(",");
    stat("descriptors", Stat::descriptor_count);
    j.text(",");
    stat("media_records", Stat::media_records);
    j.text(",");
    stat("data_errors", Stat::data_errors);
    j.text(",\"input_crc\":");
    j.hex(s[Stat::input_crc]);
    j.text(",\"consumed_crc\":");
    j.hex(s[Stat::consumed_crc]);
    j.text(",\"crc_match\":");
    if (!stale && d.eos && s[Stat::state] == static_cast<std::uint64_t>(State::primed) &&
        s[Stat::accepted_bytes] > 0 && s[Stat::accepted_bytes] == s[Stat::consumed_bytes] &&
        !s[Stat::descriptor_count])
        j.boolean(s[Stat::input_crc] == s[Stat::consumed_crc]);
    else
        j.text("null");
    j.text(",\"receive_bytes_per_second\":");
    if (sample.receive_bytes_per_second)
        j.numeric(*sample.receive_bytes_per_second);
    else
        j.text("null");
    j.text("},\"diagnostics\":{");
    j.text("\"hdmi_dtshd_capable\":");
    j.boolean(sample.hdmi_dtshd_capable);
    j.text(",");
    count("receive_age_ns", d.receive_age_ns);
    j.text(",");
    count("maximum_receive_gap_ns", d.max_receive_gap_ns);
    j.text(",");
    count("event_drops", d.event_drops);
    j.text(",\"output_native_error\":");
    j.numeric(static_cast<std::int64_t>(d.output_native));
    j.text(",\"hdmi\":");
    if (sample.hdmi) {
        HdmiContext context{d.audio,
                            d.format,
                            d.output,
                            d.audio.value[Stat::pi_nanoseconds],
                            d.playback.current.unconfirmed_output_bytes};
        json_hdmi_summary(j, *sample.hdmi, context);
    } else
        j.text("null");
    j.text(",\"transport_health\":{");
    count("heartbeat_age_ns", d.transport_health.value[0]);
    j.text(",");
    count("control_send_age_ns", d.transport_health.value[1]);
    j.text(",");
    count("reply_queue_depth", d.transport_health.value[2]);
    j.text(",");
    count("pending_handshakes", d.transport_health.value[3]);
    j.text(",\"control_rtt_us\":");
    if (d.transport_health.value[6])
        j.counter(d.transport_health.value[4]);
    else
        j.text("null");
    j.text(",\"control_retransmissions\":");
    if (d.transport_health.value[6])
        j.counter(d.transport_health.value[5]);
    else
        j.text("null");
    j.text(",");
    count("media_rtt_us", d.media_rtt_us);
    j.text(",");
    count("media_retransmissions", d.media_retransmissions);
    j.text(",");
    count("partial_record_bytes", d.partial_bytes);
    j.text("}");
    j.text(",\"client\":{");
    count("status_age_ns", d.client.value[3]);
    j.text(",");
    count("timing_rtt_ns", d.client.value[4]);
    j.text(",");
    count("retry_count", d.client.value[5]);
    j.text(",");
    count("replayed_bytes", d.client.value[6]);
    j.text(",\"tcp_rtt_us\":");
    if (d.client.value[15])
        j.counter(d.client.value[16]);
    else
        j.text("null");
    j.text(",\"tcp_retransmitted_bytes\":");
    if (d.client.value[15])
        j.counter(d.client.value[17]);
    else
        j.text("null");
    j.text(",\"estimated_rate_error_milli_ppm\":");
    j.numeric(static_cast<std::int64_t>(d.client.value[18]));
    j.text(",\"clock_held\":");
    j.boolean(d.client.value[19]);
    j.text(",");
    count("reference_clock_100ns", d.client.value[20]);
    j.text(",\"requested_state\":");
    j.quoted(d.client.value[21] ? "paused" : "playing");
    j.text(",");
    count("retained_bytes", d.client.value[22]);
    j.text(",\"native_error\":");
    j.numeric(static_cast<std::int64_t>(d.client.value[1]));
    j.text("},");
    stat("underruns", Stat::underruns);
    j.text(",");
    stat("late_wakes", Stat::late_wakes);
    j.text(",");
    stat("max_wake_ns", Stat::max_wake_ns);
    j.text(",");
    stat("keepalive_frames", Stat::keepalive_frames);
    j.text(",");
    stat("carrier_frames", Stat::carrier_frames);
    j.text(",");
    stat("carrier_monotonic_ns", Stat::pi_nanoseconds);
    j.text(",\"realtime_enabled\":");
    j.boolean(s[Stat::realtime_enabled]);
    j.text(",\"memory_locked\":");
    j.boolean(s[Stat::memory_locked]);
    j.text(",\"allocation_guard_active\":");
    j.boolean(s[Stat::allocation_guard_active]);
    j.text(",\"heap_events\":");
    if (s[Stat::allocation_guard_active])
        j.counter(s[Stat::allocations]);
    else
        j.text("null");
    j.text(",\"injected_drift_ppm\":");
    j.numeric(static_cast<std::int64_t>(s[Stat::ppm]));
    j.text(",\"output_error\":{\"code\":");
    j.numeric(s[Stat::output_error]);
    j.text(",\"name\":");
    j.quoted(error_name(static_cast<Error>(s[Stat::output_error])));
    j.text("},\"lifetime\":{");
    count("errors", d.errors_total);
    j.text(",");
    count("underruns", d.underruns_total);
    j.text(",\"last_fault\":");
    if (!d.last_fault_ns)
        j.text("null");
    else {
        j.text("{\"code\":");
        j.numeric(static_cast<unsigned>(d.last_fault));
        j.text(",\"name\":");
        j.quoted(error_name(d.last_fault));
        j.text(",");
        count("at_monotonic_ns", d.last_fault_ns);
        j.text("}");
    }
    j.text("}},\"connection_attempts\":{");
    count("total", d.attempts.total);
    j.text(",");
    count("rejected", d.attempts.rejected);
    j.text(",\"last_rejection\":");
    if (!d.attempts.rejected)
        j.text("null");
    else {
        const auto &e = d.attempts.last_rejection;
        j.text("{\"stage\":");
        j.quoted(stage_name(e.stage));
        j.text(",\"reason\":");
        j.quoted(error_name(e.error));
        j.text(",");
        count("at_monotonic_ns", e.at);
        j.text(",\"encoding\":");
        j.quoted(encoding_name(e.format.encoding));
        j.text(",\"rate_hz\":");
        j.numeric(e.format.rate);
        j.text(",\"channels\":");
        j.numeric(e.format.channels);
        j.text("}");
    }
    auto events = [&](const RecentEvents &history) {
        j.text("[");
        const auto size = std::min<std::uint64_t>(history.total, history.entries.size());
        for (std::uint64_t i = 0; i < size; ++i) {
            if (i)
                j.text(",");
            const auto &event = history.entries[(history.total - size + i) % history.entries.size()];
            j.text("{");
            count("at_monotonic_ns", event.at);
            j.text(",\"stage\":");
            j.quoted(stage_name(event.stage));
            j.text(",\"error\":{\"code\":");
            j.numeric(static_cast<unsigned>(event.error));
            j.text(",\"name\":");
            j.quoted(error_name(event.error));
            j.text("},\"format\":");
            if (event.stage != Stage::probe && event.stage != Stage::configure &&
                event.stage != Stage::playback)
                j.text("null");
            else {
                j.text("{\"encoding\":");
                j.quoted(encoding_name(event.format.encoding));
                j.text(",\"rate_hz\":");
                j.numeric(event.format.rate);
                j.text(",\"channels\":");
                j.numeric(event.format.channels);
                j.text(",\"bits\":");
                j.numeric(event.format.bits);
                j.text("}");
            }
            j.text(",");
            count("session", event.session);
            j.text(",");
            count("generation", event.generation);
            j.text("}");
        }
        j.text("]");
    };
    j.text(",\"recent\":");
    events(d.attempts);
    j.text("},\"playback_test\":{");
    auto report = [&](const PlaybackReport &r) {
        if (!r.valid) {
            j.text("null");
            return;
        }
        j.text("{\"ended\":");
        j.boolean(r.ended);
        j.text(",\"eos_received\":");
        j.boolean(r.eos);
        j.text(",\"output_mode\":");
        j.quoted(output_mode_name(r.mode));
        j.text(",");
        count("session", r.session);
        j.text(",");
        count("started_monotonic_ns", r.started);
        j.text(",");
        count("ended_monotonic_ns", r.ended_at);
        j.text(",");
        count("played_ns", r.played_ns);
        j.text(",");
        count("accepted_bytes", r.accepted);
        j.text(",");
        count("consumed_bytes", r.consumed);
        j.text(",");
        count("discarded_bytes", r.discarded);
        j.text(",\"balanced\":");
        j.boolean(r.balanced && (!r.ended || r.accepted == r.consumed + r.discarded));
        j.text(",");
        count("underruns", r.underruns);
        j.text(",");
        count("data_errors", r.data_errors);
        j.text(",");
        count("unexpected_disconnects", r.disconnects);
        j.text(",");
        count("late_wakes", r.late_wakes);
        j.text(",");
        count("buffer_starvations", r.starvations);
        j.text(",");
        count("buffering_ns", r.buffering_ns);
        j.text(",");
        count("unconfirmed_output_bytes", r.unconfirmed_output_bytes);
        j.text(",\"final_generation_crc_match\":");
        if (r.final_crc_valid)
            j.boolean(r.final_input_crc == r.final_consumed_crc);
        else
            j.text("null");
        j.text(",");
        count("max_wake_ns", r.max_wake_ns);
        j.text(",\"minimum_running_buffer_seconds\":");
        if (r.min_buffer_ns == std::numeric_limits<std::uint64_t>::max())
            j.text("null");
        else
            j.fixed(r.min_buffer_ns / 1000000);
        j.text(",\"error\":{\"code\":");
        j.numeric(static_cast<unsigned>(r.error));
        j.text(",\"name\":");
        j.quoted(error_name(r.error));
        j.text("},\"healthy\":");
        j.boolean(!r.underruns && !r.data_errors && !r.disconnects && !r.starvations &&
                  r.error == Error::ok && r.balanced &&
                  (!r.final_crc_valid || r.final_input_crc == r.final_consumed_crc));
        j.text("}");
    };
    j.text("\"current\":");
    report(d.playback.current);
    j.text(",\"last_completed\":");
    report(d.playback.last);
    j.text(",\"recent_faults\":");
    events(d.playback.faults);
    j.text("},\"closed_generation\":{");
    stat("accepted_bytes", Stat::generation_closed_accepted);
    j.text(",");
    stat("consumed_bytes", Stat::generation_closed_consumed);
    j.text(",");
    stat("discarded_bytes", Stat::generation_closed_discarded);
    j.text(",\"balanced\":");
    j.boolean(s[Stat::generation_closed_accepted] >= s[Stat::generation_closed_consumed] &&
              s[Stat::generation_closed_accepted] - s[Stat::generation_closed_consumed] ==
                  s[Stat::generation_closed_discarded]);
    j.text("},\"system\":{\"process_cpu_percent\":");
    if (sample.health.process_cpu_milli_percent)
        j.fixed(*sample.health.process_cpu_milli_percent);
    else
        j.text("null");
    j.text(",\"system_cpu_percent\":");
    if (sample.health.system_cpu_milli_percent)
        j.fixed(*sample.health.system_cpu_milli_percent);
    else
        j.text("null");
    j.text(",\"rss_bytes\":");
    j.optional_counter(sample.health.rss_bytes);
    j.text(",\"locked_bytes\":");
    j.optional_counter(sample.health.locked_bytes);
    j.text(",\"available_bytes\":");
    j.optional_counter(sample.health.available_bytes);
    j.text(",\"temperature_celsius\":");
    if (sample.health.temperature_millicelsius)
        j.fixed(static_cast<std::uint64_t>(*sample.health.temperature_millicelsius));
    else
        j.text("null");
    j.text(",\"hdmi\":[");
    for (std::size_t port = 0; port < 2; ++port) {
        if (port)
            j.text(",");
        j.text("{\"port\":");
        j.numeric(port);
        j.text(",\"connected\":");
        j.optional_bool(sample.health.hdmi_connected[port]);
        j.text(",\"enabled\":");
        j.optional_bool(sample.health.hdmi_enabled[port]);
        j.text("}");
    }
    j.text("]}}\n");
    return j.size();
}
std::size_t
format_events(const IncidentHistory &h, std::uint64_t after, std::span<char> buffer) noexcept
{
    Json j(buffer);
    const auto oldest = h.total > h.events.size() ? h.total - h.events.size() + 1 : 1;
    const auto first = after >= h.total ? 1 : std::max(oldest, after + 1);
    const auto last = after >= h.total ? 0 : first + std::min<std::uint64_t>(31, h.total - first);
    j.text("{\"total\":");
    j.counter(h.total);
    j.text(",\"dropped\":");
    j.counter(h.dropped);
    j.text(",\"truncated\":");
    j.boolean(after + 1 < oldest);
    j.text(",\"events\":[");
    for (auto id = first; id <= last; ++id) {
        if (id != first)
            j.text(",");
        const auto &e = h.events[(id - 1) % h.events.size()];
        j.text("{\"id\":");
        j.counter(e.id);
        j.text(",\"at_monotonic_ns\":");
        j.counter(e.at);
        j.text(",\"utc_ms\":");
        j.counter(e.utc_ms);
        j.text(",\"cause\":");
        j.quoted(cause_name(e.cause));
        j.text(",\"source\":");
        j.quoted(e.source ? "windows" : "pi");
        j.text(",\"clock_domain\":");
        j.quoted(e.source ? "windows_qpc" : "pi_monotonic");
        j.text(",\"native_error\":");
        j.numeric(e.native_error);
        j.text(",\"error_domain\":");
        j.quoted(!e.native_error                    ? "none"
                 : e.cause == Cause::command_failed ? "application"
                 : e.source                         ? e.native_error < 0 ? "HRESULT" : "Winsock"
                 : e.native_error < 0               ? "ALSA"
                                                    : "errno");
        if (e.cause == Cause::command_failed) {
            constexpr const char *operations[]{"unknown",
                                               "hello",
                                               "format",
                                               "run",
                                               "pause",
                                               "flush",
                                               "stop",
                                               "eos",
                                               "ping",
                                               "stats",
                                               "reply",
                                               "shutdown",
                                               "volume",
                                               "probe",
                                               "telemetry",
                                               "drain"};
            const auto operation = e.detail >> 32;
            j.text(",\"operation\":");
            j.quoted(operation < std::size(operations) ? operations[operation] : "unknown");
            j.text(",\"reason\":");
            j.quoted(error_name(static_cast<Error>(e.native_error)));
        }
        j.text(",\"session\":");
        j.counter(e.session);
        j.text(",\"generation\":");
        j.counter(e.generation);
        j.text(",\"connection\":");
        j.counter(e.connection);
        j.text(",\"state\":");
        j.quoted(state_name(static_cast<State>(e.state)));
        j.text(",\"accepted\":");
        j.counter(e.accepted);
        j.text(",\"consumed\":");
        j.counter(e.consumed);
        j.text(",\"queued\":");
        j.counter(e.queued);
        j.text(",\"pending\":");
        j.counter(e.pending);
        j.text(",\"movie_pts\":");
        j.counter(e.movie_pts);
        j.text(",\"detail\":");
        j.counter(e.detail);
        j.text("}");
    }
    j.text("]}");
    return j.size();
}
} // namespace netaudio::pi
