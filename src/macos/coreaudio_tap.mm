#include "coreaudio_tap.h"

#include <CoreAudio/CATapDescription.h>
#include <vector>
#include <cstring>

namespace audio_router::mac {

namespace {

void throw_if_err(OSStatus status, const char* api) {
    if (status != noErr) throw PlatformApiError(api, status);
}

// Reads a device's stream format (used both for the tap's aggregate
// device and for the eventual output device) into our simplified type.
AudioFormat read_device_format(AudioObjectID device_id, AudioObjectPropertyScope scope) {
    AudioStreamBasicDescription asbd{};
    UInt32 size = sizeof(asbd);
    AudioObjectPropertyAddress addr{
        kAudioDevicePropertyStreamFormat, scope, kAudioObjectPropertyElementMain};
    throw_if_err(AudioObjectGetPropertyData(device_id, &addr, 0, nullptr, &size, &asbd),
                 "AudioObjectGetPropertyData(StreamFormat)");
    AudioFormat fmt;
    fmt.sample_rate = static_cast<uint32_t>(asbd.mSampleRate);
    fmt.channels = static_cast<uint16_t>(asbd.mChannelsPerFrame);
    return fmt;
}

} // namespace

CoreAudioTapCapture::CoreAudioTapCapture() = default;
CoreAudioTapCapture::~CoreAudioTapCapture() { stop(); }

void CoreAudioTapCapture::start(RingBuffer& ring) {
    if (running()) return;
    ring_ = &ring;

    // 1. Describe a system-wide tap: capture everything mixed to the
    //    default output device (as opposed to a single process's audio).
    //    CATapDescription's designated initializer for "capture everything"
    //    takes no process list -- an empty/omitted process array taps the
    //    system mix rather than one app.
    CATapDescription* description =
        [[CATapDescription alloc] initStereoMixdownOfProcesses:@[]];
    description.name = @"audio-router-system-tap";
    description.muteBehavior = CATapUnmuted; // don't silence system audio while tapping it
    description.privateTap = YES;             // not visible as a selectable device to other apps

    AudioObjectID tap_id = kAudioObjectUnknown;
    OSStatus status = AudioHardwareCreateProcessTap(description, &tap_id);
    // NOTE: on first call this triggers the system's audio-capture
    // permission prompt (TCC). If the user denies it, this call fails.
    throw_if_err(status, "AudioHardwareCreateProcessTap");
    tap_id_ = tap_id;

    CFStringRef tap_uid = static_cast<CFStringRef>(CFRetain(description.UUID.UUIDString));
    tap_uid_ = tap_uid;

    // 2. Wrap the tap in a private aggregate device so we get a normal
    //    AudioDeviceIOProc interface to pull frames from, at a known
    //    stream format we can read back below.
    CFMutableDictionaryRef agg_desc = CFDictionaryCreateMutable(
        kCFAllocatorDefault, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFDictionarySetValue(agg_desc, CFSTR(kAudioAggregateDeviceNameKey), CFSTR("audio-router-agg"));
    CFDictionarySetValue(agg_desc, CFSTR(kAudioAggregateDeviceUIDKey), CFSTR("com.audio-router.agg"));
    CFDictionarySetValue(agg_desc, CFSTR(kAudioAggregateDeviceIsPrivateKey), kCFBooleanTrue);

    CFMutableArrayRef tap_list = CFArrayCreateMutable(kCFAllocatorDefault, 1, &kCFTypeArrayCallBacks);
    CFMutableDictionaryRef tap_entry = CFDictionaryCreateMutable(
        kCFAllocatorDefault, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFDictionarySetValue(tap_entry, CFSTR(kAudioSubTapUIDKey), tap_uid_);
    CFArrayAppendValue(tap_list, tap_entry);
    CFDictionarySetValue(agg_desc, CFSTR(kAudioAggregateDeviceTapListKey), tap_list);
    CFDictionarySetValue(agg_desc, CFSTR(kAudioAggregateDeviceTapAutoStartKey), kCFBooleanTrue);

    AudioObjectID agg_id = kAudioObjectUnknown;
    status = AudioHardwareCreateAggregateDevice(agg_desc, &agg_id);
    CFRelease(tap_entry);
    CFRelease(tap_list);
    CFRelease(agg_desc);
    throw_if_err(status, "AudioHardwareCreateAggregateDevice");
    aggregate_device_id_ = agg_id;

    // 3. Read back the format the aggregate/tap actually negotiated so we
    //    size our ring-buffer conversions correctly.
    format_ = read_device_format(aggregate_device_id_, kAudioObjectPropertyScopeInput);

    // 4. Register an IOProc that copies each callback's input buffer into
    //    our lock-free ring buffer, and start the device.
    status = AudioDeviceCreateIOProcID(aggregate_device_id_, &CoreAudioTapCapture::io_proc,
                                        this, &io_proc_id_);
    throw_if_err(status, "AudioDeviceCreateIOProcID");

    status = AudioDeviceStart(aggregate_device_id_, io_proc_id_);
    throw_if_err(status, "AudioDeviceStart");

    running_.store(true, std::memory_order_release);
}

OSStatus CoreAudioTapCapture::io_proc(AudioObjectID /*device*/,
                                      const AudioTimeStamp* /*now*/,
                                      const AudioBufferList* input_data,
                                      const AudioTimeStamp* /*input_time*/,
                                      AudioBufferList* /*output_data*/,
                                      const AudioTimeStamp* /*output_time*/,
                                      void* client_data) {
    auto* self = static_cast<CoreAudioTapCapture*>(client_data);
    if (!self->ring_ || input_data == nullptr || input_data->mNumberBuffers == 0) return noErr;

    // Aggregate/tap devices typically hand back a single interleaved
    // float32 buffer here; if the device happens to be non-interleaved
    // (multiple mono buffers) we interleave defensively before pushing
    // into the ring buffer, which always expects interleaved frames.
    const AudioBuffer& buf = input_data->mBuffers[0];
    const uint16_t channels = self->format_.channels;
    const size_t frames = channels > 0
        ? buf.mDataByteSize / (sizeof(float) * channels)
        : 0;
    if (frames == 0) return noErr;

    if (input_data->mNumberBuffers == 1) {
        self->ring_->write(static_cast<const float*>(buf.mData), frames);
        return noErr;
    }

    // Non-interleaved fallback: buffers[c] holds mono data for channel c.
    thread_local std::vector<float> interleaved;
    interleaved.resize(frames * channels);
    for (UInt32 c = 0; c < input_data->mNumberBuffers && c < channels; ++c) {
        const float* src = static_cast<const float*>(input_data->mBuffers[c].mData);
        for (size_t i = 0; i < frames; ++i) interleaved[i * channels + c] = src[i];
    }
    self->ring_->write(interleaved.data(), frames);
    return noErr;
}

void CoreAudioTapCapture::stop() {
    if (!running_.exchange(false, std::memory_order_acq_rel)) return;

    if (aggregate_device_id_ != kAudioObjectUnknown && io_proc_id_) {
        AudioDeviceStop(aggregate_device_id_, io_proc_id_);
        AudioDeviceDestroyIOProcID(aggregate_device_id_, io_proc_id_);
        io_proc_id_ = nullptr;
    }
    if (aggregate_device_id_ != kAudioObjectUnknown) {
        AudioHardwareDestroyAggregateDevice(aggregate_device_id_);
        aggregate_device_id_ = kAudioObjectUnknown;
    }
    if (tap_id_ != kAudioObjectUnknown) {
        AudioHardwareDestroyProcessTap(tap_id_);
        tap_id_ = kAudioObjectUnknown;
    }
    if (tap_uid_) { CFRelease(tap_uid_); tap_uid_ = nullptr; }
    ring_ = nullptr;
}

} // namespace audio_router::mac
