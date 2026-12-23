#include "output.hpp"
#include "hdmi.hpp"
#include "pcm.hpp"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <netaudio/eld.hpp>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>

namespace netaudio::pi {
std::uint64_t
monotonic_ns() noexcept
{
    timespec t{};
    clock_gettime(CLOCK_MONOTONIC, &t);
    return std::uint64_t(t.tv_sec) * 1000000000 + std::uint64_t(t.tv_nsec);
}
VerifyOutput::VerifyOutput(int ppm, std::uint32_t partial, VerifyFault fault)
    : partial_(partial), ppm_(ppm), fault_(fault)
{
    timer_ = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);
    if (fault == VerifyFault::disconnected) {
        int fds[2];
        if (pipe2(fds, O_CLOEXEC | O_NONBLOCK) == 0) {
            disconnected_fd_ = fds[0];
            ::close(fds[1]); // Permanently readable HUP, like a lost device fd.
        }
    }
}
VerifyOutput::~VerifyOutput()
{
    if (disconnected_fd_ >= 0)
        ::close(disconnected_fd_);
    if (timer_ >= 0)
        ::close(timer_);
}
Error
VerifyOutput::prepare(const Format &f)
{
    format_ = f;
    written_ = last_played_ = 0;
    epoch_ = 0;
    native_ = 0;
    fault_pause_ = 0;
    fault_at_ = monotonic_ns() + 1500000000;
    itimerspec t{};
    t.it_value.tv_nsec = t.it_interval.tv_nsec = 10000000;
    if (timer_ < 0 || timerfd_settime(timer_, 0, &t, nullptr) < 0)
        return Error::output;
    return Error::ok;
}
void
VerifyOutput::close() noexcept
{
    itimerspec t{};
    if (timer_ >= 0)
        timerfd_settime(timer_, 0, &t, nullptr);
    epoch_ = written_ = last_played_ = 0;
}
OutputPosition
VerifyOutput::position() noexcept
{
    const auto now = monotonic_ns();
    if (!fault_fired_ && fault_ >= VerifyFault::suspended && epoch_ && now >= fault_at_) {
        fault_fired_ = true;
        fault_pause_ = now;
        native_ = fault_ == VerifyFault::suspended ? -ESTRPIPE
                  : fault_ == VerifyFault::xrun    ? -EPIPE
                                                   : -ENODEV;
    }
    if (native_ && fault_pause_)
        return {last_played_,
                now,
                written_ - last_played_,
                native_ == -ESTRPIPE ? Error::recovering
                : native_ == -EPIPE  ? Error::underrun
                                     : Error::no_hdmi};
    if (!epoch_)
        return {0, now, written_, Error::ok};
    const auto elapsed = now - epoch_;
    const long double exact =
        static_cast<long double>(elapsed) * format_.rate * (1000000 + ppm_) / 1000000000000000.0L;
    const auto target = static_cast<std::uint64_t>(exact);
    const bool starved = target > written_ + format_.rate / 1000;
    last_played_ = std::min(target, written_);
    return {last_played_, now, written_ - last_played_, starved ? Error::underrun : Error::ok};
}
std::uint32_t
VerifyOutput::available() noexcept
{
    const auto p = position();
    const auto cap = format_.rate / 10;
    return p.pending < cap ? static_cast<std::uint32_t>(cap - p.pending) : 0;
}
std::int64_t
VerifyOutput::write(std::span<const std::byte>, std::uint32_t frames) noexcept
{
    if (!fault_fired_ && (fault_ == VerifyFault::again || fault_ == VerifyFault::interrupted) &&
        epoch_ && monotonic_ns() >= fault_at_) {
        fault_fired_ = true;
        native_ = fault_ == VerifyFault::again ? -EAGAIN : -EINTR;
        return native_;
    }
    native_ = 0;
    auto n = std::min(frames, available());
    if (partial_)
        n = std::min(n, partial_);
    written_ += n;
    if (!epoch_ && written_ >= format_.rate / 10)
        epoch_ = monotonic_ns();
    return n;
}
Error
VerifyOutput::recover() noexcept
{
    if (native_ == -ESTRPIPE && fault_pause_) {
        epoch_ += monotonic_ns() - fault_pause_;
        fault_pause_ = 0;
        native_ = 0;
        return Error::ok;
    }
    return Error::expired;
}

