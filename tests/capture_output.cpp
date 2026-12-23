#include "pcm.hpp"
#include "server.hpp"
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <signal.h>
#include <vector>

using namespace netaudio;
using namespace netaudio::pi;

class CaptureOutput final : public Output {
    VerifyOutput verify_{0, 37};
    Format format_{};
    std::array<unsigned, 8> map_{};
    std::array<std::int32_t, max_payload / 4> converted_{};
    std::vector<std::byte> bytes_ = std::vector<std::byte>(16 * 1024 * 1024);
    std::size_t used_{};

public:
    Error
    prepare(const Format &format) override
    {
        format_ = format;
        for (unsigned i = 0; i < map_.size(); ++i)
            map_[i] = i;
        return verify_.prepare(format);
    }
    void
    close() noexcept override
    {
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
        const auto written = verify_.write(data, frames);
        if (written <= 0)
            return written;
        const auto count = static_cast<std::uint32_t>(written);
        std::span<const std::byte> result;
        if (format_.bitstream())
            result = data.first(std::size_t(count) * format_.frame_bytes());
        else {
            convert_pcm(format_, data, converted_, map_, count);
            result = std::as_bytes(std::span(converted_).first(std::size_t(count) * format_.channels));
        }
        if (result.size() > bytes_.size() - used_)
            return -ENOSPC;
        std::memcpy(bytes_.data() + used_, result.data(), result.size());
        used_ += result.size();
        return written;
    }
    OutputPosition
    position() noexcept override
    {
        return verify_.position();
    }
    int
    poll_fd() const noexcept override
    {
        return verify_.poll_fd();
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
    bool
    save(const char *path) const
    {
        auto *file = std::fopen(path, "wb");
        if (!file)
            return false;
        const bool ok = std::fwrite(bytes_.data(), 1, used_, file) == used_;
        return std::fclose(file) == 0 && ok;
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
    if (argc != 3)
        return 2;
    const auto port = std::strtoul(argv[1], nullptr, 10);
    if (!port || port > 65535)
        return 2;
    signal(SIGPIPE, SIG_IGN);
    signal(SIGTERM, stop);
    CaptureOutput capture;
    Options options;
    options.port = static_cast<std::uint16_t>(port);
    options.http_port = 0;
    options.relaxed = true;
    int result{};
    {
        auto server = std::make_unique<Server>(options, &capture);
        active.store(server.get());
        result = server->run();
        active.store(nullptr);
    }
    if (!capture.save(argv[2])) {
        std::perror("capture");
        return 1;
    }
    return result;
}
