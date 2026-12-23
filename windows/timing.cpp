#include "timing.hpp"
#include <algorithm>
#include <chrono>
#include <filesystem>
#include <format>
#include <string>
#include <windows.h>

namespace netaudio::win {
namespace {
// Choose the player's largest visible window if more than one screen is active.
// Do not send window messages or call back into the DirectShow graph.
struct PlayerWindow {
    HWND handle{};
    std::int64_t area{};
};
BOOL CALLBACK
find_window(HWND hwnd, LPARAM context)
{
    DWORD pid{};
    RECT rect{};
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == GetCurrentProcessId() && IsWindowVisible(hwnd) && !IsIconic(hwnd) &&
        GetWindowRect(hwnd, &rect)) {
        auto &best = *reinterpret_cast<PlayerWindow *>(context);
        const auto area = std::int64_t(rect.right - rect.left) * (rect.bottom - rect.top);
        if (area > best.area)
            best = {hwnd, area};
    }
    return TRUE;
}
std::string
display()
{
    // Windows' configured rational refresh rate, not a measurement of video delivery.
    DISPLAYCONFIG_PATH_INFO paths[16]{};
    DISPLAYCONFIG_MODE_INFO modes[32]{};
    UINT32 count = 16, size = 32;
    if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &count, paths, &size, modes, nullptr) != ERROR_SUCCESS)
        return "null";
    MONITORINFOEXW monitor{};
    if (count > 1) {
        PlayerWindow window;
        EnumWindows(find_window, reinterpret_cast<LPARAM>(&window));
        monitor.cbSize = sizeof(monitor);
        if (!window.handle ||
            !GetMonitorInfoW(MonitorFromWindow(window.handle, MONITOR_DEFAULTTONULL), &monitor))
            return "null";
    }
    for (UINT32 i = 0; i < count; ++i) {
        const auto &source = paths[i].sourceInfo;
        if (count > 1) {
            DISPLAYCONFIG_SOURCE_DEVICE_NAME name{};
            name.header = {
                DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME, sizeof(name), source.adapterId, source.id};
            if (DisplayConfigGetDeviceInfo(&name.header) != ERROR_SUCCESS ||
                wcscmp(monitor.szDevice, name.viewGdiDeviceName) != 0)
                continue;
        }
        const auto &rate = paths[i].targetInfo.refreshRate;
        if (source.modeInfoIdx >= size ||
            modes[source.modeInfoIdx].infoType != DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE ||
            !rate.Numerator || !rate.Denominator)
            continue;
        const auto &mode = modes[source.modeInfoIdx].sourceMode;
        return std::format(R"("{}x{}@{:.3f}Hz")",
                           mode.width,
                           mode.height,
                           static_cast<double>(rate.Numerator) / rate.Denominator);
    }
    return "null";
}

// Eight fixed slots per endpoint. A second graph cannot truncate an active
// trace, and the CLI can read complete lines while the first graph is playing.
HANDLE
open_trace(std::uint16_t port)
{
    wchar_t local[1024]{};
    const auto length = GetEnvironmentVariableW(L"LOCALAPPDATA", local, 1024);
    if (!length || length >= 1024)
        return INVALID_HANDLE_VALUE;
    const auto folder =
        std::filesystem::path(local) / L"MpcNetworkAudio" / L"diagnostics" / std::to_wstring(port);
    std::filesystem::create_directories(folder);
    struct Slot {
        std::filesystem::path path;
        FILETIME modified{};
    };
    std::array<Slot, 8> slots{};
    for (std::size_t i = 0; i < slots.size(); ++i) {
        auto &slot = slots[i];
        slot.path = folder / std::format(L"timing-{}.jsonl", i);
        WIN32_FILE_ATTRIBUTE_DATA data{};
        if (GetFileAttributesExW(slot.path.c_str(), GetFileExInfoStandard, &data))
            slot.modified = data.ftLastWriteTime;
    }
    std::sort(slots.begin(), slots.end(), [](const Slot &a, const Slot &b) {
        return CompareFileTime(&a.modified, &b.modified) < 0;
    });
    for (const auto &slot : slots) {
        const auto file = CreateFileW(slot.path.c_str(),
                                      GENERIC_WRITE,
                                      FILE_SHARE_READ,
                                      nullptr,
                                      CREATE_ALWAYS,
                                      FILE_ATTRIBUTE_NORMAL,
                                      nullptr);
        if (file != INVALID_HANDLE_VALUE)
            return file;
    }
    return INVALID_HANDLE_VALUE;
}

