// clang-format off: DirectShow/Windows headers require this include order.
#include "client.hpp"
#include "interfaces.hpp"
#include <atomic>
#include <cstdio>
#include <streams.h>
#include <ks.h>
#include <ksmedia.h>
#include <memory>
#include <mmreg.h>
#include <mutex>
#include <string>
// clang-format on

using namespace netaudio;
using namespace netaudio::win;
namespace {
constexpr wchar_t renderer_name[] = L"MPC Network Audio Renderer";
void
trace(const char *action, Error error = Error::ok, const CMediaType *mt = nullptr)
{
    wchar_t path[1024];
    const auto path_length = GetEnvironmentVariableW(L"MPC_NETWORK_AUDIO_TRACE", path, 1024);
    if (!path_length || path_length >= 1024)
        return;
    char line[256];
    const auto *w = mt && mt->cbFormat >= sizeof(WAVEFORMATEX)
                        ? reinterpret_cast<const WAVEFORMATEX *>(mt->pbFormat)
                        : nullptr;
    const auto count = std::snprintf(line,
                                     sizeof(line),
                                     "%s: %s; tag=%u rate=%lu channels=%u bits=%u cb=%lu\n",
                                     action,
                                     error_name(error),
                                     w ? w->wFormatTag : 0,
                                     w ? w->nSamplesPerSec : 0UL,
                                     w ? w->nChannels : 0,
                                     w ? w->wBitsPerSample : 0,
                                     mt ? mt->cbFormat : 0UL);
    auto file = CreateFileW(path,
                            FILE_APPEND_DATA,
                            FILE_SHARE_READ | FILE_SHARE_WRITE,
                            nullptr,
                            OPEN_ALWAYS,
                            FILE_ATTRIBUTE_NORMAL,
                            nullptr);
    if (file != INVALID_HANDLE_VALUE) {
        DWORD written{};
        WriteFile(file, line, static_cast<DWORD>(count), &written, nullptr);
        CloseHandle(file);
    }
}
HRESULT
result(Error error)
{
    return error == Error::ok           ? S_OK
           : error == Error::recovering ? S_OK
           : error == Error::cancelled  ? S_FALSE
                                        : HRESULT_FROM_WIN32(ERROR_CONNECTION_ABORTED);
}
bool
parse_format(const CMediaType *mt, Format &f)
{
    if (!mt || mt->majortype != MEDIATYPE_Audio || mt->formattype != FORMAT_WaveFormatEx ||
        mt->cbFormat < sizeof(WAVEFORMATEX) || !mt->pbFormat)
        return false;
    const auto *w = reinterpret_cast<const WAVEFORMATEX *>(mt->pbFormat);
    if (mt->cbFormat < sizeof(WAVEFORMATEX) + w->cbSize || !w->nBlockAlign)
        return false;
    f = {Encoding::pcm_s16,
         w->nSamplesPerSec,
         w->nChannels,
         w->wBitsPerSample,
         w->wBitsPerSample,
         0,
         48000};
    GUID subtype = mt->subtype;
    if (w->wFormatTag == WAVE_FORMAT_DOLBY_AC3_SPDIF) {
        f.encoding = Encoding::ac3_dts;
        f.encoded_rate = w->nSamplesPerSec;
    } else if (w->wFormatTag == WAVE_FORMAT_EXTENSIBLE) {
        if (mt->cbFormat < sizeof(WAVEFORMATEXTENSIBLE) || w->cbSize < 22)
            return false;
        const auto *ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE *>(w);
        subtype = ext->SubFormat;
        f.channel_mask = ext->dwChannelMask;
        f.valid_bits =
            ext->Samples.wValidBitsPerSample ? ext->Samples.wValidBitsPerSample : w->wBitsPerSample;
        if (subtype == KSDATAFORMAT_SUBTYPE_IEC61937_DOLBY_DIGITAL_PLUS)
            f.encoding = Encoding::eac3;
        else if (subtype == KSDATAFORMAT_SUBTYPE_IEC61937_DOLBY_MLP)
            f.encoding = Encoding::truehd;
        else if (subtype == KSDATAFORMAT_SUBTYPE_IEC61937_DTS_HD)
            f.encoding = Encoding::dtshd;
    }
    if (!f.bitstream()) {
        if (subtype == MEDIASUBTYPE_IEEE_FLOAT || w->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) {
            if (w->wBitsPerSample != 32)
                return false;
            f.encoding = Encoding::pcm_f32;
        } else if (subtype == MEDIASUBTYPE_PCM || w->wFormatTag == WAVE_FORMAT_PCM) {
            switch (w->wBitsPerSample) {
                case 16:
                    f.encoding = Encoding::pcm_s16;
                    break;
                case 24:
                    f.encoding = Encoding::pcm_s24;
                    break;
                case 32:
                    f.encoding = Encoding::pcm_s32;
                    break;
                default:
                    return false;
            }
        } else
            return false;
    }
    if (!f.channel_mask) {
        if (f.channels == 1)
            f.channel_mask = 4;
        else if (f.channels == 2)
            f.channel_mask = 3;
        else if (f.channels == 6)
            f.channel_mask = 0x3f;
        else if (f.channels == 8)
            f.channel_mask = 0x63f;
    }
    if (f.bitstream() && mt->cbFormat >= sizeof(WAVEFORMATEXTENSIBLE_IEC61937)) {
        const auto *iec = reinterpret_cast<const WAVEFORMATEXTENSIBLE_IEC61937 *>(w);
        if (iec->dwEncodedSamplesPerSec)
            f.encoded_rate = iec->dwEncodedSamplesPerSec;
    }
    return f.valid() && w->nBlockAlign == f.frame_bytes();
}
class Renderer;
class AudioPin final : public CBaseInputPin {
    Renderer *renderer_;

public:
    AudioPin(Renderer *, CCritSec *, HRESULT *);
    const CMediaType &
    CurrentMediaType() const noexcept
    {
        return m_mt;
    }
    HRESULT CheckMediaType(const CMediaType *) override;
    HRESULT SetMediaType(const CMediaType *) override;
    STDMETHODIMP Receive(IMediaSample *) override;
    STDMETHODIMP BeginFlush() override;
    STDMETHODIMP EndFlush() override;
    STDMETHODIMP EndOfStream() override;
    STDMETHODIMP NewSegment(REFERENCE_TIME, REFERENCE_TIME, double) override;
};
class GraphClock final : public CBaseReferenceClock {
    ClockBridge &bridge_;

public:
    GraphClock(IUnknown *owner, HRESULT *hr, ClockBridge &bridge)
        : CBaseReferenceClock(L"Network HDMI Clock", owner, hr), bridge_(bridge)
    {
    }
    REFERENCE_TIME
    GetPrivateTime() override { return bridge_.now(); }
};
class Seeking final : public CPosPassThru {
    Renderer &renderer_;

public:
    Seeking(Renderer &, IUnknown *, HRESULT *, IPin *);
    HRESULT GetMediaTime(LONGLONG *, LONGLONG *) override;
    STDMETHODIMP
    SetRate(double rate) override { return rate == 1.0 ? S_OK : E_INVALIDARG; }
    STDMETHODIMP
    GetRate(double *rate) override
    {
        if (!rate)
            return E_POINTER;
        *rate = 1.0;
        return S_OK;
    }
};
class Renderer final : public CBaseFilter,
                       public IBasicAudio,
                       public ISpecifyPropertyPages,
                       public IAMFilterMiscFlags,
                       public INetworkAudioConfig {
    CCritSec lock_;
    std::unique_ptr<AudioPin> pin_;
    ClockBridge bridge_;
    std::unique_ptr<GraphClock> clock_;
    std::unique_ptr<Seeking> seeking_;
    Settings settings_{load_settings()};
    TimingLog timing_; // Outlives the client and its transport worker.
    // Renderer owns the client; both background threads finish before it is destroyed.
    Client client_;
    std::jthread monitor_, recovery_;
    std::atomic<bool> quitting_{}, running_{}, eos_{}, notified_{}, need_preroll_{true};
    std::atomic<bool> logical_running_{}, resume_after_flush_{}, flushing_{};
    std::atomic<std::uint64_t> transition_{};
    std::atomic<REFERENCE_TIME> graph_start_{};
    std::atomic<std::int64_t> segment_{}, next_pts_{};
    std::atomic<long> volume_{}, balance_{};
    std::atomic<Error> last_error_{Error::ok};
    std::atomic<bool> seeking_recovery_{}, recovery_requested_{}, user_seek_pending_{}, recovery_kick_{};
    std::atomic<REFERENCE_TIME> user_seek_target_{};
    std::atomic<REFERENCE_TIME> recovery_target_{};
    std::atomic<bool> desired_running_{}, internal_graph_control_{};
    bool
    filter_stopped()
    {
        CAutoLock lock(&lock_);
        return m_State == State_Stopped;
    }

public:
    Renderer(IUnknown *owner, HRESULT *hr)
        : CBaseFilter(renderer_name, owner, &lock_, CLSID_NetworkAudioRenderer),
          client_(settings_, &bridge_, &timing_)
    {
        pin_ = std::make_unique<AudioPin>(this, &lock_, hr);
        clock_ = std::make_unique<GraphClock>(GetOwner(), hr, bridge_);
        seeking_ = std::make_unique<Seeking>(*this, GetOwner(), hr, pin_.get());
        trace("created");
        recovery_ = std::jthread([this] {
            CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            ULONGLONG retry_at{};
            REFERENCE_TIME target{};
            while (!quitting_.load()) {
                if (filter_stopped() && !logical_running_.load()) {
                    recovery_requested_.store(false);
                    user_seek_pending_.store(false);
                    Sleep(20);
                    continue;
                }
                if (recovery_kick_.exchange(false))
                    retry_at = 0;
                if (client_.needs_seek() && !recovery_requested_.exchange(true))
                    target = segment_.load() + client_.checkpoint();
                if (recovery_requested_.load() && GetTickCount64() >= retry_at &&
                    !seeking_recovery_.exchange(true)) {
                    trace("recovery recreating");
                    IMediaControl *graph_control{};
                    {
                        CAutoLock lock(&lock_);
                        if (m_pGraph)
                            m_pGraph->QueryInterface(IID_IMediaControl,
                                                     reinterpret_cast<void **>(&graph_control));
                    }
                    if (graph_control) {
                        internal_graph_control_.store(true);
                        graph_control->Pause();
                        internal_graph_control_.store(false);
                    }
                    const auto epoch = transition_.load();
                    if (user_seek_pending_.exchange(false))
                        target = user_seek_target_.load();
                    recovery_target_.store(target);
                    bridge_.hold(true);
                    client_.recreate();
                    CMediaType media;
                    {
                        CAutoLock lock(&lock_);
                        media = pin_->CurrentMediaType();
                    }
                    const auto hr = set_format(&media);
                    trace("recovery format", last_error_.load(), &media);
                    if (SUCCEEDED(hr) && transition_.load() == epoch && !quitting_.load() &&
                        recovery_requested_.load()) {
                        // Seek the complete graph, as the player's seek does.
                        // Some sources expose seeking on their filter rather
                        // than the connected output pin.
                        LONGLONG position = target;
                        IMediaSeeking *graph_seek{};
                        {
                            CAutoLock lock(&lock_);
                            if (m_pGraph)
                                m_pGraph->QueryInterface(IID_IMediaSeeking,
                                                         reinterpret_cast<void **>(&graph_seek));
                        }
                        const auto seek = graph_seek
                                              ? graph_seek->SetPositions(&position,
                                                                         AM_SEEKING_AbsolutePositioning,
                                                                         nullptr,
                                                                         AM_SEEKING_NoPositioning)
                                              : E_NOINTERFACE;
                        if (graph_seek)
                            graph_seek->Release();
                        trace("recovery seek", SUCCEEDED(seek) ? Error::ok : Error::unsupported);
                        client_.note(
                            Cause::resync, FAILED(seek) ? seek : 0, static_cast<std::uint64_t>(target));
                        last_error_.store(SUCCEEDED(seek) ? Error::ok : Error::expired);
                        if (SUCCEEDED(seek)) {
                            recovery_requested_.store(user_seek_pending_.load());
                            if (!user_seek_pending_.load() && graph_control && desired_running_.load() &&
                                !filter_stopped()) {
                                internal_graph_control_.store(true);
                                graph_control->Run();
                                internal_graph_control_.store(false);
                            }
                            resume_after_flush_.store(!user_seek_pending_.load() &&
                                                      logical_running_.load());
                        } else {
                            last_error_.store(Error::unsupported);
                            recovery_requested_.store(false);
                            NotifyEvent(EC_ERRORABORT, seek, 0);
                        }
                    }
                    if (transition_.load() != epoch && !logical_running_.load() && filter_stopped())
                        client_.stop();
                    if (FAILED(hr) &&
                        (last_error_.load() == Error::unsupported ||
                         last_error_.load() == Error::protocol ||
                         last_error_.load() == Error::realtime || last_error_.load() == Error::memory)) {
                        recovery_requested_.store(false);
                        NotifyEvent(EC_ERRORABORT, hr, 0);
                    }
                    retry_at = user_seek_pending_.load() ? 0 : GetTickCount64() + 5000;
                    if (graph_control)
                        graph_control->Release();
                    seeking_recovery_.store(false);
                }
                Sleep(20);
            }
            CoUninitialize();
        });
        monitor_ = std::jthread([this] {
            bool buffering_notified{};
            while (!quitting_.load()) {
                long event{};
                LONG_PTR event_result{};
                const bool buffering = client_.recovering() || recovery_requested_.load();
                if (buffering != buffering_notified && logical_running_.load()) {
                    buffering_notified = buffering;
                    event = EC_BUFFERING_DATA;
                    event_result = buffering ? S_FALSE : S_OK;
                }
                if (buffering && logical_running_.load() && !client_.needs_seek() &&
                    !recovery_requested_.load()) {
                    running_.store(false);
                    resume_after_flush_.store(true);
                }
                if (logical_running_.load()) {
                    if (client_.failed() && !notified_.exchange(true)) {
                        resume_after_flush_.store(false);
                        running_.store(false);
                        bridge_.hold(false);
                        event = EC_ERRORABORT;
                        event_result = HRESULT_FROM_WIN32(ERROR_CONNECTION_ABORTED);
                    }
                }
                if (resume_after_flush_.load() && !flushing_.load() && logical_running_.load()) {
                    if (client_.primed() || eos_.load()) {
                        const auto epoch = transition_.load();
                        const auto intent = client_.playback_intent();
                        if (resume_after_flush_.exchange(false)) {
                            const auto error = client_.run(graph_start_.load(), intent);
                            trace("resume after flush", error);
                            if (transition_.load() == epoch) {
                                last_error_.store(error);
                                running_.store(error == Error::ok);
                                if (error == Error::recovering)
                                    resume_after_flush_.store(true);
                                if (error != Error::ok && error != Error::cancelled &&
                                    error != Error::recovering && !notified_.exchange(true)) {
                                    event = EC_ERRORABORT;
                                    event_result = HRESULT_FROM_WIN32(ERROR_CONNECTION_ABORTED);
                                    bridge_.hold(false);
                                }
                            }
                        }
                    }
                }
                if (running_.load()) {
                    if (eos_.load() && client_.drained() && !notified_.exchange(true))
                        event = EC_COMPLETE;
                }
                // Graph callbacks may acquire graph/player locks.
                if (event)
                    NotifyEvent(event, event_result, 0);
                Sleep(10);
            }
        });
    }
    ~Renderer() override
    {
        client_.record_timing("stop");
        quitting_.store(true);
        running_.store(false);
        logical_running_.store(false);
        recovery_requested_.store(false);
        resume_after_flush_.store(false);
        transition_.fetch_add(1);
        client_.stop(); // Cancel RPC/queue waits before joining their borrowers.
        monitor_.join();
        recovery_.join();
        client_.stop();
        clock_.reset();
        seeking_.reset();
        pin_.reset();
    }
    static CUnknown *WINAPI
    Create(LPUNKNOWN owner, HRESULT *hr)
    {
        auto *filter = new (std::nothrow) Renderer(owner, hr);
        if (!filter)
            *hr = E_OUTOFMEMORY;
        return filter;
    }
    DECLARE_IUNKNOWN;
    STDMETHODIMP
    NonDelegatingQueryInterface(REFIID iid, void **out) override
    {
        if (iid == IID_IBasicAudio || iid == IID_IDispatch)
            return GetInterface(static_cast<IBasicAudio *>(this), out);
        if (iid == IID_ISpecifyPropertyPages)
            return GetInterface(static_cast<ISpecifyPropertyPages *>(this), out);
        if (iid == IID_IAMFilterMiscFlags)
            return GetInterface(static_cast<IAMFilterMiscFlags *>(this), out);
        if (iid == __uuidof(INetworkAudioConfig))
            return GetInterface(static_cast<INetworkAudioConfig *>(this), out);
        if (iid == IID_IReferenceClock)
            return clock_->NonDelegatingQueryInterface(iid, out);
        if (iid == IID_IMediaSeeking || iid == IID_IMediaPosition)
            return seeking_->NonDelegatingQueryInterface(iid, out);
        return CBaseFilter::NonDelegatingQueryInterface(iid, out);
    }
    int
    GetPinCount() override
    {
        return 1;
    }
    STDMETHODIMP
    GetClassID(CLSID *id) override
    {
        if (!id)
            return E_POINTER;
        // MPC-BE 1.9.2 StreamSwitcher::CheckConnect uses IsAudioWaveRenderer's
        // hard-coded allowlist before an input connection exists. A distinct COM
        // activation CLSID remains registered, but this compatibility identity is
        // necessary to pass that check without patching/rebuilding the player.
        // Sanear is also exempted from the switcher's unwanted rate conversion.
        // Graph persistence by this reported CLSID is intentionally unsupported.
        *id = {0xdf557071, 0xc9fd, 0x433a, {0x96, 0x27, 0x81, 0xe0, 0xd3, 0x64, 0x0e, 0xd9}};
        return S_OK;
    }
    STDMETHODIMP
    JoinFilterGraph(IFilterGraph *graph, LPCWSTR name) override
    {
        trace(graph ? "join graph" : "leave graph");
        return CBaseFilter::JoinFilterGraph(graph, name);
    }
    STDMETHODIMP
    SetSyncSource(IReferenceClock *source) override
    {
        const auto hr = CBaseFilter::SetSyncSource(source);
        if (SUCCEEDED(hr)) {
            timing_.source.store(!source ? "none" : source == clock_.get() ? "renderer" : "other");
            client_.record_timing("sync");
        }
        return hr;
    }
    CBasePin *
    GetPin(int index) override
    {
        return index == 0 ? pin_.get() : nullptr;
    }
    STDMETHODIMP_(ULONG) GetMiscFlags() override { return AM_FILTER_MISC_FLAGS_IS_RENDERER; }
    HRESULT
    check(const CMediaType *mt)
    {
        Format format;
        if (!parse_format(mt, format)) {
            trace("check rejected", Error::unsupported, mt);
            return VFW_E_TYPE_NOT_ACCEPTED;
        }
        const auto e = client_.probe(format);
        trace("check", e, mt);
        last_error_.store(e);
        return e == Error::ok ? S_OK : VFW_E_TYPE_NOT_ACCEPTED;
    }
    HRESULT
    set_format(const CMediaType *mt)
    {
        Format format;
        if (!parse_format(mt, format))
            return VFW_E_TYPE_NOT_ACCEPTED;
        auto e = client_.configure(format);
        trace("configure", e, mt);
        if (e == Error::ok) {
            Control volume;
            volume.type = Message::volume;
            volume.value[0] = static_cast<std::uint64_t>(static_cast<std::int64_t>(volume_.load()));
            e = client_.request(volume);
        }
        last_error_.store(e);
        return e == Error::ok ? S_OK : VFW_E_TYPE_NOT_ACCEPTED;
    }
    HRESULT
    receive(IMediaSample *sample)
    {
        AM_MEDIA_TYPE *type{};
        if (sample->GetMediaType(&type) == S_OK) {
            CMediaType mt(*type);
            DeleteMediaType(type);
            const auto hr = pin_->SetMediaType(&mt);
            if (FAILED(hr))
                return hr;
        }
        BYTE *bytes{};
        auto hr = sample->GetPointer(&bytes);
        if (FAILED(hr))
            return hr;
        const long count = sample->GetActualDataLength();
        if (count <= 0)
            return S_OK;
        REFERENCE_TIME start{}, end{};
        if (FAILED(sample->GetTime(&start, &end)))
            start = next_pts_.load();
        if (start < 0)
            return S_OK;
        const auto &f = client_.format();
        next_pts_.store(start + frame_time(static_cast<std::uint64_t>(count) / f.frame_bytes(), f.rate));
        const auto error =
            client_.enqueue({reinterpret_cast<std::byte *>(bytes), static_cast<std::size_t>(count)},
                            start,
                            sample->IsDiscontinuity() == S_OK ? 1U : 0U);
        last_error_.store(error);
        return result(error);
    }
    HRESULT
    begin_flush()
    {
        client_.record_timing("flush");
        trace("flush");
        client_.set_playback_intent(!logical_running_.load());
        transition_.fetch_add(1);
        flushing_.store(true);
        if (logical_running_.load())
            bridge_.hold(true);
        resume_after_flush_.store(false);
        running_.store(false);
        eos_.store(false);
        notified_.store(false);
        need_preroll_.store(true);
        const auto error = client_.flush();
        last_error_.store(error);
        next_pts_.store(0);
        return result(error);
    }
    void
    end_flush()
    {
        client_.record_timing("end_flush");
        trace("end flush");
        flushing_.store(false);
        resume_after_flush_.store(logical_running_.load());
    }
    HRESULT
    end_stream()
    {
        const auto error = client_.eos();
        trace("eos", error);
        if (error == Error::ok)
            eos_.store(true);
        last_error_.store(error);
        return result(error);
    }
    void
    segment(REFERENCE_TIME start)
    {
        client_.record_timing("segment", start);
        trace("new segment");
        segment_.store(start);
        if ((client_.needs_seek() || recovery_requested_.load()) &&
            (!seeking_recovery_.load() || start != recovery_target_.load())) {
            user_seek_target_.store(start);
            user_seek_pending_.store(true);
        }
        next_pts_.store(0);
        eos_.store(false);
        notified_.store(false);
    }
    std::int64_t
    position() const
    {
        return segment_.load() + static_cast<std::int64_t>(client_.status().value[Stat::movie_pts]);
    }
    STDMETHODIMP
    GetState(DWORD timeout, FILTER_STATE *state) override
    {
        if (!state)
            return E_POINTER;
        const auto deadline = GetTickCount64() + timeout;
        do {
            CBaseFilter::GetState(0, state);
            const bool starting = *state == State_Running && logical_running_.load() && !running_.load();
            if (!starting && (*state != State_Paused || !pin_->IsConnected() || !need_preroll_.load()))
                return S_OK;
            if (client_.failed())
                return E_FAIL;
            if (!starting && (client_.primed() || eos_.load())) {
                need_preroll_.store(false);
                return S_OK;
            }
            if (timeout == 0 || GetTickCount64() >= deadline)
                return VFW_S_STATE_INTERMEDIATE;
            Sleep(5);
        } while (true);
    }
    STDMETHODIMP
    Run(REFERENCE_TIME start) override
    {
        trace("run");
        client_.set_playback_intent(false);
        if (!internal_graph_control_.load())
            desired_running_.store(true);
        client_.kick();
        recovery_kick_.store(true);
        transition_.fetch_add(1);
        resume_after_flush_.store(false);
        graph_start_.store(start);
        if (pin_->IsConnected() && !client_.configured()) {
            const auto hr = set_format(&pin_->CurrentMediaType());
            if (FAILED(hr))
                return hr;
        }
        // Upstream may resize its allocator by issuing Begin/EndFlush during
        // the first delivery. Waiting for remote preroll here deadlocks that
        // delivery against the graph's Run call. Finish Run and start remotely
        // from the monitor once data is ready; hold graph time in the meantime.
        if (client_.configured())
            client_.record_timing("run", start, nullptr, settings_.port);
        bridge_.hold(true);
        const auto hr = CBaseFilter::Run(start);
        if (SUCCEEDED(hr)) {
            // CBaseFilter::Run can call our Pause during Stopped -> Running.
            client_.set_playback_intent(false);
            running_.store(false);
            logical_running_.store(true);
            resume_after_flush_.store(true);
            need_preroll_.store(false);
            notified_.store(false);
        }
        return hr;
    }
    STDMETHODIMP
    Pause() override
    {
        client_.record_timing("pause");
        trace("pause");
        client_.set_playback_intent(true);
        if (!internal_graph_control_.load())
            desired_running_.store(false);
        client_.kick();
        recovery_kick_.store(true);
        transition_.fetch_add(1);
        logical_running_.store(false);
        resume_after_flush_.store(false);
        bridge_.hold(false);
        running_.store(false);
        // Stop tears down the remote queue. Recreate it before upstream prerolls,
        // since DirectShow transitions Stopped -> Paused -> Running on replay.
        if (m_State == State_Stopped && pin_->IsConnected() && !client_.configured()) {
            const auto hr = set_format(&pin_->CurrentMediaType());
            if (FAILED(hr))
                return hr;
        }
        if (m_State == State_Running) {
            const auto error = client_.pause(client_.playback_intent());
            last_error_.store(error);
            if (error != Error::ok)
                return result(error);
        }
        return CBaseFilter::Pause();
    }
    STDMETHODIMP
    Stop() override
    {
        client_.record_timing("stop");
        trace("stop");
        client_.set_playback_intent(true);
        desired_running_.store(false);
        transition_.fetch_add(1);
        recovery_requested_.store(false);
        user_seek_pending_.store(false);
        logical_running_.store(false);
        resume_after_flush_.store(false);
        bridge_.hold(false);
        running_.store(false);
        client_.stop();
        eos_.store(false);
        notified_.store(false);
        need_preroll_.store(true);
        return CBaseFilter::Stop();
    }
    STDMETHODIMP
    GetTypeInfoCount(UINT *count) override
    {
        if (!count)
            return E_POINTER;
        *count = 0;
        return S_OK;
    }
    STDMETHODIMP
    GetTypeInfo(UINT, LCID, ITypeInfo **) override { return E_NOTIMPL; }
    STDMETHODIMP
    GetIDsOfNames(REFIID, LPOLESTR *, UINT, LCID, DISPID *) override { return E_NOTIMPL; }
    STDMETHODIMP
    Invoke(DISPID, REFIID, LCID, WORD, DISPPARAMS *, VARIANT *, EXCEPINFO *, UINT *) override
    {
        return E_NOTIMPL;
    }
    STDMETHODIMP
    put_Volume(long value) override
    {
        if (value < -10000 || value > 0)
            return E_INVALIDARG;
        volume_.store(value);
        if (client_.configured()) {
            Control c;
            c.type = Message::volume;
            c.value[0] = static_cast<std::uint64_t>(static_cast<std::int64_t>(value));
            return result(client_.request(c));
        }
        return S_OK;
    }
    STDMETHODIMP
    get_Volume(long *value) override
    {
        if (!value)
            return E_POINTER;
        *value = volume_.load();
        return S_OK;
    }
    STDMETHODIMP
    put_Balance(long value) override
    {
        if (value != 0)
            return E_NOTIMPL;
        balance_.store(value);
        return S_OK;
    }
    STDMETHODIMP
    get_Balance(long *value) override
    {
        if (!value)
            return E_POINTER;
        *value = balance_.load();
        return S_OK;
    }
    STDMETHODIMP
    GetPages(CAUUID *pages) override
    {
        if (!pages)
            return E_POINTER;
        pages->cElems = 1;
        pages->pElems = static_cast<GUID *>(CoTaskMemAlloc(sizeof(GUID)));
        if (!pages->pElems)
            return E_OUTOFMEMORY;
        pages->pElems[0] = CLSID_NetworkAudioPage;
        return S_OK;
    }
    STDMETHODIMP
    SetEndpoint(LPCWSTR host, UINT port, BOOL verification) override
    {
        if (!host || !host[0] || port == 0 || port > 65535 || wcslen(host) > 255)
            return E_INVALIDARG;
        CAutoLock lock(&lock_);
        if (m_State != State_Stopped || pin_->IsConnected() || seeking_recovery_.load() ||
            recovery_requested_.load())
            return VFW_E_NOT_STOPPED;
        Settings settings;
        wcscpy_s(settings.host, host);
        settings.port = static_cast<std::uint16_t>(port);
        settings.verification = verification != FALSE;
        const auto error = client_.set_endpoint(settings);
        if (error != Error::ok)
            return result(error);
        settings_ = settings;
        transition_.fetch_add(1);
        return S_OK;
    }
    STDMETHODIMP
    GetEndpoint(LPWSTR host, UINT chars, UINT *port, BOOL *verify) override
    {
        if (!host || !chars || !port || !verify)
            return E_POINTER;
        CAutoLock lock(&lock_);
        wcsncpy_s(host, chars, settings_.host, _TRUNCATE);
        *port = settings_.port;
        *verify = settings_.verification;
        return S_OK;
    }
    STDMETHODIMP
    GetStatus(LPWSTR text, UINT chars) override
    {
        if (!text || !chars)
            return E_POINTER;
        CAutoLock lock(&lock_);
        const auto s = client_.status();
        const double seconds = client_.configured() ? static_cast<double>(s.value[Stat::queue_bytes]) /
                                                          client_.format().bytes_per_second()
                                                    : 0;
        wchar_t error[96]{};
        MultiByteToWideChar(CP_UTF8, 0, error_name(last_error_.load()), -1, error, 96);
        _snwprintf_s(
            text,
            chars,
            _TRUNCATE,
            L"%s\r\nState %llu; queued %.3f s; underruns %llu\r\nGeneration %llu; real-time %s; "
            L"memory locked %s\r\n%s",
            settings_.verification ? L"VERIFICATION OUTPUT - no HDMI audio" : L"HDMI output",
            s.value[Stat::state],
            seconds,
            s.value[Stat::underruns],
            s.generation,
            s.value[Stat::realtime_enabled] ? L"yes" : L"no",
            s.value[Stat::memory_locked] ? L"yes" : L"no",
            error);
        return S_OK;
    }
};
AudioPin::AudioPin(Renderer *filter, CCritSec *lock, HRESULT *hr)
    : CBaseInputPin(L"Network audio input", filter, lock, hr, L"Audio"), renderer_(filter)
{
}
HRESULT
AudioPin::CheckMediaType(const CMediaType *mt) { return renderer_->check(mt); }
HRESULT
AudioPin::SetMediaType(const CMediaType *mt)
{
    auto hr = renderer_->set_format(mt);
    return FAILED(hr) ? hr : CBaseInputPin::SetMediaType(mt);
}
STDMETHODIMP
AudioPin::Receive(IMediaSample *sample)
{
    auto hr = CBaseInputPin::Receive(sample);
    return hr == S_OK ? renderer_->receive(sample) : hr;
}
STDMETHODIMP
AudioPin::BeginFlush()
{
    auto hr = CBaseInputPin::BeginFlush();
    if (FAILED(hr))
        return hr;
    return renderer_->begin_flush();
}
STDMETHODIMP
AudioPin::EndFlush()
{
    const auto hr = CBaseInputPin::EndFlush();
    if (SUCCEEDED(hr))
        renderer_->end_flush();
    return hr;
}
STDMETHODIMP
AudioPin::EndOfStream() { return renderer_->end_stream(); }
STDMETHODIMP
AudioPin::NewSegment(REFERENCE_TIME start, REFERENCE_TIME stop, double rate)
{
    if (rate != 1.0)
        return E_INVALIDARG;
    renderer_->segment(start);
    return CBaseInputPin::NewSegment(start, stop, rate);
}
Seeking::Seeking(Renderer &renderer, IUnknown *owner, HRESULT *hr, IPin *pin)
    : CPosPassThru(L"Network seeking", owner, hr, pin), renderer_(renderer)
{
}
HRESULT
Seeking::GetMediaTime(LONGLONG *start, LONGLONG *end)
{
    if (!start)
        return E_POINTER;
    *start = renderer_.position();
    if (end)
        *end = *start;
    return S_OK;
}

class PropertyPage final : public CBasePropertyPage {
    INetworkAudioConfig *config_{};

public:
    PropertyPage(IUnknown *owner, HRESULT *)
        : CBasePropertyPage(L"Network audio settings", owner, 101, 102)
    {
    }
    static CUnknown *WINAPI
    Create(LPUNKNOWN owner, HRESULT *hr)
    {
        return new (std::nothrow) PropertyPage(owner, hr);
    }
    HRESULT
    OnConnect(IUnknown *object) override
    {
        return object->QueryInterface(__uuidof(INetworkAudioConfig),
                                      reinterpret_cast<void **>(&config_));
    }
    HRESULT
    OnDisconnect() override
    {
        if (config_) {
            config_->Release();
            config_ = nullptr;
        }
        return S_OK;
    }
    HRESULT
    OnActivate() override
    {
        wchar_t host[256], status[768];
        UINT port;
        BOOL verify;
        config_->GetEndpoint(host, 256, &port, &verify);
        SetDlgItemTextW(m_Dlg, 1001, host);
        SetDlgItemInt(m_Dlg, 1002, port, FALSE);
        CheckDlgButton(m_Dlg, 1003, verify ? BST_CHECKED : BST_UNCHECKED);
        config_->GetStatus(status, 768);
        SetDlgItemTextW(m_Dlg, 1004, status);
        SetTimer(m_Dlg, 1, 500, nullptr);
        return S_OK;
    }
    HRESULT
    OnDeactivate() override
    {
        KillTimer(m_Dlg, 1);
        return S_OK;
    }
    HRESULT
    OnApplyChanges() override
    {
        Settings s;
        GetDlgItemTextW(m_Dlg, 1001, s.host, 256);
        const auto port = GetDlgItemInt(m_Dlg, 1002, nullptr, FALSE);
        s.port = static_cast<std::uint16_t>(port);
        s.verification = IsDlgButtonChecked(m_Dlg, 1003) == BST_CHECKED;
        if (port == 0 || port > 65535)
            return E_INVALIDARG;
        auto hr = config_->SetEndpoint(s.host, port, s.verification);
        if (SUCCEEDED(hr) && !save_settings(s))
            return E_ACCESSDENIED;
        return hr;
    }
    INT_PTR
    OnReceiveMessage(HWND window, UINT message, WPARAM w, LPARAM l) override
    {
        if (message == WM_TIMER && config_) {
            wchar_t status[768];
            config_->GetStatus(status, 768);
            SetDlgItemTextW(window, 1004, status);
            return TRUE;
        }
        if (message == WM_COMMAND && (HIWORD(w) == EN_CHANGE || LOWORD(w) == 1003)) {
            m_bDirty = TRUE;
            if (m_pPageSite)
                m_pPageSite->OnStatusChange(PROPPAGESTATUS_DIRTY);
        }
        return CBasePropertyPage::OnReceiveMessage(window, message, w, l);
    }
};
std::wstring
guid_text(const GUID &guid)
{
    wchar_t text[64];
    StringFromGUID2(guid, text, 64);
    return text;
}
HRESULT
registry_string(const std::wstring &path, LPCWSTR name, LPCWSTR value)
{
    HKEY key{};
    auto e = RegCreateKeyExW(
        HKEY_CURRENT_USER, path.c_str(), 0, nullptr, 0, KEY_SET_VALUE, nullptr, &key, nullptr);
    if (e != ERROR_SUCCESS)
        return HRESULT_FROM_WIN32(e);
    e = RegSetValueExW(key,
                       name,
                       0,
                       REG_SZ,
                       reinterpret_cast<const BYTE *>(value),
                       static_cast<DWORD>((wcslen(value) + 1) * sizeof(wchar_t)));
    RegCloseKey(key);
    return HRESULT_FROM_WIN32(e);
}
} // namespace
CFactoryTemplate g_Templates[] = {
    {renderer_name, &CLSID_NetworkAudioRenderer, Renderer::Create, nullptr, nullptr},
    {L"Network Audio Settings", &CLSID_NetworkAudioPage, PropertyPage::Create, nullptr, nullptr}};
