#include "Bridge/Sampler.h"

#include "Paths.h"

#include <Windows.h>
#include <TlHelp32.h>
#include <timeapi.h>

#pragma comment(lib, "winmm.lib")

namespace
{
	constexpr std::size_t kMaxFrames = 48;
	constexpr std::size_t kMaxSamples = 40000;

	struct Sample
	{
		float          ms;
		std::uint32_t  count;
		DWORD          thread;
		std::uintptr_t frames[kMaxFrames];
	};

	std::atomic<DWORD> mainThread = 0;
	std::atomic_bool   running = false;

	// Walks the suspended thread's stack with the x64 unwind tables. Plain function (no C++
	// objects) so it can use SEH: a stack in an odd state must not take the game down.
	std::uint32_t Unwind(CONTEXT* a_context, std::uintptr_t* a_frames)
	{
		std::uint32_t count = 0;
		__try {
			while (count < kMaxFrames && a_context->Rip) {
				a_frames[count++] = a_context->Rip;
				DWORD64 imageBase = 0;
				auto*   function = ::RtlLookupFunctionEntry(a_context->Rip, &imageBase, nullptr);
				if (!function) {
					// Leaf code or a hook trampoline without unwind data: the return address is on top.
					a_context->Rip = *reinterpret_cast<DWORD64*>(a_context->Rsp);
					a_context->Rsp += 8;
					continue;
				}
				PVOID   handlerData = nullptr;
				DWORD64 establisher = 0;
				::RtlVirtualUnwind(UNW_FLAG_NHANDLER, imageBase, a_context->Rip, function, a_context, &handlerData, &establisher, nullptr);
			}
		} __except (EXCEPTION_EXECUTE_HANDLER) {
		}
		return count;
	}

	std::string Describe(std::uintptr_t a_address, std::unordered_map<std::uintptr_t, std::string>& a_names)
	{
		HMODULE module = nullptr;
		if (!::GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(a_address), &module)) {
			return std::format("?+{:X}", a_address);
		}
		const auto base = reinterpret_cast<std::uintptr_t>(module);
		auto       it = a_names.find(base);
		if (it == a_names.end()) {
			wchar_t path[MAX_PATH]{};
			::GetModuleFileNameW(module, path, MAX_PATH);
			it = a_names.emplace(base, Paths::Utf8(std::filesystem::path(path).stem())).first;
		}
		return std::format("{}+{:X}", it->second, a_address - base);
	}
}

namespace
{
	struct Sampled
	{
		HANDLE  handle;
		DWORD   id;
		ULONG64 cycles = 0;
	};

	// The game's other threads: a frame the main thread spends waiting for the engine's jobs (ID
	// 35409) is spent in them.
	std::vector<Sampled> OtherThreads()
	{
		std::vector<Sampled> threads;
		HANDLE               snapshot = ::CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
		THREADENTRY32        entry{ sizeof(entry) };
		for (BOOL more = ::Thread32First(snapshot, &entry); more; more = ::Thread32Next(snapshot, &entry)) {
			if (entry.th32OwnerProcessID != ::GetCurrentProcessId() || entry.th32ThreadID == ::GetCurrentThreadId() || entry.th32ThreadID == mainThread) {
				continue;
			}
			if (HANDLE handle = ::OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, entry.th32ThreadID)) {
				threads.push_back({ handle, entry.th32ThreadID });
			}
		}
		::CloseHandle(snapshot);
		return threads;
	}
}

namespace Sampler
{
	void SetMainThread()
	{
		mainThread = ::GetCurrentThreadId();
	}

	bool Running()
	{
		return running;
	}

	bool Start(const std::filesystem::path& a_file, double a_seconds, bool a_allThreads)
	{
		if (!mainThread || running.exchange(true)) {
			return false;
		}
		std::thread([a_file, a_seconds, a_allThreads, start = std::chrono::steady_clock::now()] {
			// Everything is allocated up front: the main thread may be suspended while holding the
			// heap lock, and allocating then would deadlock.
			auto                 samples = std::make_unique<Sample[]>(kMaxSamples);
			std::size_t          taken = 0;
			std::vector<Sampled> threads{ { ::OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, mainThread), mainThread } };
			if (a_allThreads) {
				std::ranges::move(OtherThreads(), std::back_inserter(threads));
			}
			::timeBeginPeriod(1);
			while (threads.front().handle && taken < kMaxSamples) {
				const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
				if (ms > a_seconds * 1000.0) {
					break;
				}
				for (auto& sampled : threads) {
					// The main thread always, waiting or not; the others only when they ran since the
					// last look (most of the game's threads sleep). Being suspended and resumed costs a
					// sleeping thread some cycles of its own, a few thousand.
					constexpr ULONG64 kRan = 200'000;
					ULONG64           cycles = 0;
					::QueryThreadCycleTime(sampled.handle, &cycles);
					if (sampled.id != mainThread && cycles - std::exchange(sampled.cycles, cycles) < kRan) {
						continue;
					}
					if (taken >= kMaxSamples || ::SuspendThread(sampled.handle) == static_cast<DWORD>(-1)) {
						continue;
					}
					CONTEXT context{};
					context.ContextFlags = CONTEXT_FULL;
					if (::GetThreadContext(sampled.handle, &context)) {
						auto& sample = samples[taken++];
						sample.ms = static_cast<float>(ms);
						sample.thread = sampled.id;
						sample.count = Unwind(&context, sample.frames);
					}
					::ResumeThread(sampled.handle);
				}
				::Sleep(1);
			}
			::timeEndPeriod(1);
			for (const auto& sampled : threads) {
				if (sampled.handle) {
					::CloseHandle(sampled.handle);
				}
			}

			std::unordered_map<std::uintptr_t, std::string> names;
			std::ofstream                                   out(a_file);
			for (std::size_t i = 0; i < taken; ++i) {
				out << std::format("{:.2f}\t", samples[i].ms);
				for (std::uint32_t f = 0; f < samples[i].count; ++f) {
					out << (f ? "," : "") << Describe(samples[i].frames[f], names);
				}
				// Outermost, as a frame: sampler_report.py counts it like a function ("thread 1A2C").
				if (a_allThreads) {
					out << std::format(",thread+{:X}", samples[i].thread);
				}
				out << '\n';
			}
			logger::info("sampler: {} samples written to {}", taken, Paths::Utf8(a_file));
			running = false;
		}).detach();
		return true;
	}
}
