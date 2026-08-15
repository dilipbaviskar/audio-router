#pragma once
// WASAPI render into an arbitrary output endpoint, selected by matching a
// user-supplied substring against device friendly names (e.g. "CABLE Input").
// This is how captured system audio actually reaches the virtual cable.

#include "audio_router/common.h"
#include "audio_router/ring_buffer.h"
#include <atomic>
#include <thread>
#include <string>
#include <vector>

struct IMMDevice;
struct IAudioClient;
struct IAudioRenderClient;

namespace audio_router::win {

// Enumerates all active render endpoints. Used both for `--list-devices`
// and to resolve the `--to` name into a device to open.
std::vector<DeviceInfo> enumerate_render_devices();

class WasapiRenderer {
public:
    WasapiRenderer();
    ~WasapiRenderer();

    // Opens the render endpoint whose name contains `device_name_substring`
    // (case-insensitive) and starts a render thread that pulls resampled
    // frames from `ring` (already in this endpoint's format -- resampling
    // happens in the router, not here) and writes silence on underrun.
    void start(const std::string& device_name_substring, RingBuffer& ring);
    void stop();

    AudioFormat format() const { return format_; }
    bool running() const { return running_.load(std::memory_order_acquire); }

private:
    void render_thread_proc(RingBuffer& ring);

    IMMDevice* device_ = nullptr;
    IAudioClient* audio_client_ = nullptr;
    IAudioRenderClient* render_client_ = nullptr;
    void* wait_event_ = nullptr;

    AudioFormat format_;
    uint32_t buffer_frame_count_ = 0;
    std::thread thread_;
    std::atomic<bool> running_{false};
    std::atomic<bool> stop_requested_{false};
};

} // namespace audio_router::win
