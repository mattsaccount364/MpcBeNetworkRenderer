#include "hdmi.hpp"
#include "build_identity.h"
#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <linux/netlink.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

namespace netaudio::pi {
namespace {
constexpr std::uint64_t journal_magic = 0x31494d4448414e4dULL;
constexpr std::size_t history_size = 128, record_size = 65536;
std::uint64_t
utc_ms() noexcept
{
    timespec t{};
    clock_gettime(CLOCK_REALTIME, &t);
    return std::uint64_t(t.tv_sec) * 1000 + std::uint64_t(t.tv_nsec) / 1000000;
}
std::size_t
read_file(const char *path, std::span<std::byte> out, int &error, bool &truncated) noexcept
{
    error = 0;
    truncated = false;
    const int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        error = errno;
        return 0;
    }
    std::size_t done{};
    while (done < out.size()) {
        const auto n = read(fd, out.data() + done, out.size() - done);
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0)
            error = errno;
        if (n <= 0)
            break;
        done += static_cast<std::size_t>(n);
    }
    if (done == out.size()) {
        std::byte extra;
        const auto n = read(fd, &extra, 1);
        if (n < 0)
            error = errno;
        truncated = n > 0;
    }
    close(fd);
    return done;
}
std::size_t
read_text(const char *path, std::span<char> out, int &error, bool &truncated) noexcept
{
    const auto n = read_file(path, std::as_writable_bytes(out.first(out.size() - 1)), error, truncated);
    out[n] = 0;
    return n;
}
bool
write_at(int fd, const void *value, std::size_t size, off_t offset) noexcept
{
    const auto *p = static_cast<const std::byte *>(value);
    while (size) {
        const auto n = pwrite(fd, p, size, offset);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return false;
        const auto count = static_cast<std::size_t>(n);
        p += count;
        size -= count;
        offset += n;
    }
    return true;
}
struct DiskHeader {
    std::uint64_t magic{}, episode_size{}, total{}, since{};
    std::array<HdmiCounters, 2> counters{};
    std::uint64_t notification_drops{}, queue_drops{}, persistence_errors{}, checksum{};
    std::array<std::uint64_t, 3> faults{};
};
struct DiskRecord {
    std::uint64_t magic{}, checksum{};
    HdmiEpisode episode{};
    std::array<std::byte, record_size - 16 - sizeof(HdmiEpisode)> padding{};
};
static_assert(sizeof(DiskRecord) == record_size);
std::uint64_t
checksum(const HdmiEpisode &e) noexcept
{
    return crc64(0, std::as_bytes(std::span(&e, 1)));
}
std::uint64_t
checksum(DiskHeader h) noexcept
{
    h.checksum = 0;
    return crc64(0, std::as_bytes(std::span(&h, 1)));
}
std::string_view
property(std::string_view text, std::string_view key) noexcept
{
    while (!text.empty()) {
        const auto end = text.find('\0');
        const auto item = text.substr(0, end);
        if (item.starts_with(key) && item.size() > key.size() && item[key.size()] == '=')
            return item.substr(key.size() + 1);
        if (end == text.npos)
            break;
        text.remove_prefix(end + 1);
    }
    return {};
}
void
json_fault(Json &j, const OutputFault &f) noexcept
{
    j.text("{\"at_monotonic_ns\":");
    j.counter(f.at);
    j.text(",\"operation\":");
    j.quoted(output_operation_name(f.operation));
    j.text(",\"call\":");
    j.quoted(f.call);
    j.text(",\"native_error\":");
    j.numeric(f.native);
    j.text(",\"native_error_text\":");
    j.quoted(f.native < 0 && f.native >= -4095 ? std::strerror(-f.native) : "No native errno reported");
    j.text(",\"application_error\":");
    j.quoted(error_name(f.error));
    j.text(",\"pcm_state\":");
    j.numeric(f.pcm_state);
    constexpr const char *states[]{"OPEN",
                                   "SETUP",
                                   "PREPARED",
                                   "RUNNING",
                                   "XRUN",
                                   "DRAINING",
                                   "PAUSED",
                                   "SUSPENDED",
                                   "DISCONNECTED"};
    j.text(",\"pcm_state_name\":");
    j.quoted(f.pcm_state >= 0 && f.pcm_state < 9 ? states[f.pcm_state] : "Unavailable");
    j.text(",\"port\":");
    if (f.port < 0)
        j.text("null");
    else
        j.numeric(f.port);
    j.text(",\"device\":");
    j.quoted(f.device);
    j.text(",\"last_available_frames\":");
    j.numeric(f.available);
    j.text(",\"last_delay_frames\":");
    j.numeric(f.delay);
    j.text(",\"connector_status_at_probe\":[");
    for (unsigned i = 0; i < 2; ++i) {
        if (i)
            j.text(",");
        j.numeric(f.connector_status[i]);
    }
    j.text("],\"connector_errno_at_probe\":[");
    for (unsigned i = 0; i < 2; ++i) {
        if (i)
            j.text(",");
        j.numeric(f.connector_errno[i]);
    }
    j.text("]");
    j.text("}");
}
void
json_port(Json &j, const HdmiPort &p, unsigned port, bool raw) noexcept
{
    j.text("{\"port\":");
    j.numeric(port);
    j.text(",\"path\":");
    j.quoted(p.status.path);
    j.text(",\"card\":");
    j.numeric(p.status.card);
    j.text(",\"connected\":");
    if (p.status.value < 0)
        j.text("null");
    else
        j.boolean(p.status.value == 1);
    j.text(",\"status_raw\":");
    j.quoted(p.status.raw);
    j.text(",\"status_errno\":");
    j.numeric(p.status.error);
    j.text(",\"enabled\":");
    if (p.enabled < 0)
        j.text("null");
    else
        j.boolean(p.enabled == 1);
    j.text(",\"enabled_errno\":");
    j.numeric(p.enabled_error);
    j.text(",\"dpms\":");
    j.quoted(p.dpms);
    j.text(",\"dpms_errno\":");
    j.numeric(p.dpms_error);
    j.text(",\"receiver\":");
    j.quoted(p.receiver);
    j.text(",\"edid_bytes\":");
    j.numeric(p.edid_size);
    j.text(",\"edid_errno\":");
    j.numeric(p.edid_error);
    j.text(",\"edid_truncated\":");
    j.boolean(p.edid_truncated);
    j.text(",\"edid_fingerprint\":");
    j.hex(crc64(0, std::span(p.edid).first(p.edid_size)));
    j.text(",\"eld_bytes\":");
    j.numeric(p.eld_size);
    j.text(",\"eld_errno\":");
    j.numeric(p.eld_error);
    j.text(",\"eld_truncated\":");
    j.boolean(p.eld_truncated);
    j.text(",\"eld_fingerprint\":");
    j.hex(crc64(0, std::as_bytes(std::span(p.eld).first(p.eld_size))));
    if (raw) {
        j.text(",\"eld\":");
        j.quoted({p.eld.data(), p.eld_size});
        j.text(",\"modes\":");
        j.quoted({p.modes.data(), p.modes_size});
        j.text(",\"modes_errno\":");
        j.numeric(p.modes_error);
        j.text(",\"modes_truncated\":");
        j.boolean(p.modes_truncated);
        j.text(",\"edid_hex\":\"");
        constexpr char digits[] = "0123456789abcdef";
        for (const auto b : std::span(p.edid).first(p.edid_size)) {
            const auto v = std::to_integer<unsigned>(b);
            const char hex[]{digits[v >> 4], digits[v & 15]};
            j.text({hex, 2});
        }
        j.text("\"");
    }
    j.text("}");
}
void
json_snapshot(Json &j, const HdmiSnapshot &s) noexcept
{
    j.text("{\"at_monotonic_ns\":");
    j.counter(s.at);
    j.text(",\"metadata_at_monotonic_ns\":");
    j.counter(s.metadata_at);
    j.text(",\"ports\":[");
    for (unsigned i = 0; i < 2; ++i) {
        if (i)
            j.text(",");
        json_port(j, s.ports[i], i, true);
    }
    j.text("]}");
}
void
json_episode(Json &j, const HdmiEpisode &e, bool detail) noexcept
{
    j.text("{\"id\":");
    j.counter(e.id);
    j.text(",\"utc_ms\":");
    j.counter(e.utc_ms);
    j.text(",\"at_monotonic_ns\":");
    j.counter(e.event.at);
    j.text(",\"last_at_monotonic_ns\":");
    j.counter(e.last_at);
    j.text(",\"kind\":");
    j.quoted(hdmi_kind_name(e.kind));
    j.text(",\"port\":");
    if (e.port < 0)
        j.text("null");
    else
        j.numeric(e.port);
    j.text(",\"repeats\":");
    j.counter(e.repeats);
    j.text(",\"reason\":");
    j.quoted(error_name(e.error));
    j.text(",\"mode\":");
    j.quoted(output_mode_name(static_cast<OutputMode>(e.context.audio.value[Stat::output_mode])));
    j.text(",\"simulated\":");
    const auto mode = static_cast<OutputMode>(e.context.audio.value[Stat::output_mode]);
    j.boolean(mode == OutputMode::headless || mode == OutputMode::verification);
    j.text(",\"session\":");
    j.counter(e.context.audio.session);
    j.text(",\"generation\":");
    j.counter(e.context.audio.generation);
    j.text(",\"original_output_fault\":");
    json_fault(j, e.context.output);
    if (detail) {
        j.text(",\"boot_id\":");
        j.quoted(e.boot_id);
        j.text(",\"release_id\":");
        j.quoted(e.release);
        j.text(",\"audio_sampled_monotonic_ns\":");
        j.counter(e.context.sampled);
        j.text(",\"state\":");
        j.quoted(state_name(static_cast<State>(e.context.audio.value[Stat::state])));
        j.text(",\"previous_state\":");
        if (e.kind == HdmiKind::output_fault || e.kind == HdmiKind::configure_failed)
            j.quoted(state_name(e.context.previous_state));
        else
            j.text("null");
        j.text(",\"connection\":");
        j.counter(e.context.audio.connection);
        j.text(",\"format\":{\"encoding\":");
        j.quoted(encoding_name(e.context.format.encoding));
        j.text(",\"rate\":");
        j.numeric(e.context.format.rate);
        j.text(",\"channels\":");
        j.numeric(e.context.format.channels);
        j.text(",\"bits\":");
        j.numeric(e.context.format.bits);
        j.text("}");
        j.text(",\"accounting\":{");
        constexpr Stat fields[]{Stat::accepted_bytes,
                                Stat::submitted_bytes,
                                Stat::consumed_bytes,
                                Stat::discarded_bytes,
                                Stat::queue_bytes,
                                Stat::hardware_pending_frames,
                                Stat::max_wake_ns,
                                Stat::late_wakes};
        constexpr const char *names[]{"accepted",
                                      "submitted",
                                      "consumed",
                                      "discarded",
                                      "queued",
                                      "pending_frames",
                                      "max_wake_ns",
                                      "late_wakes"};
        for (unsigned i = 0; i < std::size(fields); ++i) {
            if (i)
                j.text(",");
            j.quoted(names[i]);
            j.text(":");
            j.counter(e.context.audio.value[fields[i]]);
        }
        j.text(",\"unconfirmed_output_bytes\":");
        j.counter(e.context.unconfirmed);
        j.text("}");
        j.text(",\"system\":{\"temperature_millicelsius\":");
        if (e.health.temperature_millicelsius)
            j.numeric(*e.health.temperature_millicelsius);
        else
            j.text("null");
        j.text(",\"process_cpu_milli_percent\":");
        j.optional_counter(e.health.process_cpu_milli_percent);
        j.text(",\"available_bytes\":");
        j.optional_counter(e.health.available_bytes);
        j.text("}");
        j.text(",\"kernel_notification\":");
        j.quoted({e.notification.data(), e.notification_size});
        j.text(",\"notification_truncated\":");
        j.boolean(e.notification_truncated);
        j.text(",\"before\":");
        json_snapshot(j, e.before);
        j.text(",\"event\":");
        json_snapshot(j, e.event);
        j.text(",\"followup_pending\":");
        j.boolean(!e.after_valid && e.after_due != 0);
        j.text(",\"after\":");
        if (e.after_valid)
            json_snapshot(j, e.after);
        else
            j.text("null");
    }
    j.text("}");
}
} // namespace

