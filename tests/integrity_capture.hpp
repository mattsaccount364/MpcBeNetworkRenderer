#pragma once
// Test-build instrumentation only. Producers never allocate, wait for disk, or
// take a lock. A full queue invalidates the recording rather than delaying audio.
// clang-format off: DirectShow/Windows headers require this include order.
#include <netaudio/protocol.hpp>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <thread>
#ifdef _WIN32
#include <windows.h>
#else
#include <sys/resource.h>
#include <sched.h>
#include <pthread.h>
// clang-format on
#endif

namespace netaudio::test {
enum class CaptureKind : std::uint16_t { input = 1, admitted, output, command, end, digest, window };
struct CaptureRecord {
    CaptureKind kind{};
    std::uint64_t session{}, generation{}, offset{};
    std::int64_t pts{};
    std::uint64_t aux{};
    std::uint32_t flags{};
    Format format{};
    std::uint64_t value0{}, value1{};
};
class Capture {
    static constexpr std::size_t header_size = 128;
    struct Slot {
        std::atomic<std::size_t> sequence{};
        std::array<std::byte, header_size> header{};
        std::array<std::byte, max_payload> payload{};
        std::size_t count{};
    };
    struct Digest {
        bool used{};
        CaptureRecord record{};
        std::uint64_t crc{}, bytes{}, block_bytes{}, window_bytes{};
        std::array<std::byte, 65536> window{};
    };
    const std::size_t slots_;
    std::unique_ptr<Slot[]> queue_;
    std::unique_ptr<Digest[]> digests_ = std::make_unique<Digest[]>(128);
    std::array<char, 65536> file_buffer_{};
    std::atomic<std::size_t> enqueue_{};
    std::size_t dequeue_{};
    std::atomic<std::uint64_t> lost_{};
    std::atomic<bool> stopping_{};
    std::FILE *file_{};
    bool digest_{}, io_failed_{};
    std::uint64_t written_{}, records_{}, persisted_{};
    std::jthread writer_;

