// clang-format off: DirectShow/Windows headers require this include order.
#include "client.hpp"
#include "graph_test.hpp"
#include "interfaces.hpp"
#include <cstdio>
#include <climits>
#include <cstdlib>
#include <streams.h>
#include <wrl/client.h>
// clang-format on
using FactoryProc = HRESULT(STDAPICALLTYPE *)(REFCLSID, REFIID, void **);
using Microsoft::WRL::ComPtr;
static HRESULT
registered_renderer()
{
    ComPtr<ICreateDevEnum> devices;
    auto hr =
        CoCreateInstance(CLSID_SystemDeviceEnum, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&devices));
    if (FAILED(hr))
        return hr;
    ComPtr<IEnumMoniker> entries;
    hr = devices->CreateClassEnumerator(CLSID_AudioRendererCategory, &entries, 0);
    if (hr != S_OK)
        return E_FAIL;
    ComPtr<IMoniker> moniker;
    while (entries->Next(1, &moniker, nullptr) == S_OK) {
        ComPtr<IPropertyBag> bag;
        if (SUCCEEDED(moniker->BindToStorage(nullptr, nullptr, IID_PPV_ARGS(&bag)))) {
            VARIANT value{};
            if (SUCCEEDED(bag->Read(L"CLSID", &value, nullptr)) && value.vt == VT_BSTR) {
                GUID id{};
                CLSIDFromString(value.bstrVal, &id);
                VariantClear(&value);
                if (id == CLSID_NetworkAudioRenderer) {
                    LPOLESTR name{};
                    hr = moniker->GetDisplayName(nullptr, nullptr, &name);
                    if (FAILED(hr))
                        return hr;
                    std::wprintf(L"renderer moniker: %s\n", name);
                    ComPtr<IBindCtx> context;
                    CreateBindCtx(0, &context);
                    ComPtr<IMoniker> parsed;
                    ULONG eaten{};
                    hr = MkParseDisplayName(context.Get(), name, &eaten, &parsed);
                    CoTaskMemFree(name);
                    if (FAILED(hr))
                        return hr;
                    ComPtr<IBaseFilter> filter;
                    hr = parsed->BindToObject(nullptr, nullptr, IID_PPV_ARGS(&filter));
                    if (SUCCEEDED(hr))
                        std::puts("registered audio renderer enumerated and instantiated");
                    return hr;
                }
            } else
                VariantClear(&value);
        }
        moniker.Reset();
    }
    return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
}
static int
packet_producer(int argc, wchar_t **argv)
{
    using namespace netaudio;
    using namespace netaudio::win;
    if (argc != 7)
        return 2;
    const auto port = _wtoi(argv[2]);
    const auto encoding = _wtoi(argv[3]);
    const auto channels = _wtoi(argv[4]);
    const auto size = _wtoi(argv[5]);
    const auto samples = _wtoi(argv[6]);
    if (port <= 0 || port > 65535 ||
        ((encoding < 1 || encoding > 4) && encoding != 10 && encoding != 12) || channels < 1 ||
        channels > 8 || size <= 0 || samples <= 0)
        return 2;
    Format f{static_cast<Encoding>(encoding),
             encoding == 10 ? 48000U : 192000U,
             static_cast<std::uint32_t>(channels),
             encoding == 1 || encoding == 10 || encoding == 12 ? 16U
             : encoding == 2                                   ? 24U
                                                               : 32U,
             0,
             0,
             48000};
    f.valid_bits = f.bits;
    if (!f.valid() || size % f.frame_bytes())
        return 2;
    Settings settings;
    wcscpy_s(settings.host, L"127.0.0.1");
    settings.port = static_cast<std::uint16_t>(port);
    settings.verification = true;
    Client client(settings);
    if (const auto error = client.configure(f); error != Error::ok) {
        std::fprintf(stderr, "configure failed: %s\n", error_name(error));
        return 1;
    }
    std::vector<std::byte> bytes(static_cast<std::size_t>(size));
    for (std::size_t i = 0; i < bytes.size(); ++i)
        bytes[i] = std::byte((i * 17 + 11) & 255);
    const auto frames = bytes.size() / f.frame_bytes();
    for (int i = 0; i < samples; ++i)
        if (const auto error =
                client.enqueue(bytes, frame_time(static_cast<std::uint64_t>(i) * frames, f.rate), 0);
            error != Error::ok) {
            std::fprintf(stderr, "enqueue failed: %s\n", error_name(error));
            return 1;
        }
    const auto total = static_cast<std::uint64_t>(bytes.size()) * static_cast<unsigned>(samples);
    const auto deadline = GetTickCount64() + 30000;
    while (client.status().value[Stat::accepted_bytes] < total && !client.failed() &&
           GetTickCount64() < deadline)
        Sleep(1);
    const bool complete = client.status().value[Stat::accepted_bytes] == total;
    if (!complete)
        std::fprintf(stderr, "timed out waiting for accepted bytes\n");
    client.stop();
    return complete ? 0 : 1;
}
static int
silent_peer_probe(const wchar_t *port_text)
{
    using namespace netaudio;
    using namespace netaudio::win;
    const auto port = _wtoi(port_text);
    if (port <= 0 || port > 65535)
        return 2;
    Settings settings;
    wcscpy_s(settings.host, L"127.0.0.1");
    settings.port = static_cast<std::uint16_t>(port);
    settings.verification = true;
    Client client(settings);
    if (client.configure(Format{}) != Error::ok)
        return 1;
    Control request;
    request.type = Message::stats;
    const auto result = client.request(request);
    client.stop();
    return result == Error::recovering ? 0 : 1;
}
static int
intent_peer(const wchar_t *port_text, const wchar_t *scenario)
{
    using namespace netaudio;
    using namespace netaudio::win;
    Settings settings;
    wcscpy_s(settings.host, L"127.0.0.1");
    settings.port = static_cast<std::uint16_t>(_wtoi(port_text));
    settings.verification = true;
    Client client(settings);
    if (client.configure(Format{}) != Error::ok)
        return 1;
    const std::vector<std::byte> media(384000, std::byte{0x17});
    if (client.enqueue(media, 0, 0) != Error::ok)
        return 1;
    auto wait = [&](auto predicate) {
        const auto deadline = GetTickCount64() + 5000;
        while (!predicate() && GetTickCount64() < deadline)
            Sleep(1);
        return predicate();
    };
    if (!wait([&] { return client.primed(); }))
        return 1;
    const auto playing = client.set_playback_intent(false);
    Error run_result{};
    std::jthread run([&] { run_result = client.run(0, playing); });
    if (!wait([&] { return client.status().value[Stat::descriptor_count] == 1; })) {
        client.stop();
        return 1;
    }
    const auto started = GetTickCount64();
    if (!wcscmp(scenario, L"stop")) {
        client.stop();
        run.join();
        return GetTickCount64() - started < 1000 && run_result == Error::cancelled ? 0 : 1;
    }
    if (!wcscmp(scenario, L"flush")) {
        client.clock().hold(true);
        if (client.flush() != Error::ok)
            return 1;
        run.join();
        if (run_result != Error::cancelled || client.run(0, playing) != Error::cancelled ||
            !client.clock().held())
            return 1;
        client.stop();
        return 0;
    }
    if (!wcscmp(scenario, L"drop") || !wcscmp(scenario, L"shutdown")) {
        if (!wait([&] { return !client.linked(); })) {
            client.stop();
            return 1;
        }
        run.join();
        if (run_result != Error::recovering)
            return 1;
        if (!wcscmp(scenario, L"shutdown"))
            return 0; // The client still owns a disconnected, unanswered Run.
    }
    client.clock().hold(true);
    const auto paused = client.set_playback_intent(true);
    if (client.pause(paused) != Error::ok || GetTickCount64() - started >= 700)
        return 1;
    if (run.joinable())
        run.join();
    if (!wcscmp(scenario, L"late") && run_result != Error::cancelled)
        return 1;
    if (!wait([&] { return client.status().value[Stat::descriptor_count] == 2; }) ||
        client.run(0, playing) != Error::cancelled || !client.clock().held())
        return 1;
    Sleep(150);
    if (!client.clock().held())
        return 1;
    const auto resumed = client.set_playback_intent(false);
    if (client.run(0, resumed) != Error::ok || client.clock().held())
        return 1;
    client.stop();
    return 0;
}
static HRESULT
endpoint_stress(IBaseFilter *filter)
{
    ComPtr<INetworkAudioConfig> config;
    auto hr = filter->QueryInterface(IID_PPV_ARGS(&config));
    if (FAILED(hr))
        return hr;
    std::atomic<bool> done{}, failed{};
    std::jthread observer([&] {
        while (!done.load()) {
            wchar_t status[768], host[256];
            UINT port{};
            BOOL verification{};
            if (FAILED(config->GetStatus(status, std::size(status))) ||
                FAILED(config->GetEndpoint(host, std::size(host), &port, &verification)))
                failed.store(true);
            Sleep(1);
        }
    });
    for (unsigned n = 0; n < 128 && SUCCEEDED(hr); ++n)
        hr = config->SetEndpoint(L"127.0.0.1", 49000 + n % 2, TRUE);
    done.store(true);
    observer.join();
    return failed.load() ? E_FAIL : hr;
}
static int
endpoint_peer(const wchar_t *first, const wchar_t *second)
{
    using namespace netaudio;
    using namespace netaudio::win;
    Settings settings;
    wcscpy_s(settings.host, L"127.0.0.1");
    settings.verification = true;
    settings.port = static_cast<std::uint16_t>(_wtoi(first));
    Client client(settings);
    for (unsigned n = 0; n < 8; ++n) {
        settings.port = static_cast<std::uint16_t>(_wtoi(n % 2 ? first : second));
        if (client.set_endpoint(settings) != Error::ok || client.probe(Format{}) != Error::ok)
            return 1;
    }
    if (client.configure(Format{}) != Error::ok || client.set_endpoint(settings) != Error::busy)
        return 1;
    client.stop();
    return 0;
}
int
wmain(int argc, wchar_t **argv)
{
    if (argc > 1 && wcscmp(argv[1], L"--packet-producer") == 0)
        return packet_producer(argc, argv);
    if (argc == 3 && wcscmp(argv[1], L"--silent-peer") == 0)
        return silent_peer_probe(argv[2]);
    if (argc == 4 && wcscmp(argv[1], L"--intent-peer") == 0)
        return intent_peer(argv[2], argv[3]);
    if (argc == 4 && wcscmp(argv[1], L"--endpoint-peer") == 0)
        return endpoint_peer(argv[2], argv[3]);
    if (argc < 3) {
        std::fprintf(stderr, "Usage: renderer_tests --load-only path.ax\n");
        return 2;
    }
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    auto module = LoadLibraryW(argv[2]);
    if (!module) {
        std::fprintf(stderr, "LoadLibrary failed: %lu\n", GetLastError());
        return 1;
    }
    auto get_factory = reinterpret_cast<FactoryProc>(GetProcAddress(module, "DllGetClassObject"));
    IClassFactory *factory{};
    auto hr = get_factory ? get_factory(CLSID_NetworkAudioRenderer,
                                        IID_IClassFactory,
                                        reinterpret_cast<void **>(&factory))
                          : E_FAIL;
    IBaseFilter *filter{};
    if (SUCCEEDED(hr))
        hr = factory->CreateInstance(nullptr, IID_IBaseFilter, reinterpret_cast<void **>(&filter));
    if (SUCCEEDED(hr)) {
        IReferenceClock *clock{};
        hr = filter->QueryInterface(IID_IReferenceClock, reinterpret_cast<void **>(&clock));
        if (clock) {
            REFERENCE_TIME a, b;
            clock->GetTime(&a);
            Sleep(10);
            clock->GetTime(&b);
            if (b < a)
                hr = E_FAIL;
            clock->Release();
        }
    }
    if (SUCCEEDED(hr)) {
        ISpecifyPropertyPages *pages{};
        hr = filter->QueryInterface(IID_ISpecifyPropertyPages, reinterpret_cast<void **>(&pages));
        if (pages) {
            CAUUID ids{};
            hr = pages->GetPages(&ids);
            if (SUCCEEDED(hr) && ids.cElems != 1)
                hr = E_FAIL;
            CoTaskMemFree(ids.pElems);
            pages->Release();
        }
    }
    if (SUCCEEDED(hr) && !exercise_clocks())
        hr = E_FAIL;
    if (SUCCEEDED(hr) && wcscmp(argv[1], L"--endpoint-stress") == 0)
        hr = endpoint_stress(filter);
    if (SUCCEEDED(hr) && wcscmp(argv[1], L"--registered") == 0)
        hr = registered_renderer();
    if (SUCCEEDED(hr) &&
        (wcscmp(argv[1], L"--live") == 0 || wcscmp(argv[1], L"--recovery") == 0 ||
         wcscmp(argv[1], L"--output-recovery") == 0 || wcscmp(argv[1], L"--lease-recovery") == 0 ||
         wcscmp(argv[1], L"--intent-graph") == 0))
        hr = exercise_graph(filter,
                            argc > 3 ? argv[3] : L"192.168.1.42",
                            argc > 4 ? static_cast<UINT>(_wtoi(argv[4])) : 48210,
                            wcscmp(argv[1], L"--output-recovery") == 0 ? UINT_MAX
                            : argc > 5
                                ? static_cast<UINT>(_wtoi(argv[5])) |
                                      (wcscmp(argv[1], L"--lease-recovery") == 0 ? 0x80000000U : 0U)
                                : 0,
                            wcscmp(argv[1], L"--intent-graph") == 0);
    if (filter)
        filter->Release();
    if (factory)
        factory->Release();
    FreeLibrary(module);
    CoUninitialize();
    if (FAILED(hr)) {
        std::fprintf(stderr, "Renderer test failed: %08lx\n", hr);
        return 1;
    }
    std::puts("renderer load, clock, and property-page tests passed");
    return 0;
}