int g_cTemplates = sizeof(g_Templates) / sizeof(g_Templates[0]);
extern HINSTANCE g_hInst;
extern "C" BOOL WINAPI DllEntryPoint(HINSTANCE, ULONG, LPVOID);
BOOL APIENTRY
DllMain(HMODULE module, DWORD reason, LPVOID reserved)
{
    return DllEntryPoint(module, reason, reserved);
}
STDAPI
DllRegisterServer()
{
    wchar_t path[MAX_PATH];
    if (!GetModuleFileNameW(g_hInst, path, MAX_PATH))
        return HRESULT_FROM_WIN32(GetLastError());
    for (const auto &id : {CLSID_NetworkAudioRenderer, CLSID_NetworkAudioPage}) {
        const auto base = L"Software\\Classes\\CLSID\\" + guid_text(id);
        auto hr = registry_string(
            base, nullptr, id == CLSID_NetworkAudioRenderer ? renderer_name : L"Network Audio Settings");
        if (FAILED(hr))
            return hr;
        hr = registry_string(base + L"\\InprocServer32", nullptr, path);
        if (FAILED(hr))
            return hr;
        hr = registry_string(base + L"\\InprocServer32", L"ThreadingModel", L"Both");
        if (FAILED(hr))
            return hr;
    }
    const auto category = L"Software\\Classes\\CLSID\\" + guid_text(CLSID_AudioRendererCategory) +
                          L"\\Instance\\" + guid_text(CLSID_NetworkAudioRenderer);
    auto hr = registry_string(category, L"CLSID", guid_text(CLSID_NetworkAudioRenderer).c_str());
    if (FAILED(hr))
        return hr;
    return registry_string(category, L"FriendlyName", renderer_name);
}
STDAPI
DllUnregisterServer()
{
    const auto category = L"Software\\Classes\\CLSID\\" + guid_text(CLSID_AudioRendererCategory) +
                          L"\\Instance\\" + guid_text(CLSID_NetworkAudioRenderer);
    RegDeleteTreeW(HKEY_CURRENT_USER, category.c_str());
    for (const auto &id : {CLSID_NetworkAudioRenderer, CLSID_NetworkAudioPage}) {
        const auto key = L"Software\\Classes\\CLSID\\" + guid_text(id);
        RegDeleteTreeW(HKEY_CURRENT_USER, key.c_str());
    }
    return S_OK;
}
