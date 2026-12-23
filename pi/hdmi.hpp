#pragma once
#include "diagnostics.hpp"
#include "json.hpp"
#include "output_fault.hpp"
#include <memory>
#include <mutex>

namespace netaudio::pi {
struct ConnectorStatus {
    int value{-1}, error{}, card{-1};
    char path[160]{}, raw[32]{};
};
ConnectorStatus probe_connector(unsigned port, const char *root = "/sys/class/drm") noexcept;
enum class HdmiKind : std::uint32_t {
    started,
    disconnected,
    reconnected,
    unknown,
    enabled,
    capabilities,
    hotplug,
    output_fault,
    probe_failed,
    configure_failed,
    selection,
    status_restored
};
const char *hdmi_kind_name(HdmiKind) noexcept;
struct HdmiContext {
    Control audio{};
    Format format{};
    OutputFault output{};
    std::uint64_t sampled{}, unconfirmed{};
    State previous_state{State::idle};
};
struct HdmiTrigger {
    HdmiKind kind{};
    Error error{};
    HdmiContext context{};
};
struct HdmiPort {
    ConnectorStatus status{};
    int enabled{-1}, enabled_error{}, eld_error{}, edid_error{}, modes_error{}, dpms_error{};
    std::uint32_t edid_size{}, eld_size{}, modes_size{};
    bool edid_truncated{}, eld_truncated{}, modes_truncated{};
    char dpms[32]{}, receiver[128]{};
    std::array<std::byte, 2048> edid{};
    std::array<char, 4096> eld{};
    std::array<char, 1024> modes{};
};
struct HdmiSnapshot {
    std::uint64_t at{}, metadata_at{};
    std::array<HdmiPort, 2> ports{};
};
struct HdmiCounters {
    std::uint64_t disconnects{}, reconnects{}, read_errors{}, enabled_changes{}, capability_changes{},
        hotplugs{}, output_losses{}, probe_failures{}, last_change_utc{}, last_reconnect_utc{},
        disconnected_at{}, disconnected_boot{};
};
struct HdmiSummary {
    std::uint64_t total{}, retained{}, tracking_since_utc{}, service_since_utc{}, persistence_errors{},
        invalid_records{}, notification_drops{}, queue_drops{};
    bool notifications_available{}, persistence_available{};
    std::uint64_t output_faults{}, probe_failures{}, configuration_failures{};
    std::array<std::uint64_t, 3> fault_baseline{};
    HdmiSnapshot current{};
    std::array<HdmiCounters, 2> counters{}, service_baseline{};
};
struct HdmiEpisode {
    std::uint64_t id{}, utc_ms{}, last_at{}, repeats{1}, after_due{};
    HdmiKind kind{};
    int port{-1};
    Error error{};
    bool after_valid{};
    char boot_id[48]{}, release[160]{};
    std::array<char, 4096> notification{};
    std::uint32_t notification_size{};
    bool notification_truncated{};
    HdmiContext context{};
    SystemHealth health{};
    HdmiSnapshot before{}, event{}, after{};
};
static_assert(std::is_trivially_copyable_v<HdmiEpisode>);
static_assert(sizeof(HdmiEpisode) < 65536 - 16);
struct HdmiPaths {
    const char *drm{"/sys/class/drm"};
    const char *asound{"/proc/asound"};
    const char *boot_id{"/proc/sys/kernel/random/boot_id"};
    bool notifications{true};
};
// Maintenance owns sampling and disk I/O. HTTP only copies bounded in-memory data.
// This mutex is never used by playback/network/control threads.
class HdmiMonitor {
    struct Storage;
    std::unique_ptr<Storage> storage_;
    mutable std::mutex mutex_;
    HdmiPaths paths_;
    int notifications_{-1}, journal_{-1};
    std::uint64_t last_poll_{}, last_metadata_{}, boot_fingerprint_{};
    char boot_id_[48]{};
    HealthReader health_reader_;
    HdmiSnapshot read_snapshot(std::uint64_t, bool metadata) noexcept;
    void add(HdmiKind,
             int,
             Error,
             const HdmiContext &,
             std::uint64_t,
             const HdmiSnapshot &,
             std::string_view notification = {},
             bool truncated = false) noexcept;
    void save(std::uint64_t) noexcept;
    void save_header() noexcept;

public:
    explicit HdmiMonitor(std::uint16_t endpoint, HdmiPaths paths = {});
    ~HdmiMonitor();
    void tick(std::uint64_t now, const HdmiContext &) noexcept;
    void trigger(const HdmiTrigger &, std::uint64_t now) noexcept;
    // Also used by the native tests to feed actual kernel-message wire shapes.
    void notification(std::string_view message,
                      const HdmiContext &,
                      std::uint64_t now,
                      bool truncated = false) noexcept;
    void dropped(std::uint64_t count) noexcept;
    void summary(HdmiSummary &) const noexcept;
    std::size_t events(std::uint64_t after, std::span<char>) const noexcept;
    std::size_t details(std::uint64_t id, std::span<char>) const noexcept;
};
void json_hdmi_summary(Json &, const HdmiSummary &, const HdmiContext &) noexcept;
} // namespace netaudio::pi
