#pragma once
#include <string>
#include <atomic>

namespace audio_router::mac {

// Blocks, pumping default-output (system) audio into the output device
// matching `target_device_name`, until `keep_running` becomes false.
// Returns 0 on clean shutdown; throws AudioRouterError on unrecoverable
// setup failure (including a denied system-audio-capture permission).
int run_router(const std::string& target_device_name, std::atomic<bool>& keep_running);

} // namespace audio_router::mac
