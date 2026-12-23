#include "server.hpp"
#include "http.hpp"
#include "iec61937.hpp"
#include "pcm.hpp"
#include <algorithm>
#include <array>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <unistd.h>

extern "C" {
std::atomic<int> netaudio_playing{0};
}
extern "C" std::uint64_t netaudio_allocation_count() __attribute__((weak));
extern "C" bool netaudio_guard_active() __attribute__((weak));
namespace netaudio::pi {
namespace {
void
drain_event(int fd) noexcept
{
    std::uint64_t n;
    while (read(fd, &n, sizeof(n)) > 0) {
    }
}
bool
socket_options(int fd) noexcept
{
    int one = 1, bytes = 131072;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &bytes, sizeof(bytes));
    setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &bytes, sizeof(bytes));
    int actual{};
    socklen_t size = sizeof(actual);
    return getsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &actual, &size) == 0 && actual == 1;
}
void
close_socket(int &fd) noexcept
{
    if (fd >= 0) {
        shutdown(fd, SHUT_RDWR);
        close(fd);
        fd = -1;
    }
}
void
affinity(bool playback) noexcept
{
    cpu_set_t cpus;
    CPU_ZERO(&cpus);
    const auto n = sysconf(_SC_NPROCESSORS_ONLN);
    for (int c = 0; c < n; ++c)
        if (playback ? (c == n - 1) : (c < n - 1 || n == 1))
            CPU_SET(c, &cpus);
    pthread_setaffinity_np(pthread_self(), sizeof(cpus), &cpus);
}
} // namespace
Server::Server(Options o, Output *verification_output)
    : options_(o), verification_output_(verification_output), verify_(o.ppm, o.partial, o.fault),
      alsa_(o.hdmi_dtshd_capable), journal_(o.port), hdmi_(o.port)
{
    IncidentHistory previous;
    journal_.load(previous);
    incident_history_.publish(previous);
    playback_wake_ = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    network_wake_ = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    http_ = std::make_unique<HttpMonitor>(*this, o.http_port, o.port);
    receiver_ = std::jthread([this] { receive_loop(); });
    playback_ = std::jthread([this] { playback_loop(); });
    maintenance_ = std::jthread([this] { maintenance_loop(); });
    observer_ = std::jthread([this] { http_->run(quitting_); });
}
Server::~Server()
{
    quit();
    receiver_.join();
    playback_.join();
    maintenance_.join();
    observer_.join();
    if (playback_wake_ >= 0)
        close(playback_wake_);
    if (network_wake_ >= 0)
        close(network_wake_);
}
void
Server::wake(int fd) noexcept
{
    std::uint64_t one = 1;
    const auto ignored = write(fd, &one, sizeof(one));
    (void)ignored;
}
void
Server::quit() noexcept
{
    quitting_.store(true);
    wake(playback_wake_);
    wake(network_wake_);
    if (http_)
        http_->wake();
}
void
Server::quiesce_receiver() noexcept
{
    ingest_enabled_.store(false, std::memory_order_release);
    wake(network_wake_);
    while (!receiver_idle_.load(std::memory_order_acquire) && !quitting_.load()) {
        timespec t{0, 1000000};
        nanosleep(&t, nullptr);
    }
}
Control
Server::snapshot() const noexcept
{
    Control result;
    result.type = Message::stats;
    result.session = session_.load();
    result.connection = connection_.load();
    std::uint64_t before{}, after{};
    do {
        before = snapshot_version_.load(std::memory_order_acquire);
        if (before & 1)
            continue;
        for (std::size_t i = 0; i < stat_count; ++i)
            result.value[i] = stats_[i].load(std::memory_order_relaxed);
        result.generation = published_generation_.load(std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_acq_rel);
        after = snapshot_version_.load(std::memory_order_acquire);
    } while (before != after || (before & 1));
    result.value[Stat::input_crc] = input_crc_.load();
    result.value[Stat::data_errors] = data_errors_.load();
    result.value[Stat::media_records] = records_.load();
    result.value[Stat::allocations] = netaudio_allocation_count ? netaudio_allocation_count() : 0;
    result.value[Stat::allocation_guard_active] =
        netaudio_guard_active && netaudio_guard_active() ? 1 : 0;
    return result;
}
bool
Server::try_diagnostics(Diagnostics &result) const noexcept
{
    std::array<std::uint64_t, 14> extra{};
    for (unsigned attempt = 0; attempt < 8; ++attempt) {
        const auto before = snapshot_version_.load(std::memory_order_acquire);
        if (before & 1)
            continue;
        for (std::size_t i = 0; i < stat_count; ++i)
            result.audio.value[i] = stats_[i].load(std::memory_order_relaxed);
        for (std::size_t i = 0; i < extra.size(); ++i)
            extra[i] = observed_[i].load(std::memory_order_relaxed);
        result.audio.generation = published_generation_.load(std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_acq_rel);
        if (before != snapshot_version_.load(std::memory_order_acquire))
            continue;
        result.audio.session = session_.load();
        result.audio.value[Stat::input_crc] = input_crc_.load();
        result.audio.value[Stat::data_errors] = data_errors_.load();
        result.audio.value[Stat::media_records] = records_.load();
        result.audio.value[Stat::allocations] =
            netaudio_allocation_count ? netaudio_allocation_count() : 0;
        result.audio.value[Stat::allocation_guard_active] =
            netaudio_guard_active && netaudio_guard_active();
        result.format = {static_cast<Encoding>(extra[0]),
                         static_cast<std::uint32_t>(extra[1]),
                         static_cast<std::uint32_t>(extra[2]),
                         static_cast<std::uint32_t>(extra[3]),
                         static_cast<std::uint32_t>(extra[4]),
                         static_cast<std::uint32_t>(extra[5]),
                         static_cast<std::uint32_t>(extra[6])};
        result.format_known = extra[7];
        result.configuration = extra[8];
        result.errors_total = extra[9];
        result.underruns_total = extra[10];
        result.last_fault = static_cast<Error>(extra[11]);
        result.last_fault_ns = extra[12];
        result.eos = extra[13];
        result.connection = connection_.load();
        result.control_connected = control_connected_.load();
        result.resumed = resumed_.load();
        result.max_receive_gap_ns = media_max_gap_ns_.load();
        const auto received = media_last_ns_.load();
        result.receive_age_ns = received ? monotonic_ns() - received : 0;
        result.event_drops = event_drops_.load();
        result.output_native = output_native_.load();
        if (!output_details_.read(result.output))
            continue;
        client_telemetry_.read(result.client);
        transport_monitor_.read(result.transport_health);
        result.partial_bytes = partial_bytes_.load();
        result.media_rtt_us = media_rtt_us_.load();
        result.media_retransmissions = media_retransmissions_.load();
        std::atomic_thread_fence(std::memory_order_acq_rel);
        if (before != snapshot_version_.load(std::memory_order_acquire) ||
            result.audio.generation != generation_.load())
            continue;
        if (!playback_monitor_.read(result.playback) || !attempts_monitor_.read(result.attempts) ||
            !codec_monitor_.read(result.codec))
            continue;
        return true;
    }
    return false;
}
void
Server::receive_loop()
{
    pthread_setname_np(pthread_self(), "audio-network");
    affinity(false);
    std::array<std::byte, max_payload> payload{};
    DataBytes header{};
    int fd = -1;
    std::size_t hdone{}, pdone{};
    Data data{};
    Format format{};
    bool waiting_push{};
    CodecInspector inspector;
    std::uint64_t tcp_sample{}, receive_after{};
    while (!quitting_.load()) {
        if (fd >= 0 && monotonic_ns() - tcp_sample >= 1000000000) {
            tcp_info info{};
            socklen_t length = sizeof(info);
            if (getsockopt(fd, IPPROTO_TCP, TCP_INFO, &info, &length) == 0) {
                media_rtt_us_.store(info.tcpi_rtt);
                media_retransmissions_.store(info.tcpi_total_retrans);
            }
            tcp_sample = monotonic_ns();
        }
        if (!ingest_enabled_.load(std::memory_order_acquire)) {
            close_socket(fd);
            int p = pending_media_.exchange(-1);
            close_socket(p);
            receiver_idle_.store(true, std::memory_order_release);
            hdone = pdone = 0;
            partial_bytes_.store(0);
            waiting_push = false;
            receive_after = 0;
        }
        if (ingest_enabled_.load() && fd < 0) {
            fd = pending_media_.exchange(-1, std::memory_order_acquire);
            if (fd >= 0) {
                receiver_idle_.store(false);
                format = network_format_;
                hdone = pdone = 0;
                partial_bytes_.store(0);
                waiting_push = false;
                receive_after = 0;
                inspector.reset(format, generation_.load());
                codec_monitor_.publish(inspector.info());
            }
        }
        if (fd >= 0 && waiting_push) {
            if (data.connection != connection_.load() || data.generation != generation_.load() ||
                data.offset != ring_.accepted() || data.bytes % format.frame_bytes()) {
                data_errors_.fetch_add(1);
                if (data.connection == connection_.load() && data.generation == generation_.load())
                    protocol_fault_generation_.store(generation_.load());
                if (!receive_incidents_.push({0,
                                              monotonic_ns(),
                                              0,
                                              session_.load(),
                                              generation_.load(),
                                              connection_.load(),
                                              Cause::malformed_record,
                                              0,
                                              0,
                                              ring_.accepted(),
                                              0,
                                              0,
                                              0,
                                              0,
                                              data.offset}))
                    event_drops_.fetch_add(1);
                close_socket(fd);
                waiting_push = false;
                receiver_idle_.store(true);
                continue;
            }
            if (ring_.push(data, {payload.data(), data.bytes})) {
                const auto t = monotonic_ns(), previous = media_last_ns_.exchange(t);
                if (previous)
                    media_max_gap_ns_.store(std::max(media_max_gap_ns_.load(), t - previous));
                if (inspector.feed({payload.data(), data.bytes}))
                    codec_monitor_.publish(inspector.info());
                input_crc_.store(crc64(input_crc_.load(), {payload.data(), data.bytes}));
                records_.fetch_add(1);
                hdone = pdone = 0;
                partial_bytes_.store(0);
                waiting_push = false;
                wake(playback_wake_);
                // Fill the first ten seconds freely, then keep growing the full
                // read-ahead at no more than twice the negotiated carrier rate.
                // Start each delay here so blocked/idle time cannot bank credit.
                const auto rate = format.bytes_per_second();
                receive_after =
                    ring_.queued() >= rate * 10
                        ? monotonic_ns() +
                              (std::uint64_t(data.bytes) * 1000000000 + 2 * rate - 1) / (2 * rate)
                        : 0;
            }
        }
        if (fd >= 0 && ring_.queued() < format.bytes_per_second() * 10)
            receive_after = 0;
        const auto now = monotonic_ns();
        const bool pacing = fd >= 0 && !hdone && now < receive_after;
        int timeout = 100;
        if (waiting_push)
            timeout = 2;
        else if (pacing)
            timeout =
                static_cast<int>(std::min<std::uint64_t>(20, (receive_after - now + 999999) / 1000000));
        // events=0 still reports POLLERR/POLLHUP immediately. Exclude the
        // socket entirely while blocked, retaining the complete pending record.
        pollfd fds[2]{{network_wake_, POLLIN, 0}, {waiting_push || pacing ? -1 : fd, POLLIN, 0}};
        const int n = poll(fds, 2, timeout);
        if (n < 0 && errno != EINTR)
            break;
        if (fds[0].revents & POLLIN)
            drain_event(network_wake_);
        if (fd < 0 || waiting_push || pacing)
            continue;
        if ((fds[1].revents & (POLLERR | POLLNVAL)) ||
            ((fds[1].revents & POLLHUP) && !(fds[1].revents & POLLIN))) {
            close_socket(fd);
            receiver_idle_.store(true);
            continue;
        }
        if (!(fds[1].revents & POLLIN))
            continue;
        auto *target = hdone < header.size() ? header.data() + hdone : payload.data() + pdone;
        const auto need =
            hdone < header.size() ? header.size() - hdone : static_cast<std::size_t>(data.bytes) - pdone;
        const auto got = recv(fd, target, need, 0);
        if (got <= 0) {
            if (got < 0 && (errno == EAGAIN || errno == EINTR))
                continue;
            if (!receive_incidents_.push({0,
                                          monotonic_ns(),
                                          0,
                                          session_.load(),
                                          generation_.load(),
                                          connection_.load(),
                                          got == 0 ? Cause::peer_closed : Cause::socket_error,
                                          got == 0 ? 0 : errno,
                                          0,
                                          ring_.accepted(),
                                          0,
                                          0,
                                          0,
                                          0,
                                          hdone + pdone}))
                event_drops_.fetch_add(1);
            close_socket(fd);
            receiver_idle_.store(true);
            continue;
        }
        if (hdone < header.size()) {
            hdone += static_cast<std::size_t>(got);
            if (hdone == header.size()) {
                const auto valid = decode(header, data);
                const bool stale = valid && (data.connection != connection_.load() ||
                                             data.generation != generation_.load());
                if (!valid || stale || data.bytes % format.frame_bytes()) {
                    if (!stale) {
                        data_errors_.fetch_add(1);
                        protocol_fault_generation_.store(generation_.load());
                    }
                    if (!receive_incidents_.push(
                            {0,
                             monotonic_ns(),
                             0,
                             session_.load(),
                             generation_.load(),
                             connection_.load(),
                             stale ? Cause::stale_connection : Cause::malformed_record}))
                        event_drops_.fetch_add(1);
                    close_socket(fd);
                    receiver_idle_.store(true);
                }
            }
        } else {
            pdone += static_cast<std::size_t>(got);
            if (pdone == data.bytes)
                waiting_push = true;
        }
        partial_bytes_.store(hdone + pdone);
    }
    if (!quitting_.load())
        worker_failed_.store(true);
    close_socket(fd);
    int pending = pending_media_.exchange(-1);
    close_socket(pending);
    receiver_idle_.store(true);
}

