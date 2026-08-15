#pragma once
// Renders captured audio into a chosen output device (e.g. "BlackHole 2ch")
// using a kAudioUnitSubType_HALOutput AudioUnit bound to that device's ID.

#include "audio_router/common.h"
#include "audio_router/ring_buffer.h"
#include <AudioUnit/AudioUnit.h>
#include <AudioToolbox/AudioToolbox.h>
#include <atomic>
#include <string>
#include <vector>

namespace audio_router::mac {

std::vector<DeviceInfo> enumerate_output_devices();

class CoreAudioRenderer {
public:
    CoreAudioRenderer();
    ~CoreAudioRenderer();

    // Finds an output-capable device whose name contains
    // `device_name_substring` (case-insensitive), configures a HAL-output
    // AudioUnit bound to it, and starts pulling frames from `ring`.
    void start(const std::string& device_name_substring, RingBuffer& ring);
    void stop();

    AudioFormat format() const { return format_; }
    bool running() const { return running_.load(std::memory_order_acquire); }

private:
    static OSStatus render_callback(void* in_ref_con,
                                     AudioUnitRenderActionFlags* flags,
                                     const AudioTimeStamp* timestamp,
                                     UInt32 bus_number,
                                     UInt32 num_frames,
                                     AudioBufferList* io_data);

    AudioUnit output_unit_ = nullptr;
    AudioFormat format_;
    RingBuffer* ring_ = nullptr;
    std::atomic<bool> running_{false};
};

} // namespace audio_router::mac
