#include "Cell/LightScene.h"

namespace
{
	std::vector<RE::NiPointer<RE::ShadowSceneNode>> retired;  // for the next Create
	std::vector<RE::NiPointer<RE::ShadowSceneNode>> holding;  // let go with something still under them

	bool IsUnder(const RE::NiAVObject* a_object, const RE::NiAVObject* a_ancestor)
	{
		for (auto* node = a_object; node; node = node->parent) {
			if (node == a_ancestor) {
				return true;
			}
		}
		return false;
	}

	template <class F>
	void ForEachLight(RE::ShadowSceneNode* a_scene, F&& a_func)
	{
		auto& data = a_scene->GetRuntimeData();
		for (auto& light : data.activeLights) {
			if (light) {
				a_func(light.get());
			}
		}
		for (auto& light : data.activeShadowLights) {
			if (light) {
				a_func(light.get());
			}
		}
	}

	// The scene's light update, as Main::RenderPlayerView runs it for every registered scene
	// (ID 36559 + 0x194, through ID 106337), with the same second argument.
	void UpdateLights(RE::ShadowSceneNode* a_scene)
	{
		REL::Relocation<void (*)(RE::ShadowSceneNode*, void*)> updateLights{ REL::RelocationID(99701, 106335) };
		REL::Relocation<void***>                               viewer{ REL::RelocationID(528077, 415022) };
		updateLights(a_scene, *viewer ? **viewer : nullptr);
	}
}

namespace Cell::LightScene
{
	RE::NiPointer<RE::ShadowSceneNode> Create()
	{
		// A retired one first (Retire): never freed, each new one was ~3.4 MB more for the session
		// (most of it its sun's shadow light), every space attached.
		if (!retired.empty()) {
			auto scene = std::move(retired.back());
			retired.pop_back();
			return scene;
		}
		// Same construction as the engine's own light scenes (Main init ID 36554, menu-3D
		// ID 52726): engine heap, ctor ID 106320 with the world scene's capacities.
		using ctor_t = RE::ShadowSceneNode* (*)(void*, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t);
		REL::Relocation<ctor_t>            ctor{ REL::RelocationID(99686, 106320) };
		RE::NiPointer<RE::ShadowSceneNode> scene(ctor(RE::malloc(0x308), 0x100, 4, 4, 0x4000, 0x80, 0x10));
		// Keep the staging scene's existing engine graph index.
		scene->GetRuntimeData().sceneGraphIndex = 3;
		scene->name = "NoRoomLoadingStagingScene";
		return scene;
	}

	void Clear(RE::ShadowSceneNode* a_scene)
	{
		if (!a_scene) {
			return;
		}
		// Attaching a cell under this scene also registers its geometry, particles and actor roots
		// here (the scene is the parent). The engine's detach cleans up the scene it thinks owns
		// the cell (the world's). Clear the staging lists before reusing this scene.
		auto& data = a_scene->GetRuntimeData();
		{
			RE::BSSpinLockGuard locker(data.objectListLock);
			data.litGeometry.clear();
			data.particleNodes.clear();
			data.actorRootNodes.clear();
		}
		{
			// Lights queued and never taken in or out (a scene not shown has no light update): the
			// space is going, and its lights to be removed are queued again below.
			RE::BSSpinLockGuard locker(data.lightQueueLock);
			data.lightQueueAdd.clear();
			data.lightQueueRemove.clear();
			data.unk190.clear();
		}
		// RemoveAllLights only queues the lights, and not even that before the scene's first light
		// update (ID 106332 reads the byte the update sets at +0x300): they leave the scene and
		// their shapes at its next update, which a scene let go never had. Left queued, the lights
		// stayed active in a scene used again for the next space. So the update is run here, once to
		// make the scene take removals and once to carry them out, without its per-light upkeep
		// (walking the scene again for every light that moved).
		const bool disabled = std::exchange(data.disableLightUpdate, true);
		UpdateLights(a_scene);
		a_scene->RemoveAllLights();
		UpdateLights(a_scene);
		data.disableLightUpdate = disabled;
		SEAMLESS_ASSERT(data.activeLights.empty() && data.activeShadowLights.empty());
	}

	void Retire(RE::NiPointer<RE::ShadowSceneNode> a_scene)
	{
		if (!a_scene) {
			return;
		}
		Clear(a_scene.get());
		// Keep a scene out of the pool if it still holds a cell after release.
		const auto children = std::ranges::count_if(a_scene->GetChildren(), [](const RE::NiPointer<RE::NiAVObject>& a_child) { return a_child != nullptr; });
		if (children > 0) {
			logger::info("preload: a light scene let go with {} node(s) still under it; not used again", children);
			holding.push_back(std::move(a_scene));
			return;
		}
		retired.push_back(std::move(a_scene));
	}

