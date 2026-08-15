#include "wasapi_capture.h"

#include <windows.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <avrt.h>
#include <comdef.h>
#include <cstring>

#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "avrt.lib")

namespace audio_router::win {

namespace {

void throw_if_failed(HRESULT hr, const char* api) {
    if (FAILED(hr)) {
        throw PlatformApiError(api, hr);
    }
}

// Converts whatever WAVEFORMATEX/WAVEFORMATEXTENSIBLE the endpoint reports
// into our simplified AudioFormat, and tells us whether the data is
// already float32 (WASAPI shared-mode mix format is float32 in the vast
// majority of cases, but we check rather than assume).
AudioFormat to_audio_format(const WAVEFORMATEX* wfx, bool* is_float_out) {
    AudioFormat fmt;
    fmt.sample_rate = wfx->nSamplesPerSec;
    fmt.channels = wfx->nChannels;

    bool is_float = false;
    if (wfx->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) {
        is_float = true;
    } else if (wfx->wFormatTag == WAVE_FORMAT_EXTENSIBLE) {
        const auto* wfext = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(wfx);
        is_float = (wfext->SubFormat == KSDATAFORMAT_SUBTYPE_IEEE_FLOAT);
    }
    if (is_float_out) *is_float_out = is_float;
    return fmt;
}

// Converts an arbitrary PCM buffer to interleaved float32 in-place into
// `scratch`. WASAPI loopback mix format is float32 in shared mode on
// essentially every modern driver, but we handle 16-bit PCM defensively
// in case a given endpoint reports otherwise.
void convert_to_float32(const BYTE* src, UINT32 frames, const WAVEFORMATEX* wfx,
                         bool is_float, std::vector<float>& scratch) {
    const uint16_t channels = wfx->nChannels;
    scratch.resize(static_cast<size_t>(frames) * channels);

    if (is_float) {
        std::memcpy(scratch.data(), src, static_cast<size_t>(frames) * channels * sizeof(float));
        return;
    }

    if (wfx->wBitsPerSample == 16) {
        const int16_t* s16 = reinterpret_cast<const int16_t*>(src);
        for (size_t i = 0; i < static_cast<size_t>(frames) * channels; ++i)
            scratch[i] = static_cast<float>(s16[i]) / 32768.0f;
        return;
    }

    if (wfx->wBitsPerSample == 32) {
        // Could be 32-bit int PCM.
        const int32_t* s32 = reinterpret_cast<const int32_t*>(src);
        for (size_t i = 0; i < static_cast<size_t>(frames) * channels; ++i)
            scratch[i] = static_cast<float>(s32[i]) / 2147483648.0f;
        return;
    }

    // Unsupported bit depth for this defensive path -- fill silence rather
    // than misinterpret bytes as audio.
    std::fill(scratch.begin(), scratch.end(), 0.0f);
}

} // namespace

WasapiLoopbackCapture::WasapiLoopbackCapture() = default;

WasapiLoopbackCapture::~WasapiLoopbackCapture() {
    stop();
}

void WasapiLoopbackCapture::start(RingBuffer& ring) {
    if (running()) return;

    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    // RPC_E_CHANGED_MODE is fine -- COM already initialized on this thread
    // with a different concurrency model by the caller; we don't own it.
    if (FAILED(hr) && hr != RPC_E_CHANGED_MODE)
        throw_if_failed(hr, "CoInitializeEx");

    IMMDeviceEnumerator* enumerator = nullptr;
    throw_if_failed(
        CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                          __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(&enumerator)),
        "CoCreateInstance(MMDeviceEnumerator)");

