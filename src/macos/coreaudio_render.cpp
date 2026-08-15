#include "coreaudio_render.h"

#include <CoreAudio/CoreAudio.h>
#include <algorithm>
#include <cctype>
#include <cstring>

namespace audio_router::mac {

namespace {

void throw_if_err(OSStatus status, const char* api) {
    if (status != noErr) throw PlatformApiError(api, status);
}

std::string to_lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                    [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

std::string cfstring_to_utf8(CFStringRef s) {
    if (!s) return {};
    CFIndex len = CFStringGetLength(s);
    CFIndex max_size = CFStringGetMaximumSizeForEncoding(len, kCFStringEncodingUTF8) + 1;
    std::string out(static_cast<size_t>(max_size), '\0');
    CFStringGetCString(s, out.data(), max_size, kCFStringEncodingUTF8);
    out.resize(std::strlen(out.c_str()));
    return out;
}

std::string device_name(AudioObjectID device_id) {
    CFStringRef name = nullptr;
    UInt32 size = sizeof(name);
    AudioObjectPropertyAddress addr{
        kAudioObjectPropertyName, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
    if (AudioObjectGetPropertyData(device_id, &addr, 0, nullptr, &size, &name) != noErr || !name)
        return {};
    std::string result = cfstring_to_utf8(name);
    CFRelease(name);
    return result;
}

bool device_has_output_streams(AudioObjectID device_id) {
    AudioObjectPropertyAddress addr{
        kAudioDevicePropertyStreams, kAudioObjectPropertyScopeOutput, kAudioObjectPropertyElementMain};
    UInt32 size = 0;
    if (AudioObjectGetPropertyDataSize(device_id, &addr, 0, nullptr, &size) != noErr) return false;
    return size > 0;
}

std::vector<AudioObjectID> all_device_ids() {
    AudioObjectPropertyAddress addr{
        kAudioHardwarePropertyDevices, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
    UInt32 size = 0;
    throw_if_err(AudioObjectGetPropertyDataSize(kAudioObjectSystemObject, &addr, 0, nullptr, &size),
                 "AudioObjectGetPropertyDataSize(Devices)");
    std::vector<AudioObjectID> ids(size / sizeof(AudioObjectID));
    throw_if_err(AudioObjectGetPropertyData(kAudioObjectSystemObject, &addr, 0, nullptr, &size, ids.data()),
                 "AudioObjectGetPropertyData(Devices)");
    return ids;
}

} // namespace

std::vector<DeviceInfo> enumerate_output_devices() {
    std::vector<DeviceInfo> result;

    AudioObjectID default_id = kAudioObjectUnknown;
    UInt32 dsize = sizeof(default_id);
    AudioObjectPropertyAddress default_addr{
        kAudioHardwarePropertyDefaultOutputDevice, kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain};
    AudioObjectGetPropertyData(kAudioObjectSystemObject, &default_addr, 0, nullptr, &dsize, &default_id);

    for (AudioObjectID id : all_device_ids()) {
        if (!device_has_output_streams(id)) continue;
        DeviceInfo info;
        info.id = std::to_string(id);
        info.name = device_name(id);
        info.is_default = (id == default_id);
        result.push_back(std::move(info));
    }
    return result;
}

CoreAudioRenderer::CoreAudioRenderer() = default;
CoreAudioRenderer::~CoreAudioRenderer() { stop(); }

void CoreAudioRenderer::start(const std::string& device_name_substring, RingBuffer& ring) {
    if (running()) return;
    ring_ = &ring;

    const std::string needle = to_lower(device_name_substring);
    AudioObjectID target_id = kAudioObjectUnknown;
    for (AudioObjectID id : all_device_ids()) {
        if (!device_has_output_streams(id)) continue;
        if (to_lower(device_name(id)).find(needle) != std::string::npos) {
            target_id = id;
            break;
        }
    }
    if (target_id == kAudioObjectUnknown) {
        throw AudioRouterError(
            "No output device found matching \"" + device_name_substring + "\". "
            "Run with --list-devices to see available endpoints (e.g. install BlackHole first).");
    }

    // Build a HAL-output AudioUnit -- the standard way to render directly
    // into a specific Core Audio device by ID rather than "the system
    // default output".
    AudioComponentDescription desc{};
    desc.componentType = kAudioUnitType_Output;
    desc.componentSubType = kAudioUnitSubType_HALOutput;
    desc.componentManufacturer = kAudioUnitManufacturer_Apple;

    AudioComponent comp = AudioComponentFindNext(nullptr, &desc);
    if (!comp) throw AudioRouterError("AudioComponentFindNext found no HALOutput component");
    throw_if_err(AudioComponentInstanceNew(comp, &output_unit_), "AudioComponentInstanceNew");

    // Output units default to element 0 = output scope, but we're using
    // them for actual device output (not app output), so enable output
    // bus and set the device.
    UInt32 enable_io = 1;
    throw_if_err(AudioUnitSetProperty(output_unit_, kAudioOutputUnitProperty_EnableIO,
                                       kAudioUnitScope_Output, 0, &enable_io, sizeof(enable_io)),
                 "AudioUnitSetProperty(EnableIO output)");

    throw_if_err(AudioUnitSetProperty(output_unit_, kAudioOutputUnitProperty_CurrentDevice,
                                       kAudioUnitScope_Global, 0, &target_id, sizeof(target_id)),
                 "AudioUnitSetProperty(CurrentDevice)");

    // Read the device's native format so we know what to feed it, then
    // set our render callback's stream format to match (client side of a
    // HAL output unit; the unit does its own internal conversion if we
    // instead wanted to feed a different format, but matching avoids an
    // extra implicit resample).
    AudioStreamBasicDescription asbd{};
    UInt32 asbd_size = sizeof(asbd);
    throw_if_err(AudioUnitGetProperty(output_unit_, kAudioUnitProperty_StreamFormat,
                                       kAudioUnitScope_Output, 0, &asbd, &asbd_size),
                 "AudioUnitGetProperty(StreamFormat)");

    format_.sample_rate = static_cast<uint32_t>(asbd.mSampleRate);
    format_.channels = static_cast<uint16_t>(asbd.mChannelsPerFrame);

    AudioStreamBasicDescription client_asbd{};
    client_asbd.mSampleRate = asbd.mSampleRate;
    client_asbd.mFormatID = kAudioFormatLinearPCM;
    client_asbd.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked;
    client_asbd.mChannelsPerFrame = format_.channels;
    client_asbd.mBitsPerChannel = 32;
    client_asbd.mBytesPerFrame = sizeof(float) * format_.channels;
    client_asbd.mFramesPerPacket = 1;
    client_asbd.mBytesPerPacket = client_asbd.mBytesPerFrame;

    throw_if_err(AudioUnitSetProperty(output_unit_, kAudioUnitProperty_StreamFormat,
                                       kAudioUnitScope_Input, 0, &client_asbd, sizeof(client_asbd)),
                 "AudioUnitSetProperty(StreamFormat input)");

    AURenderCallbackStruct cb{};
    cb.inputProc = &CoreAudioRenderer::render_callback;
    cb.inputProcRefCon = this;
    throw_if_err(AudioUnitSetProperty(output_unit_, kAudioUnitProperty_SetRenderCallback,
                                       kAudioUnitScope_Input, 0, &cb, sizeof(cb)),
                 "AudioUnitSetProperty(SetRenderCallback)");

    throw_if_err(AudioUnitInitialize(output_unit_), "AudioUnitInitialize");
    throw_if_err(AudioOutputUnitStart(output_unit_), "AudioOutputUnitStart");

    running_.store(true, std::memory_order_release);
}

OSStatus CoreAudioRenderer::render_callback(void* in_ref_con,
                                             AudioUnitRenderActionFlags* /*flags*/,
                                             const AudioTimeStamp* /*timestamp*/,
                                             UInt32 /*bus_number*/,
                                             UInt32 num_frames,
                                             AudioBufferList* io_data) {
    auto* self = static_cast<CoreAudioRenderer*>(in_ref_con);
    if (!io_data || io_data->mNumberBuffers == 0 || !self->ring_) return noErr;

    AudioBuffer& buf = io_data->mBuffers[0];
    float* out = static_cast<float*>(buf.mData);
    const uint16_t channels = self->format_.channels;

    const size_t got = self->ring_->read(out, num_frames);
    if (got < num_frames) {
        // Underrun -- capture side hasn't produced enough yet; pad with
        // silence so the virtual cable never gets stale/garbage samples.
        std::memset(out + got * channels, 0, (num_frames - got) * channels * sizeof(float));
    }
    return noErr;
}

void CoreAudioRenderer::stop() {
    if (!running_.exchange(false, std::memory_order_acq_rel)) return;
    if (output_unit_) {
        AudioOutputUnitStop(output_unit_);
        AudioUnitUninitialize(output_unit_);
        AudioComponentInstanceDispose(output_unit_);
        output_unit_ = nullptr;
    }
    ring_ = nullptr;
}

} // namespace audio_router::mac
