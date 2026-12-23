// clang-format off: Winsock must precede Windows headers.
#include "client.hpp"
#include "winamp_output.hpp"
#include <algorithm>
#include <array>
#include <chrono>
#include <climits>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
// clang-format on

using namespace netaudio;
using namespace netaudio::win;
namespace {
constexpr std::size_t queue_capacity = 2 * 1024 * 1024;
extern WinampOutput module;

struct Notice {
    HMODULE library;
    std::wstring text;
};
DWORD WINAPI
show_notice(void *value)
{
    std::unique_ptr<Notice> notice(static_cast<Notice *>(value));
    MessageBoxW(nullptr, notice->text.c_str(), L"Network Audio for MediaMonkey", MB_OK | MB_ICONERROR);
    auto library = notice->library;
    notice.reset();
    FreeLibraryAndExitThread(library, 0);
}
void
notify(const wchar_t *text)
{
    OutputDebugStringW(text);
    HMODULE library{};
    if (!GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, reinterpret_cast<LPCWSTR>(&show_notice), &library)) {
        MessageBoxW(nullptr, text, L"Network Audio for MediaMonkey", MB_OK | MB_ICONERROR);
        return;
    }
    auto notice = std::make_unique<Notice>(library, text);
    const auto thread = CreateThread(nullptr, 0, show_notice, notice.get(), 0, nullptr);
    if (!thread) {
        FreeLibrary(library);
        MessageBoxW(nullptr, text, L"Network Audio for MediaMonkey", MB_OK | MB_ICONERROR);
        return;
    }
    notice.release();
    CloseHandle(thread);
}
void
notify(Error error)
{
    wchar_t text[256]{L"Playback stopped: "};
    MultiByteToWideChar(CP_UTF8,
                        0,
                        error_name(error),
                        -1,
                        text + wcslen(text),
                        static_cast<int>(std::size(text) - wcslen(text)));
    notify(text);
}

class Output {
    std::mutex lifecycle_, mutex_, stop_mutex_;
    std::condition_variable changed_;
    std::shared_ptr<Client> client_;
    std::jthread worker_;
    std::vector<std::byte> queue_ = std::vector<std::byte>(queue_capacity);
    Format format_{};
    std::size_t head_{}, size_{};
    std::uint64_t epoch_{}, written_{}, forwarded_{}, drain_wanted_{}, drain_sent_{};
    int base_ms_{}, volume_{255};
    bool opened_{}, closing_{}, flushing_{}, paused_{}, remote_started_{}, volume_dirty_{true};
    bool failed_{}, pan_warned_{}, stopped_{true};

    void
    stop_client(const std::shared_ptr<Client> &client)
    {
        std::lock_guard lock(stop_mutex_);
        if (client && !stopped_) {
            stopped_ = true;
            client->stop();
        }
    }

    void
    fail(Error error)
    {
        bool report{};
        std::shared_ptr<Client> client;
        {
            std::lock_guard lock(mutex_);
            if (!closing_ && !failed_) {
                failed_ = true;
                client = client_;
                report = true;
            }
        }
        if (report) {
            stop_client(client);
            notify(error);
        }
    }

