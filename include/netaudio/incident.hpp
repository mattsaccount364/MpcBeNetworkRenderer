#pragma once
// clang-format off: DirectShow/Windows headers require this include order.
#include "protocol.hpp"
#include <array>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#ifdef _WIN32
#include <windows.h>
#include <io.h>
#else
#include <sys/stat.h>
#include <sys/file.h>
#include <unistd.h>
// clang-format on
#endif

namespace netaudio {
enum class Cause : std::uint64_t {
    none,
    connected,
    resumed,
    peer_closed,
    socket_error,
    heartbeat_stale,
    send_stalled,
    lease_expired,
    malformed_record,
    stale_connection,
    starved,
    output_xrun,
    output_suspended,
    output_lost,
    output_error,
    retry,
    resync,
    stopped,
    worker_exit,
    queue_full,
    version_mismatch,
    user_pause,
    user_play,
    clock_hold,
    clock_anchor,
    command_failed,
    session_busy
};
inline const char *
cause_name(Cause c) noexcept
{
    constexpr const char *names[]{"none",
                                  "connected",
                                  "resumed",
                                  "peer closed",
                                  "socket error",
                                  "heartbeat stale",
                                  "send stalled",
                                  "session lease expired",
                                  "malformed record",
                                  "stale connection",
                                  "media buffer empty",
                                  "output XRUN",
                                  "output suspended",
                                  "output disconnected",
                                  "output error",
                                  "retry",
                                  "fresh stream resync",
                                  "stopped",
                                  "worker exited",
                                  "control queue full",
                                  "protocol version mismatch",
                                  "user pause",
                                  "user play",
                                  "clock held",
                                  "clock anchored",
                                  "command failed",
                                  "endpoint busy"};
    const auto i = static_cast<std::size_t>(c);
    return i < std::size(names) ? names[i] : "unknown";
}
struct Incident {
    std::uint64_t id{}, at{}, utc_ms{}, session{}, generation{}, connection{};
    Cause cause{};
    std::int64_t native_error{};
    std::uint64_t state{}, accepted{}, consumed{}, queued{}, pending{}, movie_pts{}, detail{}, source{};
};
static_assert(sizeof(Incident) == 128);
struct IncidentHistory {
    std::uint64_t total{}, dropped{};
    std::array<Incident, 256> events{};
    void
    add(Incident e) noexcept
    {
        e.id = ++total;
        events[(total - 1) % events.size()] = e;
    }
};
// Four pre-opened, unbuffered, bounded binary journals. Used only by the
// maintenance/transport worker, never by Pi playback or HTTP threads.
class IncidentJournal {
    std::array<FILE *, 4> files_{};
    unsigned current_{};
    std::size_t bytes_{};
    bool
    lock() noexcept
    {
        if (!files_[0])
            return false;
#ifdef _WIN32
        OVERLAPPED offset{};
        return LockFileEx(reinterpret_cast<HANDLE>(_get_osfhandle(_fileno(files_[0]))),
                          LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY,
                          0,
                          1,
                          0,
                          &offset) != 0;
#else
        return flock(fileno(files_[0]), LOCK_EX | LOCK_NB) == 0;
#endif
    }
    void
    unlock() noexcept
    {
#ifdef _WIN32
        OVERLAPPED offset{};
        UnlockFileEx(reinterpret_cast<HANDLE>(_get_osfhandle(_fileno(files_[0]))), 0, 1, 0, &offset);
#else
        flock(fileno(files_[0]), LOCK_UN);
#endif
    }

public:
    explicit IncidentJournal(std::uint16_t endpoint = default_port)
    {
#ifdef _WIN32
        wchar_t base[1024]{};
        if (!GetEnvironmentVariableW(L"LOCALAPPDATA", base, 800))
            return;
        wcscat_s(base, L"\\MpcNetworkAudio");
        CreateDirectoryW(base, nullptr);
        wcscat_s(base, L"\\diagnostics");
        CreateDirectoryW(base, nullptr);
        wchar_t endpoint_dir[24]{};
        swprintf_s(endpoint_dir, L"\\%u", endpoint);
        wcscat_s(base, endpoint_dir);
        CreateDirectoryW(base, nullptr);
        for (unsigned i = 0; i < 4; ++i) {
            wchar_t path[1200]{};
            swprintf_s(path, L"%s\\incidents-%u.bin", base, i);
            _wfopen_s(&files_[i], path, L"r+b");
            if (!files_[i])
                _wfopen_s(&files_[i], path, L"w+b");
        }
#else
        const char *base = std::getenv("HOME");
        if (!base)
            return;
        char directory[1024]{}, path[1100]{};
        std::snprintf(directory, sizeof(directory), "%s/.local", base);
        mkdir(directory, 0700);
        std::snprintf(directory, sizeof(directory), "%s/.local/state", base);
        mkdir(directory, 0700);
        std::snprintf(directory, sizeof(directory), "%s/.local/state/mpc-network-audio", base);
        mkdir(directory, 0700);
        std::snprintf(
            directory, sizeof(directory), "%s/.local/state/mpc-network-audio/diagnostics", base);
        mkdir(directory, 0700);
        std::snprintf(directory,
                      sizeof(directory),
                      "%s/.local/state/mpc-network-audio/diagnostics/%u",
                      base,
                      endpoint);
        mkdir(directory, 0700);
        for (unsigned i = 0; i < 4; ++i) {
            std::snprintf(path, sizeof(path), "%s/incidents-%u.bin", directory, i);
            files_[i] = std::fopen(path, "r+b");
            if (!files_[i])
                files_[i] = std::fopen(path, "w+b");
        }
#endif
        // Append to the most recently written file, preserving previous runs.
        std::uint64_t latest{};
        for (unsigned i = 0; i < 4; ++i)
            if (files_[i]) {
                std::setvbuf(files_[i], nullptr, _IONBF, 0);
                std::fseek(files_[i], 0, SEEK_END);
                const auto size = std::ftell(files_[i]);
                if (size >= static_cast<long>(sizeof(Incident)) && size <= 1048576) {
                    Incident last{};
                    std::fseek(files_[i], -static_cast<long>(sizeof(last)), SEEK_END);
                    if (std::fread(&last, sizeof(last), 1, files_[i]) == 1 && last.utc_ms >= latest) {
                        latest = last.utc_ms;
                        current_ = i;
                        bytes_ = static_cast<std::size_t>(size);
                    }
                }
            }
        if (files_[current_])
            std::fseek(files_[current_], static_cast<long>(bytes_), SEEK_SET);
    }
    ~IncidentJournal()
    {
        for (auto *f : files_)
            if (f)
                std::fclose(f);
    }
    void
    load(IncidentHistory &history) noexcept
    {
        for (unsigned n = 1; n <= 4; ++n) {
            auto *file = files_[(current_ + n) % 4];
            if (!file)
                continue;
            std::fseek(file, 0, SEEK_END);
            const auto size = std::ftell(file);
            if (size < 0 || size > 1048576)
                continue;
            const auto start = std::max<long>(0, size - static_cast<long>(256 * sizeof(Incident)));
            std::fseek(file, start, SEEK_SET);
            Incident e{};
            while (std::fread(&e, sizeof(e), 1, file) == 1) {
                if (e.utc_ms >= 1577836800000ULL && e.utc_ms < 4102444800000ULL &&
                    static_cast<std::uint64_t>(e.cause) <=
                        static_cast<std::uint64_t>(Cause::session_busy))
                    history.add(e);
            }
        }
        if (files_[current_])
            std::fseek(files_[current_], static_cast<long>(bytes_), SEEK_SET);
    }
    bool
    write(const Incident &e) noexcept
    {
        if (!lock())
            return false;
        struct Guard {
            IncidentJournal *journal;
            ~Guard() { journal->unlock(); }
        } guard{this};
        // Other graphs/processes may share the bounded journal. Reconcile the
        // append position while holding the OS lock instead of overwriting it.
        std::uint64_t latest{}, latest_at{};
        for (unsigned i = 0; i < 4; ++i)
            if (files_[i]) {
                std::fseek(files_[i], 0, SEEK_END);
                const auto size = std::ftell(files_[i]);
                if (size >= static_cast<long>(sizeof(Incident)) && size <= 1048576) {
                    Incident last{};
                    std::fseek(files_[i], -static_cast<long>(sizeof(last)), SEEK_END);
                    if (std::fread(&last, sizeof(last), 1, files_[i]) == 1 &&
                        (last.utc_ms > latest || (last.utc_ms == latest && last.at >= latest_at))) {
                        latest = last.utc_ms;
                        latest_at = last.at;
                        current_ = i;
                        bytes_ = static_cast<std::size_t>(size);
                    }
                }
            }
        if (files_[current_])
            std::fseek(files_[current_], static_cast<long>(bytes_), SEEK_SET);
        if (bytes_ + sizeof(e) > 1048576) {
            current_ = (current_ + 1) % 4;
            bytes_ = 0;
            if (files_[current_]) {
#ifdef _WIN32
                if (_chsize_s(_fileno(files_[current_]), 0))
                    return false;
#else
                if (ftruncate(fileno(files_[current_]), 0))
                    return false;
#endif
                std::rewind(files_[current_]);
            }
        }
        if (!files_[current_] || std::fwrite(&e, sizeof(e), 1, files_[current_]) != 1)
            return false;
        bytes_ += sizeof(e);
        return true;
    }
};
} // namespace netaudio
