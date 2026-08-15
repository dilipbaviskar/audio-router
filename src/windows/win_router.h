#pragma once
#include <string>
#include <atomic>

namespace audio_router::win {

// Blocks, pumping default-output audio into the render device matching
// `target_device_name`, until `keep_running` becomes false. Returns 0 on
// clean shutdown; throws AudioRouterError on unrecoverable setup failure.
int run_router(const std::string& target_device_name, std::atomic<bool>& keep_running);

} // namespace audio_router::win
