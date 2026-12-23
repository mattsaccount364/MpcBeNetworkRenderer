// clang-format off: Winsock must precede Windows headers.
#include "client.hpp"
#include "winamp_output.hpp"
// clang-format on
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cwchar>
#include <string>

using netaudio::win::WinampOutput;
static_assert(sizeof(void *) == 4);
static_assert(sizeof(WinampOutput) == 80);

struct TestRegistry {
    HKEY root{};
    bool overridden{};
    std::wstring name;
    TestRegistry()
    {
        wchar_t suffix[33]{};
        const auto length =
            GetEnvironmentVariableW(L"MPCNA_TEST_REGISTRY_ID", suffix, std::size(suffix));
        const bool valid = length == 32 && std::all_of(suffix, suffix + length, [](wchar_t c) {
                               return (c >= L'0' && c <= L'9') || (c >= L'a' && c <= L'f');
                           });
        name = std::wstring(L"Software\\MpcNetworkAudioTest-") + std::to_wstring(GetCurrentProcessId()) +
               L"-" + (valid ? suffix : std::to_wstring(GetTickCount64()));
    }
    ~TestRegistry()
    {
        if (overridden && RegOverridePredefKey(HKEY_CURRENT_USER, nullptr) != ERROR_SUCCESS) {
            std::fputs("Cannot restore test registry root\n", stderr);
            return;
        }
        if (root) {
            RegCloseKey(root);
            if (RegDeleteTreeW(HKEY_CURRENT_USER, name.c_str()) != ERROR_SUCCESS)
                std::fputs("Cannot remove test registry key\n", stderr);
        }
    }
};