    void
    work(std::shared_ptr<Client> client)
    {
        try {
            std::array<std::byte, max_payload> scratch{};
            for (;;) {
                std::uint64_t epoch{}, generation{}, forwarded{}, wanted{}, sent{};
                Client::PlaybackIntent intent;
                bool paused{}, started{}, volume_dirty{};
                int volume{};
                {
                    std::unique_lock lock(mutex_);
                    changed_.wait_for(lock, std::chrono::milliseconds(10));
                    if (closing_)
                        return;
                    if (flushing_ || failed_)
                        continue;
                    epoch = epoch_;
                    generation = client->generation();
                    intent = client->playback_intent();
                    paused = paused_;
                    started = remote_started_;
                    volume_dirty = volume_dirty_;
                    volume = volume_;
                    forwarded = forwarded_;
                    wanted = drain_wanted_;
                    sent = drain_sent_;
                }
                if (client->failed() || client->needs_seek()) {
                    fail(client->needs_seek() ? Error::expired : client->error());
                    continue;
                }
                auto handle = [&](Error error) {
                    if (error != Error::ok && error != Error::cancelled && error != Error::recovering &&
                        error != Error::busy)
                        fail(error);
                };
                if (volume_dirty) {
                    const auto gain =
                        volume == 0 ? -10000
                        : volume == 255
                            ? 0
                            : static_cast<int>(std::lround(2000 * std::log10(volume / 255.0)));
                    Control command;
                    command.type = Message::volume;
                    command.value[0] = static_cast<std::uint64_t>(static_cast<std::int64_t>(gain));
                    const auto error = client->request(command, 5000, generation);
                    handle(error);
                    std::lock_guard lock(mutex_);
                    if (epoch == epoch_ && volume == volume_ && error == Error::ok)
                        volume_dirty_ = false;
                    continue;
                }
                if (wanted > sent && forwarded >= wanted) {
                    Control command;
                    command.type = Message::drain;
                    command.value[0] = wanted;
                    const auto error = client->request(command, 5000, generation);
                    handle(error);
                    std::lock_guard lock(mutex_);
                    if (epoch == epoch_ && error == Error::ok)
                        drain_sent_ = std::max(drain_sent_, wanted);
                    continue;
                }
                const auto status = client->status();
                if (!paused && !started &&
                    (client->primed() || (sent && status.generation == generation &&
                                          status.value[Stat::accepted_bytes] >= sent &&
                                          status.value[Stat::consumed_bytes] < sent))) {
                    const auto error = client->run(0, intent);
                    handle(error);
                    std::lock_guard lock(mutex_);
                    if (epoch == epoch_ && !paused_ && intent == client->playback_intent() &&
                        error == Error::ok)
                        remote_started_ = true;
                    continue;
                }
                std::size_t count{};
                {
                    std::lock_guard lock(mutex_);
                    if (epoch != epoch_ || flushing_ || closing_)
                        continue;
                    const auto frame = format_.frame_bytes();
                    count = std::min(size_, max_payload - max_payload % frame);
                    count -= count % frame;
                    const auto first = std::min(count, queue_.size() - head_);
                    std::memcpy(scratch.data(), queue_.data() + head_, first);
                    std::memcpy(scratch.data() + first, queue_.data(), count - first);
                    forwarded = forwarded_;
                }
                if (count) {
                    const auto pts = frame_time(forwarded / format_.frame_bytes(), format_.rate);
                    const auto error = client->try_enqueue({scratch.data(), count}, pts, 0, generation);
                    handle(error);
                    std::lock_guard lock(mutex_);
                    if (epoch == epoch_ && error == Error::ok) {
                        head_ = (head_ + count) % queue_.size();
                        size_ -= count;
                        forwarded_ += count;
                    }
                }
            }
        } catch (const std::bad_alloc &) {
            fail(Error::memory);
        } catch (const std::exception &error) {
            OutputDebugStringA(error.what());
            fail(Error::output);
        }
    }

    void
    close_locked()
    {
        std::shared_ptr<Client> client;
        {
            std::lock_guard lock(mutex_);
            closing_ = true;
            opened_ = false;
            ++epoch_;
            client = client_;
        }
        changed_.notify_all();
        stop_client(client);
        if (worker_.joinable())
            worker_.join();
        {
            std::lock_guard lock(mutex_);
            client_.reset();
            head_ = size_ = 0;
        }
    }

    int
    time_for(std::uint64_t bytes) const
    {
        const auto frames = bytes / format_.frame_bytes();
        const auto ms = std::uint64_t(std::max(0, base_ms_)) + frames / format_.rate * 1000 +
                        frames % format_.rate * 1000 / format_.rate;
        return static_cast<int>(std::min<std::uint64_t>(ms, INT_MAX));
    }

public:
    ~Output() { close(); }