bool
AlsaOutput::connected(unsigned &port, OutputFault *details) noexcept
{
    bool found{};
    for (unsigned p = 0; p < 2; ++p) {
        const auto probe = probe_connector(p);
        if (details) {
            details->connector_status[p] = probe.value;
            details->connector_errno[p] = probe.error;
        }
        if (probe.value == 1 && !found) {
            port = p;
            found = true;
        }
    }
    return found;
}
bool
AlsaOutput::disconnected() noexcept
{
    // Missing/unreadable sysfs is not evidence of a disconnected cable.
    return probe_connector(0).value == 0 && probe_connector(1).value == 0;
}
Error
AlsaOutput::supports(const Format &f, OutputFault *details, bool dtshd_capable) noexcept
{
    OutputFault result;
    result.operation = OutputOperation::connector;
    auto finish = [&](Error e) {
        result.error = e;
        result.at = e == Error::ok ? 0 : monotonic_ns();
        if (details)
            *details = result;
        return e;
    };
    if (!f.valid())
        return finish(Error::unsupported);
    unsigned port{};
    if (!connected(port, &result))
        return finish(Error::no_hdmi);
    result.port = static_cast<int>(port);
    result.operation = OutputOperation::eld;
    char path[128];
    std::array<char, 16384> text{};
    bool readable{};
    int last_error{};
    // vc4 exposes eld#0; older HDA paths use eld#0.0.
    for (const auto *suffix : {"eld#0", "eld#0.0"}) {
        std::snprintf(path, sizeof(path), "/proc/asound/vc4hdmi%u/%s", port, suffix);
        const int fd = open(path, O_RDONLY | O_CLOEXEC);
        if (fd < 0) {
            last_error = errno;
            continue;
        }
        std::snprintf(result.device, sizeof(result.device), "%s", path);
        const auto count = read(fd, text.data(), text.size());
        if (count < 0)
            last_error = errno;
        ::close(fd);
        readable |= count > 0;
        if (count > 0 && hdmi_supports({text.data(), static_cast<std::size_t>(count)}, f, dtshd_capable))
            return finish(Error::ok);
    }
    result.native = readable ? 0 : -last_error;
    return finish(Error::unsupported);
}
void
AlsaOutput::capture(OutputOperation operation, Error error, int native, int state) noexcept
{
    if (fault_.at)
        return;
    fault_.at = monotonic_ns();
    fault_.operation = operation;
    fault_.error = error;
    fault_.native = native;
    fault_.pcm_state = state < 0 ? last_state_ : state;
    const auto name = output_operation_name(operation);
    const auto length = std::min(std::strlen(name), sizeof(fault_.call) - 1);
    std::memcpy(fault_.call, name, length);
    fault_.call[length] = 0;
    fault_.available = last_available_;
    fault_.delay = last_delay_;
}
bool
AlsaOutput::check(int result, OutputOperation operation, Error error, const char *call) noexcept
{
    if (result >= 0)
        return true;
    native_ = result;
    const bool first = !fault_.at;
    capture(operation, result == -ENODEV ? Error::no_hdmi : error, result);
    if (first && call) {
        const auto length = std::min(std::strlen(call), sizeof(fault_.call) - 1);
        std::memcpy(fault_.call, call, length);
        fault_.call[length] = 0;
    }
    return false;
}
Error
AlsaOutput::prepare(const Format &f)
{
    close();
    native_ = 0;
    fault_ = {};
    last_available_ = last_delay_ = 0;
    last_state_ = -1;
    format_ = f;
    unsigned port{};
    const auto supported = supports(f, &fault_, dtshd_capable_);
    if (supported != Error::ok)
        return supported;
    if (!connected(port, &fault_)) {
        capture(OutputOperation::connector, Error::no_hdmi, 0);
        return Error::no_hdmi;
    }
    fault_.port = static_cast<int>(port);
    unsigned aes3 = 1;
    switch (f.rate) {
        case 32000:
            aes3 = 3;
            break;
        case 44100:
            aes3 = 0;
            break;
        case 48000:
            aes3 = 2;
            break;
        case 88200:
            aes3 = 8;
            break;
        case 96000:
            aes3 = 10;
            break;
        case 176400:
            aes3 = 12;
            break;
        case 192000:
            aes3 = 14;
            break;
    }
    if (f.bitstream() && f.channels == 8)
        aes3 = 9;
    std::snprintf(device_,
                  sizeof(device_),
                  "hdmi:CARD=vc4hdmi%u,DEV=0,AES0=%u,AES1=130,AES2=0,AES3=%u",
                  port,
                  f.bitstream() ? 6U : 4U,
                  aes3);
    std::snprintf(fault_.device, sizeof(fault_.device), "%s", device_);
    int err = snd_pcm_open(&pcm_,
                           device_,
                           SND_PCM_STREAM_PLAYBACK,
                           SND_PCM_NONBLOCK | SND_PCM_NO_AUTO_RESAMPLE | SND_PCM_NO_AUTO_CHANNELS |
                               SND_PCM_NO_AUTO_FORMAT | SND_PCM_NO_SOFTVOL);
    if (err < 0) {
        check(err, OutputOperation::open, Error::output);
        pcm_ = nullptr;
        return err == -ENODEV ? Error::no_hdmi : Error::output;
    }
    snd_pcm_hw_params_t *hw{};
    snd_pcm_hw_params_alloca(&hw);
    unsigned rate = f.rate, period_us = 10000, buffer_us = 100000;
    int direction{};
    auto hw_ok = [&](int n, const char *name) {
        return check(n, OutputOperation::hardware_parameters, Error::unsupported, name);
    };
    if (!hw_ok(snd_pcm_hw_params_any(pcm_, hw), "snd_pcm_hw_params_any") ||
        !hw_ok(snd_pcm_hw_params_set_access(pcm_, hw, SND_PCM_ACCESS_RW_INTERLEAVED),
               "snd_pcm_hw_params_set_access") ||
        !hw_ok(snd_pcm_hw_params_set_format(
                   pcm_, hw, f.bitstream() ? SND_PCM_FORMAT_S16_LE : SND_PCM_FORMAT_S32_LE),
               "snd_pcm_hw_params_set_format") ||
        !hw_ok(snd_pcm_hw_params_set_channels(pcm_, hw, f.channels), "snd_pcm_hw_params_set_channels") ||
        !hw_ok(snd_pcm_hw_params_set_rate(pcm_, hw, rate, 0), "snd_pcm_hw_params_set_rate") ||
        !hw_ok(snd_pcm_hw_params_set_buffer_time_near(pcm_, hw, &buffer_us, &direction),
               "snd_pcm_hw_params_set_buffer_time_near") ||
        !hw_ok(snd_pcm_hw_params_set_period_time_near(pcm_, hw, &period_us, &direction),
               "snd_pcm_hw_params_set_period_time_near") ||
        !hw_ok(snd_pcm_hw_params(pcm_, hw), "snd_pcm_hw_params")) {
        close();
        return Error::unsupported;
    }
    snd_pcm_uframes_t period{}, buffer{};
    if (!check(snd_pcm_hw_params_get_period_size(hw, &period, &direction),
               OutputOperation::period,
               Error::unsupported,
               "snd_pcm_hw_params_get_period_size") ||
        !check(snd_pcm_hw_params_get_buffer_size(hw, &buffer),
               OutputOperation::period,
               Error::unsupported,
               "snd_pcm_hw_params_get_buffer_size")) {
        close();
        return Error::unsupported;
    }
    if (buffer < period * 4) {
        capture(OutputOperation::period, Error::unsupported, 0);
        close();
        return Error::unsupported;
    }
    period_ = static_cast<std::uint32_t>(period);
    buffer_ = static_cast<std::uint32_t>(buffer);
    snd_pcm_sw_params_t *sw{};
    snd_pcm_sw_params_alloca(&sw);
    auto sw_ok = [&](int n, const char *name) {
        return check(n, OutputOperation::software_parameters, Error::output, name);
    };
    if (!sw_ok(snd_pcm_sw_params_current(pcm_, sw), "snd_pcm_sw_params_current") ||
        !sw_ok(snd_pcm_sw_params_set_avail_min(pcm_, sw, period), "snd_pcm_sw_params_set_avail_min") ||
        !sw_ok(snd_pcm_sw_params_set_start_threshold(pcm_, sw, buffer),
               "snd_pcm_sw_params_set_start_threshold") ||
        !sw_ok(snd_pcm_sw_params_set_tstamp_mode(pcm_, sw, SND_PCM_TSTAMP_ENABLE),
               "snd_pcm_sw_params_set_tstamp_mode") ||
        !sw_ok(snd_pcm_sw_params_set_tstamp_type(pcm_, sw, SND_PCM_TSTAMP_TYPE_MONOTONIC),
               "snd_pcm_sw_params_set_tstamp_type") ||
        !sw_ok(snd_pcm_sw_params(pcm_, sw), "snd_pcm_sw_params")) {
        close();
        return Error::output;
    }
    for (unsigned i = 0; i < 8; ++i)
        channel_map_[i] = i;
    if (!f.bitstream()) {
        static constexpr std::array<unsigned, 8> speakers{SND_CHMAP_FL,
                                                          SND_CHMAP_FR,
                                                          SND_CHMAP_FC,
                                                          SND_CHMAP_LFE,
                                                          SND_CHMAP_RL,
                                                          SND_CHMAP_RR,
                                                          SND_CHMAP_SL,
                                                          SND_CHMAP_SR};
        std::array<unsigned, 8> input{};
        unsigned n{};
        for (unsigned bit = 0; bit < 32 && n < f.channels; ++bit)
            if (f.channel_mask & (1U << bit)) {
                unsigned pos = SND_CHMAP_UNKNOWN;
                switch (bit) {
                    case 0:
                        pos = SND_CHMAP_FL;
                        break;
                    case 1:
                        pos = SND_CHMAP_FR;
                        break;
                    case 2:
                        pos = SND_CHMAP_FC;
                        break;
                    case 3:
                        pos = SND_CHMAP_LFE;
                        break;
                    case 4:
                        pos = SND_CHMAP_RL;
                        break;
                    case 5:
                        pos = SND_CHMAP_RR;
                        break;
                    case 9:
                        pos = SND_CHMAP_SL;
                        break;
                    case 10:
                        pos = SND_CHMAP_SR;
                        break;
                    default:
                        break;
                }
                input[n++] = pos;
            }
        if (n != f.channels) {
            for (unsigned i = 0; i < f.channels; ++i)
                input[i] = speakers[i];
        }
        const snd_pcm_chmap_t *map = snd_pcm_get_chmap(pcm_);
        static constexpr std::array<unsigned, 8> fallback{SND_CHMAP_FL,
                                                          SND_CHMAP_FR,
                                                          SND_CHMAP_RL,
                                                          SND_CHMAP_RR,
                                                          SND_CHMAP_FC,
                                                          SND_CHMAP_LFE,
                                                          SND_CHMAP_SL,
                                                          SND_CHMAP_SR};
        bool valid = true;
        for (unsigned out = 0; out < f.channels; ++out) {
            unsigned pos = map && map->channels == f.channels ? map->pos[out] : fallback[out];
            bool found = false;
            for (unsigned in = 0; in < f.channels; ++in)
                if (input[in] == pos ||
                    ((pos == SND_CHMAP_RL || pos == SND_CHMAP_RR) && f.channels == 6 &&
                     input[in] == (pos == SND_CHMAP_RL ? SND_CHMAP_SL : SND_CHMAP_SR))) {
                    channel_map_[out] = in;
                    found = true;
                    break;
                }
            if (!found && f.channels == 1) {
                channel_map_[out] = 0;
                found = true;
            }
            valid &= found;
        }
        std::free(const_cast<snd_pcm_chmap_t *>(map));
        if (!valid) {
            capture(OutputOperation::channel_map, Error::unsupported, 0);
            close();
            return Error::unsupported;
        }
    }
    const auto count = snd_pcm_poll_descriptors_count(pcm_);
    // The vc4 IEC958 path exposes one descriptor. Refuse an unimplemented multi-fd backend.
    if (count != 1) {
        native_ = count < 0 ? count : 0;
        capture(OutputOperation::poll_count, Error::output, native_);
        close();
        return Error::output;
    }
    poll_count_ = static_cast<unsigned>(count);
    if (!check(snd_pcm_poll_descriptors(pcm_, poll_.data(), poll_count_),
               OutputOperation::poll_descriptors,
               Error::output) ||
        !check(snd_pcm_prepare(pcm_), OutputOperation::prepare, Error::output)) {
        close();
        return Error::output;
    }
    return Error::ok;
}
void
AlsaOutput::close() noexcept
{
    if (pcm_) {
        snd_pcm_drop(pcm_);
        snd_pcm_close(pcm_);
        pcm_ = nullptr;
    }
    written_ = last_played_ = poll_count_ = period_ = buffer_ = 0;
}
std::uint32_t
AlsaOutput::available() noexcept
{
    if (!pcm_)
        return 0;
    const auto n = snd_pcm_avail_update(pcm_);
    last_available_ = n;
    if (n < 0 && n != -EAGAIN && n != -EINTR)
        capture(OutputOperation::available,
                n == -ENODEV  ? Error::no_hdmi
                : n == -EPIPE ? Error::underrun
                              : Error::output,
                static_cast<int>(n));
    native_ = n < 0 ? static_cast<int>(n) : 0;
    return n > 0 ? static_cast<std::uint32_t>(n) : 0;
}
std::int64_t
AlsaOutput::write(std::span<const std::byte> data, std::uint32_t frames) noexcept
{
    if (!pcm_)
        return -ENODEV;
    const void *source = data.data();
    if (!format_.bitstream()) {
        frames = convert_pcm(format_, data, scratch_, channel_map_, frames);
        source = scratch_.data();
    }
    const auto n = snd_pcm_writei(pcm_, source, frames);
    if (n < 0 && n != -EAGAIN && n != -EINTR)
        capture(OutputOperation::write,
                n == -ENODEV  ? Error::no_hdmi
                : n == -EPIPE ? Error::underrun
                              : Error::output,
                static_cast<int>(n));
    native_ = n < 0 ? static_cast<int>(n) : 0;
    if (n > 0)
        written_ += static_cast<std::uint64_t>(n);
    return n;
}
OutputPosition
AlsaOutput::position() noexcept
{
    const auto now = monotonic_ns();
    if (!pcm_)
        return {0, now, 0, Error::output};
    const auto state = snd_pcm_state(pcm_);
    last_state_ = state;
    if (state == SND_PCM_STATE_SUSPENDED) {
        capture(OutputOperation::state, Error::recovering, 0, state);
        native_ = -ESTRPIPE;
        return {last_played_, now, 0, Error::recovering};
    }
    if (state == SND_PCM_STATE_XRUN) {
        capture(OutputOperation::state, Error::underrun, 0, state);
        native_ = -EPIPE;
        return {last_played_, now, 0, Error::underrun};
    }
    if (state == SND_PCM_STATE_DISCONNECTED) {
        capture(OutputOperation::state, Error::no_hdmi, 0, state);
        return {last_played_, now, 0, Error::no_hdmi};
    }
    if (fault_.at && fault_.native == -ENODEV)
        return {last_played_, now, 0, Error::no_hdmi};
    if (native_ < 0 && native_ != -EAGAIN && native_ != -EINTR)
        return {last_played_, now, 0, Error::output};
    snd_pcm_sframes_t delay{};
    const auto result = snd_pcm_delay(pcm_, &delay);
    if (result < 0) {
        native_ = result;
        if (result == -EINTR || result == -EAGAIN)
            return {last_played_, now, 0, Error::ok};
        capture(
            OutputOperation::delay, result == -ENODEV ? Error::no_hdmi : Error::output, result, state);
        return {last_played_, now, 0, result == -ENODEV ? Error::no_hdmi : Error::output};
    }
    last_delay_ = delay;
    const auto pending = delay > 0 ? std::min(written_, static_cast<std::uint64_t>(delay)) : 0;
    last_played_ = std::max(last_played_, written_ - pending);
    return {last_played_, now, pending, Error::ok};
}
Error
AlsaOutput::recover() noexcept
{
    if (!pcm_)
        return Error::expired;
    if (snd_pcm_state(pcm_) == SND_PCM_STATE_SUSPENDED) {
        const auto e = snd_pcm_resume(pcm_);
        if (e < 0 && e != -EAGAIN && e != -EINTR)
            capture(OutputOperation::resume, Error::output, e, SND_PCM_STATE_SUSPENDED);
        native_ = e;
        if (e == -EAGAIN || e == -EINTR)
            return Error::recovering;
        if (e == 0)
            return Error::ok;
    }
    // prepare/reset loses certainty about submitted frames: request a new
    // generation and decoder seek instead of inventing a consumed position.
    return Error::expired;
}
} // namespace netaudio::pi