	int Adopt(RE::ShadowSceneNode* a_scene, const RE::NiAVObject* a_cell3D)
	{
		if (!a_scene || !a_cell3D) {
			return 0;
		}
		int moved = 0;
		std::unordered_set<const RE::BSLight*> ours;
		// By NiLight too: within a crossing the engine queues a second BSLight for each light of a
		// space that changed scene as it was (Take, Give). Taken in as well, each walked the scene
		// again: 42 of Belethor's, ~3 ms of walking out.
		std::unordered_set<const RE::NiLight*> lit;
		ForEachLight(a_scene, [&](RE::BSLight* a_light) {
			ours.insert(a_light);
			lit.insert(a_light->light.get());
		});
		for (auto& light : a_scene->GetRuntimeData().lightQueueAdd) {
			if (light) {
				lit.insert(light->light.get());
			}
		}
		for (auto* engineScene : RE::BSShaderManager::State::GetSingleton().shadowSceneNode) {
			if (!engineScene || engineScene == a_scene) {
				continue;
			}
			// Collect first: RemoveLight edits the arrays being iterated.
			std::vector<RE::NiPointer<RE::BSLight>> lights;
			ForEachLight(engineScene, [&](RE::BSLight* a_light) {
				if (a_light->light && IsUnder(a_light->light.get(), a_cell3D)) {
					lights.emplace_back(a_light);
				}
			});
			for (auto& light : lights) {
				engineScene->RemoveLight(light);
				if (ours.insert(light.get()).second && lit.insert(light->light.get()).second) {
					a_scene->AddLight(light.get());
					++moved;
				}
			}
			// The cell the player just left gets its lights made anew on the attach (ID 19059), and
			// those wait in the scene's add queue until its next light update. Missed here, they
			// went live in the world scene for the frame of arrival: the room walked into was lit
			// by the one left behind as well (Jorrvaskr's hearth through its living quarters), the
			// whole screen flashed bright, and eye adaptation took a few frames to dim it again.
			std::vector<RE::NiPointer<RE::BSLight>> queued;
			{
				auto&               data = engineScene->GetRuntimeData();
				RE::BSSpinLockGuard locker(data.lightQueueLock);
				auto&               queue = data.lightQueueAdd;
				for (auto it = queue.begin(); it != queue.end();) {
					if (*it && (*it)->light && IsUnder((*it)->light.get(), a_cell3D)) {
						queued.push_back(*it);
						it = queue.erase(it);
					} else {
						++it;
					}
				}
			}
			for (auto& light : queued) {
				if (ours.insert(light.get()).second && lit.insert(light->light.get()).second) {
					a_scene->AddLight(light.get());
					++moved;
				}
			}
			if (!queued.empty()) {
				logger::info("preload: {} light(s) taken from the engine scene's add queue", queued.size());
			}
		}
		return moved;
	}

	bool LightUnder(const RE::BSLight* a_light, const RE::NiAVObject* a_ancestor)
	{
		return a_light->light && a_ancestor && IsUnder(a_light->light.get(), a_ancestor);
	}

	std::vector<RE::NiPointer<RE::BSLight>> Take(RE::ShadowSceneNode* a_scene, const LightFilter& a_which)
	{
		std::vector<RE::NiPointer<RE::BSLight>> taken;
		auto&                                   data = a_scene->GetRuntimeData();
		RE::BSSpinLockGuard                     locker(data.lightQueueLock);
		RE::BSTArray<RE::NiPointer<RE::BSLight>> kept;
		for (auto& light : data.activeLights) {
			if (light && light.get() != data.sunLight && light.get() != data.cloudLight && a_which(light.get())) {
				taken.push_back(light);
			} else {
				kept.push_back(light);
			}
		}
		data.activeLights = std::move(kept);
		return taken;
	}

	int Give(RE::ShadowSceneNode* a_scene, std::vector<RE::NiPointer<RE::BSLight>>& a_lights)
	{
		auto&               data = a_scene->GetRuntimeData();
		RE::BSSpinLockGuard locker(data.lightQueueLock);
		int                 given = 0;
		std::erase_if(a_lights, [&](const RE::NiPointer<RE::BSLight>& a_light) {
			const auto same = [&](const RE::NiPointer<RE::BSLight>& a_other) { return a_other && a_other->light == a_light->light; };
			if (std::ranges::any_of(data.activeLights, same) || std::ranges::any_of(data.lightQueueAdd, same)) {
				return false;
			}
			data.activeLights.push_back(a_light);
			++given;
			return true;
		});
		return given;
	}

	void Dispose(std::vector<RE::NiPointer<RE::BSLight>>& a_lights)
	{
		// Through a scene's own removal (ID 106338), which takes each light out of its shapes' lists:
		// let go of as they are, the shapes would keep pointing at them. A scene with nothing else
		// in it: removed from the world's, the removal took the world's own light for the same
		// NiLight with it (35 of Whiterun's 53 street lights left).
		if (a_lights.empty()) {
			return;
		}
		static RE::NiPointer<RE::ShadowSceneNode> bin = Create();
		{
			RE::BSSpinLockGuard locker(bin->GetRuntimeData().lightQueueLock);
			for (auto& light : a_lights) {
				bin->GetRuntimeData().activeLights.push_back(light);
			}
		}
		// Clear, not RemoveAllLights alone: that only queued them in a scene that has no update, and
		// every light let go stayed for good, with its ~200 KB culling process.
		Clear(bin.get());
		a_lights.clear();
	}

	std::vector<RE::NiPointer<RE::BSLight>> WorldLights()
	{
		std::vector<RE::NiPointer<RE::BSLight>> lights;
		if (auto* world = RE::BSShaderManager::State::GetSingleton().shadowSceneNode[0]) {
			ForEachLight(world, [&](RE::BSLight* a_light) { lights.emplace_back(a_light); });
		}
		return lights;
	}

	void PrepareForHandoff(RE::ShadowSceneNode* a_scene)
	{
		if (!a_scene) {
			return;
		}
		UpdateLights(a_scene);
		ForEachLight(a_scene, [](RE::BSLight* a_light) {
			a_light->frustrumCull = 0;
			a_light->lodDimmer = 1.0f;
		});
	}
}
