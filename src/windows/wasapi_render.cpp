#include "wasapi_render.h"

#include <windows.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <avrt.h>
#include <functiondiscoverykeys_devpkey.h>
#include <algorithm>
#include <cctype>
#include <cstring>

namespace audio_router::win {

namespace {

void throw_if_failed(HRESULT hr, const char* api) {
    if (FAILED(hr)) throw PlatformApiError(api, hr);
}

std::string to_lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                    [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

std::string wide_to_utf8(const wchar_t* w) {
    if (!w) return {};
    int len = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    if (len <= 0) return {};
    std::string out(static_cast<size_t>(len) - 1, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, -1, out.data(), len, nullptr, nullptr);
    return out;
}

std::wstring guid_to_wstring(LPWSTR id) { return std::wstring(id); }

} // namespace

std::vector<DeviceInfo> enumerate_render_devices() {
    std::vector<DeviceInfo> result;

    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(hr) && hr != RPC_E_CHANGED_MODE) throw_if_failed(hr, "CoInitializeEx");

    IMMDeviceEnumerator* enumerator = nullptr;
    throw_if_failed(
        CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                          __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(&enumerator)),
        "CoCreateInstance(MMDeviceEnumerator)");

    IMMDevice* default_device = nullptr;
    enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &default_device);
    std::wstring default_id;
    if (default_device) {
        LPWSTR id = nullptr;
        if (SUCCEEDED(default_device->GetId(&id))) {
            default_id = id;
            CoTaskMemFree(id);
        }
        default_device->Release();
    }

    IMMDeviceCollection* collection = nullptr;
    throw_if_failed(
        enumerator->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &collection),
        "EnumAudioEndpoints");

    UINT count = 0;
    collection->GetCount(&count);
    for (UINT i = 0; i < count; ++i) {
        IMMDevice* dev = nullptr;
        if (FAILED(collection->Item(i, &dev))) continue;

        DeviceInfo info;
        LPWSTR id = nullptr;
        if (SUCCEEDED(dev->GetId(&id))) {
            info.id = wide_to_utf8(id);
            info.is_default = (default_id == std::wstring(id));
            CoTaskMemFree(id);
        }

        IPropertyStore* props = nullptr;
        if (SUCCEEDED(dev->OpenPropertyStore(STGM_READ, &props))) {
            PROPVARIANT var;
            PropVariantInit(&var);
            if (SUCCEEDED(props->GetValue(PKEY_Device_FriendlyName, &var))) {
                info.name = wide_to_utf8(var.pwszVal);
                PropVariantClear(&var);
            }
            props->Release();
        }

        dev->Release();
        result.push_back(std::move(info));
    }

    collection->Release();
    enumerator->Release();
    return result;
}

WasapiRenderer::WasapiRenderer() = default;
WasapiRenderer::~WasapiRenderer() { stop(); }