struct Trace {
    HANDLE file{INVALID_HANDLE_VALUE};
    std::uint64_t playback{}, started{}, sampled{};
    unsigned entries{};
    ~Trace() { close(); }
    void
    close() noexcept
    {
        if (file != INVALID_HANDLE_VALUE)
            CloseHandle(file);
        file = INVALID_HANDLE_VALUE;
        started = sampled = entries = 0;
    }
    void
    write(const TimingPoint &p)
    {
        if (file == INVALID_HANDLE_VALUE || (entries >= 256 && p.event != "stop"))
            return;
        if (p.event == "sample") {
            // Telemetry is nominally 1 Hz. Allow scheduling jitter but suppress
            // the extra 100 ms telemetry messages used to deliver incidents.
            if (sampled && p.at < sampled + 900000000ULL)
                return;
            sampled = p.at;
        }
        auto line = std::format(
            R"({{"event":"{}","qpc_ns":{},"session":{},"generation":{},"connection":{},"clock":"{}")",
            p.event,
            p.at,
            p.session,
            p.generation,
            p.connection,
            p.source);
        if (p.event == "run") {
            using namespace std::chrono;
            const auto utc = duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
            line += std::format(
                R"(,"utc_ms":{},"pid":{},"playback":{},"encoding":{},"rate":{},"channels":{},"bits":{})",
                utc,
                GetCurrentProcessId(),
                p.playback,
                static_cast<unsigned>(p.format.encoding),
                p.format.rate,
                p.format.channels,
                p.format.bits);
        }
        if (p.event == "run" || p.event == "sample" || p.event == "stop")
            line += ",\"display\":" + display();
        if (p.event == "run" || p.event == "anchor" || p.event == "reanchor")
            line += std::format(R"(,"graph_start_100ns":{})", p.value);
        if (p.event == "anchor" || p.event == "reanchor")
            line += std::format(R"(,"first_frame":{},"first_pts_100ns":{},"pi_ns":{})",
                                p.first_frame,
                                static_cast<std::int64_t>(p.first_pts),
                                p.pi_ns);
        if (p.event == "segment")
            line += std::format(R"(,"start_100ns":{})", p.value);
        if (p.event == "disconnect")
            line += std::format(R"(,"error":{})", p.value);
        if (p.event == "sample")
            line += std::format(
                R"(,"reference_100ns":{},"held":{},"paused":{},"state":{},"age_ns":{},"pi_ns":{},"movie_100ns":{},"carrier_frames":{},"consumed_bytes":{})",
                p.value,
                p.held,
                p.paused,
                p.state,
                p.age,
                p.pi_ns,
                static_cast<std::int64_t>(p.movie_pts),
                p.frames,
                p.consumed);
        line += "}\n";
        DWORD written{};
        if (!WriteFile(file, line.data(), static_cast<DWORD>(line.size()), &written, nullptr) ||
            written != line.size())
            close();
        ++entries;
    }
};
} // namespace

TimingLog::TimingLog() noexcept
{
    try {
        worker_ = std::jthread([this] { run(); });
    } catch (...) {
        // Diagnostics are best effort, including thread creation.
    }
}
TimingLog::~TimingLog()
{
    {
        std::lock_guard lock(mutex_);
        closing_ = true;
    }
    ready_.notify_one();
    if (worker_.joinable())
        worker_.join();
}
void
TimingLog::run() noexcept
{
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    Trace trace;
    std::array<TimingPoint, 32> preroll{};
    std::size_t count{};
    for (;;) {
        TimingPoint point;
        {
            std::unique_lock lock(mutex_);
            ready_.wait(lock, [&] { return closing_ || read_ != write_; });
            if (read_ == write_)
                return;
            point = queue_[read_++ % queue_.size()];
        }
        try {
            if (point.playback != trace.playback) {
                if (point.event == "sample" || point.event == "stop" ||
                    (trace.started && point.event != "run"))
                    continue;
                trace.close();
                trace.playback = point.playback;
                count = 0;
            }
            if (point.event == "stop") {
                sample_until.store(0);
                trace.write(point);
                trace.close();
                count = 0;
            } else if (!trace.started) {
                // Probing the filter and opening a property page must not evict playback history.
                if (point.event != "run") {
                    if (count < preroll.size())
                        preroll[count++] = point;
                    continue;
                }
                trace.started = point.at;
                trace.file = open_trace(point.port);
                sample_until.store(point.at + 60000000000ULL);
                for (std::size_t i = 0; i < count; ++i)
                    trace.write(preroll[i]);
                trace.write(point);
            } else if (point.at <= sample_until.load())
                trace.write(point);
        } catch (...) {
            // An inaccessible diagnostics folder or formatting failure must never stop playback.
            sample_until.store(0);
            trace.close();
        }
    }
}
} // namespace netaudio::win
