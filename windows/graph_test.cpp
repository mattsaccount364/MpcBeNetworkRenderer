// clang-format off: DirectShow/Windows headers require this include order.
#include "graph_test.hpp"
#include "client.hpp"
#include "interfaces.hpp"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <climits>
#include <streams.h>
#include <ks.h>
#include <ksmedia.h>
#include <mmreg.h>
#include <wrl/client.h>
// clang-format on

HINSTANCE g_hInst = GetModuleHandleW(nullptr);
using Microsoft::WRL::ComPtr;
using namespace netaudio;
using namespace netaudio::win;
namespace {
class SyntheticSource;
class SyntheticPin final : public CSourceStream {
    SyntheticSource &owner_;
    std::uint64_t frame_{};

public:
    SyntheticPin(SyntheticSource &, HRESULT *);
    HRESULT GetMediaType(CMediaType *) override;
    HRESULT DecideBufferSize(IMemAllocator *, ALLOCATOR_PROPERTIES *) override;
    HRESULT FillBuffer(IMediaSample *) override;
    HRESULT OnThreadStartPlay() override;
    void
    reset() noexcept
    {
        frame_ = 0;
    }
};
class SourceSeek final : public CSourceSeeking {
    SyntheticSource &source_;

public:
    SourceSeek(SyntheticSource &, IUnknown *, HRESULT *, CCritSec *);
    HRESULT ChangeStart() override;
    HRESULT
    ChangeStop() override { return S_OK; }
    HRESULT
    ChangeRate() override { return m_dRateSeeking == 1.0 ? S_OK : E_INVALIDARG; }
};
class SyntheticSource final : public CSource {
    std::unique_ptr<SourceSeek> seeking_;

public:
    SyntheticPin *pin{};
    std::atomic<REFERENCE_TIME> base{};
    SyntheticSource(HRESULT *hr) : CSource(L"Network renderer test source", nullptr, CLSID_NULL)
    {
        pin = new SyntheticPin(*this, hr);
        seeking_ = std::make_unique<SourceSeek>(*this, GetOwner(), hr, pStateLock());
    }
    STDMETHODIMP
    NonDelegatingQueryInterface(REFIID iid, void **out) override
    {
        if (iid == IID_IMediaSeeking)
            return seeking_->NonDelegatingQueryInterface(iid, out);
        return CSource::NonDelegatingQueryInterface(iid, out);
    }
    HRESULT
    seek(REFERENCE_TIME start)
    {
        base.store(start);
        if (!pin->ThreadExists()) {
            pin->reset();
            return S_OK;
        }
        auto hr = pin->DeliverBeginFlush();
        if (FAILED(hr))
            return hr;
        hr = pin->Stop();
        if (FAILED(hr))
            return hr;
        pin->reset();
        hr = pin->DeliverEndFlush();
        if (FAILED(hr))
            return hr;
        return pin->Pause();
    }
};
SyntheticPin::SyntheticPin(SyntheticSource &source, HRESULT *hr)
    : CSourceStream(L"Synthetic PCM", hr, &source, L"Audio"), owner_(source)
{
}
HRESULT
SyntheticPin::GetMediaType(CMediaType *type)
{
    WAVEFORMATEX f{};
    f.wFormatTag = WAVE_FORMAT_PCM;
    f.nChannels = 2;
    f.nSamplesPerSec = 48000;
    f.wBitsPerSample = 16;
    f.nBlockAlign = 4;
    f.nAvgBytesPerSec = 192000;
    type->InitMediaType();
    type->SetType(&MEDIATYPE_Audio);
    type->SetSubtype(&MEDIASUBTYPE_PCM);
    type->SetFormatType(&FORMAT_WaveFormatEx);
    type->SetFormat(reinterpret_cast<BYTE *>(&f), sizeof(f));
    type->SetSampleSize(4);
    return S_OK;
}
HRESULT
SyntheticPin::DecideBufferSize(IMemAllocator *allocator, ALLOCATOR_PROPERTIES *props)
{
    props->cBuffers = 8;
    props->cbBuffer = 1920;
    props->cbAlign = 1;
    props->cbPrefix = 0;
    ALLOCATOR_PROPERTIES actual{};
    return allocator->SetProperties(props, &actual);
}
HRESULT
SyntheticPin::OnThreadStartPlay()
{
    return DeliverNewSegment(owner_.base.load(), 600LL * 10000000, 1.0);
}
HRESULT
SyntheticPin::FillBuffer(IMediaSample *sample)
{
    if (owner_.base.load() + frame_time(frame_, 48000) >= 600LL * 10000000)
        return S_FALSE;
    BYTE *data{};
    auto hr = sample->GetPointer(&data);
    if (FAILED(hr))
        return hr;
    const auto frames = std::min<long>(480, sample->GetSize() / 4);
    auto *words = reinterpret_cast<std::int16_t *>(data);
    for (long i = 0; i < frames; ++i) {
        const auto value = static_cast<std::int16_t>(
            std::sin(static_cast<double>(frame_ + i) * 440.0 * 6.283185307179586 / 48000.0) * 1000.0);
        words[i * 2] = value;
        words[i * 2 + 1] = value;
    }
    REFERENCE_TIME start = frame_time(frame_, 48000), end = frame_time(frame_ + frames, 48000);
    sample->SetTime(&start, &end);
    sample->SetActualDataLength(frames * 4);
    sample->SetSyncPoint(TRUE);
    sample->SetDiscontinuity(frame_ == 0);
    frame_ += frames;
    return S_OK;
}
SourceSeek::SourceSeek(SyntheticSource &source, IUnknown *owner, HRESULT *hr, CCritSec *lock)
    : CSourceSeeking(L"Synthetic seeking", owner, hr, lock), source_(source)
{
    m_rtDuration = m_rtStop = 600LL * 10000000;
    m_dwSeekingCaps = AM_SEEKING_CanSeekAbsolute | AM_SEEKING_CanGetDuration | AM_SEEKING_CanGetStopPos;
}
HRESULT
SourceSeek::ChangeStart() { return source_.seek(m_rtStart); }
HRESULT
check(HRESULT hr, const char *what)
{
    std::fprintf(stderr, "graph: %s (%08lx)\n", what, hr);
    return hr;
}
} // namespace

