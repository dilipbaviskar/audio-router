#include "win_router.h"
#include "wasapi_capture.h"
#include "wasapi_render.h"
#include "audio_router/ring_buffer.h"
#include "audio_router/resampler.h"

#include <windows.h>
#include <mmdeviceapi.h>
#include <atomic>
#include <thread>
#include <chrono>
#include <iostream>
#include <vector>

namespace audio_router::win {

namespace {

// Listens for default-render-device changes (e.g. user unplugs headphones)
// so the router can restart capture against the new endpoint rather than
// silently continuing to read from a now-stale device.
class DefaultDeviceListener : public IMMNotificationClient {
public:
    explicit DefaultDeviceListener(std::atomic<bool>& changed_flag)
        : changed_(changed_flag) {}

    ULONG STDMETHODCALLTYPE AddRef() override { return ++ref_; }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG r = --ref_;
        if (r == 0) delete this;
        return r;
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (riid == __uuidof(IMMNotificationClient)) { *ppv = this; AddRef(); return S_OK; }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow flow, ERole role, LPCWSTR) override {
        if (flow == eRender && role == eConsole) changed_.store(true, std::memory_order_release);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR, DWORD) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY) override { return S_OK; }

private:
    std::atomic<ULONG> ref_{1};
    std::atomic<bool>& changed_;
};

// Pulls resampled frames from a capture-format ring into a render-format
// ring on its own thread, since capture and render can be opened at
// different sample rates / channel counts (e.g. 48kHz/2ch mic-side vs
// 44.1kHz/2ch virtual cable).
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

} // namespace

// Runs the full capture -> resample -> render pipeline until `keep_running`
// is cleared (e.g. by a Ctrl+C handler in main.cpp). Blocks until then.
int run_router(const std::string& target_device_name, std::atomic<bool>& keep_running) {
    // 1. Open the render (virtual cable) side first so we know its native
    //    format up front -- this determines what the resampler targets.
    WasapiRenderer renderer;
    RingBuffer render_ring(1 << 16, 2); // channel count fixed up right after start()
    renderer.start(target_device_name, render_ring);

    // 2. Open loopback capture on the current default output device.
    WasapiLoopbackCapture capture;
    RingBuffer capture_ring(1 << 16, 2);
    capture.start(capture_ring);

    // Both ring buffers above were provisionally 2-channel; if either side
    // is actually mono (rare for cables/system output, but possible) the
    // RingBuffer's frame stride would be wrong. Rebuild them now that the
    // real formats are known, before any audio has flowed through them.
    if (capture_ring.channels() != capture.format().channels ||
        render_ring.channels() != renderer.format().channels) {
        capture.stop();
        renderer.stop();
        RingBuffer real_capture_ring(1 << 16, capture.format().channels);
        RingBuffer real_render_ring(1 << 16, renderer.format().channels);
        renderer.start(target_device_name, real_render_ring);
        capture.start(real_capture_ring);
        return run_router(target_device_name, keep_running); // rare path; re-enter cleanly
    }

    // 3. Bridge the two with a resampling pump thread.
    ResamplePump pump(capture_ring, render_ring, capture.format(), renderer.format());
    pump.start();

    // 4. Watch for default-output-device changes and reconnect capture
    //    transparently (e.g. user switches from speakers to headphones).
    std::atomic<bool> default_device_changed{false};
    IMMDeviceEnumerator* enumerator = nullptr;
    CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                      __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(&enumerator));
    DefaultDeviceListener* listener = new DefaultDeviceListener(default_device_changed);
    if (enumerator) enumerator->RegisterEndpointNotificationCallback(listener);

    std::cerr << "Routing: default output (" << capture.format().sample_rate << "Hz/"
              << capture.format().channels << "ch) -> \"" << target_device_name << "\" ("
              << renderer.format().sample_rate << "Hz/" << renderer.format().channels << "ch)\n"
              << "Press Ctrl+C to stop.\n";

    while (keep_running.load(std::memory_order_acquire)) {
        if (default_device_changed.exchange(false, std::memory_order_acq_rel)) {
            std::cerr << "Default output device changed, reconnecting capture...\n";
            capture.stop();
            capture_ring.reset();
            try {
                capture.start(capture_ring);
            } catch (const AudioRouterError& e) {
                std::cerr << "Failed to reconnect capture: " << e.what() << "\n";
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }

    pump.stop();
    capture.stop();
    renderer.stop();

    if (enumerator) {
        enumerator->UnregisterEndpointNotificationCallback(listener);
        enumerator->Release();
    }
    listener->Release();

    return 0;
}

} // namespace audio_router::win