    int
    open(int rate, int channels, int bits)
    {
        std::lock_guard lifecycle(lifecycle_);
        close_locked();
        Format format{bits == 16 ? Encoding::pcm_s16 : Encoding::pcm_s24,
                      static_cast<std::uint32_t>(rate),
                      static_cast<std::uint32_t>(channels),
                      static_cast<std::uint32_t>(bits),
                      static_cast<std::uint32_t>(bits),
                      channels == 1 ? 4U : 3U,
                      48000};
        if ((channels != 1 && channels != 2) || (bits != 16 && bits != 24) || !format.valid()) {
            notify(L"Unsupported or ambiguous PCM format. Use 16-bit or packed 24-bit mono or stereo.");
            return -1;
        }
        auto client = std::make_shared<Client>(load_settings());
        const auto error = client->configure(format);
        if (error != Error::ok) {
            client->stop();
            notify(error);
            return -1;
        }
        client->set_playback_intent(false);
        {
            std::lock_guard lock(stop_mutex_);
            stopped_ = false;
        }
        const auto capacity =
            client->status().value[Stat::capacity_bytes] + 64ULL * 1024 * 1024 + queue_capacity;
        {
            std::lock_guard lock(mutex_);
            format_ = format;
            client_ = client;
            head_ = size_ = 0;
            written_ = forwarded_ = drain_wanted_ = drain_sent_ = 0;
            base_ms_ = 0;
            opened_ = true;
            closing_ = flushing_ = paused_ = remote_started_ = failed_ = pan_warned_ = false;
            volume_dirty_ = true;
            ++epoch_;
        }
        worker_ = std::jthread([this, client] { work(client); });
        const auto latency = capacity * 1000 / format.bytes_per_second();
        return static_cast<int>(std::min<std::uint64_t>(latency, INT_MAX));
    }

    void
    close()
    {
        std::lock_guard lifecycle(lifecycle_);
        close_locked();
    }

    int
    write(const char *data, int length)
    {
        if (length < 0 || (!data && length)) {
            OutputDebugStringW(L"MediaMonkey supplied an invalid audio buffer.");
            return 1;
        }
        std::lock_guard lock(mutex_);
        if (!opened_ || failed_ || flushing_ || static_cast<std::size_t>(length) > queue_.size() - size_)
            return 1;
        const auto count = static_cast<std::size_t>(length);
        if (!count)
            return 0;
        const auto tail = (head_ + size_) % queue_.size();
        const auto first = std::min(count, queue_.size() - tail);
        std::memcpy(queue_.data() + tail, data, first);
        std::memcpy(queue_.data(), data + first, count - first);
        size_ += count;
        written_ += count;
        changed_.notify_one();
        return 0;
    }

    int
    can_write()
    {
        std::lock_guard lock(mutex_);
        return opened_ && !failed_ && !flushing_ ? static_cast<int>(queue_.size() - size_) : 0;
    }

    int
    is_playing()
    {
        std::lock_guard lock(mutex_);
        if (!opened_ || failed_)
            return 0;
        if (!written_)
            return 0;
        const auto aligned = written_ - written_ % format_.frame_bytes();
        drain_wanted_ = std::max(drain_wanted_, aligned);
        changed_.notify_one();
        const auto status = client_->status();
        return status.generation != client_->generation() ||
               status.value[Stat::consumed_bytes] < written_;
    }

    int
    pause(int value)
    {
        std::lock_guard lock(mutex_);
        const int previous = paused_ ? 1 : 0;
        paused_ = value != 0;
        if (paused_)
            remote_started_ = false;
        if (opened_ && client_)
            client_->set_playback_intent(paused_);
        changed_.notify_one();
        return previous;
    }

    void
    volume(int value)
    {
        if (value < 0 || value > 255) {
            notify(L"MediaMonkey supplied an invalid volume.");
            return;
        }
        std::lock_guard lock(mutex_);
        volume_ = value;
        volume_dirty_ = true;
        changed_.notify_one();
    }

    void
    pan(int value)
    {
        bool report{};
        {
            std::lock_guard lock(mutex_);
            if (value && !pan_warned_) {
                pan_warned_ = true;
                report = true;
            }
        }
        if (report)
            notify(L"Balance is not supported by this output. Set balance to the center.");
    }

    void
    flush(int time)
    {
        std::lock_guard lifecycle(lifecycle_);
        std::shared_ptr<Client> client;
        {
            std::lock_guard lock(mutex_);
            if (!opened_)
                return;
            flushing_ = true;
            ++epoch_;
            head_ = size_ = 0;
            written_ = forwarded_ = drain_wanted_ = drain_sent_ = 0;
            base_ms_ = std::max(0, time);
            remote_started_ = false;
            client = client_;
        }
        const auto error = client->flush();
        {
            std::lock_guard lock(mutex_);
            flushing_ = false;
        }
        if (error != Error::ok)
            fail(client->needs_seek() ? Error::expired : error);
        changed_.notify_one();
    }

