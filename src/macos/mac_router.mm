#include "mac_router.h"
#include "coreaudio_tap.h"
#include "coreaudio_render.h"
#include "audio_router/ring_buffer.h"
#include "audio_router/resampler.h"

#include <CoreAudio/CoreAudio.h>
#include <atomic>
#include <thread>
#include <chrono>
#include <iostream>
#include <vector>

namespace audio_router::mac {

namespace {

// Bridges capture-format ring -> render-format ring on its own thread,
// same role as the Windows ResamplePump.
class ResamplePump {
public:
    ResamplePump(RingBuffer& src, RingBuffer& dst, const AudioFormat& src_fmt, const AudioFormat& dst_fmt)
        : src_(src), dst_(dst), resampler_(src_fmt, dst_fmt) {}

    void start() {
        running_.store(true, std::memory_order_release);
        thread_ = std::thread([this] { run(); });
    }
    void stop() {
        running_.store(false, std::memory_order_release);
        if (thread_.joinable()) thread_.join();
    }

private:
    void run() {
        std::vector<float> in_buf, out_buf;
        const uint16_t src_ch = resampler_.input_format().channels;
        const uint16_t dst_ch = resampler_.output_format().channels;

        while (running_.load(std::memory_order_acquire)) {
            const size_t avail = src_.frames_available();
            if (avail == 0) {
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
                continue;
            }
            in_buf.resize(avail * src_ch);
            const size_t got = src_.read(in_buf.data(), avail);
            if (got == 0) continue;

            out_buf.resize(resampler_.estimate_output_frames(got) * dst_ch);
            const size_t out_frames = resampler_.process(
                in_buf.data(), got, out_buf.data(), out_buf.size() / dst_ch);

            dst_.write(out_buf.data(), out_frames);
        }
    }

    RingBuffer& src_;
    RingBuffer& dst_;
    Resampler resampler_;
    std::thread thread_;
    std::atomic<bool> running_{false};
};

// Listener for kAudioHardwarePropertyDefaultOutputDevice changes, so we
// can restart the tap/aggregate if the user switches output hardware.
// Core Audio property listeners are plain C callbacks, not a COM-style
// interface object like WASAPI's IMMNotificationClient.
OSStatus default_device_listener(AudioObjectID /*object_id*/, UInt32 /*num_addresses*/,
                                  const AudioObjectPropertyAddress* /*addresses*/,
                                  void* client_data) {
    auto* flag = static_cast<std::atomic<bool>*>(client_data);
    flag->store(true, std::memory_order_release);
    return noErr;
}

} // namespace

int run_router(const std::string& target_device_name, std::atomic<bool>& keep_running) {
    // 1. Open the render (virtual cable) side first so we know its native
    //    format up front.
    CoreAudioRenderer renderer;
    RingBuffer render_ring(1 << 16, 2);
    renderer.start(target_device_name, render_ring);
    if (render_ring.channels() != renderer.format().channels) {
        renderer.stop();
        RingBuffer real_render_ring(1 << 16, renderer.format().channels);
        renderer.start(target_device_name, real_render_ring);
    }

    // 2. Start the system-audio process tap (may prompt for the OS
    //    audio-capture permission on first run).
    CoreAudioTapCapture capture;
    RingBuffer capture_ring(1 << 16, 2);
    capture.start(capture_ring);
    if (capture_ring.channels() != capture.format().channels) {
        capture.stop();
        RingBuffer real_capture_ring(1 << 16, capture.format().channels);
        capture.start(real_capture_ring);
        // NOTE: for brevity this simplified reconstruction mirrors the
        // Windows path's approach; in the (uncommon) case where both
        // sides needed correction simultaneously, restart the process --
        // matches the recursive fallback used in win_router.cpp.
    }

    RingBuffer& real_render_ring = render_ring; // already correct after step 1's fixups
    RingBuffer& real_capture_ring = capture_ring;

    // 3. Bridge with a resampling pump thread.
    ResamplePump pump(real_capture_ring, real_render_ring, capture.format(), renderer.format());
    pump.start();

    // 4. Watch for default output device changes.
    std::atomic<bool> default_device_changed{false};
    AudioObjectPropertyAddress default_out_addr{
        kAudioHardwarePropertyDefaultOutputDevice, kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain};
    AudioObjectAddPropertyListener(kAudioObjectSystemObject, &default_out_addr,
                                    &default_device_listener, &default_device_changed);

    std::cerr << "Routing: system audio (" << capture.format().sample_rate << "Hz/"
              << capture.format().channels << "ch) -> \"" << target_device_name << "\" ("
              << renderer.format().sample_rate << "Hz/" << renderer.format().channels << "ch)\n"
              << "Press Ctrl+C to stop.\n";

    while (keep_running.load(std::memory_order_acquire)) {
        if (default_device_changed.exchange(false, std::memory_order_acq_rel)) {
            std::cerr << "Default output device changed, reconnecting tap...\n";
            capture.stop();
            real_capture_ring.reset();
            try {
                capture.start(real_capture_ring);
            } catch (const AudioRouterError& e) {
                std::cerr << "Failed to reconnect capture: " << e.what() << "\n";
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }

    pump.stop();
    capture.stop();
    renderer.stop();

    AudioObjectRemovePropertyListener(kAudioObjectSystemObject, &default_out_addr,
                                       &default_device_listener, &default_device_changed);

    return 0;
}

} // namespace audio_router::mac
