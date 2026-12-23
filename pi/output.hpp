#pragma once
#include "output_fault.hpp"
#include <alsa/asoundlib.h>
#include <array>
#include <cerrno>
#include <cstdint>
#include <netaudio/protocol.hpp>
#include <span>
#ifdef NETAUDIO_INTEGRITY
#include "../tests/integrity_capture.hpp"
#endif

namespace netaudio::pi {
enum class VerifyFault { none, again, interrupted, suspended, xrun, disconnected };
std::uint64_t monotonic_ns() noexcept;
struct OutputPosition {
    std::uint64_t frames{}, time_ns{}, pending{};
    Error error{Error::ok};
};
class Output {
public:
#ifdef NETAUDIO_INTEGRITY
    virtual void
    test_context(const test::CaptureRecord &) noexcept
    {
    }
    virtual void
    test_control(const Control &, Message) noexcept
    {
    }
#endif
    virtual ~Output() = default;
    virtual Error prepare(const Format &) = 0;
    virtual void close() noexcept = 0;
    virtual std::uint32_t available() noexcept = 0;
    virtual std::int64_t write(std::span<const std::byte>, std::uint32_t frames) noexcept = 0;
    virtual OutputPosition position() noexcept = 0;
    virtual int poll_fd() const noexcept = 0;
    virtual std::uint32_t period_frames() const noexcept = 0;
    virtual std::uint32_t buffer_frames() const noexcept = 0;
    virtual int
    native_error() const noexcept
    {
        return 0;
    }
    virtual Error
    recover() noexcept
    {
        return Error::output;
    }
    virtual OutputFault
    diagnostics() const noexcept
    {
        return {};
    }
};
class VerifyOutput final : public Output {
    Format format_{};
    std::uint64_t epoch_{}, written_{}, last_played_{};
    std::uint32_t partial_{};
    int timer_{-1}, disconnected_fd_{-1};
    int ppm_{};
    VerifyFault fault_{};
    std::uint64_t fault_at_{}, fault_pause_{};
    bool fault_fired_{};
    int native_{};

public:
    explicit VerifyOutput(int ppm = 0, std::uint32_t partial = 0, VerifyFault fault = VerifyFault::none);
    Error recover() noexcept override;
    int
    native_error() const noexcept override
    {
        return native_;
    }
    ~VerifyOutput() override;
    Error prepare(const Format &) override;
    void close() noexcept override;
    std::uint32_t available() noexcept override;
    std::int64_t write(std::span<const std::byte>, std::uint32_t) noexcept override;
    OutputPosition position() noexcept override;
    int
    poll_fd() const noexcept override
    {
        return native_ == -ENODEV && disconnected_fd_ >= 0 ? disconnected_fd_ : timer_;
    }
    std::uint32_t
    period_frames() const noexcept override
    {
        return format_.rate / 100;
    }
    std::uint32_t
    buffer_frames() const noexcept override
    {
        return format_.rate / 10;
    }
};
class AlsaOutput final : public Output {
    const bool dtshd_capable_{};
    snd_pcm_t *pcm_{};
    Format format_{};
    std::array<std::int32_t, max_payload / 4> scratch_{};
    std::array<unsigned, 8> channel_map_{};
    std::array<pollfd, 16> poll_{};
    unsigned poll_count_{};
    int native_{};
    std::uint64_t written_{}, last_played_{};
    std::uint32_t period_{}, buffer_{};
    char device_[160]{};
    OutputFault fault_{};
    std::int64_t last_available_{}, last_delay_{};
    int last_state_{-1};
    void capture(OutputOperation, Error, int native, int state = -1) noexcept;
    bool check(int result, OutputOperation, Error, const char *call = nullptr) noexcept;

public:
    explicit AlsaOutput(bool dtshd_capable = false) : dtshd_capable_(dtshd_capable) {}
    Error prepare(const Format &) override;
    void close() noexcept override;
    ~AlsaOutput() override { close(); }
    std::uint32_t available() noexcept override;
    std::int64_t write(std::span<const std::byte>, std::uint32_t) noexcept override;
    OutputPosition position() noexcept override;
    int
    poll_fd() const noexcept override
    {
        return poll_count_ ? poll_[0].fd : -1;
    }
    std::uint32_t
    period_frames() const noexcept override
    {
        return period_;
    }
    std::uint32_t
    buffer_frames() const noexcept override
    {
        return buffer_;
    }
    static bool connected(unsigned &port, OutputFault *details = nullptr) noexcept;
    int
    native_error() const noexcept override
    {
        return native_;
    }
    Error recover() noexcept override;
    static bool disconnected() noexcept;
    static Error supports(const Format &,
                          OutputFault *details = nullptr,
                          bool dtshd_capable = false) noexcept;
    OutputFault
    diagnostics() const noexcept override
    {
        return fault_;
    }
};
} // namespace netaudio::pi
