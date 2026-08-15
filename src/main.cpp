// Cross-platform CLI entry point for audio-router.
//
//   audio_router --list-devices
//   audio_router --to "CABLE Input (VB-Audio Virtual Cable)"   (Windows)
//   audio_router --to "BlackHole 2ch"                            (macOS)
//
// Captures the current default output device and continuously mirrors it
// into the render device whose name matches --to, until Ctrl+C.

#include "audio_router/common.h"

#include <atomic>
#include <csignal>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

#if defined(_WIN32)
#include "windows/wasapi_render.h"
#include "windows/win_router.h"
#elif defined(__APPLE__)
#include "macos/coreaudio_render.h"
#include "macos/mac_router.h"
#endif

namespace {

std::atomic<bool> g_keep_running{true};

void handle_sigint(int) {
    g_keep_running.store(false, std::memory_order_release);
}

void print_usage(const char* argv0) {
    std::cerr << "Usage:\n"
              << "  " << argv0 << " --list-devices\n"
              << "  " << argv0 << " --to \"<virtual cable device name or substring>\"\n";
}

void list_devices() {
#if defined(_WIN32)
    auto devices = audio_router::win::enumerate_render_devices();
#elif defined(__APPLE__)
    auto devices = audio_router::mac::enumerate_output_devices();
#else
    std::vector<audio_router::DeviceInfo> devices;
    std::cerr << "Device enumeration is only implemented for Windows and macOS.\n";
#endif

    std::cout << "Available output devices:\n";
    for (const auto& d : devices) {
        std::cout << "  " << (d.is_default ? "[default] " : "          ")
                  << d.name << "\n";
    }
    if (devices.empty()) {
        std::cout << "  (none found)\n";
    }
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        print_usage(argv[0]);
        return 1;
    }

    std::string to_device;
    bool list_only = false;

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--list-devices") {
            list_only = true;
        } else if (arg == "--to" && i + 1 < argc) {
            to_device = argv[++i];
        } else if (arg == "--help" || arg == "-h") {
            print_usage(argv[0]);
            return 0;
        } else {
            std::cerr << "Unrecognized argument: " << arg << "\n";
            print_usage(argv[0]);
            return 1;
        }
    }

    if (list_only) {
        try {
            list_devices();
        } catch (const audio_router::AudioRouterError& e) {
            std::cerr << "Error listing devices: " << e.what() << "\n";
            return 1;
        }
        return 0;
    }

    if (to_device.empty()) {
        print_usage(argv[0]);
        return 1;
    }

    std::signal(SIGINT, handle_sigint);
#if defined(SIGTERM)
    std::signal(SIGTERM, handle_sigint);
#endif

    try {
#if defined(_WIN32)
        return audio_router::win::run_router(to_device, g_keep_running);
#elif defined(__APPLE__)
        return audio_router::mac::run_router(to_device, g_keep_running);
#else
        std::cerr << "audio-router only supports Windows (WASAPI) and macOS (Core Audio) today.\n";
        return 1;
#endif
    } catch (const audio_router::AudioRouterError& e) {
        std::cerr << "Fatal error: " << e.what() << "\n";
        return 1;
    }
}
