#pragma once

#include <Windows.h>

namespace Paths
{
	// The folder this DLL was loaded from (Data/SKSE/Plugins), where its ini files are installed.
	// The working directory is usually the game's, but that is up to whatever launched the game
	// (a shortcut's "Start in", a mod manager's setting).
	inline const std::filesystem::path& PluginDirectory()
	{
		static const std::filesystem::path directory = [] {
			HMODULE module = nullptr;
			::GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(&PluginDirectory), &module);
			std::wstring path(MAX_PATH, L'\0');
			for (;;) {
				const auto length = ::GetModuleFileNameW(module, path.data(), static_cast<DWORD>(path.size()));
				SEAMLESS_ASSERT(length != 0);
				if (length < path.size()) {
					path.resize(length);
					break;
				}
				path.resize(path.size() * 2);  // truncated: a long install path
			}
			return std::filesystem::path(path).parent_path();
		}();
		return directory;
	}

	// For the log, which is UTF-8. A path's string() throws on a character outside the ANSI code
	// page (a game under a Cyrillic or Chinese folder name).
	inline std::string Utf8(const std::filesystem::path& a_path)
	{
		const auto text = a_path.u8string();
		return { reinterpret_cast<const char*>(text.data()), text.size() };
	}

}
