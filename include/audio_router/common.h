#pragma once
// Shared types used by both the WASAPI and Core Audio backends so the
// ring buffer / resampler code can stay platform-agnostic.

#include <cstdint>
#include <cstddef>
#include <string>
#include <stdexcept>

namespace audio_router {

// Minimal description of an interleaved PCM float32 stream.
// Both backends convert their native format (WASAPI's WAVEFORMATEX,
// Core Audio's AudioStreamBasicDescription) to/from this on the boundary,
// so the ring buffer and resampler only ever see one format.
struct AudioFormat {
    uint32_t sample_rate = 48000;
    uint16_t channels = 2;

    bool operator==(const AudioFormat& other) const {
        return sample_rate == other.sample_rate && channels == other.channels;
    }
    bool operator!=(const AudioFormat& other) const { return !(*this == other); }
};

struct DeviceInfo {
    std::string id;           // platform-native device id (GUID string / CFString UID)
    std::string name;         // human-readable display name, used for --to matching
    bool is_default = false;
};

class AudioRouterError : public std::runtime_error {
public:
    explicit AudioRouterError(const std::string& what) : std::runtime_error(what) {}
};

// Thrown when a platform API call returns a hard failure (HRESULT / OSStatus).
class PlatformApiError : public AudioRouterError {
public:
    PlatformApiError(const std::string& api, long code)
        : AudioRouterError(api + " failed with code " + std::to_string(code)),
          api_(api), code_(code) {}
    const std::string& api() const { return api_; }
    long code() const { return code_; }
private:
    std::string api_;
    long code_;
};

} // namespace audio_router