void
Server::playback_loop()
{
    pthread_setname_np(pthread_self(), "audio-playback");
    affinity(true);
    volatile std::byte stack_pages[256 * 1024]{};
    for (std::size_t i = 0; i < sizeof(stack_pages); i += 4096)
        stack_pages[i] = std::byte{1};
    std::array<std::byte, max_payload> scratch{}, pause_data{}, hash_scratch{};
    std::array<Span, 8192> ledger{};
    std::uint64_t lread{}, lwrite{};
    Output *output{};
    Format format{};
    State current = State::idle;
    Error error = Error::ok;
    OutputMode backend = OutputMode::none;
    Data active{};
    std::uint32_t active_done{};
    std::uint32_t burst_remaining{};
    bool iec_tracked{};
    bool have_active{}, eos{}, play_requested{}, closing{}, drain_pending{};
    Control pending{};
    bool pending_valid{};
    std::uint64_t hw_written{}, media_submitted{}, media_consumed{}, discarded{}, last_media_end{},
        consumed_crc{}, underruns{}, late{}, max_wake{}, keepalive{}, started{}, first_hw{},
        first_time{}, old_accepted{}, old_consumed{}, old_discarded{};
    std::int64_t movie_pts{}, first_pts{};
    std::uint64_t last_loop = monotonic_ns();
    std::size_t pause_size{}, pause_offset{};
    std::uint64_t scratch_offset{};
    std::size_t scratch_bytes{};
    std::int32_t scratch_volume{};
    bool format_known{}, error_recorded{}, setup_failure{};
    OutputFault output_details{};
    State fault_previous{State::idle};
    std::uint64_t eos_end{}, drain_end{}, resume_sequence{}, urgent_seen{}, output_retry{};
    Control deferred;
    bool deferred_valid{};
    std::uint64_t cancelled_session{}, cancelled_before{};
    std::uint64_t configuration{}, errors_total{}, underruns_total{}, last_fault_ns{};
    Error last_fault{};
    PlaybackMonitor monitor;
    PlaybackReport report;
    bool generation_accounted{};
    std::uint64_t report_tick = monotonic_ns(), seen_underruns{}, seen_late{}, seen_data{};
    auto close_generation = [&] {
        if (report.valid && !generation_accounted) {
            const auto accepted = ring_.accepted();
            report.accepted += accepted;
            report.consumed += media_consumed;
            report.discarded += accepted >= media_consumed ? accepted - media_consumed : 0;
            report.balanced &= accepted >= media_consumed;
            ++report.generations;
        }
        generation_accounted = true;
    };
    auto complete = [&](Control request, Error e = Error::ok) {
        const auto original_type = request.type;
        auto s = snapshot();
        request.type = Message::reply;
        request.error = e;
        request.value = s.value;
        request.format = format;
        request.generation = generation_.load();
#ifdef NETAUDIO_INTEGRITY
        if (verification_output_)
            verification_output_->test_control(request, original_type);
#else
        (void)original_type;
#endif
        if (!completions_.push(request)) {
            error = Error::protocol;
            current = State::error;
        }
    };
    auto publish = [&](OutputPosition pos) {
        if ((current == State::error || current == State::waiting_output) && !error_recorded) {
            if (output)
                output_details = output->diagnostics();
            if (!output_details.at) {
                output_details.at = pos.time_ns;
                output_details.error = error;
                output_details.native = output ? output->native_error() : 0;
                if (!setup_failure) {
                    output_details.operation = OutputOperation::state;
                    output_details.pcm_state = error == Error::no_hdmi    ? 8
                                               : error == Error::underrun ? 4
                                                                          : -1;
                }
            }
            output_details_.publish(output_details);
            output_native_.store(
                static_cast<std::uint64_t>(static_cast<std::int64_t>(output_details.native)));
            HdmiTrigger evidence;
            evidence.kind = setup_failure ? HdmiKind::configure_failed : HdmiKind::output_fault;
            evidence.error = error;
            auto &context = evidence.context;
            context.output = output_details;
            context.format = format;
            context.sampled = pos.time_ns;
            context.unconfirmed = report.unconfirmed_output_bytes;
            context.previous_state = fault_previous;
            context.audio.session = session_.load();
            context.audio.generation = generation_.load();
            context.audio.connection = connection_.load();
            context.audio.value[Stat::state] = static_cast<std::uint64_t>(current);
            context.audio.value[Stat::output_mode] = static_cast<std::uint64_t>(backend);
            context.audio.value[Stat::accepted_bytes] = ring_.accepted();
            context.audio.value[Stat::submitted_bytes] = media_submitted;
            context.audio.value[Stat::consumed_bytes] = media_consumed;
            context.audio.value[Stat::discarded_bytes] = discarded;
            context.audio.value[Stat::queue_bytes] = ring_.accepted() - media_consumed - discarded;
            context.audio.value[Stat::hardware_pending_frames] = pos.pending;
            context.audio.value[Stat::max_wake_ns] = max_wake;
            context.audio.value[Stat::late_wakes] = late;
            if (!hdmi_playback_.push(evidence))
                hdmi_drops_.fetch_add(1);
            ++errors_total;
            if (error == Error::underrun)
                ++underruns_total;
            last_fault = error;
            last_fault_ns = pos.time_ns;
            error_recorded = true;
            monitor.faults.add(
                {pos.time_ns, session_.load(), generation_.load(), Stage::playback, error, format});
            if (report.valid)
                report.error = error;
        } else if (current != State::error && current != State::waiting_output)
            error_recorded = false;
        if (report.valid) {
            report.eos = eos;
            if (current == State::playing || current == State::draining)
                report.played_ns += pos.time_ns - std::min(pos.time_ns, report_tick);
            if (current == State::buffering || current == State::waiting_output)
                report.buffering_ns += pos.time_ns - std::min(pos.time_ns, report_tick);
            report.underruns += underruns >= seen_underruns ? underruns - seen_underruns : underruns;
            report.late_wakes += late >= seen_late ? late - seen_late : late;
            const auto data_errors = data_errors_.load();
            report.data_errors += data_errors >= seen_data ? data_errors - seen_data : data_errors;
            report.max_wake_ns = std::max(report.max_wake_ns, max_wake);
            seen_underruns = underruns;
            seen_late = late;
            seen_data = data_errors;
            if (current == State::playing && !eos && format.bytes_per_second()) {
                const std::uint64_t ns =
                    (ring_.accepted() - media_submitted) * 1000000000ULL / format.bytes_per_second();
                report.min_buffer_ns = std::min(report.min_buffer_ns, ns);
            }
        }
        report_tick = pos.time_ns;
        monitor.active_mode = output ? backend : OutputMode::none;
        monitor.last_mode = backend;
        monitor.current = report;
        if (report.valid && !generation_accounted) {
            monitor.current.accepted += ring_.accepted();
            monitor.current.consumed += media_consumed;
            monitor.current.discarded += discarded;
        }
        playback_monitor_.publish(monitor);
        snapshot_version_.fetch_add(1, std::memory_order_acq_rel);
        const std::array<std::uint64_t, 14> extra{static_cast<std::uint64_t>(format.encoding),
                                                  format.rate,
                                                  format.channels,
                                                  format.bits,
                                                  format.valid_bits,
                                                  format.channel_mask,
                                                  format.encoded_rate,
                                                  format_known ? 1ULL : 0ULL,
                                                  configuration,
                                                  errors_total,
                                                  underruns_total,
                                                  static_cast<std::uint64_t>(last_fault),
                                                  last_fault_ns,
                                                  eos ? 1ULL : 0ULL};
        for (std::size_t i = 0; i < extra.size(); ++i)
            observed_[i].store(extra[i], std::memory_order_relaxed);
        const auto accepted = ring_.accepted();
        published_generation_.store(generation_.load(), std::memory_order_relaxed);
        const std::array<std::uint64_t, stat_count> values{
            static_cast<std::uint64_t>(current),
            pos.frames,
            pos.time_ns,
            static_cast<std::uint64_t>(movie_pts),
            accepted,
            media_submitted,
            media_consumed,
            discarded,
            accepted - media_consumed - discarded,
            ring_.capacity(),
            pos.pending,
            underruns,
            late,
            max_wake,
            0,
            consumed_crc,
            0,
            realtime_.load() ? 1ULL : 0ULL,
            memory_locked_.load() ? 1ULL : 0ULL,
            backend == OutputMode::verification || backend == OutputMode::headless ? 1ULL : 0ULL,
            first_hw,
            static_cast<std::uint64_t>(first_pts),
            first_time,
            old_accepted,
            old_consumed,
            old_discarded,
            ring_.descriptors(),
            0,
            0,
            keepalive,
            started ? monotonic_ns() - started : 0,
            static_cast<std::uint64_t>(
                static_cast<std::int64_t>(backend == OutputMode::verification ? options_.ppm : 0)),
            0,
            static_cast<std::uint64_t>(error),
            output ? output->period_frames() : 0ULL,
            output ? output->buffer_frames() : 0ULL,
            static_cast<std::uint64_t>(backend),
            resume_sequence};
        for (std::size_t i = 0; i < values.size(); ++i)
            stats_[i].store(values[i], std::memory_order_relaxed);
        snapshot_version_.fetch_add(1, std::memory_order_release);
    };
    while (!quitting_.load()) {
        const auto now = monotonic_ns();
        const auto wake_delay = now - last_loop;
        last_loop = now;
        if (current == State::playing) {
            max_wake = std::max(max_wake, wake_delay);
            if (wake_delay > 50000000)
                ++late;
        }
        OutputPosition pos = output ? output->position() : OutputPosition{0, now, 0, Error::ok};
        if (protocol_fault_generation_.load() == generation_.load() &&
            protocol_fault_generation_.load() != 0 && current != State::idle) {
            fault_previous = current;
            error = Error::protocol;
            current = State::error;
            play_requested = false;
            netaudio_playing.store(0);
        }
        while (lread < lwrite) {
            auto &span = ledger[lread % ledger.size()];
            const auto done = pos.frames > span.hw ? std::min(span.frames, pos.frames - span.hw) : 0;
            if (done > span.done && span.media) {
                const auto count = (done - span.done) * format.frame_bytes();
                const auto offset = span.offset + span.done * format.frame_bytes();
                ring_.copy(offset, {hash_scratch.data(), static_cast<std::size_t>(count)});
                consumed_crc =
                    crc64(consumed_crc, {hash_scratch.data(), static_cast<std::size_t>(count)});
                media_consumed += count;
                ring_.release(span.offset + done * format.frame_bytes());
                movie_pts = span.pts + frame_time(done, format.rate);
            }
            span.done = done;
            if (done == span.frames)
                ++lread;
            else
                break;
        }
        if (output && pos.error != Error::ok && current != State::error &&
            current != State::waiting_output) {
            fault_previous = current;
            report.unconfirmed_output_bytes += media_submitted - media_consumed;
            error = pos.error;
            if (error == Error::underrun)
                ++underruns;
            current = error == Error::no_hdmi ? State::error : State::waiting_output;
            netaudio_playing.store(0);
            output_native_.store(
                static_cast<std::uint64_t>(static_cast<std::int64_t>(output->native_error())));
            if (!playback_incidents_.push({0,
                                           now,
                                           0,
                                           session_.load(),
                                           generation_.load(),
                                           connection_.load(),
                                           error == Error::underrun     ? Cause::output_xrun
                                           : error == Error::no_hdmi    ? Cause::output_lost
                                           : error == Error::recovering ? Cause::output_suspended
                                                                        : Cause::output_error,
                                           output->native_error(),
                                           static_cast<std::uint64_t>(current),
                                           ring_.accepted(),
                                           media_consumed,
                                           ring_.accepted() - media_submitted,
                                           pos.pending,
                                           static_cast<std::uint64_t>(movie_pts)}))
                event_drops_.fetch_add(1);
            events_.push({now, static_cast<std::uint64_t>(error), 0, 1});
            publish(pos); // Preserve the original output fault before requesting a fresh generation.
            if (pending_valid) {
                publish(pos);
                complete(pending, error);
                pending_valid = false;
            }
        }
        if (current == State::waiting_output && now >= output_retry) {
            output_retry = now + 500000000;
            const auto recovered = output->recover();
            if (recovered == Error::ok) {
                error = Error::ok;
                current = play_requested ? State::buffering : State::paused;
            } else if (recovered == Error::expired)
                error = Error::expired;
        }
        Control cmd;
        auto next_command = [&] {
            const auto sequence = urgent_sequence_.load();
            if (sequence != urgent_seen) {
                if (!urgent_.read(cmd))
                    return false;
                urgent_seen = sequence;
                return true;
            }
            if (deferred_valid) {
                cmd = deferred;
                deferred_valid = false;
            } else if (!commands_.pop(cmd))
                return false;
            const auto after = urgent_sequence_.load();
            if (after != urgent_seen) {
                deferred = cmd;
                deferred_valid = true;
                if (!urgent_.read(cmd))
                    return false;
                urgent_seen = after;
            }
            return true;
        };
        while (next_command()) {
            if (cmd.type != Message::shutdown_session &&
                ((cmd.session && cmd.session != session_.load()) ||
                 (cmd.id && cmd.session == cancelled_session && cmd.id < cancelled_before))) {
                complete(cmd, Error::cancelled);
                continue;
            }
            if (cmd.type == Message::drain) {
                if (cmd.generation != generation_.load()) {
                    complete(cmd, Error::cancelled);
                } else if (!output || format.bitstream() || eos || !format.frame_bytes() ||
                           cmd.value[0] % format.frame_bytes()) {
                    complete(cmd, Error::protocol);
                } else {
                    drain_end = std::max(drain_end, cmd.value[0]);
                    drain_pending = drain_end > media_consumed;
                    publish(pos);
                    complete(cmd);
                }
                continue;
            }
            if (pending_valid) {
                publish(pos);
                complete(pending, Error::cancelled);
                pending_valid = false;
            }
            if (cmd.type == Message::format) {
                setup_failure = true;
                fault_previous = State::preparing;
                output_details = {};
                if (!report.valid && monitor.last.valid && monitor.last.session == cmd.value[2]) {
                    report = monitor.last;
                    report.ended = false;
                    report.ended_at = 0;
                    monitor.last = {};
                }
                ++configuration;
                format_known = true;
                error_recorded = false;
                netaudio_playing.store(0);
                current = State::preparing;
                play_requested = false;
                if (output)
                    output->close();
                close_generation();
                generation_accounted = false;
                backend = static_cast<OutputMode>(cmd.value[0]);
                format = cmd.format;
                old_accepted = ring_.accepted();
                old_consumed = media_consumed;
                old_discarded = old_accepted - old_consumed;
                ring_.reset_quiescent();
                generation_.store(cmd.generation);
                input_crc_.store(0);
                records_.store(0);
                data_errors_.store(0);
                protocol_fault_generation_.store(0);
                have_active = false;
                active_done = 0;
                burst_remaining = 0;
                iec_tracked = false;
                scratch_bytes = 0;
                eos = false;
                drain_pending = false;
                drain_end = 0;
                report.final_crc_valid = false;
                eos_end = 0;
                lread = lwrite = hw_written = media_submitted = media_consumed = discarded =
                    last_media_end = consumed_crc = underruns = late = max_wake = keepalive = started =
                        first_hw = first_time = 0;
                movie_pts = first_pts = 0;
                closing = false;
                sched_param param{40};
                realtime_.store(pthread_setschedparam(pthread_self(), SCHED_FIFO, &param) == 0);
                memory_locked_.store(mlockall(MCL_CURRENT | MCL_FUTURE) == 0);
                if (!options_.relaxed && (!realtime_.load() || !memory_locked_.load())) {
                    error = !realtime_.load() ? Error::realtime : Error::memory;
                    output = nullptr;
                    current = State::error;
                    publish({0, now, 0, error});
                    complete(cmd, error);
                    continue;
                }
                output = backend == OutputMode::verification
                             ? (verification_output_ ? verification_output_ : &verify_)
                         : backend == OutputMode::headless ? static_cast<Output *>(&headless_)
                                                           : static_cast<Output *>(&alsa_);
                error = output->prepare(format);
                output_details = output->diagnostics();
                output_details_.publish(output_details);
                pause_size = make_pause(
                    format,
                    {pause_data.data(),
                     std::min<std::size_t>(
                         pause_data.size(),
                         std::max<std::uint32_t>(1, output->period_frames()) * format.frame_bytes())});
                pause_offset = 0;
                current = error == Error::ok ? State::primed : State::error;
                if (error != Error::ok) {
                    output->close();
                    output = nullptr;
                }
                pos = output ? output->position() : OutputPosition{0, now, 0, error};
                publish(pos);
                if (error == Error::ok) {
                    HdmiTrigger selection;
                    selection.kind = HdmiKind::selection;
                    selection.context = {snapshot(), format, output_details, pos.time_ns, 0};
                    if (!hdmi_playback_.push(selection))
                        hdmi_drops_.fetch_add(1);
                }
                setup_failure = false;
                complete(cmd, error);
            } else if (cmd.type == Message::run) {
                if (!output || current == State::error) {
                    publish(pos);
                    complete(cmd, error == Error::ok ? Error::output : error);
                    continue;
                }
                if (current == State::playing && play_requested) {
                    publish(pos);
                    complete(cmd);
                    continue;
                }
                if (!report.valid) {
                    report = {};
                    report.valid = true;
                    report.mode = backend;
                    report.session = logical_playback_.load();
                    report.started = now;
                    report.min_buffer_ns = std::numeric_limits<std::uint64_t>::max();
                    seen_underruns = underruns;
                    seen_late = late;
                    seen_data = data_errors_.load();
                    // Include errors seen during preroll, before Run arrived.
                    report.underruns = seen_underruns;
                    report.late_wakes = seen_late;
                    report.data_errors = seen_data;
                    report_tick = now;
                    monitor.last = {};
                }
                play_requested = true;
                current = State::preparing;
                pending = cmd;
                pending_valid = true;
                first_hw = first_time = 0;
            } else if (cmd.type == Message::pause) {
                netaudio_playing.store(0);
                play_requested = false;
                current = State::pausing;
                pending = cmd;
                pending_valid = true;
            } else if (cmd.type == Message::flush) {
                netaudio_playing.store(0);
                play_requested = false;
                current = State::seeking;
                pending = cmd;
                pending_valid = true;
                if (!burst_remaining) {
                    have_active = false;
                    active_done = 0;
                }
            } else if (cmd.type == Message::stop || cmd.type == Message::shutdown_session) {
                protocol_fault_generation_.store(0);
                if (cancelled_session != cmd.session)
                    cancelled_before = 0;
                cancelled_session = cmd.session;
                cancelled_before = std::max(cancelled_before, cmd.id);
                publish(pos);
                close_generation();
                if (report.valid) {
                    report.ended = true;
                    report.ended_at = now;
                    report.eos = eos;
                    report.disconnects += cmd.value[1] ? 1 : 0;
                    report.balanced &= report.accepted == report.consumed + report.discarded;
                    monitor.last = report;
                    report = {};
                }
                netaudio_playing.store(0);
                play_requested = false;
                drain_pending = false;
                drain_end = 0;
                current = State::idle;
                closing = true;
                if (output) {
                    output->close();
                    output = nullptr;
                }
                old_accepted = ring_.accepted();
                old_consumed = media_consumed;
                old_discarded = old_accepted - old_consumed;
                ring_.reset_quiescent();
                have_active = false;
                burst_remaining = 0;
                iec_tracked = false;
                scratch_bytes = 0;
                lread = lwrite = 0;
                media_submitted = media_consumed = discarded = 0;
                movie_pts = first_pts = 0;
                publish({0, now, 0, Error::ok});
                complete(cmd);
                error = Error::ok;
                closing = false;
            } else if (cmd.type == Message::eos) {
                if (cmd.value[0] < ring_.accepted() || cmd.value[0] % format.frame_bytes()) {
                    complete(cmd, Error::protocol);
                    continue;
                }
                eos = true;
                eos_end = cmd.value[0];
                publish(pos);
                complete(cmd);
            }
        }
        if (output && current != State::error && current != State::waiting_output && !closing) {
            if (current == State::pausing &&
                (!have_active || (format.bitstream() && iec_tracked && !burst_remaining)) &&
                !burst_remaining && pos.frames >= last_media_end) {
                current = State::paused;
                publish(pos);
                if (pending_valid) {
                    complete(pending);
                    pending_valid = false;
                }
            }
            if (current == State::seeking && !burst_remaining && pos.frames >= last_media_end) {
                close_generation();
                generation_accounted = false;
                old_accepted = ring_.accepted();
                old_consumed = media_consumed;
                old_discarded = old_accepted - old_consumed;
                ring_.reset_quiescent();
                protocol_fault_generation_.store(0);
                generation_.store(pending.generation);
                input_crc_.store(0);
                records_.store(0);
                media_submitted = media_consumed = discarded = consumed_crc = 0;
                movie_pts = first_pts = 0;
                eos = false;
                drain_pending = false;
                drain_end = 0;
                report.final_crc_valid = false;
                eos_end = 0;
                have_active = false;
                iec_tracked = false;
                scratch_bytes = 0;
                current = State::primed;
                first_hw = first_time = 0;
                publish(pos);
                if (pending_valid) {
                    complete(pending);
                    pending_valid = false;
                }
            }
            const auto buffered = ring_.accepted() - media_submitted;
            if (current == State::buffering && play_requested &&
                (buffered >= format.preroll_bytes() ||
                 (drain_pending && ring_.accepted() >= drain_end && buffered) ||
                 (eos && ring_.accepted() == eos_end && buffered))) {
                current = State::preparing;
                first_time = first_hw = 0;
            }
            if (play_requested && current == State::preparing && eos && ring_.accepted() == eos_end &&
                !buffered) {
                current = State::primed;
                play_requested = false;
                publish(pos);
                if (pending_valid) {
                    complete(pending);
                    pending_valid = false;
                }
            }
            if (play_requested && current == State::preparing &&
                (buffered >= format.preroll_bytes() ||
                 (drain_pending && ring_.accepted() >= drain_end && buffered) ||
                 (eos && ring_.accepted() == eos_end && buffered))) {
                current = State::playing;
                started = now;
                netaudio_playing.store(1);
            }
            unsigned budget = 64;
            while (budget-- && lwrite - lread < ledger.size() - 1) {
                const auto available = output->available();
                if (!available)
                    break;
                const auto pause_stride =
                    format.bitstream()
                        ? ((format.encoding == Encoding::truehd || format.encoding == Encoding::eac3)
                               ? 4U
                               : 3U) *
                              format.frame_bytes()
                        : format.frame_bytes();
                const bool aligned_pause = pause_offset % pause_stride == 0;
                const bool want_media =
                    (current == State::playing && aligned_pause) ||
                    (current == State::pausing && (burst_remaining || (have_active && !iec_tracked))) ||
                    (current == State::seeking && burst_remaining);
                if (want_media && !have_active) {
                    if (ring_.peek(active)) {
                        have_active = true;
                        active_done = 0;
                    } else if (current == State::pausing || current == State::seeking) {
                        break;
                    } else if (eos && ring_.accepted() == eos_end) {
                        current = State::draining;
                        play_requested = false;
                    } else {
                        if (pos.pending > 2 * output->period_frames())
                            break;
                        current = State::buffering;
                        netaudio_playing.store(0);
                        if (drain_pending && media_submitted >= drain_end) {
                            drain_pending = false;
                            drain_end = 0;
                        } else {
                            ++report.starvations;
                            if (!playback_incidents_.push({0,
                                                           now,
                                                           0,
                                                           session_.load(),
                                                           generation_.load(),
                                                           connection_.load(),
                                                           Cause::starved,
                                                           0,
                                                           static_cast<std::uint64_t>(current),
                                                           ring_.accepted(),
                                                           media_consumed,
                                                           0,
                                                           pos.pending,
                                                           static_cast<std::uint64_t>(movie_pts)}))
                                event_drops_.fetch_add(1);
                        }
                    }
                }
                const bool media =
                    have_active && ((current == State::playing && aligned_pause) ||
                                    (current == State::pausing && (burst_remaining || !iec_tracked)) ||
                                    (current == State::seeking && burst_remaining));
                std::size_t bytes{};
                std::int64_t pts{};
                std::uint64_t offset{};
                const std::byte *source = scratch.data();
                if (media) {
                    offset = active.offset + active_done;
                    const auto volume = volume_.load();
                    const bool cached = scratch_bytes && volume == scratch_volume &&
                                        offset >= scratch_offset &&
                                        offset - scratch_offset < scratch_bytes;
                    if (cached) {
                        const auto at = static_cast<std::size_t>(offset - scratch_offset);
                        source += at;
                        bytes = std::min({std::size_t(active.bytes - active_done),
                                          scratch_bytes - at,
                                          std::size_t(available) * format.frame_bytes()});
                    } else {
                        bytes = std::min({std::size_t(active.bytes - active_done),
                                          scratch.size(),
                                          std::size_t(available) * format.frame_bytes()});
                        ring_.copy(offset, {scratch.data(), bytes});
                    }
                    if (!cached && format.bitstream() && !burst_remaining) {
                        bool blocked{}, invalid{};
                        for (std::size_t at = 0; at + 4 <= bytes; at += format.frame_bytes()) {
                            const auto prefix = std::span(scratch).subspan(at, bytes - at);
                            const bool raw_dts =
                                format.encoding == Encoding::ac3_dts && raw_dts_preamble(prefix);
                            if (!raw_dts && !burst_preamble(prefix))
                                continue;
                            std::array<std::byte, 10> header{};
                            const auto remaining = ring_.accepted() - offset - at;
                            const auto header_bytes = std::min<std::uint64_t>(remaining, header.size());
                            ring_.copy(offset + at,
                                       {header.data(), static_cast<std::size_t>(header_bytes)});
                            const auto view =
                                std::span(header).first(static_cast<std::size_t>(header_bytes));
                            const auto burst =
                                raw_dts ? inspect_raw_dts(view) : inspect_burst(format, view);
                            if (burst.status == BurstStatus::unrecognized)
                                continue;
                            if (at) {
                                bytes = at;
                                break;
                            }
                            if (burst.status == BurstStatus::invalid) {
                                invalid = true;
                                break;
                            }
                            if (current == State::pausing) {
                                iec_tracked = true;
                                blocked = true;
                                break;
                            }
                            if (burst.status == BurstStatus::incomplete_header ||
                                remaining < burst.bytes) {
                                invalid = eos && ring_.accepted() == eos_end;
                                blocked = !invalid;
                                break;
                            }
                            iec_tracked = true;
                            burst_remaining = burst.bytes;
                            break;
                        }
                        if (invalid) {
                            scratch_bytes = 0;
                            error = Error::protocol;
                            current = State::error;
                            play_requested = false;
                            data_errors_.fetch_add(1);
                            netaudio_playing.store(0);
                            if (!playback_incidents_.push({0,
                                                           now,
                                                           0,
                                                           session_.load(),
                                                           generation_.load(),
                                                           connection_.load(),
                                                           Cause::malformed_record,
                                                           0,
                                                           static_cast<std::uint64_t>(current),
                                                           ring_.accepted(),
                                                           media_consumed,
                                                           0,
                                                           pos.pending,
                                                           static_cast<std::uint64_t>(movie_pts),
                                                           offset}))
                                event_drops_.fetch_add(1);
                            publish(pos);
                            if (pending_valid) {
                                complete(pending, error);
                                pending_valid = false;
                            }
                            break;
                        }
                        if (blocked) {
                            scratch_bytes = 0;
                            if (current == State::playing) {
                                current = State::buffering;
                                ++report.starvations;
                                netaudio_playing.store(0);
                                if (!playback_incidents_.push({0,
                                                               now,
                                                               0,
                                                               session_.load(),
                                                               generation_.load(),
                                                               connection_.load(),
                                                               Cause::starved,
                                                               0,
                                                               static_cast<std::uint64_t>(current),
                                                               ring_.accepted(),
                                                               media_consumed,
                                                               0,
                                                               pos.pending,
                                                               static_cast<std::uint64_t>(movie_pts)}))
                                    event_drops_.fetch_add(1);
                            }
                            break;
                        }
                    }
                    if (burst_remaining)
                        bytes = std::min<std::size_t>(bytes, burst_remaining);
                    pts = active.pts + frame_time(active_done / format.frame_bytes(), format.rate);
                    if (!cached) {
                        apply_gain(format, {scratch.data(), bytes}, volume);
                        scratch_offset = offset;
                        scratch_bytes = bytes;
                        scratch_volume = volume;
                    }
                } else {
                    scratch_bytes = 0;
                    bytes = pause_size;
                    if (current == State::playing && !aligned_pause)
                        bytes = pause_stride - pause_offset % pause_stride;
                    bytes = std::min(bytes, std::size_t(available) * format.frame_bytes());
                    if (!bytes)
                        break;
                    const auto first = std::min(bytes, pause_size - pause_offset);
                    std::memcpy(scratch.data(), pause_data.data() + pause_offset, first);
                    std::memcpy(scratch.data() + first, pause_data.data(), bytes - first);
                }
                const auto frames = static_cast<std::uint32_t>(bytes / format.frame_bytes());
                if (!frames)
                    break;
#ifdef NETAUDIO_INTEGRITY
                test::CaptureRecord capture_context;
                capture_context.kind = test::CaptureKind::output;
                capture_context.session = session_.load();
                capture_context.generation = generation_.load();
                capture_context.offset = offset;
                capture_context.pts = pts;
                capture_context.flags = media ? 1U : 0U;
                capture_context.format = format;
                output->test_context(capture_context);
#endif
                const auto n =
                    output->write({source, std::size_t(frames) * format.frame_bytes()}, frames);
                if (n < 0) {
                    if (n == -EAGAIN || n == -EINTR)
                        break;
                    fault_previous = current;
                    error = n == -ENODEV     ? Error::no_hdmi
                            : n == -EPIPE    ? Error::underrun
                            : n == -ESTRPIPE ? Error::recovering
                                             : Error::output;
                    if (error == Error::underrun)
                        ++underruns;
                    current = error == Error::no_hdmi ? State::error : State::waiting_output;
                    output_native_.store(static_cast<std::uint64_t>(n));
                    netaudio_playing.store(0);
                    break;
                }
                if (n == 0)
                    break;
                const auto count = static_cast<std::uint64_t>(n);
                ledger[lwrite % ledger.size()] = {
                    hw_written, count, offset, generation_.load(), 0, pts, media};
                ++lwrite;
                if (media) {
                    if (!first_time) {
                        ++resume_sequence;
                        first_hw = hw_written;
                        first_pts = pts;
                        const auto sample = output->position();
                        first_time =
                            sample.time_ns + (first_hw > sample.frames
                                                  ? (first_hw - sample.frames) * 1000000000 / format.rate
                                                  : 0);
                        publish(sample);
                        if (pending_valid && pending.type == Message::run) {
                            complete(pending);
                            pending_valid = false;
                        }
                    }
                    const auto nbytes = static_cast<std::uint32_t>(count * format.frame_bytes());
                    active_done += nbytes;
                    media_submitted += nbytes;
                    if (burst_remaining)
                        burst_remaining -= nbytes;
                    last_media_end = hw_written + count;
                    if (active_done == active.bytes) {
                        Data ignored;
                        ring_.pop(ignored);
                        have_active = false;
                        active_done = 0;
                    }
                } else {
                    keepalive += count;
                    pause_offset = (pause_offset + count * format.frame_bytes()) % pause_size;
                }
                hw_written += count;
            }
            if (current == State::draining && pos.frames >= last_media_end) {
                report.final_input_crc = input_crc_.load();
                report.final_consumed_crc = consumed_crc;
                report.final_crc_valid = ring_.accepted() == media_consumed;
                netaudio_playing.store(0);
                current = State::primed;
                events_.push({now, media_consumed, consumed_crc, 2});
            }
        }
        pos = output ? output->position() : OutputPosition{0, monotonic_ns(), 0, Error::ok};
        publish(pos);
        // A failed ALSA descriptor can continuously report ERR/HUP. Keep the
        // fault latched without spinning a FIFO thread; control still wakes it.
        const bool poll_output = output && current != State::error && current != State::waiting_output;
        pollfd fds[2]{{playback_wake_, POLLIN, 0},
                      {poll_output ? output->poll_fd() : -1, POLLOUT | POLLIN, 0}};
        if (poll(fds, 2, poll_output ? 2 : 100) < 0 && errno != EINTR) {
            if (!playback_incidents_.push({0,
                                           monotonic_ns(),
                                           0,
                                           session_.load(),
                                           generation_.load(),
                                           connection_.load(),
                                           Cause::worker_exit,
                                           errno}))
                event_drops_.fetch_add(1);
            worker_failed_.store(true);
            break;
        }
        if (fds[0].revents & POLLIN)
            drain_event(playback_wake_);
        if ((output == &verify_ || output == &headless_) && fds[1].revents & POLLIN)
            drain_event(output->poll_fd());
    }
    netaudio_playing.store(0);
    if (output)
        output->close();
}