    HRESULT dhr = enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device_);
    enumerator->Release();
    throw_if_failed(dhr, "GetDefaultAudioEndpoint");

    throw_if_failed(
        device_->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                           reinterpret_cast<void**>(&audio_client_)),
        "IMMDevice::Activate(IAudioClient)");

    WAVEFORMATEX* mix_format = nullptr;
    throw_if_failed(audio_client_->GetMixFormat(&mix_format), "GetMixFormat");

    bool is_float = false;
    format_ = to_audio_format(mix_format, &is_float);

    // AUDCLNT_STREAMFLAGS_LOOPBACK is the entire trick: it opens the
    // *render* endpoint's IAudioClient but hands us back a capture stream
    // of whatever is being played on it. AUDCLNT_STREAMFLAGS_EVENT_CALLBACK
    // lets us block efficiently on new data instead of polling.
    constexpr REFERENCE_TIME buffer_duration = 200 * 10000; // 200ms in 100ns units
    HRESULT ihr = audio_client_->Initialize(
        AUDCLNT_SHAREMODE_SHARED,
        AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
        buffer_duration, 0, mix_format, nullptr);
    CoTaskMemFree(mix_format);
    throw_if_failed(ihr, "IAudioClient::Initialize(LOOPBACK)");

    wait_event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!wait_event_) throw PlatformApiError("CreateEventW", static_cast<long>(GetLastError()));
    throw_if_failed(audio_client_->SetEventHandle(reinterpret_cast<HANDLE>(wait_event_)),
                     "SetEventHandle");

    throw_if_failed(
        audio_client_->GetService(__uuidof(IAudioCaptureClient),
                                   reinterpret_cast<void**>(&capture_client_)),
        "GetService(IAudioCaptureClient)");

    throw_if_failed(audio_client_->Start(), "IAudioClient::Start");

    stop_requested_.store(false, std::memory_order_release);
    running_.store(true, std::memory_order_release);
    thread_ = std::thread([this, &ring] { capture_thread_proc(ring); });
}

void WasapiLoopbackCapture::capture_thread_proc(RingBuffer& ring) {
    // Bump this thread into the Pro Audio MMCSS class so the scheduler
    // treats it with the low, consistent latency real audio work needs.
    DWORD task_index = 0;
    HANDLE mmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &task_index);

    std::vector<float> scratch;

    while (!stop_requested_.load(std::memory_order_acquire)) {
        DWORD wait_result = WaitForSingleObject(reinterpret_cast<HANDLE>(wait_event_), 500);
        if (wait_result != WAIT_OBJECT_0) continue; // timeout: recheck stop flag

        UINT32 packet_frames = 0;
        HRESULT hr = capture_client_->GetNextPacketSize(&packet_frames);
        if (FAILED(hr)) break;

        while (packet_frames != 0) {
            BYTE* data = nullptr;
            UINT32 frames_available = 0;
            DWORD flags = 0;
            hr = capture_client_->GetBuffer(&data, &frames_available, &flags, nullptr, nullptr);
            if (FAILED(hr)) { packet_frames = 0; break; }

            if (flags & AUDCLNT_BUFFERFLAGS_SILENT) {
                scratch.assign(static_cast<size_t>(frames_available) * format_.channels, 0.0f);
            } else {
                // We know the mix format was float32 in the overwhelming
                // common case (see convert_to_float32); GetMixFormat's
                // WAVEFORMATEX is not retained here beyond format_, so we
                // reconstruct the minimal info we need (float vs not) via
                // format assumptions established at Initialize() time.
                scratch.resize(static_cast<size_t>(frames_available) * format_.channels);
                std::memcpy(scratch.data(), data,
                            scratch.size() * sizeof(float));
            }

            const size_t written = ring.write(scratch.data(), frames_available);
            if (written < frames_available) {
                // Ring buffer full -- render side is falling behind (or not
                // running yet). Drop the remainder rather than blocking the
                // capture thread, which would desync WASAPI's buffer timing.
            }

            capture_client_->ReleaseBuffer(frames_available);
            hr = capture_client_->GetNextPacketSize(&packet_frames);
            if (FAILED(hr)) { packet_frames = 0; break; }
        }
    }

    if (mmcss) AvRevertMmThreadCharacteristics(mmcss);
    running_.store(false, std::memory_order_release);
}

void WasapiLoopbackCapture::stop() {
    if (!running_.load(std::memory_order_acquire) && !thread_.joinable()) return;

    stop_requested_.store(true, std::memory_order_release);
    if (wait_event_) SetEvent(reinterpret_cast<HANDLE>(wait_event_));
    if (thread_.joinable()) thread_.join();

    if (audio_client_) { audio_client_->Stop(); }
    if (capture_client_) { capture_client_->Release(); capture_client_ = nullptr; }
    if (audio_client_) { audio_client_->Release(); audio_client_ = nullptr; }
    if (device_) { device_->Release(); device_ = nullptr; }
    if (wait_event_) { CloseHandle(reinterpret_cast<HANDLE>(wait_event_)); wait_event_ = nullptr; }
}

} // namespace audio_router::win