    static auto
    header(const CaptureRecord &r, std::uint32_t bytes, std::uint64_t sequence) noexcept
    {
        std::array<std::byte, header_size> h{};
        put(h, 0, std::uint32_t{0x4349414e}); // NAIC
        put(h, 4, std::uint16_t{1});
        put(h, 6, static_cast<std::uint16_t>(r.kind));
        put(h, 8, r.session);
        put(h, 16, r.generation);
        put(h, 24, r.offset);
        put(h, 32, r.pts);
        put(h, 40, r.aux);
        put(h, 48, r.flags);
        put(h, 52, bytes);
        const std::array<std::uint32_t, 7> f{static_cast<std::uint32_t>(r.format.encoding),
                                             r.format.rate,
                                             r.format.channels,
                                             r.format.bits,
                                             r.format.valid_bits,
                                             r.format.channel_mask,
                                             r.format.encoded_rate};
        for (std::size_t i = 0; i < f.size(); ++i)
            put(h, 56 + i * 4, f[i]);
        put(h, 88, sequence);
        put(h, 96, r.value0);
        put(h, 104, r.value1);
        put(h,
            112,
            static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                           std::chrono::steady_clock::now().time_since_epoch())
                                           .count()));
        return h;
    }
    void
    write(std::span<const std::byte> h, std::span<const std::byte> data) noexcept
    {
        // Source read-ahead across repeated seeks is larger than output media.
#ifdef _WIN32
        constexpr auto limit = 2ULL * 1024 * 1024 * 1024;
#else
        constexpr auto limit = 1024ULL * 1024 * 1024;
#endif
        if (io_failed_ || written_ + h.size() + data.size() > limit) {
            io_failed_ = true;
            return;
        }
        if (std::fwrite(h.data(), 1, h.size(), file_) != h.size() ||
            (!data.empty() && std::fwrite(data.data(), 1, data.size(), file_) != data.size()))
            io_failed_ = true;
        written_ += h.size() + data.size();
    }
    void
    emit_digest(const Digest &d) noexcept
    {
        auto record = d.record;
        record.aux = static_cast<std::uint64_t>(record.kind);
        record.kind = CaptureKind::digest;
        record.offset = d.bytes - d.block_bytes;
        record.value0 = d.crc;
        record.value1 = d.block_bytes;
        write(header(record, 0, records_), {});
    }
    void
    consume(const Slot &slot) noexcept
    {
        const auto kind = static_cast<CaptureKind>(get<std::uint16_t>(slot.header, 6));
        const auto flags = get<std::uint32_t>(slot.header, 48);
        if (digest_ && kind != CaptureKind::command) {
            // Keepalives are validated by the raw suite; do not grow soak files.
            if (kind == CaptureKind::output && flags == 0)
                return;
            const auto session = get<std::uint64_t>(slot.header, 8);
            const auto generation = get<std::uint64_t>(slot.header, 16);
            for (unsigned i = 0; i < 128; ++i) {
                auto &d = digests_[i];
                if (d.used && (d.record.kind != kind || d.record.session != session ||
                               d.record.generation != generation))
                    continue;
                if (!d.used) {
                    d.used = true;
                    d.record.kind = kind;
                    d.record.session = session;
                    d.record.generation = generation;
                    d.record.flags = flags;
                    d.record.format = {static_cast<Encoding>(get<std::uint32_t>(slot.header, 56)),
                                       get<std::uint32_t>(slot.header, 60),
                                       get<std::uint32_t>(slot.header, 64),
                                       get<std::uint32_t>(slot.header, 68),
                                       get<std::uint32_t>(slot.header, 72),
                                       get<std::uint32_t>(slot.header, 76),
                                       get<std::uint32_t>(slot.header, 80)};
                }
                // Enqueued and output media must be continuous within a generation.
                if (kind != CaptureKind::input && get<std::uint64_t>(slot.header, 24) != d.bytes)
                    ++lost_;
                std::size_t at{};
                while (at < slot.count) {
                    const auto count = std::min<std::size_t>(65536 - d.block_bytes, slot.count - at);
                    const auto part = std::span(slot.payload).subspan(at, count);
                    std::memcpy(d.window.data() + d.block_bytes, part.data(), count);
                    d.crc = crc64(d.crc, part);
                    d.bytes += count;
                    d.block_bytes += count;
                    at += count;
                    d.window_bytes = d.block_bytes;
                    if (d.block_bytes == 65536) {
                        emit_digest(d);
                        d.block_bytes = d.crc = 0;
                    }
                }
                return;
            }
            ++lost_;
        } else {
            auto h = slot.header;
            if (digest_)
                put(h, 88, persisted_++);
            write(h, std::span(slot.payload).first(slot.count));
        }
    }
    void
    loop() noexcept
    {
#ifdef _WIN32
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
#else
        setpriority(PRIO_PROCESS, 0, 10);
        cpu_set_t cpus;
        if (pthread_getaffinity_np(pthread_self(), sizeof(cpus), &cpus) == 0 && CPU_COUNT(&cpus) > 1) {
            for (int core = CPU_SETSIZE - 1; core >= 0; --core)
                if (CPU_ISSET(core, &cpus)) {
                    CPU_CLR(core, &cpus);
                    break;
                }
            pthread_setaffinity_np(pthread_self(), sizeof(cpus), &cpus);
        }
#endif
        for (;;) {
            auto &slot = queue_[dequeue_ % slots_];
            if (slot.sequence.load(std::memory_order_acquire) == dequeue_ + 1) {
                consume(slot);
                ++records_;
                slot.sequence.store(dequeue_ + slots_, std::memory_order_release);
                ++dequeue_;
            } else {
                if (stopping_.load(std::memory_order_acquire) && dequeue_ == enqueue_.load())
                    break;
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        }
        for (unsigned i = 0; i < 128; ++i)
            if (auto &d = digests_[i]; d.used) {
                if (d.block_bytes)
                    emit_digest(d);
                auto record = d.record;
                record.aux = static_cast<std::uint64_t>(record.kind);
                record.kind = CaptureKind::window;
                record.offset = d.bytes - d.window_bytes;
                write(header(record, static_cast<std::uint32_t>(d.window_bytes), records_),
                      std::span(d.window).first(static_cast<std::size_t>(d.window_bytes)));
            }
        CaptureRecord end;
        end.kind = CaptureKind::end;
        end.value0 = lost_.load();
        end.value1 = records_;
        end.flags = io_failed_ ? 1U : 0U;
        // Always try to publish the footer, including when the raw byte cap failed.
        auto h = header(end, 0, records_);
        if (std::fwrite(h.data(), 1, h.size(), file_) != h.size())
            io_failed_ = true;
        if (std::fflush(file_) != 0)
            io_failed_ = true;
    }

public:
    explicit Capture(const char *path, bool digest = false, std::size_t capacity = 256)
        : slots_(capacity), queue_(std::make_unique<Slot[]>(capacity)), digest_(digest)
    {
        for (std::size_t i = 0; i < slots_; ++i)
            queue_[i].sequence.store(i);
        file_ = std::fopen(path, "wb");
        if (!file_)
            throw std::runtime_error("Cannot create integrity capture");
        std::setvbuf(file_, file_buffer_.data(), _IOFBF, file_buffer_.size());
        writer_ = std::jthread([this] { loop(); });
    }
    ~Capture()
    {
        finish();
        if (file_)
            std::fclose(file_);
    }
    void
    finish() noexcept
    {
        stopping_.store(true, std::memory_order_release);
        if (writer_.joinable())
            writer_.join();
    }
    bool
    good() const noexcept
    {
        return !io_failed_ && !lost_.load();
    }
    bool
    digesting() const noexcept
    {
        return digest_;
    }
    void
    record(CaptureRecord r, std::span<const std::byte> data = {}) noexcept
    {
        // Input samples can exceed the wire maximum. Preserve their origin offset.
        std::size_t at{};
        do {
            const auto count = std::min<std::size_t>(max_payload, data.size() - at);
            auto pos = enqueue_.load(std::memory_order_relaxed);
            Slot *slot{};
            for (;;) {
                slot = &queue_[pos % slots_];
                const auto seq = slot->sequence.load(std::memory_order_acquire);
                const auto delta = static_cast<std::intptr_t>(seq) - static_cast<std::intptr_t>(pos);
                if (!delta) {
                    if (enqueue_.compare_exchange_weak(pos, pos + 1, std::memory_order_relaxed))
                        break;
                } else if (delta < 0) {
                    ++lost_;
                    return;
                } else
                    pos = enqueue_.load(std::memory_order_relaxed);
            }
            auto part = r;
            part.offset += at;
            part.value1 += at;
            slot->header = header(part, static_cast<std::uint32_t>(count), pos);
            slot->count = count;
            if (count)
                std::memcpy(slot->payload.data(), data.data() + at, count);
            slot->sequence.store(pos + 1, std::memory_order_release);
            at += count;
        } while (at < data.size());
    }
};
} // namespace netaudio::test
