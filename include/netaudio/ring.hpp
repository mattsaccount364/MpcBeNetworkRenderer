#pragma once
#include "protocol.hpp"
#include <algorithm>
#include <atomic>
#include <memory>
#include <new>
#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4324) // Intentional cache-line isolation of queue cursors.
#endif

namespace netaudio {
static_assert(std::atomic<std::uint64_t>::is_always_lock_free);
template <class T, std::size_t N> class Spsc {
    static_assert((N & (N - 1)) == 0);
    std::array<T, N> data_{};
    alignas(64) std::atomic<std::uint64_t> write_{};
    alignas(64) std::atomic<std::uint64_t> read_{};

public:
    bool
    push(const T &value) noexcept
    {
        const auto w = write_.load(std::memory_order_relaxed);
        if (w - read_.load(std::memory_order_acquire) == N)
            return false;
        data_[w & (N - 1)] = value;
        write_.store(w + 1, std::memory_order_release);
        return true;
    }
    bool
    pop(T &value) noexcept
    {
        const auto r = read_.load(std::memory_order_relaxed);
        if (r == write_.load(std::memory_order_acquire))
            return false;
        value = data_[r & (N - 1)];
        read_.store(r + 1, std::memory_order_release);
        return true;
    }
    bool
    peek(T &value) const noexcept
    {
        const auto r = read_.load(std::memory_order_relaxed);
        if (r == write_.load(std::memory_order_acquire))
            return false;
        value = data_[r & (N - 1)];
        return true;
    }
    std::uint64_t
    size() const noexcept
    {
        return write_.load(std::memory_order_acquire) - read_.load(std::memory_order_acquire);
    }
    void
    reset_quiescent() noexcept
    {
        write_.store(0, std::memory_order_relaxed);
        read_.store(0, std::memory_order_relaxed);
    }
};

class AudioRing {
    std::unique_ptr<std::byte[]> bytes_;
    Spsc<Data, descriptor_capacity> descriptors_;
    alignas(64) std::atomic<std::uint64_t> accepted_{};
    alignas(64) std::atomic<std::uint64_t> released_{};

public:
    AudioRing() : bytes_(new std::byte[payload_capacity]{}) {}
    void
    reset_quiescent() noexcept
    {
        descriptors_.reset_quiescent();
        accepted_.store(0);
        released_.store(0);
    }
    bool
    push(const Data &d, std::span<const std::byte> data) noexcept
    {
        const auto w = accepted_.load(std::memory_order_relaxed);
        if (d.offset != w || data.size() != d.bytes || d.bytes > payload_capacity ||
            w - released_.load(std::memory_order_acquire) + d.bytes > payload_capacity ||
            descriptors_.size() >= descriptor_capacity)
            return false;
        const auto at = static_cast<std::size_t>(w % payload_capacity);
        const auto first = std::min(data.size(), payload_capacity - at);
        std::memcpy(bytes_.get() + at, data.data(), first);
        std::memcpy(bytes_.get(), data.data() + first, data.size() - first);
        accepted_.store(w + d.bytes, std::memory_order_release);
        return descriptors_.push(d);
    }
    bool
    peek(Data &d) const noexcept
    {
        return descriptors_.peek(d);
    }
    bool
    pop(Data &d) noexcept
    {
        return descriptors_.pop(d);
    }
    void
    copy(std::uint64_t offset, std::span<std::byte> dest) const noexcept
    {
        const auto at = static_cast<std::size_t>(offset % payload_capacity);
        const auto first = std::min(dest.size(), payload_capacity - at);
        std::memcpy(dest.data(), bytes_.get() + at, first);
        std::memcpy(dest.data() + first, bytes_.get(), dest.size() - first);
    }
    void
    release(std::uint64_t end) noexcept
    {
        released_.store(end, std::memory_order_release);
    }
    std::uint64_t
    accepted() const noexcept
    {
        return accepted_.load(std::memory_order_acquire);
    }
    std::uint64_t
    released() const noexcept
    {
        return released_.load(std::memory_order_acquire);
    }
    std::uint64_t
    capacity() const noexcept
    {
        return payload_capacity;
    }
    std::uint64_t
    queued() const noexcept
    {
        const auto released = released_.load(std::memory_order_acquire);
        return accepted_.load(std::memory_order_acquire) - released;
    }
    std::uint64_t
    descriptors() const noexcept
    {
        return descriptors_.size();
    }
};
} // namespace netaudio
#ifdef _MSC_VER
#pragma warning(pop)
#endif
