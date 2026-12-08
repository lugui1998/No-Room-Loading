#pragma once

#include <RE/Skyrim.h>
#include <SKSE/SKSE.h>

#ifdef NO_ROOM_LOADING_DEV
#	include <nlohmann/json.hpp>
#endif

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <format>
#include <numbers>
#include <future>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

using namespace std::literals;
#ifdef NO_ROOM_LOADING_DEV
using json = nlohmann::json;
#endif

namespace logger = SKSE::log;

// Active in every build: the plugin only ever runs as RelWithDebInfo, where <cassert> is compiled
// out. A broken assumption about the engine is logged and then crashes on the spot, so Crash
// Logger records the stack where it went wrong instead of wherever the damage shows up later.
#define SEAMLESS_ASSERT(a_condition)                                                                   \
	do {                                                                                               \
		if (!(a_condition)) [[unlikely]] {                                                             \
			logger::critical("assertion failed: {} ({}:{})", #a_condition, __FILE__, __LINE__);        \
			spdlog::default_logger()->flush();                                                         \
			__debugbreak();                                                                            \
		}                                                                                              \
	} while (false)
