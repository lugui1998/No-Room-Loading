#pragma once

// A staging scene isolates a preloaded cell and its lights from the player's scene.
namespace Cell::LightScene
{
	[[nodiscard]] RE::NiPointer<RE::ShadowSceneNode> Create();
	void Clear(RE::ShadowSceneNode* a_scene);
	// Keep the scene alive for cached render passes that still reference its sun light.
	void Retire(RE::NiPointer<RE::ShadowSceneNode> a_scene);

	int Adopt(RE::ShadowSceneNode* a_scene, const RE::NiAVObject* a_cell3D);
	[[nodiscard]] bool LightUnder(const RE::BSLight* a_light, const RE::NiAVObject* a_ancestor);
	[[nodiscard]] std::vector<RE::NiPointer<RE::BSLight>> WorldLights();

	// Move active lights and their geometry pairs between scenes. Dispose removes
	// any remaining lights through the engine, which removes the pairs as well.
	using LightFilter = std::function<bool(const RE::BSLight*)>;
	[[nodiscard]] std::vector<RE::NiPointer<RE::BSLight>> Take(RE::ShadowSceneNode* a_scene, const LightFilter& a_which);
	int Give(RE::ShadowSceneNode* a_scene, std::vector<RE::NiPointer<RE::BSLight>>& a_lights);
	void Dispose(std::vector<RE::NiPointer<RE::BSLight>>& a_lights);

	// Flush the staging scene's queued lights before handing an interior to the engine.
	void PrepareForHandoff(RE::ShadowSceneNode* a_scene);
}