int
wmain(int argc, wchar_t **argv)
{
    if (argc == 3 && wcscmp(argv[1], L"--expect-busy") == 0) {
        const auto port = std::wcstoul(argv[2], nullptr, 10);
        if (!port || port > 65535)
            return 2;
        netaudio::win::Settings settings;
        wcscpy_s(settings.host, L"127.0.0.1");
        settings.port = static_cast<std::uint16_t>(port);
        netaudio::win::Client client(settings);
        return client.configure(netaudio::Format{}) == netaudio::Error::busy ? 0 : 1;
    }
    const bool recovery =
        argc >= 4 && (wcscmp(argv[1], L"--recovery") == 0 || wcscmp(argv[1], L"--recovery-24") == 0);
    const bool intent = argc >= 4 && wcscmp(argv[1], L"--intent") == 0;
    const bool packed24 =
        argc >= 4 && (wcscmp(argv[1], L"--exercise-24") == 0 || wcscmp(argv[1], L"--recovery-24") == 0);
    if ((argc != 3 || wcscmp(argv[1], L"--load-only") != 0) &&
        ((argc != 4 && argc != 5) ||
         (wcscmp(argv[1], L"--exercise") != 0 && !packed24 && !recovery && !intent))) {
        std::fputs(
            "Usage: MediaMonkeyOutputTests --load-only <plugin> | --exercise <plugin> <port> [host]\n",
            stderr);
        return 2;
    }
    const bool exercise = argc >= 4;
    TestRegistry registry;
    if (exercise) {
        if (RegCreateKeyExW(HKEY_CURRENT_USER,
                            registry.name.c_str(),
                            0,
                            nullptr,
                            0,
                            KEY_ALL_ACCESS,
                            nullptr,
                            &registry.root,
                            nullptr) != ERROR_SUCCESS ||
            RegOverridePredefKey(HKEY_CURRENT_USER, registry.root) != ERROR_SUCCESS) {
            std::fputs("Cannot isolate test settings\n", stderr);
            return 1;
        }
        registry.overridden = true;
        HKEY settings{};
        const auto port = static_cast<DWORD>(std::wcstoul(argv[3], nullptr, 10));
        const wchar_t *host = argc == 5 ? argv[4] : L"127.0.0.1";
        const DWORD verification = 1;
        if (RegCreateKeyExW(HKEY_CURRENT_USER,
                            L"Software\\MpcNetworkAudio",
                            0,
                            nullptr,
                            0,
                            KEY_SET_VALUE,
                            nullptr,
                            &settings,
                            nullptr) != ERROR_SUCCESS ||
            RegSetValueExW(settings,
                           L"Host",
                           0,
                           REG_SZ,
                           reinterpret_cast<const BYTE *>(host),
                           static_cast<DWORD>((wcslen(host) + 1) * sizeof(wchar_t))) != ERROR_SUCCESS ||
            RegSetValueExW(
                settings, L"Port", 0, REG_DWORD, reinterpret_cast<const BYTE *>(&port), sizeof(port)) !=
                ERROR_SUCCESS ||
            RegSetValueExW(settings,
                           L"Verification",
                           0,
                           REG_DWORD,
                           reinterpret_cast<const BYTE *>(&verification),
                           sizeof(verification)) != ERROR_SUCCESS) {
            std::fputs("Cannot set isolated test endpoint\n", stderr);
            return 1;
        }
        RegCloseKey(settings);
    }
    const auto library = LoadLibraryW(argv[2]);
    if (!library) {
        std::fputs("Cannot load output plugin\n", stderr);
        return 1;
    }
    const auto entry =
        reinterpret_cast<WinampOutput *(__cdecl *)()>(GetProcAddress(library, "winampGetOutModule"));
    auto *module = entry ? entry() : nullptr;
    const bool valid = module && module->version == 0x10 && module->description && module->id >= 65536 &&
                       module->config && module->about && module->init && module->quit && module->open &&
                       module->close && module->write && module->can_write && module->is_playing &&
                       module->pause && module->volume && module->pan && module->flush &&
                       module->output_time && module->written_time;
    if (!valid) {
        std::fputs("Invalid Winamp output ABI\n", stderr);
        FreeLibrary(library);
        return 1;
    }
    bool passed = true;
    if (exercise) {
        module->instance = library;
        module->init();
        if (module->open(48000, 2, packed24 ? 24 : 16, 0, 0) < 0)
            passed = false;
        std::array<char, 7200> samples{};
        const auto count = packed24 ? 7200 : 4800;
        for (std::size_t i = 0; i < samples.size(); ++i)
            samples[i] = static_cast<char>((i * 17 + 3) & 255);
        if (passed)
            passed = !module->is_playing() && module->write(nullptr, 0) == 0;
        if (passed && !intent) {
            module->volume(0);
            Sleep(100);
            module->volume(128);
            Sleep(100);
            module->volume(255);
            Sleep(100);
        }
        auto write_and_wait = [&](int expected_ms) {
            const auto capacity = module->can_write();
            const auto start = GetTickCount64();
            if (capacity < count || module->write(samples.data(), 1) != 0 ||
                module->can_write() < capacity - 1 ||
                module->write(samples.data() + 1, count - 1) != 0 || GetTickCount64() - start > 500 ||
                !module->is_playing())
                return false;
            const auto deadline = GetTickCount64() + 10000;
            while (module->is_playing() && GetTickCount64() < deadline)
                Sleep(10);
            return !module->is_playing() && module->written_time() == expected_ms &&
                   module->output_time() == expected_ms;
        };
        if (passed && intent) {
            for (unsigned n = 0; n < 80 && passed; ++n)
                passed = module->write(samples.data(), count) == 0;
            std::puts("READY");
            std::fflush(stdout);
            for (int command; passed && (command = std::getchar()) != EOF;) {
                const auto before = GetTickCount64();
                if (command == 'p') {
                    module->pause(1);
                    passed = GetTickCount64() - before < 500;
                    std::puts("PAUSED");
                } else if (command == 'r') {
                    module->pause(0);
                    std::puts("RESUMED");
                } else if (command == 'v') {
                    module->volume(128);
                } else if (command == 'f') {
                    module->flush(1000);
                    passed = module->write(samples.data(), count) == 0;
                    module->is_playing();
                    std::puts("FLUSHED");
                } else if (command == 's')
                    break;
                std::fflush(stdout);
            }
        } else if (passed && recovery) {
            // Six seconds fit in the adapter's local ring for either format.
            // The external proxy interrupts real playback and subsequent writes
            // must still drain without reopening the output module.
            for (unsigned i = 0; i < 240 && passed; ++i)
                passed = module->can_write() >= count && module->write(samples.data(), count) == 0;
            const auto deadline = GetTickCount64() + 20000;
            while (module->is_playing() && GetTickCount64() < deadline)
                Sleep(10);
            passed = passed && !module->is_playing() && module->written_time() == 6000 &&
                     module->output_time() == 6000;
            if (passed)
                passed = write_and_wait(6025);
        } else if (passed)
            passed = write_and_wait(25);
        if (passed && !intent) {
            passed = module->pause(1) == 0;
            Sleep(150);
            passed = passed && module->pause(0) == 1;
        }
        if (passed && !intent)
            passed = write_and_wait(recovery ? 6050 : 50);
        if (passed && !intent) {
            module->flush(1000);
            passed = write_and_wait(1025);
        }
        module->close();
        module->quit();
    }
    FreeLibrary(library);
    if (!passed) {
        std::fputs("Output callback exercise failed\n", stderr);
        return 1;
    }
    std::puts("MediaMonkey output ABI loaded");
    return 0;
}