void WasapiRenderer::start(const std::string& device_name_substring, RingBuffer& ring) {
    if (running()) return;

    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(hr) && hr != RPC_E_CHANGED_MODE) throw_if_failed(hr, "CoInitializeEx");

    IMMDeviceEnumerator* enumerator = nullptr;
    throw_if_failed(
        CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                          __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(&enumerator)),
        "CoCreateInstance(MMDeviceEnumerator)");

    IMMDeviceCollection* collection = nullptr;
    throw_if_failed(
        enumerator->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &collection),
        "EnumAudioEndpoints");

    const std::string needle = to_lower(device_name_substring);
    UINT count = 0;
    collection->GetCount(&count);

    for (UINT i = 0; i < count && !device_; ++i) {
        IMMDevice* dev = nullptr;
        if (FAILED(collection->Item(i, &dev))) continue;

        IPropertyStore* props = nullptr;
        std::string name;
        if (SUCCEEDED(dev->OpenPropertyStore(STGM_READ, &props))) {
            PROPVARIANT var;
            PropVariantInit(&var);
            if (SUCCEEDED(props->GetValue(PKEY_Device_FriendlyName, &var))) {
                name = wide_to_utf8(var.pwszVal);
                PropVariantClear(&var);
            }
            props->Release();
        }

        if (to_lower(name).find(needle) != std::string::npos) {
            device_ = dev; // keep this reference
        } else {
            dev->Release();
        }
    }
    collection->Release();
    enumerator->Release();

    if (!device_) {
        throw AudioRouterError(
            "No render device found matching \"" + device_name_substring + "\". "
            "Run with --list-devices to see available endpoints (e.g. install "
            "VB-CABLE / BlackHole first).");
    }

    throw_if_failed(
        device_->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                           reinterpret_cast<void**>(&audio_client_)),
        "IMMDevice::Activate(IAudioClient)");

    WAVEFORMATEX* mix_format = nullptr;
    throw_if_failed(audio_client_->GetMixFormat(&mix_format), "GetMixFormat");
    format_.sample_rate = mix_format->nSamplesPerSec;
    format_.channels = mix_format->nChannels;

    constexpr REFERENCE_TIME buffer_duration = 200 * 10000; // 200ms
    HRESULT ihr = audio_client_->Initialize(
        AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
        buffer_duration, 0, mix_format, nullptr);
    CoTaskMemFree(mix_format);
    throw_if_failed(ihr, "IAudioClient::Initialize(render)");

    throw_if_failed(audio_client_->GetBufferSize(&buffer_frame_count_), "GetBufferSize");

    wait_event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!wait_event_) throw PlatformApiError("CreateEventW", static_cast<long>(GetLastError()));
    throw_if_failed(audio_client_->SetEventHandle(reinterpret_cast<HANDLE>(wait_event_)),
                     "SetEventHandle");

    throw_if_failed(
        audio_client_->GetService(__uuidof(IAudioRenderClient),
                                   reinterpret_cast<void**>(&render_client_)),
        "GetService(IAudioRenderClient)");

    // Pre-fill one full buffer of silence before Start() so the very first
    // event doesn't race an empty ring buffer.
    BYTE* data = nullptr;
    if (SUCCEEDED(render_client_->GetBuffer(buffer_frame_count_, &data))) {
        render_client_->ReleaseBuffer(buffer_frame_count_, AUDCLNT_BUFFERFLAGS_SILENT);
    }

    throw_if_failed(audio_client_->Start(), "IAudioClient::Start(render)");

    stop_requested_.store(false, std::memory_order_release);
    running_.store(true, std::memory_order_release);
    thread_ = std::thread([this, &ring] { render_thread_proc(ring); });
}

void WasapiRenderer::render_thread_proc(RingBuffer& ring) {
    DWORD task_index = 0;
    HANDLE mmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &task_index);

    std::vector<float> scratch;

    while (!stop_requested_.load(std::memory_order_acquire)) {
        DWORD wait_result = WaitForSingleObject(reinterpret_cast<HANDLE>(wait_event_), 500);
        if (wait_result != WAIT_OBJECT_0) continue;

        UINT32 padding = 0;
        if (FAILED(audio_client_->GetCurrentPadding(&padding))) continue;
        const UINT32 frames_to_write = buffer_frame_count_ - padding;
        if (frames_to_write == 0) continue;

        BYTE* data = nullptr;
        if (FAILED(render_client_->GetBuffer(frames_to_write, &data))) continue;

        scratch.resize(static_cast<size_t>(frames_to_write) * format_.channels);
        const size_t got = ring.read(scratch.data(), frames_to_write);

        if (got < frames_to_write) {
            // Underrun: capture side isn't keeping up (or default device
            // just changed and hasn't reconnected yet). Zero-fill the rest
            // so we output silence instead of stale/garbage samples.
            std::fill(scratch.begin() + got * format_.channels, scratch.end(), 0.0f);
        }

        std::memcpy(data, scratch.data(), scratch.size() * sizeof(float));
        render_client_->ReleaseBuffer(frames_to_write, 0);
    }

    if (mmcss) AvRevertMmThreadCharacteristics(mmcss);
    running_.store(false, std::memory_order_release);
}

void WasapiRenderer::stop() {
    if (!running_.load(std::memory_order_acquire) && !thread_.joinable()) return;

    stop_requested_.store(true, std::memory_order_release);
    if (wait_event_) SetEvent(reinterpret_cast<HANDLE>(wait_event_));
    if (thread_.joinable()) thread_.join();

    if (audio_client_) audio_client_->Stop();
    if (render_client_) { render_client_->Release(); render_client_ = nullptr; }
    if (audio_client_) { audio_client_->Release(); audio_client_ = nullptr; }
    if (device_) { device_->Release(); device_ = nullptr; }
    if (wait_event_) { CloseHandle(reinterpret_cast<HANDLE>(wait_event_)); wait_event_ = nullptr; }
}

} // namespace audio_router::win
