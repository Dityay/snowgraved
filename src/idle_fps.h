#pragma once

#include <atomic>
#include <cstdint>
#include <optional>
#include <string>

namespace snowgraved::idle_fps {

void spawn(const std::atomic<bool>& shutdown);

// Pure parsing helpers (unit-tested on host).
std::optional<std::string> find_touch_event(const std::string& proc_devices);
std::optional<std::string> find_pwrkey_event(const std::string& proc_devices);
std::optional<uint64_t> parse_gpu_busy_pct(const std::string& raw);

}  // namespace snowgraved::idle_fps
