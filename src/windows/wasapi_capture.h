#pragma once
// WASAPI loopback capture of the default render (output) endpoint.
// See: https://learn.microsoft.com/windows/win32/coreaudio/loopback-recording

#include "audio_router/common.h"
#include "audio_router/ring_buffer.h"
#include <atomic>
#include <thread>
#include <functional>
#include <memory>

struct IMMDevice;
struct IAudioClient;
struct IAudioCaptureClient;

namespace audio_router::win {

// Called on default-device-change notifications so the router can restart
// capture on the new default endpoint transparently.
using DefaultDeviceChangedCallback = std::function<void()>;

class WasapiLoopbackCapture {
public:
    WasapiLoopbackCapture();
    ~WasapiLoopbackCapture();

    // Opens the current default render endpoint in loopback mode and
    // starts a dedicated capture thread that pushes frames into `ring`.
    // Throws PlatformApiError on failure.
    void start(RingBuffer& ring);
    void stop();

    // Format actually negotiated with the endpoint (its shared-mode mix
    // format) -- callers use this to size the resampler correctly.
    AudioFormat format() const { return format_; }

    bool running() const { return running_.load(std::memory_order_acquire); }

private:
    void capture_thread_proc(RingBuffer& ring);

    IMMDevice* device_ = nullptr;
    IAudioClient* audio_client_ = nullptr;
    IAudioCaptureClient* capture_client_ = nullptr;
    void* wait_event_ = nullptr; // HANDLE, opaque to avoid pulling <windows.h> into the header

    AudioFormat format_;
    std::thread thread_;
    std::atomic<bool> running_{false};
    std::atomic<bool> stop_requested_{false};
};

} // namespace audio_router::win
