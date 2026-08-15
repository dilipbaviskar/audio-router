#pragma once
// macOS system-audio capture via the Core Audio Process Tap API
// (macOS 14.4+): AudioHardwareCreateProcessTap + an aggregate device
// wrapping it, which exposes system output as a normal input-capable
// AudioDeviceIOProc without needing a kernel/HAL driver.
//
// Reference: CATapDescription / AudioHardwareCreateProcessTap in
// <CoreAudio/CATapDescription.h> and <CoreAudio/AudioHardware.h>.

#include "audio_router/common.h"
#include "audio_router/ring_buffer.h"
#include <AudioToolbox/AudioToolbox.h>
#include <CoreAudio/CoreAudio.h>
#include <atomic>
#include <string>

namespace audio_router::mac {

class CoreAudioTapCapture {
public:
    CoreAudioTapCapture();
    ~CoreAudioTapCapture();

    // Creates a system-wide process tap (captures the mix of everything
    // playing through the current default output device), wraps it in a
    // private aggregate device, and starts pulling frames into `ring` via
    // an AudioDeviceIOProc. Throws PlatformApiError on failure (including
    // if the user declines the system-audio-recording permission prompt).
    void start(RingBuffer& ring);
    void stop();

    AudioFormat format() const { return format_; }
    bool running() const { return running_.load(std::memory_order_acquire); }

private:
    static OSStatus io_proc(AudioObjectID device,
                             const AudioTimeStamp* now,
                             const AudioBufferList* input_data,
                             const AudioTimeStamp* input_time,
                             AudioBufferList* output_data,
                             const AudioTimeStamp* output_time,
                             void* client_data);

    AudioObjectID tap_id_ = kAudioObjectUnknown;
    AudioObjectID aggregate_device_id_ = kAudioObjectUnknown;
    AudioDeviceIOProcID io_proc_id_ = nullptr;
    CFStringRef tap_uid_ = nullptr;

    AudioFormat format_;
    RingBuffer* ring_ = nullptr; // non-owning, valid only while running
    std::atomic<bool> running_{false};
};

} // namespace audio_router::mac