struct HdmiMonitor::Storage {
    HdmiSummary summary{};
    std::array<HdmiEpisode, history_size> episodes{};
    DiskRecord disk{};
    std::array<int, 2> known_status{{-1, -1}};
};
ConnectorStatus
probe_connector(unsigned port, const char *root) noexcept
{
    ConnectorStatus result;
    for (unsigned card = 0; card < 4; ++card) {
        std::snprintf(
            result.path, sizeof(result.path), "%s/card%u-HDMI-A-%u/status", root, card, port + 1);
        bool truncated{};
        const auto n = read_text(result.path, result.raw, result.error, truncated);
        if (result.error == ENOENT || result.error == ENOTDIR)
            continue;
        result.card = static_cast<int>(card);
        if (!result.error && !n)
            result.error = ENODATA;
        const std::string_view raw(result.raw, n);
        if (!result.error && raw.starts_with("connected"))
            result.value = 1;
        else if (!result.error && raw.starts_with("disconnected"))
            result.value = 0;
        return result;
    }
    return result;
}
const char *
hdmi_kind_name(HdmiKind k) noexcept
{
    constexpr const char *names[]{"monitor started",
                                  "DRM reported disconnected",
                                  "DRM reported connected",
                                  "connector status unavailable",
                                  "connector enabled state changed",
                                  "EDID/ELD capabilities changed",
                                  "DRM hotplug notification",
                                  "output fault",
                                  "format probe failed",
                                  "output configuration failed",
                                  "output selected",
                                  "connector status available again"};
    const auto n = static_cast<std::size_t>(k);
    return n < std::size(names) ? names[n] : "unknown";
}
HdmiMonitor::HdmiMonitor(std::uint16_t endpoint, HdmiPaths paths)
    : storage_(std::make_unique<Storage>()), paths_(paths)
{
    auto &s = storage_->summary;
    s.service_since_utc = s.tracking_since_utc = utc_ms();
    bool truncated{};
    int error{};
    read_text(paths.boot_id, boot_id_, error, truncated);
    boot_fingerprint_ = crc64(0, std::as_bytes(std::span(boot_id_)));
    if (paths.notifications) {
        notifications_ =
            socket(AF_NETLINK, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, NETLINK_KOBJECT_UEVENT);
        sockaddr_nl address{};
        address.nl_family = AF_NETLINK;
        address.nl_groups = 1;
        if (notifications_ >= 0 &&
            bind(notifications_, reinterpret_cast<sockaddr *>(&address), sizeof(address)) < 0) {
            close(notifications_);
            notifications_ = -1;
        }
    }
    s.notifications_available = notifications_ >= 0;
    if (const char *home = std::getenv("HOME")) {
        char path[1200];
        for (const char *suffix : {"/.local",
                                   "/.local/state",
                                   "/.local/state/mpc-network-audio",
                                   "/.local/state/mpc-network-audio/diagnostics"}) {
            std::snprintf(path, sizeof(path), "%s%s", home, suffix);
            mkdir(path, 0700);
        }
        std::snprintf(
            path, sizeof(path), "%s/.local/state/mpc-network-audio/diagnostics/%u", home, endpoint);
        mkdir(path, 0700);
        const auto n = std::strlen(path);
        std::snprintf(path + n, sizeof(path) - n, "/hdmi-history.bin");
        journal_ = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
        if (journal_ >= 0 && flock(journal_, LOCK_EX | LOCK_NB) < 0) {
            close(journal_);
            journal_ = -1;
        }
    }
    s.persistence_available = journal_ >= 0;
    if (journal_ >= 0) {
        DiskHeader header{};
        if (pread(journal_, &header, sizeof(header), 0) == sizeof(header) &&
            header.magic == journal_magic && header.episode_size == sizeof(HdmiEpisode) &&
            checksum(header) == header.checksum) {
            s.total = header.total;
            s.tracking_since_utc = header.since;
            s.counters = header.counters;
            s.notification_drops = header.notification_drops;
            s.queue_drops = header.queue_drops;
            s.persistence_errors = header.persistence_errors;
            s.output_faults = header.faults[0];
            s.probe_failures = header.faults[1];
            s.configuration_failures = header.faults[2];
            const auto first = s.total > history_size ? s.total - history_size + 1 : 1;
            for (auto id = first; id <= s.total; ++id) {
                auto &disk = storage_->disk;
                const auto at =
                    static_cast<off_t>(sizeof(DiskHeader) + (id - 1) % history_size * record_size);
                if (pread(journal_, &disk, sizeof(disk), at) == sizeof(disk) &&
                    disk.magic == journal_magic && disk.episode.id == id &&
                    checksum(disk.episode) == disk.checksum) {
                    storage_->episodes[(id - 1) % history_size] = disk.episode;
                    storage_->episodes[(id - 1) % history_size].after_due = 0;
                    ++s.retained;
                } else
                    ++s.invalid_records;
            }
        }
        if (ftruncate(journal_, static_cast<off_t>(sizeof(DiskHeader) + history_size * record_size)) < 0)
            ++s.persistence_errors;
    } else
        ++s.persistence_errors;
    s.service_baseline = s.counters;
    s.fault_baseline = {s.output_faults, s.probe_failures, s.configuration_failures};
    for (auto &c : s.counters)
        if (c.disconnected_boot != boot_fingerprint_)
            c.disconnected_at = 0;
}
HdmiMonitor::~HdmiMonitor()
{
    if (notifications_ >= 0)
        close(notifications_);
    if (journal_ >= 0) {
        save_header();
        fdatasync(journal_);
        close(journal_);
    }
}
HdmiSnapshot
HdmiMonitor::read_snapshot(std::uint64_t now, bool metadata) noexcept
{
    auto result = storage_->summary.current;
    result.at = now;
    if (metadata)
        result.metadata_at = now;
    for (unsigned i = 0; i < 2; ++i) {
        auto &p = result.ports[i];
        p.status = probe_connector(i, paths_.drm);
        char path[256], text[32]{};
        bool truncated{};
        std::snprintf(
            path, sizeof(path), "%s/card%d-HDMI-A-%u/enabled", paths_.drm, p.status.card, i + 1);
        read_text(path, text, p.enabled_error, truncated);
        p.enabled = std::string_view(text).starts_with("enabled")    ? 1
                    : std::string_view(text).starts_with("disabled") ? 0
                                                                     : -1;
        if (!metadata)
            continue;
        std::snprintf(path, sizeof(path), "%s/card%d-HDMI-A-%u/dpms", paths_.drm, p.status.card, i + 1);
        read_text(path, p.dpms, p.dpms_error, truncated);
        std::snprintf(path, sizeof(path), "%s/card%d-HDMI-A-%u/edid", paths_.drm, p.status.card, i + 1);
        p.edid_size =
            static_cast<std::uint32_t>(read_file(path, p.edid, p.edid_error, p.edid_truncated));
        std::snprintf(path, sizeof(path), "%s/card%d-HDMI-A-%u/modes", paths_.drm, p.status.card, i + 1);
        p.modes_size =
            static_cast<std::uint32_t>(read_text(path, p.modes, p.modes_error, p.modes_truncated));
        for (const auto *suffix : {"eld#0", "eld#0.0"}) {
            std::snprintf(path, sizeof(path), "%s/vc4hdmi%u/%s", paths_.asound, i, suffix);
            p.eld_size =
                static_cast<std::uint32_t>(read_text(path, p.eld, p.eld_error, p.eld_truncated));
            if (p.eld_error != ENOENT)
                break;
        }
        p.receiver[0] = 0;
        const std::string_view eld(p.eld.data(), p.eld_size);
        auto at = eld.find("monitor_name");
        if (at != eld.npos) {
            auto name = eld.substr(at + 12);
            name = name.substr(0, name.find('\n'));
            const auto begin = name.find_first_not_of(" \t\r");
            if (begin != name.npos) {
                name.remove_prefix(begin);
                std::snprintf(
                    p.receiver, sizeof(p.receiver), "%.*s", static_cast<int>(name.size()), name.data());
            }
        }
    }
    return result;
}
void
HdmiMonitor::save_header() noexcept
{
    if (journal_ < 0)
        return;
    const auto &s = storage_->summary;
    DiskHeader h{journal_magic,
                 sizeof(HdmiEpisode),
                 s.total,
                 s.tracking_since_utc,
                 s.counters,
                 s.notification_drops,
                 s.queue_drops,
                 s.persistence_errors,
                 0,
                 {s.output_faults, s.probe_failures, s.configuration_failures}};
    h.checksum = checksum(h);
    if (!write_at(journal_, &h, sizeof(h), 0))
        ++storage_->summary.persistence_errors;
}
void
HdmiMonitor::save(std::uint64_t id) noexcept
{
    if (journal_ < 0)
        return;
    auto &disk = storage_->disk;
    disk.magic = journal_magic;
    disk.episode = storage_->episodes[(id - 1) % history_size];
    disk.checksum = checksum(disk.episode);
    const auto at = static_cast<off_t>(sizeof(DiskHeader) + (id - 1) % history_size * record_size);
    if (!write_at(journal_, &disk, sizeof(disk), at))
        ++storage_->summary.persistence_errors;
    save_header();
}
void
HdmiMonitor::add(HdmiKind kind,
                 int port,
                 Error error,
                 const HdmiContext &context,
                 std::uint64_t now,
                 const HdmiSnapshot &before,
                 std::string_view notification,
                 bool truncated) noexcept
{
    auto &s = storage_->summary;
    if (s.total) {
        auto &last = storage_->episodes[(s.total - 1) % history_size];
        if ((kind == HdmiKind::hotplug || kind == HdmiKind::probe_failed) && last.kind == kind &&
            last.port == port && last.error == error && last.context.format == context.format &&
            last.context.audio.session == context.audio.session && now >= last.last_at &&
            now - last.last_at < 1000000000) {
            ++last.repeats;
            last.last_at = now;
            save(last.id);
            return;
        }
    }
    auto &e = storage_->episodes[s.total % history_size];
    e = {};
    e.id = ++s.total;
    s.retained = std::min<std::uint64_t>(history_size, s.retained + 1);
    e.kind = kind;
    e.port = port;
    e.error = error;
    e.utc_ms = utc_ms();
    e.last_at = now;
    e.context = context;
    e.before = before;
    e.event = s.current;
    e.after_due = now + 1000000000;
    e.health = health_reader_.sample(now);
    std::snprintf(e.boot_id, sizeof(e.boot_id), "%s", boot_id_);
    std::snprintf(e.release, sizeof(e.release), "%s", MPCNA_RELEASE_ID);
    e.notification_size =
        static_cast<std::uint32_t>(std::min(notification.size(), e.notification.size()));
    if (e.notification_size)
        std::memcpy(e.notification.data(), notification.data(), e.notification_size);
    e.notification_truncated = truncated || notification.size() > e.notification.size();
    save(e.id);
    char line[768];
    const auto n =
        std::snprintf(line,
                      sizeof(line),
                      "HDMI incident %llu: %s; port=%d mode=%s operation=%s errno=%d pcm_state=%d "
                      "session=%llu generation=%llu\n",
                      static_cast<unsigned long long>(e.id),
                      hdmi_kind_name(kind),
                      port,
                      output_mode_name(static_cast<OutputMode>(context.audio.value[Stat::output_mode])),
                      output_operation_name(context.output.operation),
                      context.output.native,
                      context.output.pcm_state,
                      static_cast<unsigned long long>(context.audio.session),
                      static_cast<unsigned long long>(context.audio.generation));
    if (n > 0) {
        const auto ignored = write(
            STDERR_FILENO, line, std::min<std::size_t>(static_cast<std::size_t>(n), sizeof(line) - 1));
        (void)ignored;
    }
}
void
HdmiMonitor::tick(std::uint64_t now, const HdmiContext &context) noexcept
{
    if (notifications_ >= 0) {
        for (unsigned budget = 0; budget < 16; ++budget) {
            std::array<char, 4096> bytes{};
            sockaddr_nl sender{};
            iovec io{bytes.data(), bytes.size()};
            msghdr msg{};
            msg.msg_name = &sender;
            msg.msg_namelen = sizeof(sender);
            msg.msg_iov = &io;
            msg.msg_iovlen = 1;
            const auto n = recvmsg(notifications_, &msg, MSG_DONTWAIT);
            if (n < 0) {
                if (errno == ENOBUFS) {
                    std::lock_guard lock(mutex_);
                    ++storage_->summary.notification_drops;
                    save_header();
                }
                break;
            }
            if (sender.nl_pid == 0)
                notification(
                    {bytes.data(), std::min<std::size_t>(static_cast<std::size_t>(n), bytes.size())},
                    context,
                    now,
                    (msg.msg_flags & MSG_TRUNC) != 0);
        }
    }
    if (last_poll_ && now - last_poll_ < 100000000)
        return;
    std::lock_guard lock(mutex_);
    auto &s = storage_->summary;
    const auto before = s.current;
    bool metadata = !last_metadata_ || now - last_metadata_ >= 1000000000;
    auto current = read_snapshot(now, metadata);
    bool changed{};
    for (unsigned i = 0; i < 2; ++i)
        changed |= before.ports[i].status.value != current.ports[i].status.value ||
                   before.ports[i].status.error != current.ports[i].status.error ||
                   before.ports[i].enabled != current.ports[i].enabled;
    if (changed && !metadata) {
        current = read_snapshot(now, true);
        metadata = true;
    }
    s.current = current;
    if (!last_poll_)
        add(HdmiKind::started, -1, Error::ok, context, now, before);
    for (unsigned i = 0; i < 2; ++i) {
        auto &count = s.counters[i];
        const auto &a = before.ports[i], &b = current.ports[i];
        if ((b.status.error && b.status.error != a.status.error) ||
            (b.enabled_error && b.enabled_error != a.enabled_error) ||
            (metadata && ((b.eld_error && b.eld_error != a.eld_error) ||
                          (b.edid_error && b.edid_error != a.edid_error))))
            ++count.read_errors;
        if (last_poll_ && (a.status.value != b.status.value || a.status.error != b.status.error)) {
            const auto known = storage_->known_status[i];
            const auto kind = b.status.value < 0        ? HdmiKind::unknown
                              : known == b.status.value ? HdmiKind::status_restored
                              : b.status.value == 0     ? HdmiKind::disconnected
                                                        : HdmiKind::reconnected;
            count.last_change_utc = utc_ms();
            if (b.status.value == 0 && known == 1) {
                ++count.disconnects;
                count.disconnected_at = now;
                count.disconnected_boot = boot_fingerprint_;
            }
            if (b.status.value == 1 && known == 0) {
                ++count.reconnects;
                count.last_reconnect_utc = utc_ms();
            }
            add(kind, static_cast<int>(i), Error::ok, context, now, before);
        }
        if (b.status.value >= 0)
            storage_->known_status[i] = b.status.value;
        if (last_poll_ && a.enabled != b.enabled) {
            ++count.enabled_changes;
            add(HdmiKind::enabled, static_cast<int>(i), Error::ok, context, now, before);
        }
        if (last_poll_ && metadata &&
            (a.eld_size != b.eld_size || a.edid_size != b.edid_size || a.eld_error != b.eld_error ||
             a.edid_error != b.edid_error || std::memcmp(a.eld.data(), b.eld.data(), b.eld_size) ||
             std::memcmp(a.edid.data(), b.edid.data(), b.edid_size))) {
            ++count.capability_changes;
            add(HdmiKind::capabilities, static_cast<int>(i), Error::ok, context, now, before);
        }
    }
    last_poll_ = now;
    if (metadata)
        last_metadata_ = now;
    for (auto &e : storage_->episodes) {
        if (e.id && !e.after_valid && e.after_due && now >= e.after_due &&
            std::strcmp(e.boot_id, boot_id_) == 0) {
            // Follow-up must include fresh metadata even if another event moved its cadence.
            e.after = read_snapshot(now, true);
            e.after_valid = true;
            save(e.id);
        }
    }
}
void
HdmiMonitor::notification(std::string_view message,
                          const HdmiContext &context,
                          std::uint64_t now,
                          bool truncated) noexcept
{
    if (property(message, "SUBSYSTEM") != "drm" || property(message, "HOTPLUG") != "1")
        return;
    std::lock_guard lock(mutex_);
    auto &s = storage_->summary;
    const auto before = s.current;
    s.current = read_snapshot(now, true);
    int port = -1;
    const auto connector = property(message, "CONNECTOR");
    for (unsigned i = 0; i < 2; ++i) {
        char path[256], text[32];
        int error{};
        bool cut{};
        std::snprintf(path,
                      sizeof(path),
                      "%s/card%d-HDMI-A-%u/connector_id",
                      paths_.drm,
                      s.current.ports[i].status.card,
                      i + 1);
        read_text(path, text, error, cut);
        auto value = std::string_view(text);
        value = value.substr(0, value.find_first_of("\r\n"));
        if (!connector.empty() && connector == value)
            port = static_cast<int>(i);
    }
    if (port >= 0)
        ++s.counters[static_cast<unsigned>(port)].hotplugs;
    else
        for (auto &c : s.counters)
            ++c.hotplugs; // Card-wide notification: no connector was specified.
    if (truncated)
        ++s.notification_drops;
    add(HdmiKind::hotplug, port, Error::ok, context, now, before, message, truncated);
    // Preserve the previous status for tick's transition accounting.
    s.current = before;
    last_poll_ = 0 == before.at ? 0 : now - 100000000;
}
void
HdmiMonitor::trigger(const HdmiTrigger &trigger, std::uint64_t now) noexcept
{
    std::lock_guard lock(mutex_);
    auto &s = storage_->summary;
    const auto before = s.current;
    s.current = read_snapshot(now, true);
    if (trigger.kind == HdmiKind::output_fault)
        ++s.output_faults;
    if (trigger.kind == HdmiKind::probe_failed)
        ++s.probe_failures;
    if (trigger.kind == HdmiKind::configure_failed)
        ++s.configuration_failures;
    const int port = trigger.context.output.port;
    if (port >= 0 && port < 2) {
        auto &c = s.counters[static_cast<unsigned>(port)];
        if (trigger.kind == HdmiKind::probe_failed)
            ++c.probe_failures;
        if (trigger.kind == HdmiKind::output_fault &&
            trigger.context.audio.value[Stat::output_mode] ==
                static_cast<std::uint64_t>(OutputMode::hdmi) &&
            (trigger.error == Error::no_hdmi || trigger.context.output.native == -ENODEV))
            ++c.output_losses;
    }
    add(trigger.kind, port, trigger.error, trigger.context, now, before);
    s.current = before; // The normal sampler still records any simultaneous connector transition.
    if (before.at)
        last_poll_ = now - 100000000;
}
void
HdmiMonitor::dropped(std::uint64_t count) noexcept
{
    std::lock_guard lock(mutex_);
    if (storage_->summary.queue_drops != count) {
        storage_->summary.queue_drops = count;
        save_header();
    }
}
void
HdmiMonitor::summary(HdmiSummary &out) const noexcept
{
    std::lock_guard lock(mutex_);
    out = storage_->summary;
}
std::size_t
HdmiMonitor::events(std::uint64_t after, std::span<char> out) const noexcept
{
    std::lock_guard lock(mutex_);
    const auto &s = storage_->summary;
    Json j(out);
    const auto oldest = s.total > history_size ? s.total - history_size + 1 : 1;
    j.text("{\"total\":");
    j.counter(s.total);
    j.text(",\"truncated\":");
    j.boolean(after < oldest - 1);
    j.text(",\"events\":[");
    unsigned emitted{};
    for (auto id = std::max(oldest, after == UINT64_MAX ? after : after + 1);
         id <= s.total && emitted < 32;
         ++id) {
        const auto &e = storage_->episodes[(id - 1) % history_size];
        if (e.id != id)
            continue;
        if (emitted++)
            j.text(",");
        json_episode(j, e, false);
    }
    j.text("]}");
    return j.size();
}
std::size_t
HdmiMonitor::details(std::uint64_t id, std::span<char> out) const noexcept
{
    std::lock_guard lock(mutex_);
    const auto &e = storage_->episodes[(id ? id - 1 : 0) % history_size];
    if (!id || e.id != id)
        return 0;
    Json j(out);
    json_episode(j, e, true);
    return j.size();
}
void
json_hdmi_summary(Json &j, const HdmiSummary &s, const HdmiContext &context) noexcept
{
    j.text("{\"total\":");
    j.counter(s.total);
    j.text(",\"retained\":");
    j.counter(s.retained);
    j.text(",\"tracking_since_utc_ms\":");
    j.counter(s.tracking_since_utc);
    j.text(",\"service_since_utc_ms\":");
    j.counter(s.service_since_utc);
    j.text(",\"notifications_available\":");
    j.boolean(s.notifications_available);
    j.text(",\"persistence_available\":");
    j.boolean(s.persistence_available);
    j.text(",\"persistence_errors\":");
    j.counter(s.persistence_errors);
    j.text(",\"invalid_records\":");
    j.counter(s.invalid_records);
    j.text(",\"notification_drops\":");
    j.counter(s.notification_drops);
    j.text(",\"queue_drops\":");
    j.counter(s.queue_drops);
    j.text(",\"output_faults\":");
    j.counter(s.output_faults);
    j.text(",\"probe_failures\":");
    j.counter(s.probe_failures);
    j.text(",\"configuration_failures\":");
    j.counter(s.configuration_failures);
    j.text(",\"faults_this_service\":[");
    j.counter(s.output_faults - s.fault_baseline[0]);
    j.text(",");
    j.counter(s.probe_failures - s.fault_baseline[1]);
    j.text(",");
    j.counter(s.configuration_failures - s.fault_baseline[2]);
    j.text("]");
    j.text(",\"sampled_monotonic_ns\":");
    j.counter(s.current.at);
    j.text(",\"last_output_details\":");
    json_fault(j, context.output);
    j.text(",\"ports\":[");
    for (unsigned i = 0; i < 2; ++i) {
        if (i)
            j.text(",");
        j.text("{\"current\":");
        json_port(j, s.current.ports[i], i, false);
        const bool active =
            context.audio.value[Stat::output_mode] == static_cast<std::uint64_t>(OutputMode::hdmi) &&
            context.audio.value[Stat::state] != static_cast<std::uint64_t>(State::idle) &&
            context.output.port == static_cast<int>(i);
        j.text(",\"active\":");
        j.boolean(active);
        const auto &c = s.counters[i], &base = s.service_baseline[i];
        auto counts = [&](bool service) {
            j.text("{\"disconnects\":");
            j.counter(c.disconnects - (service ? base.disconnects : 0));
            j.text(",\"reconnects\":");
            j.counter(c.reconnects - (service ? base.reconnects : 0));
            j.text(",\"read_error_episodes\":");
            j.counter(c.read_errors - (service ? base.read_errors : 0));
            j.text(",\"hotplug_notifications\":");
            j.counter(c.hotplugs - (service ? base.hotplugs : 0));
            j.text(",\"capability_changes\":");
            j.counter(c.capability_changes - (service ? base.capability_changes : 0));
            j.text(",\"output_losses\":");
            j.counter(c.output_losses - (service ? base.output_losses : 0));
            j.text(",\"probe_failures\":");
            j.counter(c.probe_failures - (service ? base.probe_failures : 0));
            j.text("}");
        };
        j.text(",\"total\":");
        counts(false);
        j.text(",\"this_service\":");
        counts(true);
        j.text(",\"last_change_utc_ms\":");
        j.counter(c.last_change_utc);
        j.text(",\"last_reconnect_utc_ms\":");
        j.counter(c.last_reconnect_utc);
        j.text(",\"observed_disconnect_ns\":");
        if (s.current.ports[i].status.value == 0 && c.disconnected_at &&
            s.current.at >= c.disconnected_at)
            j.counter(s.current.at - c.disconnected_at);
        else
            j.text("null");
        j.text("}");
    }
    j.text("]}");
}
} // namespace netaudio::pi
