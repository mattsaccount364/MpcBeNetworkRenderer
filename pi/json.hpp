#pragma once
#include <charconv>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <string_view>

namespace netaudio::pi {
// Bounded JSON writer, shared by the ordinary dashboard and HDMI evidence.
class Json {
    std::span<char> buffer_;
    std::size_t used_{};
    bool ok_{true};

public:
    explicit Json(std::span<char> buffer) : buffer_(buffer) {}
    void
    text(std::string_view v) noexcept
    {
        if (v.size() > buffer_.size() - used_) {
            ok_ = false;
            return;
        }
        std::memcpy(buffer_.data() + used_, v.data(), v.size());
        used_ += v.size();
    }
    template <class T>
    void
    numeric(T value) noexcept
    {
        char b[32];
        const auto r = std::to_chars(b, b + sizeof(b), value);
        if (r.ec != std::errc{}) {
            ok_ = false;
            return;
        }
        text({b, static_cast<std::size_t>(r.ptr - b)});
    }
    template <class T>
    void
    counter(T value) noexcept
    {
        text("\"");
        numeric(value);
        text("\"");
    }
    void
    quoted(std::string_view v) noexcept
    {
        constexpr char digits[] = "0123456789abcdef";
        text("\"");
        for (const unsigned char c : v) {
            if (c == '"')
                text("\\\"");
            else if (c == '\\')
                text("\\\\");
            else if (c < 32 || c >= 127) {
                // Escape arbitrary sysfs bytes too; the resulting JSON is valid UTF-8.
                const char escape[]{'\\', 'u', '0', '0', digits[c >> 4], digits[c & 15]};
                text({escape, sizeof(escape)});
            } else {
                const char value = static_cast<char>(c);
                text({&value, 1});
            }
        }
        text("\"");
    }
    void
    boolean(bool v) noexcept
    {
        text(v ? "true" : "false");
    }
    void
    fixed(std::uint64_t thousandths) noexcept
    {
        numeric(thousandths / 1000);
        text(".");
        const char digits[]{char('0' + thousandths / 100 % 10),
                            char('0' + thousandths / 10 % 10),
                            char('0' + thousandths % 10)};
        text({digits, 3});
    }
    void
    optional_counter(std::optional<std::uint64_t> v) noexcept
    {
        if (v)
            counter(*v);
        else
            text("null");
    }
    void
    optional_bool(std::optional<bool> v) noexcept
    {
        if (v)
            boolean(*v);
        else
            text("null");
    }
    void
    hex(std::uint64_t v) noexcept
    {
        constexpr char digits[] = "0123456789abcdef";
        char out[16];
        for (unsigned i = 0; i < 16; ++i)
            out[i] = digits[(v >> ((15 - i) * 4)) & 15];
        text("\"");
        text({out, 16});
        text("\"");
    }
    std::size_t
    size() const noexcept
    {
        return ok_ ? used_ : 0;
    }
};
} // namespace netaudio::pi
