#pragma once

#include "Cell/LightScene.h"

namespace Cell
{
	// Keeps destination cells attached under a private light scene until native travel.
	class RemoteCell
	{
	public:
		// Main thread. Interiors may be handed over while attached.
		bool Attach(RE::TESObjectCELL* a_cell);
		// Exteriors are staged one cell at a time and detached before native entry.
		bool BeginExteriorAttach(RE::TESObjectCELL* a_cell);
		bool ContinueExteriorAttach();
		[[nodiscard]] bool IsExteriorAttaching() const { return exteriorAttach.has_value(); }
		[[nodiscard]] bool ExteriorPrewarmFinished() const { return !prewarmModel && !prewarmLand && prewarmCells.empty(); }
		[[nodiscard]] bool NearlyPrepared(float a_seconds) const
		{
			return !IsExteriorAttaching() && landPending.empty() &&
				(quietSeconds > 0.0f && quietRequired - quietSeconds <= a_seconds) && prewarmCells.size() <= 4;
		}

		[[nodiscard]] RE::ShadowSceneNode* Scene() const { return scene.get(); }
		void SetPaused(bool a_paused) { paused = a_paused; }
		void Release(bool a_handOver = false);
		void Update(float a_delta);

		static bool InstallInteriorHandoffHooks();
		static bool InstallExteriorActorStagingHook();
		static bool InstallExteriorPrewarmHooks();
		[[nodiscard]] static bool Holds(const RE::TESObjectCELL* a_cell);
		// Detach a room offered for handoff if the native attach never took it.
		static void ReturnHandedRoom();
		// Reattach staged persistent references once the native grid takes their cells.
		static void HangHandedPersistent();
		// Before changing saves, unload detached exterior cells whose data can outlast the world.
		static void UnloadDetachedExteriors();

		[[nodiscard]] bool Attached() const { return !cells.empty(); }
		[[nodiscard]] bool Healthy() const;
		[[nodiscard]] bool FullyLoaded() const;
		[[nodiscard]] const std::vector<RE::TESObjectCELL*>& Cells() const { return cells; }

		static constexpr int kNeighbourRadius = 1;

	private:
		static RE::NiAVObject* Cell3D(const RE::TESObjectCELL* a_cell);
		static bool Attachable(const RE::TESObjectCELL* a_cell);
		void BeginAttach();
		void CompleteAttach(RE::TESObjectCELL* a_cell, bool a_preloaded, const std::vector<RE::NiPointer<RE::BSLight>>& a_worldLights);
		void RestoreWorldLights(const std::vector<RE::NiPointer<RE::BSLight>>& a_worldLights) const;
		void AttachOne(RE::TESObjectCELL* a_cell);

		struct ExteriorAttach
		{
			int next = 0;
			bool preloaded = false;
		};
		std::optional<ExteriorAttach> exteriorAttach;

		// Persistent 3D is staged without activating exterior actors.
		struct PersistentCandidates
		{
			std::vector<RE::TESObjectCELL*> cells;
			std::vector<RE::NiPointer<RE::TESObjectREFR>> refs;
		};
		using PersistentByCell = std::unordered_map<const RE::TESObjectCELL*, std::vector<RE::FormID>>;
		PersistentCandidates persistentCandidates;
		void FindPersistent(const std::vector<RE::TESObjectCELL*>& a_cells);
		PersistentByCell PersistentIn(int& a_newlyQueued);
		int AdoptPersistent(RE::TESObjectCELL* a_cell, const PersistentByCell& a_persistent);
		std::unordered_set<RE::FormID> persistentQueued;
		std::unordered_set<RE::FormID> persistentLoadTried;
		std::vector<RE::NiPointer<RE::NiAVObject>> borrowedPersistent;
		static inline std::vector<RE::FormID> handedPersistent;
		float persistentCheck = 0.0f;
		std::size_t roundNext = 0;
		PersistentByCell roundPersistent;

		// Read the rest of the arrival grid, terrain and map assets across frames.
		std::vector<std::pair<std::int16_t, std::int16_t>> prewarmCells;
		bool prewarmModel = false;
		bool preloadExterior = false;
		RE::TESObjectCELL* prewarmLand = nullptr;
		RE::NiPointer<RE::NiNode> worldMapClouds;
		void Prewarm();

		// Temporarily hang a room graph's always-render objects under the staged cell.
		void HangAlwaysRender(RE::TESObjectCELL* a_cell);
		void UnhangAlwaysRender();
		std::vector<RE::NiPointer<RE::NiNode>> alwaysRenderHolders;

		RE::NiPointer<RE::ShadowSceneNode> scene;
		std::vector<RE::TESObjectCELL*> cells;
		static inline std::vector<RE::TESObjectCELL*> held;

		// An offered room waits under this root until the engine changes cells.
		static inline RE::NiPointer<RE::NiNode> keptRoot;
		static inline RE::TESObjectCELL* handedRoom = nullptr;
		static inline RE::TESObjectCELL* roomTaken = nullptr;
		static inline std::vector<RE::NiPointer<RE::BSLight>> handedRoomLights;
		static inline std::vector<RE::NiPointer<RE::BSLight>> handedRoomShadowLights;
		static RE::NiNode* KeptRoot();
		static void TakeRoomLights(RE::ShadowSceneNode* a_scene, const RE::NiAVObject* a_cell3D);
		friend struct RoomAttachHook;
		friend struct RoomFinishHook;

		// Collision stays visual only while staging exterior clutter. Restore its original
		// flags and position before the native attach.
		struct Stilled
		{
			RE::NiPointer<RE::NiAVObject> object;
			RE::NiPointer<RE::bhkNiCollisionObject> collision;
			std::uint32_t flags;
			bool asleep;
		};
		std::vector<Stilled> stilledClutter;
		void Still(RE::NiAVObject* a_object, RE::bhkNiCollisionObject* a_collision);
		void StillLooseObjects(RE::TESObjectCELL* a_cell);
		void RestoreLooseObjects();
		void CheckLooseItems();

		static void ShowFadedIn(RE::NiAVObject* a_root);
		bool paused = false;
		int adoptedLights = 0;
		std::vector<RE::TESObjectCELL*> landPending;
		static constexpr float kQuietSecondsRequired = 1.5f;
		static constexpr float kQuietSecondsPreloaded = 0.0f;
		static constexpr float kQuietSecondsLeftCell = 0.3f;
		float quietRequired = kQuietSecondsRequired;
		float quietSeconds = 0.0f;
		int lastQueued = 0;
		float stuckSeconds = 0.0f;
		bool ready = false;
		float readySeconds = 0.0f;
		bool itemsChecked = false;
	};
}