bool
exercise_clocks()
{
    {
        ClockBridge clock;
        const auto epoch = counter_ns();
        Control c;
        c.format = {};
        c.value[Stat::pi_nanoseconds] = epoch;
        c.value[Stat::first_frame] = 4800; // 100 ms of keepalive before the first sample
        c.value[Stat::accepted_bytes] = 192000;
        clock.anchor(c, 100000000);
        clock.disconnected(epoch, 0);
        const auto half = clock.now_at(epoch + 600000000);
        const auto expired = clock.now_at(epoch + 3000000000);
        if (std::abs(half - 105000000) > 10000 || std::abs(expired - 110000000) > 10000)
            return false;
        c.value[Stat::pi_nanoseconds] = epoch + 3000000000;
        c.value[Stat::carrier_frames] = 144000;
        c.value[Stat::first_frame] = 144000;
        c.value[Stat::first_pts] = 10000000;
        c.value[Stat::consumed_bytes] = 192000;
        c.value[Stat::accepted_bytes] = 384000;
        clock.anchor(c, 100000000);
        if (std::abs(clock.now_at(epoch + 3500000000) - 115000000) > 10000)
            return false;
        std::puts("Clock extrapolation stops at buffered horizon and re-anchors after recovery");
    }
    for (const bool silent : {false, true}) {
        // Three minutes queued, with different PC and Pi clock origins. On
        // silent loss the last ping reached the Pi 200 ms before the last stats.
        ClockBridge clock;
        constexpr std::uint64_t win = 100'000'000'000ULL, pi = 500'000'000'000ULL;
        clock.timing(win, win, pi);
        Control c;
        c.value[Stat::pi_nanoseconds] = pi;
        c.value[Stat::accepted_bytes] = 180 * c.format.bytes_per_second();
        clock.anchor(c, 0);
        clock.disconnected(win + control_timeout_ns, silent ? pi - 200'000'000 : 0);
        if (clock.now_at(win + 30'000'000'000ULL) != 300'000'000)
            return false;
        clock.disconnected(win + 40'000'000'000ULL, 0);
        const auto limit = silent ? 613'000'000 : 615'000'000;
        if (clock.now_at(win + 70'000'000'000ULL) != limit ||
            clock.now_at(win + 90'000'000'000ULL) != limit)
            return false;
        c.value[Stat::pi_nanoseconds] = pi + 90'000'000'000ULL;
        c.value[Stat::first_frame] = c.value[Stat::carrier_frames] = 90 * c.format.rate;
        c.value[Stat::first_pts] = limit;
        clock.anchor(c, 0);
        if (clock.now_at(win + 91'000'000'000ULL) != limit + 10'000'000)
            return false;
    }
    std::puts("Disconnect lease bounds a long queue across retries and releases on a fresh anchor");
    {
        ClockBridge clock;
        clock.hold(true);
        const auto held = clock.now();
        Sleep(5);
        if (clock.now() != held)
            return false;
        clock.hold(false);
        if (clock.now() < held)
            return false;
    }
    for (const int drift : {-500, -100, 0, 100, 500}) {
        ClockBridge clock;
        clock.reset(48000);
        const std::uint64_t epoch = 1000000000000000ULL;
        const double pi_epoch = 2000000000000000.0;
        const double pi_scale = 1.0001;
        Control anchor;
        anchor.value[Stat::first_frame] = 0;
        anchor.value[Stat::first_pts] = 0;
        clock.anchor(anchor, static_cast<std::int64_t>(epoch / 100));
        std::int64_t last{};
        double maximum{};
        for (std::uint64_t tick = 0; tick <= 360000; ++tick) {
            const auto elapsed = tick * 20000000ULL;
            const auto win = epoch + elapsed;
            const auto pi =
                static_cast<std::uint64_t>(pi_epoch + static_cast<double>(elapsed) * pi_scale);
            const auto frames = static_cast<std::uint64_t>(static_cast<double>(elapsed) * 48000.0 *
                                                           (1 + drift / 1000000.0) / 1000000000.0);
            if (tick % 15 == 0)
                clock.timing(win - 1000000, win + 1000000, pi);
            Control status;
            status.value[Stat::carrier_frames] = frames;
            status.value[Stat::pi_nanoseconds] = pi;
            clock.status(status, win);
            const auto now = clock.now_at(win);
            const double expected =
                static_cast<double>(epoch / 100) + static_cast<double>(frames) * 10000000.0 / 48000.0;
            if (now < last)
                return false;
            last = now;
            if (tick > 100)
                maximum = std::max(maximum, std::abs(static_cast<double>(now) - expected));
        }
        std::printf("two-hour drift %+d ppm: max error %.3f ms\n", drift, maximum / 10000.0);
        if (maximum > 200000.0)
            return false;
    }
    return true;
}

HRESULT
exercise_graph(IBaseFilter *filter, LPCWSTR host, UINT port, UINT recovery_port, bool intent_test)
{
    ComPtr<INetworkAudioConfig> config;
    auto hr = filter->QueryInterface(IID_PPV_ARGS(&config));
    if (FAILED(hr))
        return hr;
    hr = config->SetEndpoint(host, port, TRUE);
    if (FAILED(hr))
        return hr;
    ComPtr<IGraphBuilder> graph;
    hr = CoCreateInstance(CLSID_FilterGraph, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&graph));
    if (FAILED(hr))
        return hr;
    auto *source = new SyntheticSource(&hr);
    source->AddRef();
    ComPtr<IBaseFilter> source_ref;
    source_ref.Attach(source);
    if (FAILED(hr = graph->AddFilter(filter, L"Network output")) ||
        FAILED(hr = graph->AddFilter(source, L"Synthetic PCM source")))
        return hr;
    ComPtr<IEnumPins> pins;
    ComPtr<IPin> input;
    hr = filter->EnumPins(&pins);
    if (FAILED(hr))
        return hr;
    pins->Next(1, &input, nullptr);
    // Exercise the actual input pin's decoder-facing format negotiation, not
    // only the protocol's Format struct.
    for (const auto &subtype : {KSDATAFORMAT_SUBTYPE_IEC61937_DOLBY_MLP,
                                KSDATAFORMAT_SUBTYPE_IEC61937_DTS_HD,
                                KSDATAFORMAT_SUBTYPE_IEC61937_DOLBY_DIGITAL_PLUS,
                                MEDIASUBTYPE_PCM,
                                MEDIASUBTYPE_IEEE_FLOAT}) {
        WAVEFORMATEXTENSIBLE wave{};
        wave.Format = {WAVE_FORMAT_EXTENSIBLE, 8, 192000, 3072000, 16, 16, 22};
        wave.dwChannelMask = 0x63f;
        wave.Samples.wValidBitsPerSample = 16;
        wave.SubFormat = subtype;
        if (subtype == KSDATAFORMAT_SUBTYPE_IEC61937_DOLBY_DIGITAL_PLUS) {
            wave.Format.nChannels = 2;
            wave.Format.nBlockAlign = 4;
            wave.Format.nAvgBytesPerSec = 768000;
            wave.dwChannelMask = 3;
        } else if (subtype == MEDIASUBTYPE_IEEE_FLOAT) {
            wave.Format.wBitsPerSample = wave.Samples.wValidBitsPerSample = 32;
            wave.Format.nBlockAlign = 32;
            wave.Format.nAvgBytesPerSec = 6144000;
        }
        CMediaType mt;
        mt.SetType(&MEDIATYPE_Audio);
        mt.SetSubtype(&MEDIASUBTYPE_PCM);
        mt.SetFormatType(&FORMAT_WaveFormatEx);
        mt.SetFormat(reinterpret_cast<BYTE *>(&wave), sizeof(wave));
        if (input->QueryAccept(&mt) != S_OK) {
            std::fputs("Decoder-facing format negotiation rejected a supported carrier\n", stderr);
            return E_FAIL;
        }
    }
    if (FAILED(hr = check(graph->ConnectDirect(source->pin, input.Get(), nullptr), "connect")))
        return hr;
    ComPtr<IMediaControl> control;
    ComPtr<IMediaSeeking> seeking;
    graph.As(&control);
    graph.As(&seeking);
    if (FAILED(hr = check(control->Pause(), "preroll pause")))
        return hr;
    OAFilterState state{};
    hr = control->GetState(10000, &state);
    if (hr != S_OK) {
        std::fprintf(stderr, "Preroll did not complete: %08lx\n", hr);
        return E_FAIL;
    }
    const bool lease = recovery_port != UINT_MAX && (recovery_port & 0x80000000U) != 0;
    // Fill past the lease while paused, at the Pi's normal 2x ingestion rate.
    if (lease)
        Sleep(34000);
    if (FAILED(hr = check(control->Run(), "initial run")))
        return hr;
    ComPtr<IMediaFilter> graph_filter;
    ComPtr<IReferenceClock> selected, supplied;
    graph.As(&graph_filter);
    graph_filter->GetSyncSource(&selected);
    filter->QueryInterface(IID_PPV_ARGS(&supplied));
    ComPtr<IUnknown> selected_identity, supplied_identity;
    if (selected)
        selected.As(&selected_identity);
    if (supplied)
        supplied.As(&supplied_identity);
    if (!selected_identity || selected_identity != supplied_identity) {
        std::fprintf(stderr, "Graph did not select the Pi-disciplined reference clock\n");
        control->Stop();
        return E_FAIL;
    }
    Sleep(400);
    if (intent_test) {
        const auto started = GetTickCount64();
        if (FAILED(control->Pause()) || GetTickCount64() - started >= 700)
            return E_FAIL;
        Sleep(300);
        if (FAILED(control->Run()))
            return E_FAIL;
        Sleep(300);
        return control->Stop();
    }
    if (recovery_port) {
        if (recovery_port == UINT_MAX) {
            Sleep(7500);
            LONGLONG a{}, b{};
            seeking->GetCurrentPosition(&a);
            Sleep(1000);
            seeking->GetCurrentPosition(&b);
            std::printf("Output recovery progress %.3f -> %.3f\n", a / 10000000.0, b / 10000000.0);
            control->Stop();
            return b > a + 1000000 ? S_OK : E_FAIL;
        }
        recovery_port &= 0xffff;
        auto fault = [&](const char *text) {
            SOCKET socket = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            sockaddr_in address{};
            address.sin_family = AF_INET;
            address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            address.sin_port = htons(static_cast<u_short>(recovery_port));
            const auto connected =
                ::connect(socket, reinterpret_cast<sockaddr *>(&address), sizeof(address));
            char reply[8]{};
            const bool ok = connected == 0 &&
                            send(socket, text, static_cast<int>(strlen(text)), 0) > 0 &&
                            recv(socket, reply, sizeof(reply), 0) > 0;
            closesocket(socket);
            return ok;
        };
        auto advancing = [&](DWORD wait) {
            LONGLONG a{}, b{};
            seeking->GetCurrentPosition(&a);
            Sleep(wait);
            seeking->GetCurrentPosition(&b);
            std::printf("Recovery progress %.3f -> %.3f\n", a / 10000000.0, b / 10000000.0);
            std::fflush(stdout);
            return b > a + static_cast<LONGLONG>(wait) * 8000;
        };
        Sleep(2000);
        // Inspect the selected reference clock during the failure. A successful
        // seek afterwards could otherwise hide video running past stopped audio.
        REFERENCE_TIME start{}, playing{}, frozen{}, later{}, position{}, held{};
        if (FAILED(selected->GetTime(&start)) || !fault(lease ? "SILENT 66\n" : "SILENT 18\n"))
            return E_FAIL;
        Sleep(3000);
        if (FAILED(selected->GetTime(&playing)) || playing < start + 25'000'000)
            return E_FAIL;
        Sleep(lease ? 60000 : 12500);
        if (FAILED(selected->GetTime(&frozen)) || FAILED(seeking->GetCurrentPosition(&position)))
            return E_FAIL;
        Sleep(1500);
        if (FAILED(selected->GetTime(&later)) || FAILED(seeking->GetCurrentPosition(&held)))
            return E_FAIL;
        const auto elapsed = (frozen - start) / 10000000.0;
        std::printf("Clock advanced %.3f s before %s, then %.3f s during the hold\n",
                    elapsed,
                    lease ? "lease expiry" : "buffer depletion",
                    (later - frozen) / 10000000.0);
        if (later != frozen || held != position || (lease && (elapsed < 60 || elapsed > 62)))
            return E_FAIL;
        Sleep(lease ? 11500 : 9000);
        if (!advancing(1500))
            return E_FAIL;
        const auto seek = source->base.load();
        std::printf("Graph held at %.3f s, source seek %.3f s\n", held / 10000000.0, seek / 10000000.0);
        if (lease) {
            // A stale pre-outage checkpoint can also produce a running graph.
            // The fresh seek should be near the hold, within heartbeat uncertainty.
            if (std::abs(held - seek) > 5'000'000)
                return E_FAIL;
            std::puts("Expired-session checkpoint and automatic fresh-stream seek passed");
            return control->Stop();
        }
        if (seek != 0 || !fault("SILENT 4\n"))
            return E_FAIL;
        if (!advancing(3000))
            return E_FAIL;
        Sleep(6000);
        if (!advancing(1000) || !fault("CUT 3\n"))
            return E_FAIL;
        Sleep(6500);
        if (!advancing(1000))
            return E_FAIL;
        if (!fault("MEDIA\n"))
            return E_FAIL;
        Sleep(3000);
        if (!advancing(1000))
            return E_FAIL;
        if (!fault("CUT 5\n"))
            return E_FAIL;
        Sleep(1700);
        const auto paused_at = GetTickCount64();
        if (FAILED(control->Pause()) || GetTickCount64() - paused_at > 700)
            return E_FAIL;
        Sleep(1000);
        if (FAILED(control->Run()))
            return E_FAIL;
        Sleep(8500);
        if (!advancing(1000))
            return E_FAIL;
        if (!fault("CUT 5\n"))
            return E_FAIL;
        Sleep(1700);
        const auto stopped_at = GetTickCount64();
        if (FAILED(control->Stop()) || GetTickCount64() - stopped_at > 1000)
            return E_FAIL;
        std::puts("Automatic short/long outage, media-only reconnect, offline Pause/Play and "
                  "cancellation passed");
        return S_OK;
    }
    REFERENCE_TIME first{}, paused{}, after{};
    seeking->GetCurrentPosition(&first);
    if (FAILED(hr = check(control->Pause(), "pause")))
        return hr;
    seeking->GetCurrentPosition(&paused);
    Sleep(200);
    seeking->GetCurrentPosition(&after);
    if (paused != after) {
        std::fprintf(stderr, "Position advanced while paused: %lld -> %lld\n", paused, after);
        return E_FAIL;
    }
    if (FAILED(hr = check(control->Run(), "resume")))
        return hr;
    Sleep(300);
    seeking->GetCurrentPosition(&after);
    if (after <= paused)
        return E_FAIL;
    for (REFERENCE_TIME target : {2LL * 10000000, 120LL * 10000000, 1LL * 10000000}) {
        if (FAILED(hr = check(
                       seeking->SetPositions(
                           &target, AM_SEEKING_AbsolutePositioning, nullptr, AM_SEEKING_NoPositioning),
                       "seek")))
            return hr;
        Sleep(500);
        seeking->GetCurrentPosition(&after);
        std::printf("seek to %.1f s; reported %.3f s\n", target / 10000000.0, after / 10000000.0);
        if (after < target || after > target + 2LL * 10000000) {
            control->Stop();
            return E_FAIL;
        }
    }
    if (FAILED(hr = check(control->Pause(), "pause before seek")))
        return hr;
    REFERENCE_TIME target = 50LL * 10000000;
    if (FAILED(hr = seeking->SetPositions(
                   &target, AM_SEEKING_AbsolutePositioning, nullptr, AM_SEEKING_NoPositioning)))
        return hr;
    control->GetState(10000, &state);
    seeking->GetCurrentPosition(&paused);
    Sleep(150);
    seeking->GetCurrentPosition(&after);
    if (paused != after || after != target) {
        std::fprintf(stderr,
                     "Paused seek position %.3f -> %.3f, expected 50\n",
                     paused / 10000000.0,
                     after / 10000000.0);
        control->Stop();
        return E_FAIL;
    }
    if (FAILED(hr = control->Run()))
        return hr;
    for (REFERENCE_TIME rapid : {300LL * 10000000, 8LL * 10000000, 70LL * 10000000}) {
        if (FAILED(hr = seeking->SetPositions(
                       &rapid, AM_SEEKING_AbsolutePositioning, nullptr, AM_SEEKING_NoPositioning)))
            return hr;
    }
    std::fputs("graph: stopping after rapid seeks\n", stderr);
    hr = control->Stop();
    if (FAILED(hr))
        return hr;
    std::fputs("graph: replaying\n", stderr);
    if (FAILED(hr = control->Pause()) || control->GetState(10000, &state) != S_OK ||
        FAILED(hr = control->Run()))
        return E_FAIL;
    Sleep(150);
    if (FAILED(hr = control->Stop()))
        return hr;
    std::puts(
        "DirectShow clock selection, pause/resume, paused and rapid seek, stop/replay tests passed");
    return S_OK;
}
