#include "Cell/Pristine.h"

namespace
{
	using CreateClone = RE::NiObject* (*)(RE::NiObject*, RE::NiCloningProcess&);

	struct Hooked
	{
		std::uintptr_t vtable;
		CreateClone original;
	};

	// Read by the clone hook on the engine's loading threads.
	std::mutex lock;
	std::unordered_map<const RE::NiObject*, std::uint32_t> originalFlags;
	std::vector<Hooked> hooked;
	std::atomic<int> repairsLogged{};

	std::uintptr_t VtableOf(const RE::NiObject* a_object)
	{
		return *reinterpret_cast<const std::uintptr_t*>(a_object);
	}

	RE::NiObject* CreateCloneThunk(RE::NiObject* a_original, RE::NiCloningProcess& a_cloning)
	{
		CreateClone original = nullptr;
		{
			std::scoped_lock guard(lock);
			original = std::ranges::find(hooked, VtableOf(a_original), &Hooked::vtable)->original;
		}
		auto* copy = original(a_original, a_cloning);
		std::scoped_lock guard(lock);
		const auto it = originalFlags.find(a_original);
		if (it == originalFlags.end()) {
			return copy;
		}
		*reinterpret_cast<std::uint32_t*>(&static_cast<RE::bhkNiCollisionObject*>(copy)->flags) = it->second;
		if (repairsLogged++ < 3) {
			logger::info("preload: copied '{}' with its original collision flags", a_original->GetRTTI()->name);
		}
		return copy;
	}
}

namespace Cell::Pristine
{
	void FlagsChanged(RE::bhkNiCollisionObject* a_collision, std::uint32_t a_before)
	{
		const auto vtable = VtableOf(a_collision);
		std::scoped_lock guard(lock);
		const bool inserted = originalFlags.emplace(a_collision, a_before).second;
		SEAMLESS_ASSERT(inserted);
		if (!std::ranges::contains(hooked, vtable, &Hooked::vtable)) {
			// Store the original before the new vtable entry can be called.
			hooked.push_back({ vtable, reinterpret_cast<CreateClone*>(vtable)[0x17] });
			REL::Relocation<std::uintptr_t>(vtable).write_vfunc(0x17, &CreateCloneThunk);
		}
	}

	void FlagsBack(RE::bhkNiCollisionObject* a_collision)
	{
		std::scoped_lock guard(lock);
		const auto erased = originalFlags.erase(a_collision);
		SEAMLESS_ASSERT(erased == 1);
	}
}
