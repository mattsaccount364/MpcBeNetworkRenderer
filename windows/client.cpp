// clang-format off: DirectShow/Windows headers require this include order.
#include "client.hpp"
#include <algorithm>
#include <cstring>
#include <cstdlib>
#include <cwchar>
#include <mstcpip.h>
// clang-format on

namespace netaudio::win {
namespace {
constexpr wchar_t settings_key[] = L"Software\\MpcNetworkAudio";
// Retain unacknowledged media independently of the Pi's read-ahead allocation.
constexpr std::size_t client_queue_capacity = 64 * 1024 * 1024;
struct Winsock {
    Winsock()
    {
        WSADATA d{};
        WSAStartup(MAKEWORD(2, 2), &d);
    }
    ~Winsock() { WSACleanup(); }
};
void
init_winsock()
{
    static Winsock instance;
}
std::uint64_t
double_bits(double value)
{
    return std::bit_cast<std::uint64_t>(value);
}
double
bits_double(std::uint64_t value)
{
    return std::bit_cast<double>(value);
}
double
confirmed_end_frame(const Control &c) noexcept
{
    const auto &s = c.value;
    const auto remaining =
        s[Stat::accepted_bytes] - std::min(s[Stat::accepted_bytes], s[Stat::consumed_bytes]);
    // At startup or resume, the first media frame can still be behind
    // keepalive in the hardware queue. No movie audio is consumed until then.
    const auto first = std::max(s[Stat::carrier_frames], s[Stat::first_frame]);
    return static_cast<double>(first) +
           static_cast<double>(remaining) / std::max(1U, c.format.frame_bytes());
}
} // namespace
std::uint64_t
counter_ns() noexcept
{
    LARGE_INTEGER value{}, frequency{};
    QueryPerformanceCounter(&value);
    QueryPerformanceFrequency(&frequency);
    return std::uint64_t(value.QuadPart / frequency.QuadPart) * 1000000000 +
           std::uint64_t(value.QuadPart % frequency.QuadPart) * 1000000000 /
               std::uint64_t(frequency.QuadPart);
}
Settings
load_settings()
{
    Settings s;
    DWORD bytes = sizeof(s.host);
    RegGetValueW(HKEY_CURRENT_USER, settings_key, L"Host", RRF_RT_REG_SZ, nullptr, s.host, &bytes);
    DWORD port = s.port, verify = 0;
    bytes = sizeof(port);
    RegGetValueW(HKEY_CURRENT_USER, settings_key, L"Port", RRF_RT_REG_DWORD, nullptr, &port, &bytes);
    bytes = sizeof(verify);
    RegGetValueW(
        HKEY_CURRENT_USER, settings_key, L"Verification", RRF_RT_REG_DWORD, nullptr, &verify, &bytes);
    s.port = port > 0 && port < 65536 ? static_cast<std::uint16_t>(port) : default_port;
    s.verification = verify != 0;
    s.host[255] = 0;
    return s;
}
bool
save_settings(const Settings &s)
{
    HKEY key{};
    if (RegCreateKeyExW(
            HKEY_CURRENT_USER, settings_key, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &key, nullptr) !=
        ERROR_SUCCESS)
        return false;
    const DWORD p = s.port, v = s.verification ? 1 : 0;
    bool ok =
        RegSetValueExW(key,
                       L"Host",
                       0,
                       REG_SZ,
                       reinterpret_cast<const BYTE *>(s.host),
                       static_cast<DWORD>((wcslen(s.host) + 1) * sizeof(wchar_t))) == ERROR_SUCCESS;
    ok &= RegSetValueExW(key, L"Port", 0, REG_DWORD, reinterpret_cast<const BYTE *>(&p), sizeof(p)) ==
          ERROR_SUCCESS;
    ok &= RegSetValueExW(
              key, L"Verification", 0, REG_DWORD, reinterpret_cast<const BYTE *>(&v), sizeof(v)) ==
          ERROR_SUCCESS;
    RegCloseKey(key);
    return ok;
}
void
ClockBridge::publish() noexcept
{
    sequence_.fetch_add(1, std::memory_order_acq_rel);
    const std::array<double, 10> v{working_.frame,
                                   working_.pi_ns,
                                   working_.rate,
                                   working_.pi_minus_win,
                                   working_.anchor_frame,
                                   working_.anchor_ref,
                                   working_.received_win,
                                   working_.anchored ? 1.0 : 0.0,
                                   working_.nominal_rate,
                                   working_.max_frame};
    for (std::size_t i = 0; i < v.size(); ++i)
        words_[i].store(double_bits(v[i]), std::memory_order_relaxed);
    sequence_.fetch_add(1, std::memory_order_release);
}
void
ClockBridge::reset(std::uint32_t rate)
{
    std::lock_guard lock(writer_);
    working_.rate = working_.nominal_rate = rate;
    working_.anchored = false;
    working_.received_win = 0;
    rate_frame_ = rate_pi_ = 0;
    min_rtt_ = 1e30;
    publish();
}
void
ClockBridge::timing(std::uint64_t sent, std::uint64_t received, std::uint64_t pi)
{
    std::lock_guard lock(writer_);
    const double rtt = static_cast<double>(received - sent);
    const bool initial = min_rtt_ == 1e30;
    min_rtt_ = std::min(rtt, min_rtt_ * 1.02 + 1000.0);
    if (rtt <= min_rtt_ + 200000.0) {
        const double offset =
            static_cast<double>(pi) - (static_cast<double>(sent) + static_cast<double>(received)) / 2.0;
        working_.pi_minus_win = initial ? offset : working_.pi_minus_win * .9 + offset * .1;
        publish();
    }
}
void
ClockBridge::status(const Control &c, std::uint64_t received_win)
{
    if (!c.value[Stat::pi_nanoseconds])
        return;
    std::lock_guard lock(writer_);
    const double pi = static_cast<double>(c.value[Stat::pi_nanoseconds]),
                 frame = static_cast<double>(c.value[Stat::carrier_frames]);
    if (rate_pi_ && pi > rate_pi_ + 250000000.0 && frame >= rate_frame_) {
        const double measured = (frame - rate_frame_) * 1000000000.0 / (pi - rate_pi_);
        if (measured > working_.rate * .98 && measured < working_.rate * 1.02)
            working_.rate = working_.rate * .9 + measured * .1;
        rate_frame_ = frame;
        rate_pi_ = pi;
    } else if (!rate_pi_ || frame < rate_frame_) {
        rate_frame_ = frame;
        rate_pi_ = pi;
    }
    working_.frame = frame;
    working_.pi_ns = pi;
    working_.received_win = static_cast<double>(received_win);
    working_.max_frame = confirmed_end_frame(c);
    publish();
}
void
ClockBridge::anchor(const Control &c, std::int64_t start)
{
    std::lock_guard lock(writer_);
    working_.anchor_frame = static_cast<double>(c.value[Stat::first_frame]);
    working_.anchor_ref = static_cast<double>(start) +
                          static_cast<double>(static_cast<std::int64_t>(c.value[Stat::first_pts]));
    working_.anchored = true;
    working_.frame = static_cast<double>(c.value[Stat::carrier_frames]);
    working_.pi_ns = static_cast<double>(c.value[Stat::pi_nanoseconds]);
    working_.received_win = static_cast<double>(counter_ns());
    working_.max_frame = confirmed_end_frame(c);
    publish();
}
void
ClockBridge::disconnected(std::uint64_t detected_win, std::uint64_t last_ping_pi)
{
    std::lock_guard lock(writer_);
    if (!working_.anchored)
        return;
    // With a silent link the Pi may time out before Windows. Its last
    // acknowledged ping gives the earliest timeout in the Pi clock domain.
    double lost_pi = static_cast<double>(detected_win) + working_.pi_minus_win;
    if (last_ping_pi)
        lost_pi = std::min(lost_pi, static_cast<double>(last_ping_pi + control_timeout_ns));
    const double remaining_ns = std::max(0.0, lost_pi + session_lease_ns - working_.pi_ns);
    const double last_frame = working_.frame + remaining_ns * working_.rate / 1000000000.0;
    // Keep playing confirmed media. Only fresh status or an anchor can
    // extend this horizon, never a retry or a socket handshake.
    working_.max_frame = std::min(working_.max_frame, last_frame);
    publish();
}
std::int64_t
ClockBridge::now() noexcept
{
    return now_at(counter_ns());
}
void
ClockBridge::hold(bool enabled) noexcept
{
    if (enabled) {
        if (!held_.load()) {
            held_time_.store(static_cast<std::uint64_t>(now()));
            held_.store(true);
        }
    } else
        held_.store(false);
}
std::int64_t
ClockBridge::now_at(std::uint64_t win) noexcept
{
    if (held_.load())
        return static_cast<std::int64_t>(std::max(held_time_.load(), last_time_.load()));
    std::array<double, 10> v{};
    std::uint64_t before{}, after{};
    do {
        before = sequence_.load(std::memory_order_acquire);
        if (before & 1)
            continue;
        for (std::size_t i = 0; i < v.size(); ++i)
            v[i] = bits_double(words_[i].load(std::memory_order_relaxed));
        std::atomic_thread_fence(std::memory_order_acq_rel);
        after = sequence_.load(std::memory_order_acquire);
    } while (before != after || (before & 1));
    double result = static_cast<double>(win) / 100.0;
    if (v[7] && v[6]) {
        const double pi_now = static_cast<double>(win) + v[3];
        const double frame = std::min(v[9], v[0] + std::max(0.0, pi_now - v[1]) * v[2] / 1000000000.0);
        // Anchor is expressed in media time; the hardware rate disciplines progression.
        result = v[5] + (frame - v[4]) * 10000000.0 / v[8];
    }
    auto value = static_cast<std::uint64_t>(std::max(0.0, result));
    auto old = last_time_.load();
    while (old < value && !last_time_.compare_exchange_weak(old, value)) {
    }
    return static_cast<std::int64_t>(std::max(old, value));
}

namespace {
void
close_fd(SOCKET &fd)
{
    if (fd != INVALID_SOCKET) {
        shutdown(fd, SD_BOTH);
        closesocket(fd);
        fd = INVALID_SOCKET;
    }
}
bool
would_block(int e)
{
    return e == WSAEWOULDBLOCK || e == WSAEINTR;
}
bool
can_send(const Control &status, const Data &record)
{
    const auto &s = status.value;
    const auto end = record.offset + record.bytes;
    if (end > s[Stat::capacity_bytes] + s[Stat::consumed_bytes])
        return false;
    // Send initial preroll immediately, then bound the audio TCP can deliver
    // past the graph's last confirmation. Always allow one whole record.
    const auto window = std::max<std::uint64_t>(status.format.send_window_bytes(), record.bytes);
    return end <= status.format.preroll_bytes() || end <= s[Stat::accepted_bytes] + window;
}
} // namespace
Client::Client(Settings s, ClockBridge *clock, TimingLog *timing)
    : settings_(s), clock_(clock ? clock : &own_clock_), timing_(timing),
      journal_(std::make_unique<IncidentJournal>(s.port))
{
#ifdef NETAUDIO_INTEGRITY
    if (const auto *path = std::getenv("MPC_NETWORK_AUDIO_CAPTURE"))
        capture_ = std::make_unique<test::Capture>(
            path, std::getenv("MPC_NETWORK_AUDIO_CAPTURE_DIGEST") != nullptr, 4096);
#endif
    init_winsock();
    session_.store(counter_ns() ^ GetCurrentProcessId());
    logical_playback_.store(session_.load());
    worker_ = std::jthread([this] { io_loop(); });
}
Client::~Client()
{
    closing_.store(true);
    interrupt_io_.store(true);
    want_connected_.store(false);
    queue_cv_.notify_all();
    response_cv_.notify_all();
    endpoint_cv_.notify_all();
    worker_.join();
}
void
Client::record_timing(std::string_view event,
                      std::int64_t value,
                      const Control *snapshot,
                      std::uint16_t port) noexcept
{
    if (!timing_)
        return;
    TimingPoint point{event,
                      timing_->source.load(),
                      counter_ns(),
                      logical_playback_.load(),
                      session_.load(),
                      generation_.load(),
                      connection_.load(),
                      value,
                      port,
                      clock_->held(),
                      paused_.load()};
    if (event == "run")
        point.format = format();
    if (snapshot) {
        if (snapshot->session != point.session || snapshot->generation != point.generation ||
            snapshot->connection != point.connection)
            return;
        const auto &s = snapshot->value;
        const auto received = status_received_.load();
        point.age = point.at - std::min(point.at, received);
        point.state = s[Stat::state];
        point.movie_pts = s[Stat::movie_pts];
        point.frames = s[Stat::carrier_frames];
        point.consumed = s[Stat::consumed_bytes];
        point.pi_ns = s[Stat::pi_nanoseconds];
        point.first_frame = s[Stat::first_frame];
        point.first_pts = s[Stat::first_pts];
    }
    timing_->push(point);
}
Error
Client::set_endpoint(const Settings &settings)
{
    if (!settings.host[0] || !settings.port || !std::wmemchr(settings.host, 0, std::size(settings.host)))
        return Error::protocol;
    std::unique_lock endpoint(endpoint_mutex_);
    if (configured_.load())
        return Error::busy;
    endpoint_changing_.store(true);
    interrupt_io_.store(true);
    cancel_requests_.fetch_add(1);
    want_connected_.store(false);
    linked_.store(false);
    response_cv_.notify_all();
    // Wait for cancelled ordinary RPC callers before resetting their mailbox.
    std::lock_guard serial(request_mutex_);
    invalidate_playback(true);
    clear_queue();
    endpoint_settings_ = settings;
    endpoint_pending_ = true;
    endpoint_cv_.wait(endpoint, [&] { return !endpoint_pending_ || closing_.load(); });
    return closing_.load() ? Error::cancelled : endpoint_result_;
}
bool
Client::current_intent(PlaybackIntent intent) const noexcept
{
    return intent.serial == intent_serial_ && intent.generation == generation_.load();
}
void
Client::queue_playback(Message type)
{
    playback_ = {};
    playback_.type = type;
    playback_.id = next_id_.fetch_add(1) + 1;
    playback_.session = session_.load();
    playback_.generation = generation_.load();
    playback_serial_ = intent_serial_;
    playback_valid_ = true;
    playback_ready_ = false;
}
void
Client::invalidate_playback(bool new_generation)
{
    std::lock_guard lock(response_mutex_);
    ++intent_serial_;
    if (new_generation)
        generation_.fetch_add(1);
    confirmed_intent_ = 0;
    playback_valid_ = playback_ready_ = false;
    response_cv_.notify_all();
}
Client::PlaybackIntent
Client::set_playback_intent(bool paused)
{
    std::lock_guard lock(response_mutex_);
    ++intent_serial_;
    confirmed_intent_ = 0;
    playback_valid_ = playback_ready_ = false;
    if (paused_.exchange(paused) != paused)
        note(paused ? Cause::user_pause : Cause::user_play);
    if (paused && configured_.load()) {
        queue_playback(Message::pause);
        if (!linked_.load() || needs_seek_.load())
            clock_->hold(true);
    }
    kick();
    response_cv_.notify_all();
    return {intent_serial_, generation_.load()};
}
Client::PlaybackIntent
Client::playback_intent()
{
    std::lock_guard lock(response_mutex_);
    return {intent_serial_, generation_.load()};
}
SOCKET
Client::connect_socket(const Settings &s, const std::atomic<bool> &cancel)
{
    wchar_t port[16];
    swprintf_s(port, L"%u", s.port);
    ADDRINFOW hints{};
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_family = AF_UNSPEC;
    ADDRINFOW *addresses{};
    if (GetAddrInfoW(s.host, port, &hints, &addresses))
        return INVALID_SOCKET;
    SOCKET result = INVALID_SOCKET;
    for (auto *address = addresses; address && !cancel.load(); address = address->ai_next) {
        auto fd = socket(address->ai_family, address->ai_socktype, address->ai_protocol);
        if (fd == INVALID_SOCKET)
            continue;
        u_long nonblock = 1;
        ioctlsocket(fd, FIONBIO, &nonblock);
        int one = 1, bytes = 131072;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<char *>(&one), sizeof(one));
        setsockopt(fd, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<char *>(&bytes), sizeof(bytes));
        const auto e = ::connect(fd, address->ai_addr, static_cast<int>(address->ai_addrlen));
        bool connected = e == 0;
        if (!connected && WSAGetLastError() == WSAEWOULDBLOCK) {
            const auto deadline = GetTickCount64() + 300;
            while (!cancel.load() && GetTickCount64() < deadline) {
                WSAPOLLFD p{fd, POLLWRNORM, 0};
                if (WSAPoll(&p, 1, 20) > 0) {
                    int error{}, size = sizeof(error);
                    getsockopt(fd, SOL_SOCKET, SO_ERROR, reinterpret_cast<char *>(&error), &size);
                    connected = !error;
                    break;
                }
            }
        }
        int actual{}, size = sizeof(actual);
        if (connected &&
            getsockopt(fd, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<char *>(&actual), &size) == 0 &&
            actual == 1) {
            result = fd;
            break;
        }
        closesocket(fd);
    }
    FreeAddrInfoW(addresses);
    return result;
}
bool
Client::send_all(SOCKET fd, std::span<const std::byte> bytes, const std::atomic<bool> &cancel)
{
    std::size_t done{};
    const auto deadline = GetTickCount64() + 800;
    while (done < bytes.size() && !cancel.load() && GetTickCount64() < deadline) {
        const auto n = send(fd,
                            reinterpret_cast<const char *>(bytes.data() + done),
                            static_cast<int>(bytes.size() - done),
                            0);
        if (n > 0)
            done += static_cast<std::size_t>(n);
        else if (n == 0 || !would_block(WSAGetLastError()))
            return false;
        else {
            WSAPOLLFD p{fd, POLLWRNORM, 0};
            WSAPoll(&p, 1, 10);
        }
    }
    return done == bytes.size();
}
bool
Client::receive_all(SOCKET fd, std::span<std::byte> bytes, const std::atomic<bool> &cancel)
{
    std::size_t done{};
    const auto deadline = GetTickCount64() + 1000;
    while (done < bytes.size() && !cancel.load() && GetTickCount64() < deadline) {
        const auto n = recv(
            fd, reinterpret_cast<char *>(bytes.data() + done), static_cast<int>(bytes.size() - done), 0);
        if (n > 0)
            done += static_cast<std::size_t>(n);
        else if (n == 0 || !would_block(WSAGetLastError()))
            return false;
        else {
            WSAPOLLFD p{fd, POLLRDNORM, 0};
            WSAPoll(&p, 1, 10);
        }
    }
    return done == bytes.size();
}
Error
Client::connect()
{
    const auto token = cancel_requests_.load();
    if (endpoint_changing_.load())
        return Error::busy;
    if (failed_.load())
        return terminal_error_.load();
    want_connected_.store(true);
    kick();
    std::unique_lock lock(response_mutex_);
    response_cv_.wait_for(lock, std::chrono::seconds(5), [&] {
        return linked_.load() || failed_.load() || closing_.load() || needs_seek_.load() ||
               cancel_requests_.load() != token;
    });
    if (cancel_requests_.load() != token)
        return Error::cancelled;
    return linked_.load()       ? Error::ok
           : needs_seek_.load() ? Error::expired
           : failed_.load()     ? terminal_error_.load()
                                : Error::timeout;
}
Error
Client::request(Control &c, DWORD timeout, std::uint64_t expected_generation)
{
    const auto token = cancel_requests_.load();
    std::lock_guard serial(request_mutex_);
    if (token != cancel_requests_.load() || endpoint_changing_.load() ||
        (expected_generation && expected_generation != generation_.load()))
        return Error::cancelled;
    if (closing_.load() || failed_.load())
        return terminal_error_.load();
    if (!linked_.load())
        return configured_.load() ? Error::recovering : Error::timeout;
    c.id = next_id_.fetch_add(1) + 1;
    c.session = session_.load();
    c.generation = generation_.load();
    {
        std::lock_guard lock(response_mutex_);
        pending_ = c;
        pending_valid_ = true;
        response_ready_ = false;
    }
    std::unique_lock lock(response_mutex_);
    const auto complete = response_cv_.wait_for(lock, std::chrono::milliseconds(timeout), [&] {
        return response_ready_ || closing_.load() || failed_.load() || !linked_.load() ||
               cancel_requests_.load() != token;
    });
    if (cancel_requests_.load() != token) {
        pending_valid_ = false;
        return Error::cancelled;
    }
    if (!response_ready_) {
        // Same request ID can be retransmitted by the transport after reconnect.
        return failed_.load()                          ? terminal_error_.load()
               : !linked_.load() && configured_.load() ? Error::recovering
               : complete                              ? Error::output
                                                       : Error::timeout;
    }
    c = response_;
    response_ready_ = false;
#ifdef NETAUDIO_INTEGRITY
    if (capture_) {
        test::CaptureRecord record;
        record.kind = test::CaptureKind::command;
        record.session = c.session;
        record.generation = c.generation;
        record.aux = static_cast<std::uint64_t>(pending_.type);
        record.flags = static_cast<std::uint32_t>(c.error);
        record.format = c.format;
        capture_->record(record, encode(c));
    }
#endif
    return c.error;
}
void
Client::clear_queue()
{
    std::lock_guard lock(queue_mutex_);
    queue_.clear();
    queued_bytes_ = 0;
    enqueued_ = 0;
    queue_cv_.notify_all();
}
void
Client::recreate()
{
    cancel_requests_.fetch_add(1);
    response_cv_.notify_all();
    fresh_connection_.store(true);
    configured_.store(false);
    flushing_.store(true);
    reset_serial_.fetch_add(1);
    clear_queue();
    session_.store(counter_ns() ^ GetCurrentProcessId());
    invalidate_playback(true);
    needs_seek_.store(false);
    failed_.store(false);
    eos_requested_.store(false);
    {
        std::lock_guard lock(response_mutex_);
        pending_valid_ = false;
    }
    want_connected_.store(true);
    linked_.store(false);
    kick();
    flushing_.store(false);
}
Error
Client::configure(const Format &f)
{
    if (configured_.load() && f == format() && !needs_seek_.load())
        return Error::ok;
    if (!f.valid())
        return Error::unsupported;
    if (configured_.load() && status().value[Stat::accepted_bytes])
        return Error::unsupported;
    if (auto e = connect(); e != Error::ok)
        return e;
    flushing_.store(true);
    invalidate_playback(true);
    reset_serial_.fetch_add(1);
    clear_queue();
    Control c;
    c.type = Message::format;
    c.format = f;
    const auto e = request(c);
    if (e != Error::ok) {
        flushing_.store(false);
        return e;
    }
    {
        std::lock_guard lock(format_mutex_);
        format_ = f;
    }
    {
        std::lock_guard lock(status_mutex_);
        status_ = c;
    }
    clock_->reset(f.rate);
    configured_.store(true);
    need_media_.store(true);
    eos_requested_.store(false);
    flushing_.store(false);
    queue_cv_.notify_all();
    return Error::ok;
}
Error
Client::probe(const Format &f)
{
    if (!f.valid())
        return Error::unsupported;
    if (auto e = connect(); e != Error::ok)
        return e;
    Control c;
    c.type = Message::probe_format;
    c.format = f;
    return request(c);
}
Error
Client::enqueue(std::span<const std::byte> bytes, std::int64_t pts, std::uint32_t flags)
{
    return enqueue_impl(bytes, pts, flags, true, 0);
}
Error
Client::try_enqueue(std::span<const std::byte> bytes,
                    std::int64_t pts,
                    std::uint32_t flags,
                    std::uint64_t expected_generation)
{
    return enqueue_impl(bytes, pts, flags, false, expected_generation);
}
Error
Client::enqueue_impl(std::span<const std::byte> bytes,
                     std::int64_t pts,
                     std::uint32_t flags,
                     bool wait,
                     std::uint64_t expected_generation)
{
    if (!configured_.load())
        return Error::cancelled;
    const auto f = format();
    if (bytes.size() % f.frame_bytes())
        return Error::protocol;
    if (f.bitstream() && bytes.size() > max_payload)
        return Error::unsupported;
    const auto generation = generation_.load();
    if (expected_generation && expected_generation != generation)
        return Error::cancelled;
#ifdef NETAUDIO_INTEGRITY
    const auto input = capture_input_.fetch_add(1) + 1;
    if (capture_) {
        test::CaptureRecord record;
        record.kind = test::CaptureKind::input;
        record.session = session_.load();
        record.generation = generation;
        record.pts = pts;
        record.flags = flags;
        record.format = f;
        record.value0 = input;
        capture_->record(record, bytes);
    }
#endif
    const auto record_limit = max_payload - max_payload % f.frame_bytes();
    if (!wait && bytes.size() > record_limit)
        return Error::unsupported;
    std::size_t at{};
    while (at < bytes.size()) {
        const auto count = std::min(record_limit, bytes.size() - at);
        std::unique_lock lock(queue_mutex_, std::defer_lock);
        if (wait)
            lock.lock();
        else if (!lock.try_lock())
            return Error::busy;
        if (wait) {
            queue_cv_.wait(lock, [&] {
                return queued_bytes_ + count <= client_queue_capacity || flushing_.load() ||
                       !configured_.load() || failed_.load() || closing_.load();
            });
        }
        if (flushing_.load() || !configured_.load() || generation != generation_.load())
            return Error::cancelled;
        if (failed_.load() || closing_.load())
            return Error::output;
        if (queued_bytes_ + count > client_queue_capacity)
            return Error::busy;
        auto frame = std::make_shared<Frame>();
        frame->header = {generation,
                         enqueued_,
                         pts + frame_time(at / f.frame_bytes(), f.rate),
                         static_cast<std::uint32_t>(count),
                         flags};
        frame->bytes.assign(bytes.begin() + static_cast<std::ptrdiff_t>(at),
                            bytes.begin() + static_cast<std::ptrdiff_t>(at + count));
#ifdef NETAUDIO_INTEGRITY
        if (capture_) {
            test::CaptureRecord record;
            record.kind = test::CaptureKind::admitted;
            record.session = session_.load();
            record.generation = generation;
            record.offset = enqueued_;
            record.pts = frame->header.pts;
            record.flags = flags;
            record.format = f;
            record.value0 = input;
            record.value1 = at;
            record.aux = count;
            // Raw input is already recorded. The admission is an exact reference
            // to that immutable sample; final output detects any copy corruption.
            capture_->record(
                record, capture_->digesting() ? bytes.subspan(at, count) : std::span<const std::byte>{});
        }
#endif
        enqueued_ += count;
        queued_bytes_ += count;
        queue_.push_back(std::move(frame));
        at += count;
    }
    return Error::ok;
}
Control
Client::status() const
{
    std::lock_guard lock(status_mutex_);
    return status_;
}
bool
Client::primed() const
{
    const auto s = status();
    const auto bytes = s.value[Stat::accepted_bytes] -
                       std::min(s.value[Stat::accepted_bytes], s.value[Stat::submitted_bytes]);
    return linked_.load() && configured_.load() && !needs_seek_.load() &&
           (bytes >= format().preroll_bytes() ||
            (eos_requested_.load() && s.value[Stat::accepted_bytes] == eos_end_.load()));
}
bool
Client::drained() const
{
    const auto s = status();
    return eos_requested_.load() && s.value[Stat::consumed_bytes] == eos_end_.load() &&
           s.value[Stat::state] == static_cast<std::uint64_t>(State::primed);
}
Error
Client::playback_request(Message type, PlaybackIntent intent, std::int64_t start)
{
    std::unique_lock lock(response_mutex_);
    if (!current_intent(intent) || paused_.load() != (type == Message::pause))
        return Error::cancelled;
    if (closing_.load() || failed_.load())
        return terminal_error_.load();
    if (!configured_.load())
        return type == Message::pause ? Error::ok : Error::cancelled;
    if (type == Message::run)
        graph_start_.store(static_cast<std::uint64_t>(start));
    if (!playback_valid_ || playback_serial_ != intent.serial || playback_.type != type)
        queue_playback(type);
    kick();
    if (!linked_.load() || needs_seek_.load()) {
        if (type == Message::pause)
            clock_->hold(true);
        return type == Message::pause ? Error::ok : Error::recovering;
    }
    const auto complete = response_cv_.wait_for(
        lock, std::chrono::milliseconds(type == Message::pause ? 250 : 10000), [&] {
            return !current_intent(intent) || playback_ready_ || closing_.load() || failed_.load() ||
                   !linked_.load();
        });
    if (!current_intent(intent))
        return Error::cancelled;
    if (failed_.load() || closing_.load())
        return terminal_error_.load();
    if (playback_ready_)
        return playback_response_.error;
    if (type == Message::pause) {
        if (!linked_.load())
            clock_->hold(true);
        return Error::ok;
    }
    return !linked_.load() ? Error::recovering : complete ? Error::output : Error::timeout;
}
Error
Client::run(std::int64_t start, PlaybackIntent intent)
{
    return playback_request(Message::run, intent, start);
}
Error
Client::pause(PlaybackIntent intent)
{
    return playback_request(Message::pause, intent);
}
Error
Client::flush()
{
    cancel_requests_.fetch_add(1);
    response_cv_.notify_all();
    if (!configured_.load())
        return Error::ok;
    flushing_.store(true);
    invalidate_playback(true);
    reset_serial_.fetch_add(1);
    clear_queue();
    eos_requested_.store(false);
    if (!linked_.load()) {
        needs_seek_.store(true);
        flushing_.store(false);
        return Error::recovering;
    }
    Control c;
    c.type = Message::flush;
    const auto e = request(c);
    if (e == Error::ok) {
        std::lock_guard lock(status_mutex_);
        status_ = c;
        need_media_.store(true);
    }
    flushing_.store(false);
    queue_cv_.notify_all();
    return e;
}
Error
Client::eos()
{
    {
        std::lock_guard lock(queue_mutex_);
        eos_end_.store(enqueued_);
    }
    eos_requested_.store(true);
    if (!linked_.load())
        return Error::ok;
    Control c;
    c.type = Message::eos;
    c.value[0] = eos_end_.load();
    const auto e = request(c);
    return e == Error::recovering ? Error::ok : e;
}
void
Client::stop()
{
    cancel_requests_.fetch_add(1);
    response_cv_.notify_all();
    flushing_.store(true);
    configured_.store(false);
    paused_.store(true);
    invalidate_playback();
    eos_requested_.store(false);
    clear_queue();
    reset_serial_.fetch_add(1);
    need_media_.store(false);
    if (linked_.load()) {
        Control c;
        c.type = Message::stop;
        request(c, 500);
    }
    want_connected_.store(false);
    recovering_.store(false);
    needs_seek_.store(false);
    kick();
    queue_cv_.notify_all();
    failed_.store(false);
    fresh_connection_.store(true);
    pinned_mode_.store(0);
    session_.store(counter_ns() ^ GetCurrentProcessId());
    logical_playback_.store(session_.load());
}
void
Client::io_loop()
{
    SOCKET control = INVALID_SOCKET, media = INVALID_SOCKET;
    ControlBytes input{}, output{};
    std::size_t have{}, sent = control_size;
    DataBytes data_header{};
    std::shared_ptr<Frame> frame;
    std::size_t data_sent{};
    std::uint64_t cursor{}, reset_seen{}, sent_request{}, last_received{}, ping_at{}, feedback_at{},
        next_retry{}, retries{}, anchor_seen{}, sent_playback{};
    PlaybackIntent output_intent{};
    bool resumed{}, eos_sent{}, was_waiting{};
    std::deque<Incident> feedback;
    std::uint64_t event_serial{}, highest_sent{}, last_rtt{}, last_ping_pi{};
    unsigned failures{}, busy_turns{};
    auto backoff = [&] {
        constexpr ULONGLONG delays[]{500, 1000, 2000, 5000};
        return delays[std::min<unsigned>(failures ? failures - 1 : 0, 3)];
    };
    auto incident = [&](Cause cause, std::int64_t native = 0, std::uint64_t detail = 0) {
        FILETIME utc{};
        GetSystemTimeAsFileTime(&utc);
        const auto raw = (std::uint64_t(utc.dwHighDateTime) << 32) | utc.dwLowDateTime;
        const auto s = status();
        Incident e{0,
                   counter_ns(),
                   raw / 10000 - 11644473600000ULL,
                   session_.load(),
                   generation_.load(),
                   connection_.load(),
                   cause,
                   native,
                   s.value[Stat::state],
                   s.value[Stat::accepted_bytes],
                   s.value[Stat::consumed_bytes],
                   s.value[Stat::queue_bytes],
                   s.value[Stat::hardware_pending_frames],
                   s.value[Stat::movie_pts],
                   detail,
                   1};
        e.id = ++event_serial;
        journal_->write(e);
        if (feedback.size() == 256)
            feedback.pop_front();
        feedback.push_back(e);
        last_native_.store(native);
    };
    auto detach = [&](Cause cause, std::int64_t error = 0, std::uint64_t channel = 1) {
        // Handshake retries during a single outage are not new disconnects.
        if (linked_.load()) {
            if (configured_.load())
                clock_->disconnected(counter_ns(), cause == Cause::heartbeat_stale ? last_ping_pi : 0);
            record_timing("disconnect", error);
        }
        incident(cause, error, (channel << 32) | data_sent);
        close_fd(control);
        close_fd(media);
        frame.reset();
        have = 0;
        sent = control_size;
        data_sent = 0;
        sent_request = 0;
        sent_playback = 0;
        output_intent = {};
        if (linked_.exchange(false))
            failures = 0;
        ++failures;
        if (configured_.load())
            recovering_.store(true);
        response_cv_.notify_all();
        next_retry = GetTickCount64() + backoff();
    };
    while (!closing_.load()) {
        {
            std::lock_guard endpoint(endpoint_mutex_);
            if (endpoint_pending_) {
                close_fd(control);
                close_fd(media);
                frame.reset();
                have = data_sent = 0;
                cursor = highest_sent = 0;
                sent = control_size;
                sent_request = sent_playback = next_retry = retries = anchor_seen = 0;
                reset_seen = reset_serial_.load();
                fresh_connection_.store(false);
                resumed = eos_sent = was_waiting = false;
                output_intent = {};
                feedback.clear();
                endpoint_result_ = Error::ok;
                try {
                    auto journal = std::make_unique<IncidentJournal>(endpoint_settings_.port);
                    settings_ = endpoint_settings_;
                    journal_ = std::move(journal);
                } catch (const std::bad_alloc &) {
                    endpoint_result_ = Error::memory;
                }
                {
                    std::lock_guard lock(response_mutex_);
                    pending_valid_ = response_ready_ = false;
                    playback_valid_ = playback_ready_ = false;
                }
                {
                    std::lock_guard lock(status_mutex_);
                    status_ = {};
                }
                {
                    std::lock_guard lock(format_mutex_);
                    format_ = {};
                }
                {
                    std::lock_guard lock(notes_mutex_);
                    note_read_ = note_write_ = 0;
                }
                configured_.store(false);
                want_connected_.store(false);
                linked_.store(false);
                failed_.store(false);
                recovering_.store(false);
                needs_seek_.store(false);
                paused_.store(true);
                need_media_.store(false);
                eos_requested_.store(false);
                flushing_.store(false);
                pinned_mode_.store(0);
                status_received_.store(0);
                checkpoint_.store(0);
                retry_count_.store(0);
                replayed_.store(0);
                last_native_.store(0);
                connection_.store(0);
                session_.store(counter_ns() ^ GetCurrentProcessId());
                logical_playback_.store(session_.load());
                clock_->reset(48000);
                interrupt_io_.store(false);
                endpoint_changing_.store(false);
                endpoint_pending_ = false;
                endpoint_cv_.notify_all();
            }
        }
        bool progressed{};
        Incident queued_note;
        bool have_note{};
        {
            std::lock_guard lock(notes_mutex_);
            if (note_read_ != note_write_) {
                queued_note = notes_[note_read_++ % notes_.size()];
                have_note = true;
            }
        }
        if (have_note)
            incident(queued_note.cause, queued_note.native_error, queued_note.detail);
        const auto tick = GetTickCount64();
        if (!want_connected_.load() || failed_.load()) {
            close_fd(control);
            close_fd(media);
            linked_.store(false);
            frame.reset();
            resumed = false;
            Sleep(5);
            continue;
        }
        if (reset_seen != reset_serial_.load()) {
            reset_seen = reset_serial_.load();
            close_fd(media);
            frame.reset();
            cursor = data_sent = 0;
            highest_sent = 0;
            eos_sent = false;
            if (fresh_connection_.exchange(false)) {
                close_fd(control);
                resumed = false;
                linked_.store(false);
            }
        }
        if (kick_.exchange(false))
            next_retry = 0;
        if (needs_seek_.load()) {
            Sleep(10);
            continue;
        }
        if (control == INVALID_SOCKET) {
            if (tick < next_retry) {
                Sleep(10);
                continue;
            }
            retry_count_.store(++retries);
            incident(Cause::retry, 0, retries);
            control = connect_socket(settings_, interrupt_io_);
            if (control == INVALID_SOCKET) {
                ++failures;
                next_retry = GetTickCount64() + backoff();
                continue;
            }
            connection_.fetch_add(1);
            const auto connecting_reset = reset_serial_.load();
            Control hello;
            hello.type = Message::hello;
            hello.session = session_.load();
            hello.generation = generation_.load();
            hello.connection = connection_.load();
            hello.value[0] = resumed ? 3 : 1;
            hello.value[1] = settings_.verification;
            hello.value[2] = pinned_mode_.load();
            hello.value[3] = logical_playback_.load();
            hello.value[4] = paused_.load();
            ControlBytes response{};
            Control ack;
            if (!send_all(control, encode(hello), interrupt_io_) ||
                !receive_all(control, response, interrupt_io_) || !decode(response, ack)) {
                if (get<std::uint32_t>(response, 0) == magic &&
                    get<std::uint16_t>(response, 4) != version) {
                    terminal_error_.store(Error::version_mismatch);
                    failed_.store(true);
                    incident(Cause::version_mismatch);
                    close_fd(control);
                    response_cv_.notify_all();
                    queue_cv_.notify_all();
                } else
                    detach(Cause::socket_error, WSAGetLastError());
                continue;
            }
            if (!want_connected_.load() || hello.session != session_.load() ||
                connecting_reset != reset_serial_.load()) {
                close_fd(control);
                continue;
            }
            if (ack.error == Error::expired) {
                const auto old = status();
                checkpoint_.store(static_cast<std::int64_t>(ack.value[Stat::movie_pts]
                                                                ? ack.value[Stat::movie_pts]
                                                                : old.value[Stat::movie_pts]));
                needs_seek_.store(true);
                recovering_.store(true);
                incident(Cause::resync, 0, ack.value[Stat::pi_nanoseconds] ? 0 : 1);
                close_fd(control);
                response_cv_.notify_all();
                continue;
            }
            if (ack.error == Error::protocol || ack.error == Error::version_mismatch ||
                ack.error == Error::unsupported || ack.error == Error::busy) {
                terminal_error_.store(ack.error);
                failed_.store(true);
                incident(ack.error == Error::version_mismatch ? Cause::version_mismatch
                         : ack.error == Error::busy           ? Cause::session_busy
                                                              : Cause::malformed_record,
                         static_cast<std::int64_t>(ack.error));
                close_fd(control);
                response_cv_.notify_all();
                queue_cv_.notify_all();
                continue;
            }
            if (ack.error != Error::ok) {
                detach(Cause::socket_error, static_cast<std::int64_t>(ack.error));
                continue;
            }
            const auto accepted = ack.value[Stat::accepted_bytes];
            if (resumed && configured_.load()) {
                std::lock_guard lock(queue_mutex_);
                while (!queue_.empty() &&
                       queue_.front()->header.offset + queue_.front()->bytes.size() <= accepted) {
                    queued_bytes_ -= queue_.front()->bytes.size();
                    queue_.pop_front();
                }
                if (accepted > enqueued_ ||
                    (!queue_.empty() && queue_.front()->header.offset != accepted) ||
                    (queue_.empty() && accepted != enqueued_)) {
                    checkpoint_.store(static_cast<std::int64_t>(ack.value[Stat::movie_pts]));
                    needs_seek_.store(true);
                    close_fd(control);
                    continue;
                }
                cursor = accepted;
                need_media_.store(true);
                {
                    std::lock_guard state(status_mutex_);
                    status_ = ack;
                }
                record_timing("reconnect");
                incident(Cause::resumed, 0, accepted);
            } else
                incident(Cause::connected);
            resumed = true;
            have = 0;
            sent = control_size;
            sent_request = 0;
            sent_playback = 0;
            last_received = counter_ns();
            ping_at = feedback_at = last_ping_pi = 0;
            eos_sent = false;
            linked_.store(true);
            failures = 0;
            response_cv_.notify_all();
            queue_cv_.notify_all();
            // A fresh Pause must run even when an ordinary RPC awaits replay.
            {
                std::lock_guard lock(response_mutex_);
                if (paused_.load() && configured_.load())
                    queue_playback(Message::pause);
            }
        }
        auto pause_unsent = [&] {
            std::lock_guard lock(response_mutex_);
            return paused_.load() && playback_valid_ && playback_.type == Message::pause &&
                   (sent_playback != playback_.id || sent != control_size);
        };
        if (need_media_.load() && configured_.load() && media == INVALID_SOCKET && !flushing_.load() &&
            !pause_unsent()) {
            media = connect_socket(settings_, interrupt_io_);
            if (media != INVALID_SOCKET) {
                Control hello;
                hello.type = Message::hello;
                hello.session = session_.load();
                hello.generation = generation_.load();
                hello.connection = connection_.load();
                hello.value[0] = 2;
                if (!send_all(media, encode(hello), interrupt_io_)) {
                    close_fd(media);
                    detach(Cause::socket_error, WSAGetLastError());
                    continue;
                }
                need_media_.store(false);
            } else {
                detach(Cause::socket_error, WSAGetLastError());
                continue;
            }
        }
        const auto now = counter_ns();
        if (sent == control_size) {
            Control c;
            bool ready{};
            output_intent = {};
            {
                std::lock_guard lock(response_mutex_);
                if (!pending_valid_ && eos_requested_.load() && !eos_sent) {
                    pending_ = {};
                    pending_.type = Message::eos;
                    pending_.id = next_id_.fetch_add(1) + 1;
                    pending_.value[0] = eos_end_.load();
                    pending_.generation = generation_.load();
                    pending_valid_ = true;
                    eos_sent = true;
                }
            }
            {
                std::lock_guard lock(response_mutex_);
                if (playback_valid_ && playback_.generation == generation_.load() &&
                    playback_serial_ == intent_serial_ && playback_.id != sent_playback) {
                    c = playback_;
                    sent_playback = c.id;
                    output_intent = {playback_serial_, c.generation};
                    ready = true;
                } else if (!playback_valid_ && pending_valid_ && pending_.id != sent_request) {
                    c = pending_;
                    sent_request = c.id;
                    ready = true;
                }
            }
            if (!ready && now - feedback_at >= (feedback.empty() ? 1000000000ULL : 100000000ULL)) {
                c.type = Message::telemetry;
                c.value[1] = static_cast<std::uint64_t>(last_native_.load());
                if (!feedback.empty()) {
                    const auto &e = feedback.front();
                    c.value[0] = static_cast<std::uint64_t>(e.cause);
                    c.value[1] = static_cast<std::uint64_t>(e.native_error);
                    c.value[2] = e.detail;
                    c.value[9] = e.id;
                    c.value[7] = e.at;
                    c.value[8] = e.utc_ms;
                    c.value[10] = e.session;
                    c.value[11] = e.generation;
                    c.value[12] = e.connection;
                    c.value[24] = e.state;
                    c.value[25] = e.accepted;
                    c.value[26] = e.consumed;
                    c.value[27] = e.queued;
                    c.value[28] = e.pending;
                    c.value[29] = e.movie_pts;
                }
                c.value[3] = status_received_.load() ? now - status_received_.load() : 0;
                c.value[5] = retry_count_.load();
                c.value[6] = replayed_.load();
                c.value[4] = last_rtt;
                c.value[18] = static_cast<std::uint64_t>(clock_->rate_error_milli_ppm());
                c.value[19] = clock_->held();
                c.value[20] = static_cast<std::uint64_t>(clock_->now());
                if (timing_ && now < timing_->sample_until.load()) {
                    const auto snapshot = status();
                    record_timing("sample", static_cast<std::int64_t>(c.value[20]), &snapshot);
                }
                c.value[21] = paused_.load();
                {
                    std::lock_guard lock(queue_mutex_);
                    c.value[22] = queued_bytes_;
                }
                DWORD requested_version = 0, returned{};
                TCP_INFO_v0 info{};
                if (WSAIoctl(control,
                             SIO_TCP_INFO,
                             &requested_version,
                             sizeof(requested_version),
                             &info,
                             sizeof(info),
                             &returned,
                             nullptr,
                             nullptr) == 0) {
                    c.value[15] = 1;
                    c.value[16] = info.RttUs;
                    c.value[17] = info.BytesRetrans;
                }
                feedback_at = now;
                ready = true;
            }
            if (!ready && now - ping_at >= 300000000) {
                c.type = Message::ping;
                c.value[0] = now;
                ping_at = now;
                ready = true;
            }
            if (ready) {
                c.session = session_.load();
                c.connection = connection_.load();
                c.generation = generation_.load();
                output = encode(c);
                sent = 0;
            }
        }
        // An untouched record can be withdrawn. A partially sent record must
        // finish to preserve framing; the newest intent is sent immediately next.
        if (sent == 0 && output_intent.serial) {
            std::lock_guard lock(response_mutex_);
            if (!current_intent(output_intent))
                sent = control_size;
        }
        if (sent < control_size) {
            const auto n = send(control,
                                reinterpret_cast<const char *>(output.data() + sent),
                                static_cast<int>(output.size() - sent),
                                0);
            if (n > 0) {
                sent += static_cast<std::size_t>(n);
                progressed = true;
            } else if (n == 0 || !would_block(WSAGetLastError())) {
                detach(Cause::socket_error, WSAGetLastError());
                continue;
            }
        }
        const auto received = recv(control,
                                   reinterpret_cast<char *>(input.data() + have),
                                   static_cast<int>(input.size() - have),
                                   0);
        if (received > 0) {
            progressed = true;
            last_received = now;
            have += static_cast<std::size_t>(received);
            if (have == input.size()) {
                Control c;
                have = 0;
                if (!decode(input, c) || c.session != session_.load() ||
                    c.connection != connection_.load()) {
                    detach(Cause::malformed_record);
                    continue;
                }
                if (c.type == Message::stats && c.generation == generation_.load()) {
                    if (c.value[Stat::output_mode])
                        pinned_mode_.store(c.value[Stat::output_mode]);
                    c.format = format();
                    {
                        std::lock_guard lock(status_mutex_);
                        status_ = c;
                    }
                    status_received_.store(now);
                    checkpoint_.store(static_cast<std::int64_t>(c.value[Stat::movie_pts]));
                    {
                        std::lock_guard lock(queue_mutex_);
                        const auto accepted = c.value[Stat::accepted_bytes];
                        while (!queue_.empty() &&
                               queue_.front()->header.offset + queue_.front()->bytes.size() <=
                                   accepted) {
                            queued_bytes_ -= queue_.front()->bytes.size();
                            queue_.pop_front();
                        }
                    }
                    queue_cv_.notify_all();
                    const auto state = static_cast<State>(c.value[Stat::state]);
                    const bool waiting = state == State::buffering || state == State::waiting_output ||
                                         (state == State::preparing && recovering_.load());
                    if (waiting && !was_waiting) {
                        record_timing("waiting");
                        incident(Cause::clock_hold);
                    }
                    if (state == State::waiting_output)
                        clock_->hold(true);
                    if (state == State::error && configured_.load()) {
                        terminal_error_.store(static_cast<Error>(c.value[Stat::output_error]));
                        failed_.store(true);
                        response_cv_.notify_all();
                        queue_cv_.notify_all();
                        continue;
                    }
                    if (state == State::waiting_output &&
                        c.value[Stat::output_error] == static_cast<std::uint64_t>(Error::expired)) {
                        needs_seek_.store(true);
                        recovering_.store(true);
                    }
                    if (state == State::buffering || state == State::waiting_output)
                        recovering_.store(true);
                    std::lock_guard intent_lock(response_mutex_);
                    if (c.value[Stat::resume_sequence] != anchor_seen && c.value[Stat::start_pi_ns] &&
                        !paused_.load() && confirmed_intent_ == intent_serial_ && !flushing_.load()) {
                        anchor_seen = c.value[Stat::resume_sequence];
                        clock_->anchor(c, static_cast<std::int64_t>(graph_start_.load()));
                        clock_->hold(false);
                        record_timing("reanchor", static_cast<std::int64_t>(graph_start_.load()), &c);
                        if (state == State::playing)
                            recovering_.store(false);
                        incident(Cause::clock_anchor, 0, c.value[Stat::first_pts]);
                    } else if (!waiting)
                        clock_->status(c, now);
                    was_waiting = waiting;
                } else if (c.type == Message::telemetry) {
                    while (!feedback.empty() && feedback.front().id <= c.value[0])
                        feedback.pop_front();
                } else if (c.type == Message::reply && c.id) {
                    std::lock_guard lock(response_mutex_);
                    if (playback_valid_ && c.id == playback_.id &&
                        current_intent({playback_serial_, c.generation})) {
                        playback_response_ = c;
                        playback_ready_ = true;
                        playback_valid_ = false;
                        if (playback_.type == Message::run && !paused_.load() && c.error == Error::ok) {
                            confirmed_intent_ = intent_serial_;
                            anchor_seen = c.value[Stat::resume_sequence];
                            clock_->anchor(c, static_cast<std::int64_t>(graph_start_.load()));
                            clock_->hold(false);
                            record_timing("anchor", static_cast<std::int64_t>(graph_start_.load()), &c);
                            recovering_.store(false);
                        }
#ifdef NETAUDIO_INTEGRITY
                        if (capture_) {
                            test::CaptureRecord record;
                            record.kind = test::CaptureKind::command;
                            record.session = c.session;
                            record.generation = c.generation;
                            record.aux = static_cast<std::uint64_t>(playback_.type);
                            record.flags = static_cast<std::uint32_t>(c.error);
                            record.format = c.format;
                            capture_->record(record, encode(c));
                        }
#endif
                        response_cv_.notify_all();
                    } else if (pending_valid_ && c.id == pending_.id) {
                        response_ = c;
                        response_ready_ = true;
                        pending_valid_ = false;
                        response_cv_.notify_all();
                    }
                } else if (c.type == Message::reply) {
                    last_rtt = now - c.value[0];
                    last_ping_pi = c.value[1];
                    clock_->timing(c.value[0], now, last_ping_pi);
                }
            }
        } else if (received == 0 || !would_block(WSAGetLastError())) {
            detach(Cause::peer_closed, received ? WSAGetLastError() : 0);
            continue;
        }
        if (now - last_received > control_timeout_ns) {
            detach(Cause::heartbeat_stale);
            continue;
        }
        if (media != INVALID_SOCKET && !flushing_.load() && !pause_unsent()) {
            if (!frame) {
                std::lock_guard lock(queue_mutex_);
                for (const auto &candidate : queue_)
                    if (candidate->header.generation == generation_.load() &&
                        candidate->header.offset == cursor) {
                        if (can_send(status(), candidate->header))
                            frame = candidate;
                        break;
                    }
                if (frame) {
                    auto header = frame->header;
                    header.connection = connection_.load();
                    data_header = encode(header);
                    data_sent = 0;
                }
            }
            if (frame) {
                const auto header = data_sent < data_header_size;
                const auto *data = header ? data_header.data() + data_sent
                                          : frame->bytes.data() + data_sent - data_header_size;
                const auto count = header ? data_header_size - data_sent
                                          : frame->bytes.size() - (data_sent - data_header_size);
                const auto n =
                    send(media, reinterpret_cast<const char *>(data), static_cast<int>(count), 0);
                if (n > 0) {
                    progressed = true;
                    data_sent += static_cast<std::size_t>(n);
                    if (data_sent == data_header_size + frame->bytes.size()) {
                        const auto end = cursor + frame->bytes.size();
                        if (cursor < highest_sent)
                            replayed_.fetch_add(std::min(end, highest_sent) - cursor);
                        highest_sent = std::max(highest_sent, end);
                        cursor = end;
                        frame.reset();
                    }
                } else if (n == 0 || !would_block(WSAGetLastError())) {
                    detach(Cause::socket_error, WSAGetLastError(), 2);
                    continue;
                }
            }
        }
        if (progressed) {
            if (++busy_turns == 64) {
                SwitchToThread();
                busy_turns = 0;
            }
        } else {
            busy_turns = 0;
            Sleep(1);
        }
    }
    close_fd(media);
    close_fd(control);
    linked_.store(false);
    response_cv_.notify_all();
    queue_cv_.notify_all();
}
} // namespace netaudio::win