    int
    output_time()
    {
        std::lock_guard lock(mutex_);
        if (!opened_)
            return 0;
        const auto status = client_->status();
        const auto consumed = status.generation == client_->generation()
                                  ? std::min(written_, status.value[Stat::consumed_bytes])
                                  : 0;
        return time_for(consumed);
    }

    int
    written_time()
    {
        std::lock_guard lock(mutex_);
        return opened_ ? time_for(written_) : 0;
    }

    bool
    opened()
    {
        std::lock_guard lock(mutex_);
        return opened_;
    }
};

Output output;

INT_PTR CALLBACK
settings_dialog(HWND window, UINT message, WPARAM wparam, LPARAM)
{
    if (message == WM_INITDIALOG) {
        const auto settings = load_settings();
        SetDlgItemTextW(window, 1001, settings.host);
        SetDlgItemInt(window, 1002, settings.port, FALSE);
        CheckDlgButton(window, 1003, settings.verification ? BST_CHECKED : BST_UNCHECKED);
        return TRUE;
    }
    if (message != WM_COMMAND)
        return FALSE;
    if (LOWORD(wparam) == IDCANCEL) {
        EndDialog(window, IDCANCEL);
        return TRUE;
    }
    if (LOWORD(wparam) == IDOK) {
        Settings settings;
        GetDlgItemTextW(window, 1001, settings.host, static_cast<int>(std::size(settings.host)));
        BOOL valid{};
        const auto port = GetDlgItemInt(window, 1002, &valid, FALSE);
        if (!settings.host[0] || !valid || !port || port > 65535) {
            MessageBoxW(window,
                        L"Enter a host and a port from 1 to 65535.",
                        L"Network Audio",
                        MB_OK | MB_ICONERROR);
            return TRUE;
        }
        settings.port = static_cast<std::uint16_t>(port);
        settings.verification = IsDlgButtonChecked(window, 1003) == BST_CHECKED;
        if (!save_settings(settings)) {
            MessageBoxW(window, L"Could not save settings.", L"Network Audio", MB_OK | MB_ICONERROR);
            return TRUE;
        }
        EndDialog(window, IDOK);
        return TRUE;
    }
    return FALSE;
}
void __cdecl
config(HWND parent)
{
    if (output.opened()) {
        MessageBoxW(parent,
                    L"Stop playback before changing the endpoint.",
                    L"Network Audio",
                    MB_OK | MB_ICONINFORMATION);
        return;
    }
    if (DialogBoxParamW(module.instance, MAKEINTRESOURCEW(101), parent, settings_dialog, 0) == -1)
        notify(L"Could not open the network audio settings dialog.");
}
void __cdecl
about(HWND parent)
{
    MessageBoxW(parent,
                L"Decoded PCM output to the Raspberry Pi network audio receiver.",
                L"Network Audio for MediaMonkey",
                MB_OK | MB_ICONINFORMATION);
}
void __cdecl
init()
{
}
void __cdecl
quit()
{
    output.close();
}
int __cdecl
open(int rate, int channels, int bits, int, int)
{
    try {
        return output.open(rate, channels, bits);
    } catch (const std::bad_alloc &) {
        output.close();
        notify(Error::memory);
        return -1;
    } catch (const std::exception &error) {
        output.close();
        OutputDebugStringA(error.what());
        notify(Error::output);
        return -1;
    }
}
void __cdecl
close()
{
    output.close();
}
int __cdecl
write(char *data, int length)
{
    return output.write(data, length);
}
int __cdecl
can_write()
{
    return output.can_write();
}
int __cdecl
is_playing()
{
    return output.is_playing();
}
int __cdecl
pause(int value)
{
    return output.pause(value);
}
void __cdecl
volume(int value)
{
    output.volume(value);
}
void __cdecl
pan(int value)
{
    output.pan(value);
}
void __cdecl
flush(int time)
{
    output.flush(time);
}
int __cdecl
output_time()
{
    return output.output_time();
}
int __cdecl
written_time()
{
    return output.written_time();
}
char description[] = "Network Audio for MediaMonkey";
WinampOutput module{0x10,  description, 0x4d4e41, nullptr, nullptr,     config,      about,
                    init,  quit,        open,     close,   write,       can_write,   is_playing,
                    pause, volume,      pan,      flush,   output_time, written_time};
} // namespace

extern "C" WinampOutput *__cdecl
winampGetOutModule()
{
    return &module;
}
