#include "pcm.hpp"
#include "server.hpp"
#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <memory>

using namespace netaudio;
using namespace netaudio::pi;
class IntegrityOutput final : public Output {
    test::Capture capture_;
    VerifyOutput verify_;
    test::CaptureRecord context_{};
    test::CaptureRecord buffered_context_{};
    std::array<std::byte, max_payload> buffered_{};
    std::size_t used_{};
    Format format_{};
    std::array<unsigned, 8> map_{0, 1, 2, 3, 4, 5, 6, 7};
    std::array<std::int32_t, max_payload / 4> converted_{};
    void
    flush_capture() noexcept
    {
        if (used_)
            capture_.record(buffered_context_, std::span(buffered_).first(used_));
        used_ = 0;
    }
    void
    append(std::span<const std::byte> bytes, std::uint32_t frames) noexcept
    {
        const auto &f = buffered_context_.format;
        const auto input_bytes = f.bitstream() ? used_ : used_ / 4 * (f.bits / 8);
        if (used_ && (context_.session != buffered_context_.session ||
                      context_.generation != buffered_context_.generation ||
                      context_.flags != buffered_context_.flags || context_.format != f ||
                      (context_.flags && context_.offset != buffered_context_.offset + input_bytes) ||
                      bytes.size() > buffered_.size() - used_))
            flush_capture();
        if (!used_) {
            buffered_context_ = context_;
            buffered_context_.aux = 0;
            buffered_context_.value0 = frames;
            buffered_context_.value1 = frames;
        }
        std::memcpy(buffered_.data() + used_, bytes.data(), bytes.size());
        used_ += bytes.size();
        ++buffered_context_.aux;
        buffered_context_.value0 = std::min<std::uint64_t>(buffered_context_.value0, frames);
        buffered_context_.value1 = std::max<std::uint64_t>(buffered_context_.value1, frames);
    }

public:
    IntegrityOutput(const char *path, bool digest, unsigned partial, int ppm)
        : capture_(path, digest), verify_(ppm, partial)
    {
    }
    Error
    prepare(const Format &format) override
    {
        flush_capture();
        format_ = format;
        return verify_.prepare(format);
    }
    void
    close() noexcept override
    {
        flush_capture();
        verify_.close();
    }
    std::uint32_t
    available() noexcept override
    {
        return verify_.available();
    }
    std::int64_t
    write(std::span<const std::byte> data, std::uint32_t frames) noexcept override
    {
        const auto limit = format_.bitstream() ? max_payload / format_.frame_bytes()
                                               : converted_.size() / format_.channels;
        const auto written =
            verify_.write(data, std::min<std::uint32_t>(frames, static_cast<std::uint32_t>(limit)));
        if (written <= 0)
            return written;
        const auto count = static_cast<std::uint32_t>(written);
        if (format_.bitstream())
            append(data.first(std::size_t(count) * format_.frame_bytes()), count);
        else {
            convert_pcm(format_, data, converted_, map_, count);
            append(std::as_bytes(std::span(converted_).first(std::size_t(count) * format_.channels)),
                   count);
        }
        return written;
    }
    OutputPosition
    position() noexcept override
    {
        return verify_.position();
    }
    // Server drains only its own VerifyOutput timerfds. The injected sink uses
    // the server's 2ms timeout, avoiding a permanently-readable foreign timerfd.
    int
    poll_fd() const noexcept override
    {
        return -1;
    }
    std::uint32_t
    period_frames() const noexcept override
    {
        return verify_.period_frames();
    }
    std::uint32_t
    buffer_frames() const noexcept override
    {
        return verify_.buffer_frames();
    }
    void
    test_context(const test::CaptureRecord &context) noexcept override
    {
        context_ = context;
    }
    void
    test_control(const Control &control, Message original) noexcept override
    {
        flush_capture();
        test::CaptureRecord record;
        record.kind = test::CaptureKind::command;
        record.session = control.session;
        record.generation = control.generation;
        record.aux = static_cast<std::uint64_t>(original);
        record.flags = static_cast<std::uint32_t>(control.error);
        record.format = control.format;
        capture_.record(record, encode(control));
    }
    bool
    finish() noexcept
    {
        flush_capture();
        capture_.finish();
        return capture_.good();
    }
};
static std::atomic<Server *> active{};
static void
stop(int)
{
    const auto saved = errno;
    if (auto *server = active.load(std::memory_order_relaxed))
        server->quit();
    errno = saved;
}
int
main(int argc, char **argv)
{
    if (argc < 4 || argc > 7)
        return 2;
    const auto port = std::strtoul(argv[1], nullptr, 10), http = std::strtoul(argv[2], nullptr, 10);
    if (!port || port > 65535 || http > 65535)
        return 2;
    const bool digest = argc > 4 && std::atoi(argv[4]) != 0;
    const auto partial = argc > 5 ? static_cast<unsigned>(std::strtoul(argv[5], nullptr, 10)) : 37U;
    const auto ppm = argc > 6 ? std::atoi(argv[6]) : 0;
    std::signal(SIGPIPE, SIG_IGN);
    std::signal(SIGTERM, stop);
    std::signal(SIGINT, stop);
    IntegrityOutput capture(argv[3], digest, partial, ppm);
    Options options;
    options.port = static_cast<std::uint16_t>(port);
    options.http_port = static_cast<std::uint16_t>(http);
    options.relaxed = true;
    options.ppm = ppm;
    options.partial = partial;
    int result;
    {
        auto server = std::make_unique<Server>(options, &capture);
        active.store(server.get());
        result = server->run();
        active.store(nullptr);
    }
    return capture.finish() ? result : 1;
}