void
Server::maintenance_loop()
{
    pthread_setname_np(pthread_self(), "audio-maint");
    affinity(false);
    setpriority(PRIO_PROCESS, 0, 0);
    int fd = options_.log_path ? open(options_.log_path, O_CREAT | O_APPEND | O_WRONLY | O_CLOEXEC, 0600)
                               : -1;
    IncidentHistory history;
    incident_history_.read(history);
    while (!quitting_.load() || control_incidents_.size() || receive_incidents_.size() ||
           playback_incidents_.size() || hdmi_control_.size() || hdmi_playback_.size()) {
        bool changed{};
        Incident incident;
        auto drain = [&](auto &queue) {
            while (queue.pop(incident)) {
                timespec utc{};
                clock_gettime(CLOCK_REALTIME, &utc);
                if (!incident.utc_ms)
                    incident.utc_ms = static_cast<std::uint64_t>(utc.tv_sec) * 1000 +
                                      static_cast<std::uint64_t>(utc.tv_nsec) / 1000000;
                history.add(incident);
                incident.id = history.total;
                if (!journal_.write(incident))
                    event_drops_.fetch_add(1);
                changed = true;
            }
        };
        drain(control_incidents_);
        drain(receive_incidents_);
        drain(playback_incidents_);
        Diagnostics diagnostics;
        HdmiContext context;
        if (try_diagnostics(diagnostics))
            context = {diagnostics.audio,
                       diagnostics.format,
                       diagnostics.output,
                       diagnostics.audio.value[Stat::pi_nanoseconds],
                       diagnostics.playback.current.unconfirmed_output_bytes};
        const auto sampled = monotonic_ns();
        HdmiTrigger trigger;
        while (hdmi_control_.pop(trigger))
            hdmi_.trigger(trigger, sampled);
        while (hdmi_playback_.pop(trigger))
            hdmi_.trigger(trigger, sampled);
        hdmi_.dropped(hdmi_drops_.load());
        if (!quitting_.load())
            hdmi_.tick(sampled, context);
        if (changed) {
            history.dropped = event_drops_.load();
            incident_history_.publish(history);
        }
        Event e;
        while (events_.pop(e))
            if (fd >= 0) {
                const auto ignored = write(fd, &e, sizeof(e));
                (void)ignored;
            }
        timespec t{0, 20000000};
        nanosleep(&t, nullptr);
    }
    if (fd >= 0)
        close(fd);
}

int
Server::run()
{
    pthread_setname_np(pthread_self(), "audio-control");
    affinity(false);
    int listener = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (listener < 0)
        return 1;
    int one = 1;
    setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(options_.port);
    address.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(listener, reinterpret_cast<sockaddr *>(&address), sizeof(address)) < 0 ||
        listen(listener, 8) < 0) {
        std::perror("listen");
        close(listener);
        return 1;
    }
    std::fprintf(stderr,
                 "mpc-network-audio protocol %u listening on %u (%s)\n",
                 version,
                 options_.port,
                 options_.relaxed ? "RELAXED TEST MODE" : "strict real-time mode");
    struct Handshake {
        int fd{-1};
        ControlBytes bytes{};
        std::size_t done{};
        std::uint64_t deadline{};
        bool replying{};
    };
    struct Cached {
        Control request{}, reply{};
        bool used{}, pending{};
    };
    std::array<Handshake, 8> handshakes{};
    std::array<Cached, 64> cache{};
    std::size_t cache_next{};
    int control = -1;
    ControlBytes input{}, sending{};
    std::size_t input_done{}, send_done = control_size;
    Spsc<Control, 64> outgoing;
    bool stats_pending{}, ping_pending{}, session_verify{};
    Control last_ping{}, checkpoint{};
    std::uint64_t heartbeat{}, last_stats{}, last_accepted{}, lease_deadline{}, control_sent{},
        health_at{}, client_event_seen{};
    OutputMode session_mode = OutputMode::none;
    RecentEvents attempts;
    auto record = [&](Cause cause, std::int64_t native = 0, std::uint64_t detail = 0) {
        const auto a = snapshot();
        Incident e{0,
                   monotonic_ns(),
                   0,
                   session_.load(),
                   generation_.load(),
                   connection_.load(),
                   cause,
                   native,
                   a.value[Stat::state],
                   a.value[Stat::accepted_bytes],
                   a.value[Stat::consumed_bytes],
                   a.value[Stat::queue_bytes],
                   a.value[Stat::hardware_pending_frames],
                   a.value[Stat::movie_pts],
                   detail};
        if (!control_incidents_.push(e))
            event_drops_.fetch_add(1);
    };
    auto attempt = [&](Stage stage, Error error, const Format &f = Format{}) {
        attempts.add({monotonic_ns(), session_.load(), generation_.load(), stage, error, f});
        attempts_monitor_.publish(attempts);
    };
    auto urgent_stop = [&](bool unexpected) {
        Control stop;
        stop.type = Message::shutdown_session;
        stop.session = session_.load();
        stop.value[1] = unexpected;
        urgent_.publish(stop);
        urgent_sequence_.fetch_add(1);
        wake(playback_wake_);
    };
    auto detach = [&](Cause cause, std::int64_t native = 0) {
        if (control < 0)
            return;
        record(cause, native, heartbeat ? monotonic_ns() - heartbeat : 0);
        attempt(Stage::disconnect, Error::recovering);
        close_socket(control);
        control_connected_.store(false);
        quiesce_receiver();
        // The loop's 'now' can predate this detach. Compare absolute times so
        // that a heartbeat timeout cannot underflow and expire its own lease.
        lease_deadline = monotonic_ns() + session_lease_ns;
        input_done = 0;
        send_done = control_size;
        outgoing.reset_quiescent();
        stats_pending = ping_pending = false;
    };
    auto enqueue = [&](Control c) {
        c.connection = connection_.load();
        if (!outgoing.push(c))
            detach(Cause::queue_full);
    };
    auto reply = [&](Control c) {
        c.type = Message::reply;
        for (auto &item : cache)
            if (item.used && item.request.id == c.id && c.id) {
                item.reply = c;
                item.pending = false;
                break;
            }
        if (control >= 0)
            enqueue(c);
    };
    auto choose_mode = [&] {
        if (session_mode != OutputMode::none)
            return session_mode;
        return session_verify               ? OutputMode::verification
               : AlsaOutput::disconnected() ? OutputMode::headless
                                            : OutputMode::hdmi;
    };
    while (!quitting_.load() && !worker_failed_.load()) {
        const auto now = monotonic_ns();
        if (now - health_at >= 1000000000) {
            Control health;
            health.value[0] = heartbeat ? now - heartbeat : 0;
            health.value[1] = send_done < control_size ? now - control_sent : 0;
            health.value[2] = outgoing.size();
            for (const auto &h : handshakes)
                if (h.fd >= 0)
                    ++health.value[3];
            if (control >= 0) {
                tcp_info info{};
                socklen_t length = sizeof(info);
                if (getsockopt(control, IPPROTO_TCP, TCP_INFO, &info, &length) == 0) {
                    health.value[4] = info.tcpi_rtt;
                    health.value[5] = info.tcpi_total_retrans;
                    health.value[6] = 1;
                }
            }
            transport_monitor_.publish(health);
            health_at = now;
        }
        Control completed;
        while (completions_.pop(completed)) {
            if (completed.session != session_.load())
                continue;
            if (completed.error == Error::ok &&
                completed.value[Stat::state] == static_cast<std::uint64_t>(State::primed) &&
                completed.format.valid()) {
                network_format_ = completed.format;
                ingest_enabled_.store(true, std::memory_order_release);
                wake(network_wake_);
            }
            if (completed.error != Error::ok && completed.error != Error::cancelled) {
                Message operation = Message::hello;
                for (const auto &item : cache)
                    if (item.used && item.request.id == completed.id) {
                        operation = item.request.type;
                        break;
                    }
                attempt(operation == Message::format ? Stage::configure : Stage::playback,
                        completed.error,
                        completed.format);
                record(Cause::command_failed,
                       static_cast<std::int64_t>(completed.error),
                       (static_cast<std::uint64_t>(operation) << 32) | (completed.id & 0xffffffff));
            }
            if (completed.id)
                reply(completed);
        }
        if (control >= 0 && now - heartbeat > control_timeout_ns)
            detach(Cause::heartbeat_stale);
        if (control < 0 && session_.load() && lease_deadline && now >= lease_deadline) {
            checkpoint = snapshot();
            checkpoint.format = network_format_;
            record(Cause::lease_expired);
            urgent_stop(true);
            session_.store(0);
            lease_deadline = 0;
            session_mode = OutputMode::none;
        }
        // During a fast fill, acknowledge half a send window without waiting
        // for the next periodic status. Only the normal snapshot grants credit.
        if (control >= 0 && (now - last_stats >= 20'000'000 ||
                             stats_[Stat::accepted_bytes].load(std::memory_order_relaxed) >
                                 last_accepted + network_format_.send_window_bytes() / 2)) {
            stats_pending = true;
            last_stats = now;
        }
        if (control >= 0 && send_done == control_size) {
            Control next;
            if (outgoing.pop(next)) {
                sending = encode(next);
                send_done = 0;
            } else if (ping_pending) {
                sending = encode(last_ping);
                send_done = 0;
                ping_pending = false;
            } else if (stats_pending) {
                const auto status = snapshot();
                last_accepted = status.value[Stat::accepted_bytes];
                sending = encode(status);
                send_done = 0;
                stats_pending = false;
            }
            if (send_done == 0)
                control_sent = now;
        }
        if (control >= 0 && send_done < control_size && now - control_sent > control_timeout_ns)
            detach(Cause::send_stalled);
        std::array<pollfd, 10> fds{};
        fds[0] = {listener, POLLIN, 0};
        fds[1] = {control, static_cast<short>(POLLIN | (send_done < control_size ? POLLOUT : 0)), 0};
        for (std::size_t i = 0; i < handshakes.size(); ++i) {
            auto &h = handshakes[i];
            if (h.fd >= 0 && now >= h.deadline) {
                record(Cause::heartbeat_stale, 0, 1);
                close_socket(h.fd);
            }
            fds[2 + i] = {h.fd, static_cast<short>(h.replying ? POLLOUT : POLLIN), 0};
        }
        if (poll(fds.data(), fds.size(), 5) < 0) {
            if (errno == EINTR)
                continue;
            worker_failed_.store(true);
            break;
        }
        if (fds[0].revents & POLLIN) {
            int fd = accept4(listener, nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK);
            if (fd >= 0) {
                auto slot = std::find_if(
                    handshakes.begin(), handshakes.end(), [](const auto &h) { return h.fd < 0; });
                if (slot == handshakes.end() || !socket_options(fd))
                    close_socket(fd);
                else {
                    *slot = {};
                    slot->fd = fd;
                    slot->deadline = now + 1000000000;
                }
            }
        }
        for (std::size_t i = 0; i < handshakes.size(); ++i) {
            auto &h = handshakes[i];
            if (h.fd < 0)
                continue;
            const auto events = fds[2 + i].revents;
            if (events & (POLLERR | POLLNVAL)) {
                close_socket(h.fd);
                continue;
            }
            if (h.replying) {
                if (events & POLLOUT) {
                    const auto n =
                        send(h.fd, h.bytes.data() + h.done, h.bytes.size() - h.done, MSG_NOSIGNAL);
                    if (n > 0) {
                        h.done += static_cast<std::size_t>(n);
                        if (h.done == h.bytes.size())
                            close_socket(h.fd);
                    } else if (n == 0 || (errno != EAGAIN && errno != EINTR))
                        close_socket(h.fd);
                }
                continue;
            }
            if (!(events & (POLLIN | POLLHUP)))
                continue;
            const auto n = recv(h.fd, h.bytes.data() + h.done, h.bytes.size() - h.done, 0);
            if (n <= 0) {
                if (n == 0 || (errno != EAGAIN && errno != EINTR))
                    close_socket(h.fd);
                continue;
            }
            h.done += static_cast<std::size_t>(n);
            if (h.done != h.bytes.size())
                continue;
            Control hello;
            Error rejected = Error::ok;
            const bool valid = decode(h.bytes, hello) && hello.type == Message::hello;
            if (!valid)
                rejected = get<std::uint16_t>(h.bytes, 4) != version ? Error::version_mismatch
                                                                     : Error::protocol;
            const auto role = hello.value[0];
            if (valid && role == 2) {
                if (control >= 0 && hello.session == session_.load() &&
                    hello.generation == generation_.load() && hello.connection == connection_.load() &&
                    ingest_enabled_.load() && pending_media_.load() < 0 && receiver_idle_.load()) {
                    receiver_idle_.store(false);
                    pending_media_.store(h.fd);
                    h.fd = -1;
                    wake(network_wake_);
                    continue;
                }
                rejected = Error::protocol;
            } else if (valid && (role == 1 || role == 3)) {
                if (control >= 0 && role == 1) {
                    char c{};
                    if (recv(control, &c, 1, MSG_PEEK | MSG_DONTWAIT) == 0)
                        detach(Cause::peer_closed);
                }
                if (role == 3 && (hello.session != session_.load() || !session_.load() ||
                                  hello.generation != generation_.load()))
                    rejected = Error::expired;
                else if (role == 3 && hello.connection <= connection_.load())
                    rejected = Error::protocol;
                else if (role == 3 &&
                         (snapshot().value[Stat::state] == static_cast<std::uint64_t>(State::idle) ||
                          snapshot().value[Stat::output_error] ==
                              static_cast<std::uint64_t>(Error::expired))) {
                    checkpoint = snapshot();
                    checkpoint.format = network_format_;
                    rejected = Error::expired;
                    // A closed, faulted owner cannot resume without a fresh stream.
                    // Healthy network-disconnected owners still retain their lease.
                } else if (role == 1 &&
                           (control >= 0 || (session_.load() && [&] {
                                const auto state = snapshot();
                                const auto value = static_cast<State>(state.value[Stat::state]);
                                const bool faulted = value == State::error ||
                                                     (value == State::waiting_output &&
                                                      state.value[Stat::output_error] ==
                                                          static_cast<std::uint64_t>(Error::expired));
                                return value != State::idle && !faulted;
                            }())))
                    rejected = Error::busy;
                else {
                    quiesce_receiver();
                    if (role == 1) {
                        if (session_.load()) {
                            checkpoint = snapshot();
                            urgent_stop(false);
                        }
                        cache = {};
                        cache_next = 0;
                        session_.store(hello.session);
                        client_event_seen = 0;
                        logical_playback_.store(hello.value[3] ? hello.value[3] : hello.session);
                        session_verify = hello.value[1] == 1;
                        session_mode = hello.value[2] >= 1 && hello.value[2] <= 3
                                           ? static_cast<OutputMode>(hello.value[2])
                                           : OutputMode::none;
                        volume_.store(0);
                    } else {
                        close_socket(control);
                        resumed_.fetch_add(1);
                        replay_requests_.fetch_add(1);
                    }
                    connection_.store(hello.connection);
                    control = h.fd;
                    h.fd = -1;
                    input_done = 0;
                    send_done = control_size;
                    outgoing.reset_quiescent();
                    stats_pending = ping_pending = false;
                    control_connected_.store(true);
                    heartbeat = now;
                    lease_deadline = 0;
                    if (role == 3) {
                        ingest_enabled_.store(true);
                        wake(network_wake_);
                    }
                    auto ack = snapshot();
                    ack.type = Message::reply;
                    ack.id = hello.id;
                    ack.session = hello.session;
                    ack.connection = hello.connection;
                    ack.format = network_format_;
                    enqueue(ack);
                    record(role == 3 ? Cause::resumed : Cause::connected);
                    attempt(Stage::connection, Error::ok);
                    continue;
                }
            } else if (valid)
                rejected = Error::protocol;
            attempt(Stage::connection, rejected, hello.format);
            record(rejected == Error::version_mismatch ? Cause::version_mismatch
                   : rejected == Error::busy           ? Cause::session_busy
                                                       : Cause::stale_connection,
                   0,
                   role);
            Control response = rejected == Error::expired ? checkpoint : Control{};
            response.type = Message::reply;
            response.id = hello.id;
            response.session = hello.session;
            response.connection = hello.connection;
            response.error = rejected;
            h.bytes = encode(response);
            h.done = 0;
            h.replying = true;
        }
        if (control < 0 || fds[1].fd != control)
            continue;
        if ((fds[1].revents & (POLLERR | POLLNVAL)) ||
            ((fds[1].revents & POLLHUP) && !(fds[1].revents & POLLIN))) {
            int e{};
            socklen_t length = sizeof(e);
            getsockopt(control, SOL_SOCKET, SO_ERROR, &e, &length);
            detach(Cause::socket_error, e);
            continue;
        }
        if (fds[1].revents & POLLOUT) {
            const auto n =
                send(control, sending.data() + send_done, sending.size() - send_done, MSG_NOSIGNAL);
            if (n > 0)
                send_done += static_cast<std::size_t>(n);
            else if (n == 0 || (errno != EAGAIN && errno != EINTR)) {
                detach(Cause::socket_error, errno);
                continue;
            }
        }
        if (!(fds[1].revents & POLLIN))
            continue;
        const auto n = recv(control, input.data() + input_done, input.size() - input_done, 0);
        if (n <= 0) {
            if (n == 0 || (errno != EAGAIN && errno != EINTR))
                detach(n == 0 ? Cause::peer_closed : Cause::socket_error, n == 0 ? 0 : errno);
            continue;
        }
        input_done += static_cast<std::size_t>(n);
        if (input_done != input.size())
            continue;
        Control cmd;
        input_done = 0;
        if (!decode(input, cmd) || cmd.session != session_.load() ||
            cmd.connection != connection_.load()) {
            attempt(Stage::protocol, Error::protocol);
            record(Cause::malformed_record);
            detach(Cause::malformed_record);
            continue;
        }
        heartbeat = now;
        if (cmd.type == Message::ping) {
            last_ping = cmd;
            last_ping.type = Message::reply;
            last_ping.value[1] = now;
            ping_pending = true;
            continue;
        }
        if (cmd.type == Message::stats) {
            auto r = snapshot();
            r.id = cmd.id;
            reply(r);
            continue;
        }
        if (cmd.type == Message::telemetry) {
            client_telemetry_.publish(cmd);
            if (cmd.value[0] && cmd.value[9] > client_event_seen) {
                Incident e{};
                e.at = cmd.value[7];
                e.utc_ms = cmd.value[8];
                e.session = cmd.value[10];
                e.generation = cmd.value[11];
                e.connection = cmd.value[12];
                e.cause = static_cast<Cause>(cmd.value[0]);
                e.native_error = static_cast<std::int64_t>(cmd.value[1]);
                e.state = cmd.value[24];
                e.accepted = cmd.value[25];
                e.consumed = cmd.value[26];
                e.queued = cmd.value[27];
                e.pending = cmd.value[28];
                e.movie_pts = cmd.value[29];
                e.source = 1;
                e.detail = cmd.value[2];
                if (control_incidents_.push(e))
                    client_event_seen = cmd.value[9];
                else
                    event_drops_.fetch_add(1);
            }
            cmd.type = Message::telemetry;
            cmd.value[0] = client_event_seen;
            enqueue(cmd);
            continue;
        }
        bool duplicate{};
        for (const auto &item : cache)
            if (cmd.id && item.used && item.request.id == cmd.id) {
                duplicate = true;
                if (item.request.type != cmd.type || item.request.generation != cmd.generation ||
                    item.request.format != cmd.format || item.request.value != cmd.value) {
                    cmd.error = Error::protocol;
                    reply(cmd);
                } else if (!item.pending)
                    enqueue(item.reply);
                break;
            }
        if (duplicate)
            continue;
        auto &entry = cache[cache_next++ % cache.size()];
        entry = {cmd, {}, true, true};
        if (cmd.type == Message::volume) {
            volume_.store(static_cast<std::int32_t>(cmd.value[0]));
            reply(cmd);
            continue;
        }
        if (cmd.type == Message::probe_format) {
            OutputFault details;
            cmd.error = !cmd.format.valid() ? Error::unsupported
                        : choose_mode() != OutputMode::hdmi
                            ? Error::ok
                            : AlsaOutput::supports(cmd.format, &details, options_.hdmi_dtshd_capable);
            if (cmd.error != Error::ok) {
                HdmiTrigger trigger;
                trigger.kind = HdmiKind::probe_failed;
                trigger.error = cmd.error;
                trigger.context = {snapshot(), cmd.format, details, monotonic_ns(), 0};
                if (!hdmi_control_.push(trigger))
                    hdmi_drops_.fetch_add(1);
            }
            attempt(Stage::probe, cmd.error, cmd.format);
            reply(cmd);
            continue;
        }
        if (cmd.type == Message::format) {
            if (!cmd.format.valid()) {
                cmd.error = Error::unsupported;
                attempt(Stage::configure, cmd.error, cmd.format);
                reply(cmd);
                continue;
            }
            quiesce_receiver();
            network_format_ = cmd.format;
            session_mode = choose_mode();
            cmd.value[0] = static_cast<std::uint64_t>(session_mode);
            cmd.value[2] = logical_playback_.load();
            attempt(Stage::configure, Error::ok, cmd.format);
        } else if (cmd.type == Message::flush || cmd.type == Message::stop ||
                   cmd.type == Message::shutdown_session) {
            quiesce_receiver();
        } else if (cmd.type != Message::run && cmd.type != Message::pause && cmd.type != Message::eos &&
                   cmd.type != Message::drain) {
            cmd.error = Error::protocol;
            attempt(Stage::protocol, cmd.error);
            reply(cmd);
            continue;
        }
        if (cmd.type == Message::stop || cmd.type == Message::shutdown_session) {
            urgent_.publish(cmd);
            urgent_sequence_.fetch_add(1);
            record(Cause::stopped);
        } else if (commands_.size() >= 63 || !commands_.push(cmd)) {
            cmd.error = Error::busy;
            record(Cause::queue_full);
            reply(cmd);
        }
        wake(playback_wake_);
    }
    if (worker_failed_.load())
        record(Cause::worker_exit);
    quiesce_receiver();
    close_socket(control);
    for (auto &h : handshakes)
        close_socket(h.fd);
    close(listener);
    if (worker_failed_.load())
        std::fputs("Audio worker failed; exiting for service restart\n", stderr);
    return worker_failed_.load() ? 1 : 0;
}
} // namespace netaudio::pi
