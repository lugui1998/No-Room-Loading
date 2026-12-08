#include "Cell/RemoteCell.h"

#include "Hooks.h"
#include "Cell/LightScene.h"
#include "Cell/Pristine.h"
#include "Probe.h"

#ifdef NO_ROOM_LOADING_DEV
#	include "Bridge/Perf.h"
#endif

namespace
{
	using CellState = RE::TESObjectCELL::CellState;

	// Set around our own attach of a remote cell (RemoteCell::AttachOne, AttachGraphHook).
	bool attachingRemote = false;
	bool exteriorActorStagingInstalled = false;
	// Standalone preload holds at most one exterior. Publish its world and cell coordinates
	// together because native actor updates can run on worker threads.
	std::atomic<std::uint64_t> stagedExterior{ 0 };

	// Set around our own detach of a cell (KeepHeld).
	bool detachingRemote = false;

	// Set around Prewarm's attach and detach of a cell (QuietAttachEventHook).
	thread_local bool prewarming = false;

	struct StageReferenceHook
	{
		static void Thunk(RE::TESObjectCELL* a_cell, const RE::RefHandle* a_handle)
		{
			if (attachingRemote && a_cell && a_cell->IsExteriorCell() && a_handle) {
				const auto ref = RE::TESObjectREFR::LookupByHandle(*a_handle);
				if (ref && ref->As<RE::Actor>()) {
					return;
				}
			}
			original(a_cell, a_handle);
		}
		static inline REL::Relocation<decltype(Thunk)> original;
	};

	struct StageActorMovementHook
	{
		static RE::bhkCharacterController* Thunk(RE::Actor* a_actor, float a_delta, const RE::NiPoint3& a_movement)
		{
			if (const auto staged = stagedExterior.load(std::memory_order_acquire)) {
				const auto* world = a_actor->GetWorldspace();
				if (world && world->GetFormID() == (staged >> 32)) {
					const auto x = static_cast<std::int16_t>(staged >> 16);
					const auto y = static_cast<std::int16_t>(staged);
					const auto& position = a_actor->GetPosition();
					constexpr auto radius = Cell::RemoteCell::kNeighbourRadius;
					if (std::abs(std::floor(position.x / 4096.0f) - x) <= radius &&
						std::abs(std::floor(position.y / 4096.0f) - y) <= radius) {
						return a_actor->GetCharController();
					}
				}
			}
			return original(a_actor, a_delta, a_movement);
		}
		static inline REL::Relocation<decltype(Thunk)> original;
	};

	// The engine's detach (ID 19130), for a cell we let go of while the player stays where they are.
	void DetachCell(RE::TESObjectCELL* a_cell, bool a_arg)
	{
		static REL::Relocation<void (*)(RE::TESObjectCELL*, bool)> detach{ REL::RelocationID(18655, 19130) };
		detachingRemote = true;
		detach(a_cell, a_arg);
		detachingRemote = false;
	}

	// A worldspace's Havok world only holds what lies within its broadphase, ±73728 units around a
	// centre the engine moves along with the player (ID 19196, each frame, for the world it steps).
	// Indoors nothing moved it for the street: at the College of Winterhold (114000, 111000) all of
	// it lay outside, every body overlapping every other and nobody standing on anything; the
	// people walking in the yard seen from the Hall of the Elements fell through it. Moved only
	// once the street is far enough from the centre, as the engine does.
	void Recenter(RE::bhkWorld* a_world, const RE::TESObjectCELL* a_cell)
	{
		using Recenter_t = bool (*)(RE::bhkWorld*, const RE::hkVector4&);
		static REL::Relocation<Recenter_t> recenter{ REL::RelocationID(76759, 78632) };
		const auto* coordinates = const_cast<RE::TESObjectCELL*>(a_cell)->GetCoordinates();
		const float scale = RE::bhkWorld::GetWorldScale();
		recenter(a_world, RE::hkVector4((coordinates->cellX + 0.5f) * 4096.0f * scale, (coordinates->cellY + 0.5f) * 4096.0f * scale, 0.0f, 0.0f));
	}

	std::vector<RE::Actor*> ActorsIn(const RE::TESObjectCELL* a_cell)
	{
		std::vector<RE::Actor*> actors;
		a_cell->ForEachReference([&](RE::TESObjectREFR* a_ref) {
			auto* actor = a_ref ? a_ref->As<RE::Actor>() : nullptr;
			if (actor && !actor->IsPlayerRef()) {
				actors.push_back(actor);
			}
			return RE::BSContainer::ForEachResult::kContinue;
		});
		return actors;
	}

	// The land's own fade-in: BSLightingShaderProperty + 0x108 of each land quad, which the depth
	// prepass takes as the strength of its dithered alpha mask (ID 107762 + 0xB84, AlphaTestRef.w,
	// for multi-texture landscape). The engine raises it from 0 only for the cells of its own grid.
	// At 0 the prepass dithered the whole quad away and the lighting pass (depth test EQUAL) drew
	// nothing there: through the doorway the distant land showed where the street's ground was.
	void ShowLand(RE::TESObjectCELL* a_cell)
	{
		auto* land = a_cell && a_cell->IsExteriorCell() ? a_cell->GetRuntimeData().cellLand : nullptr;
		auto* data = land ? land->loadedData : nullptr;
		for (int quad = 0; data && quad < 4; ++quad) {
			if (!data->mesh[quad]) {
				continue;
			}
			RE::BSVisit::TraverseScenegraphGeometries(data->mesh[quad], [](RE::BSGeometry* a_shape) {
				if (auto* property = netimmerse_cast<RE::BSLightingShaderProperty*>(a_shape->GetGeometryRuntimeData().shaderProperty.get())) {
					property->unk108 = 1.0f;
				}
				return RE::BSVisit::BSVisitControl::kContinue;
			});
		}
	}

	void BuildLand(RE::TESObjectCELL* a_cell)
	{
		a_cell->GetRuntimeData().cellLand->LoadVertices(true, true);
		ShowLand(a_cell);
	}

	// Whether the engine animates a_cell's references itself: only for the interior the player is
	// in, or else for the grid's cells (TES, ID 13325).
	bool AnimatedByEngine(const RE::TESObjectCELL* a_cell)
	{
		auto* tes = RE::TES::GetSingleton();
		if (tes->interiorCell) {
			return a_cell == tes->interiorCell;
		}
		for (std::uint32_t x = 0; x < tes->gridCells->length; ++x) {
			for (std::uint32_t y = 0; y < tes->gridCells->length; ++y) {
				if (tes->gridCells->GetCell(x, y) == a_cell) {
					return true;
				}
			}
		}
		return false;
	}

	// What the engine does each frame for the cells the player is in, over the cell's animated
	// references (LOADED_CELL_DATA +0x40): their animation graphs (ID 18900), and a selective update
	// of their 3D by the frame's time, which runs their controllers. Without it the fire in Understone
	// Keep's braziers stood still behind the doorway (SE) or never started (AE). The engine's
	// per-reference update (ID 18894) isn't called for that: it skipped these references (it also
	// checks the 3D's room against the player's visible rooms).
	//
	// The particle systems aren't moved by the update itself: it returns flag 0x100 for a 3D that has
	// some, and ID 18894 then queues it (ID 19366) for the jobs that simulate them (ID 19387). Without
	// the queue the room's particles stood where they were when it was merged, still and out of
	// the doorway: no flames in the Bannered Mare's hearth seen from the street.
	void AnimateReferences(RE::TESObjectCELL* a_cell)
	{
		if (AnimatedByEngine(a_cell)) {
			return;
		}
		static REL::Relocation<void (*)(RE::TESObjectCELL*)> animate{ REL::RelocationID(18469, 18900) };
		static REL::Relocation<const float*>                 frameTime{ REL::RelocationID(514188, 400333) };
		static REL::Relocation<void (*)(RE::NiAVObject*)>    queueParticles{ REL::RelocationID(18952, 19366) };
		animate(a_cell);
		for (const auto& handle : a_cell->GetRuntimeData().loadedData->unk040) {
			const auto ref = handle.get();
			if (auto* object = ref ? ref->Get3D2() : nullptr) {
				// Anew for each, with ID 18894's flags: the update writes flags back into it.
				RE::NiUpdateData data{ *frameTime, RE::NiUpdateData::Flag::kNone };
				reinterpret_cast<std::uint32_t&>(data.flags) = 2;
				object->UpdateSelectedDownwardPass(data, 0);
				if (reinterpret_cast<std::uint32_t&>(data.flags) & 0x100) {
					queueParticles(object);
				}
			}
		}
	}
}

namespace Cell
{
	RE::NiAVObject* RemoteCell::Cell3D(const RE::TESObjectCELL* a_cell)
	{
		auto* loaded = a_cell ? a_cell->GetRuntimeData().loadedData : nullptr;
		return loaded ? loaded->cell3D.get() : nullptr;
	}

	bool RemoteCell::Attachable(const RE::TESObjectCELL* a_cell)
	{
		// Attached/Attaching by the engine means it's (becoming) a current cell; never steal it.
		const auto state = a_cell ? a_cell->cellState.get() : CellState::kAttached;
		return a_cell && a_cell != RE::PlayerCharacter::GetSingleton()->GetParentCell() && state != CellState::kAttached && state != CellState::kAttaching &&
		       state != CellState::kDetaching;
	}

	RE::NiNode* RemoteCell::KeptRoot()
	{
		if (!keptRoot) {
			keptRoot.reset(RE::NiNode::Create(0));
		}
		return keptRoot.get();
	}

	void RemoteCell::TakeRoomLights(RE::ShadowSceneNode* a_scene, const RE::NiAVObject* a_cell3D)
	{
		LightScene::Dispose(handedRoomLights);
		handedRoomShadowLights.clear();
		// Not the player's own (a torch, a spell in hand): the engine makes those where the player is.
		auto*      player = RE::PlayerCharacter::GetSingleton();
		const auto ofRoom = [&](const RE::BSLight* a_light) {
			return LightScene::LightUnder(a_light, a_cell3D) && !LightScene::LightUnder(a_light, player->Get3D(false)) && !LightScene::LightUnder(a_light, player->Get3D(true));
		};
		handedRoomLights = LightScene::Take(a_scene, ofRoom);
		// Left in the scene, whose own removal lets go of their shadow maps.
		for (auto& light : a_scene->GetRuntimeData().activeShadowLights) {
			if (light && ofRoom(light.get())) {
				handedRoomShadowLights.emplace_back(light.get());
			}
		}
	}

	void RemoteCell::ReturnHandedRoom()
	{
		auto* cell = std::exchange(handedRoom, nullptr);
		roomTaken = nullptr;
		if (!cell) {
			return;
		}
		RE::NiPointer<RE::NiAVObject> cell3D(Cell3D(cell));
		if (cell->cellState.get() == CellState::kAttached && cell3D->parent == keptRoot.get()) {
			keptRoot->DetachChild(cell3D.get());
			RE::TES::GetSingleton()->objRoot->AttachChild(cell3D.get(), true);
			DetachCell(cell, true);
		}
		LightScene::Dispose(handedRoomLights);
		handedRoomShadowLights.clear();
		logger::warn("preload: {} handed over attached wasn't taken by the engine; detached", Probe::DescribeCell(cell));
	}

	namespace
	{
		std::uint64_t CellKey(std::int32_t a_x, std::int32_t a_y)
		{
			return (static_cast<std::uint64_t>(static_cast<std::uint32_t>(a_x)) << 32) | static_cast<std::uint32_t>(a_y);
		}

		std::uint64_t CellKeyAt(const RE::NiPoint3& a_pos)
		{
			return CellKey(static_cast<std::int32_t>(std::floor(a_pos.x / 4096.0f)), static_cast<std::int32_t>(std::floor(a_pos.y / 4096.0f)));
		}
	}

	void RemoteCell::FindPersistent(const std::vector<RE::TESObjectCELL*>& a_cells)
	{
		persistentCandidates.cells = a_cells;
		persistentCandidates.refs.clear();
		auto* first = a_cells.empty() ? nullptr : a_cells.front();
		auto* world = first && !first->IsInteriorCell() ? first->GetRuntimeData().worldSpace : nullptr;
		if (!world || !world->persistentCell) {
			return;
		}
		std::unordered_set<std::uint64_t> shown;
		for (auto* cell : a_cells) {
			if (auto* coordinates = cell->IsInteriorCell() ? nullptr : cell->GetCoordinates()) {
				shown.insert(CellKey(coordinates->cellX, coordinates->cellY));
			}
		}
		world->persistentCell->ForEachReference([&](RE::TESObjectREFR* a_ref) {
			if (a_ref && !a_ref->As<RE::Actor>() && shown.contains(CellKeyAt(a_ref->GetPosition()))) {
				persistentCandidates.refs.emplace_back(a_ref);
			}
			return RE::BSContainer::ForEachResult::kContinue;
		});
	}

	RemoteCell::PersistentByCell RemoteCell::PersistentIn(int& a_newlyQueued)
	{
		PersistentByCell found;
		std::unordered_map<std::uint64_t, const RE::TESObjectCELL*> byCoordinates;
		for (auto* cell : persistentCandidates.cells) {
			if (auto* coordinates = cell->IsInteriorCell() ? nullptr : cell->GetCoordinates()) {
				byCoordinates.emplace(CellKey(coordinates->cellX, coordinates->cellY), cell);
			}
		}
		// The engine's model loader, as TESObjectREFR::Enable (ID 19800) queues a reference's 3D:
		// read on its loader threads, set on the main thread when done.
		static REL::Relocation<void**>                                                     modelLoader{ REL::RelocationID(514183, 400332) };
		static REL::Relocation<void (*)(void*, RE::TESObjectREFR*, std::uint32_t, bool)> queueReference{ REL::RelocationID(12910, 13057) };
		static REL::Relocation<std::uint32_t (*)(RE::TES*, RE::TESObjectCELL*, std::uint32_t)> loadPriority{ REL::RelocationID(13176, 13321) };
		int queued = 0, loadedHere = 0;
		for (const auto& candidate : persistentCandidates.refs) {
			auto* const      ref = candidate.get();
			const RE::FormID id = ref->GetFormID();
			const auto       cell = byCoordinates.find(CellKeyAt(ref->GetPosition()));
			if (cell == byCoordinates.end()) {
				continue;
			}
			// A game loaded indoors after being outdoors in the same session leaves them without 3D
			// (a fresh start doesn't): Belethor's house with its porch, the paving of Whiterun's
			// market were missing from the view out, and with no collision under the door the
			// player walking out was put 135 units down in the stream below the porch. Queued here
			// for the engine's loader: loaded on the main thread, 137 of them around Whiterun's gate
			// stopped the game for 0.8 s. The queue counts each in its cell's queued references
			// (ID 19151), which the readiness in Update waits for, and the loader counts it off when
			// it is done, with 3D or without (a model it can't load).
			// Leave unloaded door models for the native attach.
			if (!ref->Get3D()) {
				auto* base = ref->GetBaseObject();
				auto* model = base ? base->As<RE::TESModel>() : nullptr;
				if (!model || !model->GetModel() || !model->GetModel()[0] || base->Is(RE::FormType::Door) || ref->IsDisabled() || ref->IsDeleted() ||
					static_cast<RE::TESObject*>(base)->IsMarker()) {
					continue;
				}
				// Once per attach: queued again at every look, one the loader finished without 3D would
				// be counted in its cell anew each time, and the space never counted as loaded.
				// A reference still filed under a cell without loaded data (the worldspace's persistent
				// cell) has nowhere to be counted (ID 19151 crashed on it): loaded here.
				auto* parent = ref->GetParentCell();
				if (parent && parent->GetRuntimeData().loadedData) {
					if (persistentQueued.insert(id).second) {
						queueReference(*modelLoader, ref, loadPriority(RE::TES::GetSingleton(), parent, 0), false);
						++queued;
					}
					continue;
				}
				// Once per attach too: a model that gives no 3D was read from disk again on the main
				// thread four times a second.
				if (!persistentLoadTried.insert(id).second) {
					continue;
				}
				ref->Load3D(false);
				if (!ref->Get3D()) {
					continue;
				}
				++loadedHere;
			}
			found[cell->second].push_back(id);
		}
		a_newlyQueued = queued;
		if (loadedHere) {
			logger::info("preload: 3D of {} persistent reference(s) without a loaded cell loaded at once", loadedHere);
		}
		return found;
	}

	int RemoteCell::AdoptPersistent(RE::TESObjectCELL* a_cell, const PersistentByCell& a_persistent)
	{
		// Outdoors, persistent references (a house, its porch: Riverwood's Trader) belong to the
		// worldspace's persistent cell; the grid attaches their 3D to the cell they stand in. When the
		// player goes inside, the engine takes them off it (some frames after the cell change), and
		// the cell alone left a hole where the building was. Their 3D still exists, unparented:
		// hang it under the cell again. Repeated from Update for the ones taken off later.
		auto* cell3D = Cell3D(a_cell) ? Cell3D(a_cell)->AsNode() : nullptr;
		const auto refs = a_persistent.find(a_cell);
		if (!cell3D || refs == a_persistent.end()) {
			return 0;
		}
		auto* root = scene.get();
		auto* havokWorld = a_cell->GetbhkWorld();
		int   restored = 0;
		int   hung = 0;
		for (const auto id : refs->second) {
			auto* ref = RE::TESForm::LookupByID<RE::TESObjectREFR>(id);
			auto* object = ref ? ref->Get3D() : nullptr;
			if (!object) {
				continue;
			}
			// The 3D may hang in a node the engine took off the scene as a whole (the persistent
			// cell's own); that node is what goes under the staging scene.
			RE::NiAVObject* top = object;
			while (top->parent) {
				top = top->parent;
			}
			if (top != root && top->AsNode() != RE::Main::WorldRootNode()) {
				root->AttachChild(top, true);
				borrowedPersistent.emplace_back(top);
				++hung;
			}
			// Their collision went with them: the engine took their bodies out of the worldspace's
			// Havok world too. Whiterun's market street is one (WRMainRoadMarket): simulated from
			// indoors, the people walking on it sank through it to the land 100 units below, and
			// were seen up to their heads in the ground, also after walking out. Put back in.
			if (havokWorld && !ref->As<RE::Actor>()) {
				RE::BSVisit::TraverseScenegraphObjects(object, [&](RE::NiAVObject* a_object) {
					auto* collision = a_object->collisionObject ? netimmerse_cast<RE::bhkNiCollisionObject*>(a_object->collisionObject.get()) : nullptr;
					auto* body = collision ? collision->body.get() : nullptr;
					if (body && !body->GetWorld1()) {
						body->MoveToWorld(havokWorld);
						++restored;
					}
					return RE::BSVisit::BSVisitControl::kContinue;
				});
			}
		}
		if (restored) {
			logger::info("preload: {} collision object(s) of persistent references put back into {:08X}'s Havok world", restored, a_cell->GetFormID());
		}
		return hung;
	}

	void RemoteCell::AttachOne(RE::TESObjectCELL* a_cell)
	{
		// 19111 loads the cell's temporary references (no-op when loaded); 18976 attaches it
		// under a parent node of our choosing; 19063 finishes the attach (state -> Attached).
		REL::Relocation<bool (*)(RE::TESObjectCELL*)>               loadTempData{ REL::RelocationID(18637, 19111) };
		REL::Relocation<void (*)(RE::TESObjectCELL*, RE::NiNode*)> attachCell{ REL::RelocationID(18518, 18976) };
		REL::Relocation<std::uint8_t (*)(RE::TESObjectCELL*, bool)> finishAttach{ REL::RelocationID(18594, 19063) };
		// The native attach would install the preloaded cell's occlusion graph in
		// the world scene and clear the current cell's lights. AttachGraphHook
		// keeps the existing graph active until the player travels.
		auto* worldScene = RE::BSShaderManager::State::GetSingleton().shadowSceneNode[0];
		auto* worldGraph = worldScene ? worldScene->GetRuntimeData().portalGraph : nullptr;
		loadTempData(a_cell);
		attachingRemote = true;
		attachCell(a_cell, scene.get());
		finishAttach(a_cell, true);
		attachingRemote = false;
		// The land's meshes are built only when the engine loads a cell into its own grid (IDs 13285
		// and 13427 call this right after 19063), which a remote cell never goes through: a street
		// read from disk while the player is indoors (a game loaded in a room) had no ground through
		// the doorway until the player had been outside once. A land already built is left as it is.
		// Not GetLand(): it makes an empty land for a cell whose own is not loaded, built flat at
		// the engine's "no data" height of -27000 units.
		auto* land = a_cell->IsExteriorCell() ? a_cell->GetRuntimeData().cellLand : nullptr;
		if (land && land->data.flags.any(RE::OBJ_LAND::Flag::kVertexNormals_HeightMap, RE::OBJ_LAND::Flag::kVertexColors, RE::OBJ_LAND::Flag::kLayers, RE::OBJ_LAND::Flag::kMPCD)) {
			if (land->loadedData) {
				land->LoadVertices(true, true);
			} else {
				landPending.push_back(a_cell);
			}
		}
		ShowLand(a_cell);
		if (worldScene) {
			worldScene->SetPortalGraph(worldGraph);
		}
		cells.push_back(a_cell);
		held.push_back(a_cell);

		// High process so the engine runs full AI, animation and movement for its NPCs; it does
		// not demote them again while the cell stays attached.
		if (a_cell->IsInteriorCell()) {
			for (auto* actor : ActorsIn(a_cell)) {
				if (!actor->IsDead()) {
					actor->MoveToHigh();
				}
			}
		}
		// A light ref creates its light when its 3D loads. In a cell that is still loaded from an
		// earlier visit nothing loads, and the lights the engine removed when the player left were
		// never made again: the cell would be handed off unlit. TES::SetCurrentCell recreates them with
		// ID 19059 (cell, true), which runs ID 19678 (CreatePointLight) for each reference with 3D;
		// they land in the world scene and are adopted like any other.
		REL::Relocation<void (*)(RE::TESObjectCELL*, bool)> attachRefLights{ REL::RelocationID(18590, 19059) };
		attachRefLights(a_cell, true);
		adoptedLights += LightScene::Adopt(scene.get(), Cell3D(a_cell));
	}

	void RemoteCell::BeginAttach()
	{
		scene = LightScene::Create();
		adoptedLights = 0;
		persistentQueued.clear();
		persistentLoadTried.clear();
		persistentCandidates = {};
		persistentCheck = 0.0f;
		roundNext = 0;
		roundPersistent.clear();
	}

	bool RemoteCell::Attach(RE::TESObjectCELL* a_cell)
	{
		if (!cells.empty() || !Attachable(a_cell) || !a_cell->IsInteriorCell()) {
			return false;
		}
		BeginAttach();
		const bool preloaded = Cell3D(a_cell) != nullptr;
		const auto worldLights = LightScene::WorldLights();
		AttachOne(a_cell);
		CompleteAttach(a_cell, preloaded, worldLights);
		return true;
	}

	bool RemoteCell::BeginExteriorAttach(RE::TESObjectCELL* a_cell)
	{
		if (!exteriorActorStagingInstalled || !cells.empty() || !Attachable(a_cell) || a_cell->IsInteriorCell()) {
			return false;
		}
		auto* world = a_cell->GetRuntimeData().worldSpace;
		const auto* coordinates = a_cell->GetCoordinates();
		if (!world || !coordinates) {
			return false;
		}
		const auto worldLights = LightScene::WorldLights();
		if (world->LoadCell(static_cast<std::int16_t>(coordinates->cellX), static_cast<std::int16_t>(coordinates->cellY)) != a_cell) {
			RestoreWorldLights(worldLights);
			return false;
		}
		BeginAttach();
		preloadExterior = true;
		stagedExterior.store((static_cast<std::uint64_t>(world->GetFormID()) << 32) |
			(static_cast<std::uint64_t>(static_cast<std::uint16_t>(coordinates->cellX)) << 16) |
			static_cast<std::uint16_t>(coordinates->cellY), std::memory_order_release);
		exteriorAttach = ExteriorAttach{ 0, Cell3D(a_cell) != nullptr };
		AttachOne(a_cell);
		RestoreWorldLights(worldLights);
		return true;
	}

	bool RemoteCell::ContinueExteriorAttach()
	{
		if (!exteriorAttach) {
			return false;
		}
		if (!Healthy()) {
			Release();
			return false;
		}
		constexpr int side = 2 * kNeighbourRadius + 1;
		constexpr int count = side * side;
		auto* primary = cells.front();
		const auto worldLights = LightScene::WorldLights();
		auto& progress = *exteriorAttach;
		if (progress.next == count) {
			const bool preloaded = progress.preloaded;
			exteriorAttach.reset();
			CompleteAttach(primary, preloaded, worldLights);
			return true;
		}
		if (progress.next == count / 2) {
			++progress.next;  // The centre came from BeginExteriorAttach.
		}
		const int next = progress.next++;
		auto* world = primary->GetRuntimeData().worldSpace;
		const auto* coordinates = primary->GetCoordinates();
		auto* neighbour = world->LoadCell(static_cast<std::int16_t>(coordinates->cellX + next % side - kNeighbourRadius),
			static_cast<std::int16_t>(coordinates->cellY + next / side - kNeighbourRadius));
		if (neighbour && Attachable(neighbour)) {
			progress.preloaded &= Cell3D(neighbour) != nullptr;
			AttachOne(neighbour);
		}
		RestoreWorldLights(worldLights);
		return false;
	}

	void RemoteCell::CompleteAttach(RE::TESObjectCELL* a_cell, bool a_preloaded, const std::vector<RE::NiPointer<RE::BSLight>>& a_worldLights)
	{
		prewarmCells.clear();
		prewarmLand = nullptr;
		worldMapClouds.reset();
		// Warm the cells of the arrival grid beyond the staged neighbourhood, too.
		prewarmModel = !a_cell->IsInteriorCell();
		if (prewarmModel) {
			const auto* coordinates = a_cell->GetCoordinates();
			const int   radius = static_cast<int>(RE::GetINISetting("uGridsToLoad:General")->data.u) / 2;
			for (int dy = -radius; dy <= radius; ++dy) {
				for (int dx = -radius; dx <= radius; ++dx) {
					prewarmCells.emplace_back(static_cast<std::int16_t>(coordinates->cellX + dx), static_cast<std::int16_t>(coordinates->cellY + dy));
				}
			}
		}
		// All the cells' persistent references in one pass over the worldspace's persistent cell
		// (thousands of references in a city): done per cell, it was most of an attach.
		{
#ifdef NO_ROOM_LOADING_DEV
			const Perf::Scope scope("attach persistent");
#endif
			int               newlyQueued = 0;
			FindPersistent(cells);
			const auto persistent = PersistentIn(newlyQueued);
			if (newlyQueued) {
				logger::info("preload: 3D of {} persistent reference(s) queued for loading", newlyQueued);
			}
			for (auto* cell : cells) {
				// Their lights (a lantern on a house) come with them.
				if (AdoptPersistent(cell, persistent)) {
					adoptedLights += LightScene::Adopt(scene.get(), Cell3D(cell));
				}
			}
		}
		RestoreWorldLights(a_worldLights);
		quietRequired = !a_preloaded ? kQuietSecondsRequired :
			a_cell->IsInteriorCell() ? kQuietSecondsPreloaded : kQuietSecondsLeftCell;
		quietSeconds = 0.0f;
		// Per remote space: carried over, a queue the previous cell left stuck at the same count
		// made the next one count as loaded before it had loaded anything.
		lastQueued = 0;
		stuckSeconds = 0.0f;
		ready = false;
		readySeconds = 0.0f;
		itemsChecked = false;
		logger::info("preload: attached {} (+{} neighbouring cells, {} lights)", Probe::DescribeCell(a_cell), cells.size() - 1, adoptedLights);
	}

	void RemoteCell::RestoreWorldLights(const std::vector<RE::NiPointer<RE::BSLight>>& a_worldLights) const
	{
		if (auto* worldScene = RE::BSShaderManager::State::GetSingleton().shadowSceneNode[0]) {
			const auto kept = LightScene::WorldLights();
			// A recently visited cell's lights can still be in the world scene. Restoring any light
			// adopted by the staged scene would register it in both.
			const auto ofRemote = [&](const RE::NiPointer<RE::BSLight>& a_light) {
				for (const RE::NiAVObject* node = a_light->light.get(); node; node = node->parent) {
					if (std::ranges::any_of(cells, [&](RE::TESObjectCELL* a_cell) { return Cell3D(a_cell) == node; })) {
						return true;
					}
				}
				return false;
			};
			int restored = 0;
			for (const auto& light : a_worldLights) {
				if (std::ranges::find(kept, light) == kept.end() && !ofRemote(light)) {
					worldScene->AddLight(light.get());
					++restored;
				}
			}
			if (restored) {
				logger::info("preload: {} world light(s) put back after the attach", restored);
			}
		}
	}

	void RemoteCell::ShowFadedIn(RE::NiAVObject* a_root)
	{
		if (auto* fade = a_root->AsFadeNode()) {
			fade->GetRuntimeData().currentFade = 1.0f;
			return;
		}
		if (auto* node = a_root->AsNode()) {
			for (auto& child : node->GetChildren()) {
				if (child) {
					ShowFadedIn(child.get());
				}
			}
		}
	}

	bool RemoteCell::Healthy() const
	{
		auto* root = scene.get();
		return root && !cells.empty() && std::ranges::all_of(cells, [&](RE::TESObjectCELL* a_cell) {
			auto* cell3D = Cell3D(a_cell);
			return a_cell->cellState.get() == CellState::kAttached && cell3D && cell3D->parent == root;
		});
	}

	bool RemoteCell::FullyLoaded() const
	{
		return !IsExteriorAttaching() && !cells.empty() && ready;
	}

	void RemoteCell::HangAlwaysRender(RE::TESObjectCELL* a_cell)
	{
		auto* loaded = a_cell->GetRuntimeData().loadedData;
		auto* graph = loaded ? loaded->portalGraph.get() : nullptr;
		auto* cell3D = Cell3D(a_cell) ? Cell3D(a_cell)->AsNode() : nullptr;
		if (!graph || !cell3D) {
			return;
		}
		auto holder = std::ranges::find_if(alwaysRenderHolders, [&](const auto& a_holder) { return a_holder->parent == cell3D; });
		int  hung = 0;
		// Also those still waiting to be taken in: the graph takes in 3D finished after the attach
		// only while it is the scene's (Mistveil Keep's steps, loaded a moment late).
		std::vector<RE::NiAVObject*> objects;
		for (const auto* list : { &graph->alwaysRenderChildren, &graph->pendingAlwaysRenderAdds }) {
			for (const auto& object : *list) {
				objects.push_back(object.get());
			}
		}
		for (const auto& removed : graph->pendingAlwaysRenderRemoves) {
			std::erase(objects, removed.get());
		}
		for (auto* object : objects) {
			if (!object || object->parent) {
				continue;
			}
			if (holder == alwaysRenderHolders.end()) {
				RE::NiPointer<RE::NiNode> node(RE::NiNode::Create());
				node->name = "SeamlessAlwaysRender";
				// At the end: the main view's cull goes by the cell node's slots and leaves some
				// out (ID 36643), a free slot among them.
				cell3D->AttachChild(node.get(), false);
				alwaysRenderHolders.push_back(node);
				holder = std::prev(alwaysRenderHolders.end());
			}
			(*holder)->AttachChild(object, true);
			++hung;
		}
		if (hung) {
			RE::NiUpdateData update;
			(*holder)->Update(update);
			logger::info("preload: {} always-drawn object(s) of {} hung into its 3D", hung, Probe::DescribeCell(a_cell));
		}
	}

	void RemoteCell::UnhangAlwaysRender()
	{
		// Back as the engine keeps them, unparented, where they stand in their cell.
		for (auto& holder : alwaysRenderHolders) {
			std::vector<RE::NiPointer<RE::NiAVObject>> children;
			for (auto& child : holder->GetChildren()) {
				if (child) {
					children.push_back(child);
				}
			}
			for (auto& child : children) {
				holder->DetachChild(child.get());
				RE::NiUpdateData update;
				child->Update(update);
			}
			if (holder->parent) {
				holder->parent->DetachChild(holder.get());
			}
		}
		alwaysRenderHolders.clear();
	}

	namespace
	{
		RE::hkpRigidBody* RigidOf(RE::bhkNiCollisionObject* a_collision)
		{
			auto* body = a_collision->body ? a_collision->body->AsBhkRigidBody() : nullptr;
			return body ? body->GetRigidBody() : nullptr;
		}

		bool Asleep(const RE::hkpRigidBody* a_rigid)
		{
			return a_rigid->simulationIsland && !a_rigid->simulationIsland->activeMark;
		}
	}

	void RemoteCell::RestoreLooseObjects()
	{
		// A held item's body is not held: whatever moved it meanwhile (woken while its shelf's
		// collision wasn't in the world yet, so it fell), handed back as it is the engine reads the
		// item's place from it, takes it for fallen out and sets it down on one marker of its cell. A
		// balcony's tables at the College were found in a pile in the yard after walking out of the
		// Hall of Countenance, once, not reproduced. Such a body is put back where its item is, and
		// back to sleep if it was asleep when taken.
		static REL::Relocation<void (*)(RE::hkpEntity*)> deactivate{ REL::RelocationID(60097, 60850) };
		const float                                      scale = RE::bhkWorld::GetWorldScale();
		std::vector<RE::TESObjectREFR*>                  moved;
		std::vector<RE::hkpRigidBody*>                   woken;
		for (auto& [object, stilled, flags, asleep] : stilledClutter) {
			*reinterpret_cast<std::uint32_t*>(&stilled->flags) = flags;
			Pristine::FlagsBack(stilled.get());
			auto* collision = object->collisionObject ? netimmerse_cast<RE::bhkNiCollisionObject*>(object->collisionObject.get()) : nullptr;
			if (collision != stilled.get()) {
				continue;
			}
			auto* rigid = RigidOf(collision);
			if (!rigid) {
				continue;
			}
			RE::hkVector4 at;
			collision->body->AsBhkRigidBody()->GetPosition(at);
			const RE::NiPoint3 bodyAt{ at.quad.m128_f32[0] / scale, at.quad.m128_f32[1] / scale, at.quad.m128_f32[2] / scale };
			// Further than a body's offset from its node (bhkRigidBodyT) can be.
			if (bodyAt.GetDistance(object->world.translate) > 100.0f) {
				auto* ref = RE::TESObjectREFR::FindReferenceFor3D(object.get());
				if (ref && std::ranges::find(moved, ref) == moved.end()) {
					moved.push_back(ref);
				}
			}
			if (asleep && !Asleep(rigid)) {
				woken.push_back(rigid);
			}
		}
		for (auto* ref : moved) {
			ref->Update3DPosition(true);
		}
		if (!woken.empty()) {
			RE::BSWriteLockGuard lock(cells.front()->GetbhkWorld()->worldLock);
			for (auto* rigid : woken) {
				deactivate(rigid);
			}
		}
		if (!moved.empty() || !woken.empty()) {
			logger::info("preload: {} held item(s) whose body had moved put back where they are recorded, {} body/bodies woken meanwhile put back to sleep", moved.size(), woken.size());
		}
		stilledClutter.clear();
	}

	void RemoteCell::Still(RE::NiAVObject* a_object, RE::bhkNiCollisionObject* a_collision)
	{
		auto* rigid = RigidOf(a_collision);
		stilledClutter.push_back({ RE::NiPointer<RE::NiAVObject>(a_object), RE::NiPointer<RE::bhkNiCollisionObject>(a_collision), a_collision->flags.underlying(), rigid && Asleep(rigid) });
		Pristine::FlagsChanged(a_collision, a_collision->flags.underlying());
		a_collision->flags.reset(RE::bhkNiCollisionObject::Flag::kActive, RE::bhkNiCollisionObject::Flag::kSyncOnUpdate);
	}

	void RemoteCell::Release(bool a_handOver)
	{
		if (IsExteriorAttaching()) {
			exteriorAttach.reset();
			a_handOver = false;
		}
		if (cells.empty()) {
			return;
		}
		landPending.clear();
		UnhangAlwaysRender();
		auto* tes = RE::TES::GetSingleton();
		auto* engineRoot = tes ? tes->objRoot : nullptr;
		const bool handRoom = a_handOver && engineRoot && cells.size() == 1 && cells.front()->IsInteriorCell();
		auto* root = scene.get();
		auto* here = RE::PlayerCharacter::GetSingleton()->GetParentCell();
		RestoreLooseObjects();
		if (handRoom) {
			TakeRoomLights(scene.get(), Cell3D(cells.front()));
		}
		LightScene::Clear(scene.get());
		// Persistent references' 3D goes back to how the engine left it (unparented); the grid
		// attaches it again when the player comes back out. Only if it is still ours: if the
		// engine has hung it into the world again meanwhile (the player came back out another
		// way), taking it off its parent would leave a hole where the building is.
		// Each stays listed until it hangs somewhere again (HangHandedPersistent). The list emptied
		// here and at every attach, the ones still waiting for their cell (those of a worldspace's
		// runtime cell, attached frames after the arrival) were forgotten when the room just left was
		// attached behind its door 3 ms later: Dragonsreach's entrance, its bridge and the walls
		// round it had 3D that hung nowhere, also after loading a save.
		const auto handBack = [](RE::TESObjectREFR* a_ref) {
			if (!std::ranges::contains(handedPersistent, a_ref->GetFormID())) {
				handedPersistent.push_back(a_ref->GetFormID());
			}
		};
		for (auto& object : borrowedPersistent) {
			if (object->parent == root) {
				root->DetachChild(object.get());
			}
			// A reference's own 3D, not a node of the engine's that holds several: one we loaded
			// (PersistentIn), which the engine's attach of its cell on walking out leaves where it is.
			// Not only when handed over: let go first and then walked out the engine's way (the door
			// walked into before the street was there, or shut and opened again quickly), Riften's
			// canal walk and houses outside Beggar's Row were gone and the player fell into the canal.
			if (auto* ref = RE::TESObjectREFR::FindReferenceFor3D(object.get()); ref && ref->Get3D() == object.get()) {
				handBack(ref);
			}
		}
		borrowedPersistent.clear();
		worldMapClouds.reset();
#ifdef NO_ROOM_LOADING_DEV
		const Perf::Scope detachScope("release: detach");
#endif
		for (auto* cell : cells | std::views::reverse) {
			auto* cell3D = Cell3D(cell);
			if (handRoom && cell3D && cell3D->parent == root && cell->cellState.get() == CellState::kAttached && cell != here) {
				// In no scene until the engine hangs it under its root (RoomAttachHook): hung there now,
				// its shapes would wait in the world scene's list of new geometry, which the change of
				// room graph on the way empties, and never be paired with the room's lights.
				RE::NiPointer<RE::NiAVObject> keep(cell3D);
				root->DetachChild(cell3D);
				KeptRoot()->AttachChild(cell3D, true);
				handedRoom = cell;
			} else if (cell3D && cell3D->parent == root && cell != here) {
				// Off our root *before* the engine detach: detaching with cell3D still under our root
				// crashed seconds later (S2f). If the engine has meanwhile re-parented the cell (the
				// player walked in normally), it owns it now and we only forget it.
				root->DetachChild(cell3D);
				DetachCell(cell, true);
			} else {
				logger::info("preload: forgot {} (taken over by the engine)", Probe::DescribeCell(cell));
			}
		}
		for (auto* cell : cells) {
			std::erase(held, cell);
		}
		logger::info("preload: released {} (+{} neighbouring cells)", Probe::DescribeCell(cells.front()), cells.size() - 1);
		cells.clear();
		if (preloadExterior) {
			stagedExterior.store(0, std::memory_order_release);
			preloadExterior = false;
		}
		roundNext = 0;
		roundPersistent.clear();
		persistentCandidates = {};
		adoptedLights = 0;
		LightScene::Retire(std::move(scene));
	}

	// Loading a save takes the worldspace left down, its portal graph with it, and then moves the
	// actors the save has elsewhere into their cells. A cell still loaded counts for that as one to
	// hang the actor's 3D into (ID 13308), which needs the graph (ID 19165 via ID 19167): an elk
	// that wandered from Helgen's street into a detached cell kept its 3D; loading a save then
	// crashed on it. Unloading detached cells here (ID 13721) lets the save reload them.
	void RemoteCell::UnloadDetachedExteriors()
	{
		std::vector<RE::TESObjectCELL*> detached;
		std::vector<RE::TESObjectCELL*> skyCells;
		for (auto* world : RE::TESDataHandler::GetSingleton()->GetFormArray<RE::TESWorldSpace>()) {
			if (world && world->skyCell) {
				skyCells.push_back(world->skyCell);
			}
		}
		{
			auto [forms, lock] = RE::TESForm::GetAllForms();
			RE::BSReadLockGuard guard(lock);
			for (auto& [id, form] : *forms) {
				auto* cell = form->As<RE::TESObjectCELL>();
				// Not a worldspace's sky cell: the load's change of worldspace (ID 13315 + 0x1EB) gives
				// it the new worldspace's room graph without looking whether it is loaded, when the
				// two worldspaces share it (Windhelm's and Solitude's: a crash loading from Sadri's
				// Used Wares into Solitude).
				if (cell && !cell->IsInteriorCell() && cell->cellState.get() == CellState::kUnattached && std::ranges::find(skyCells, cell) == skyCells.end()) {
					detached.push_back(cell);
				}
			}
		}
		REL::Relocation<void (*)(RE::TES*, RE::TESObjectCELL*)> unloadCell{ REL::RelocationID(13623, 13721) };
		// Out of the engine's buffer of exterior cells first (TES + 0xD0, kept packed: ID 13368 stops
		// at the first empty slot), as the engine empties a slot it unloads. Left in, a cell made at
		// runtime (Markarth's 'Wilderness') was freed by the unload and unloaded once more from its
		// slot when the load pushed it off the end (ID 13434 -> 13721 -> 19130 on freed memory).
		auto*      tes = RE::TES::GetSingleton();
		const auto slots = RE::GetINISetting("uExterior Cell Buffer:General")->data.u;
		std::uint32_t kept = 0;
		for (std::uint32_t i = 0; i < slots; ++i) {
			auto* cell = std::exchange(tes->exteriorBuffer[i], nullptr);
			if (cell && std::ranges::find(detached, cell) == detached.end()) {
				tes->exteriorBuffer[kept++] = cell;
			}
		}
		for (auto* cell : detached) {
			unloadCell(tes, cell);
		}
		logger::info("preload: {} detached exterior cell(s) unloaded before the world is replaced", detached.size());
	}

	void RemoteCell::HangHandedPersistent()
	{
		// Loaded by us while the player was indoors (a game loaded in a room after being outdoors in
		// the same session), their 3D hung under the street. Handed over, it hung nowhere: the
		// engine attaching their cell on the way out hangs only the 3D it loads itself, and Markarth's
		// ground and rocks outside the Smelter Overseer's House were gone, only their collision left.
		// ID 19165 is what the engine's cell attach (ID 18976, through ID 19187) puts each one in with.
		REL::Relocation<void (*)(RE::TESObjectCELL*, RE::TESObjectREFR*, bool, bool)> attachRef3D{ REL::RelocationID(18683, 19165) };
		int hung = 0;
		std::erase_if(handedPersistent, [&](RE::FormID a_id) {
			auto* ref = RE::TESForm::LookupByID<RE::TESObjectREFR>(a_id);
			auto* object = ref ? ref->Get3D() : nullptr;
			if (!object || object->parent) {
				return true;
			}
			// Kept for when the engine has attached it (after its loading screen, some frames on).
			// (ID 19165 crashed on a cell without 3D.)
			auto* cell = ref->GetParentCell();
			if (!Cell3D(cell) || cell->cellState.get() != CellState::kAttached) {
				return false;
			}
			attachRef3D(cell, ref, true, false);
			++hung;
			return true;
		});
		if (hung) {
			logger::info("preload: {} persistent reference(s) hung into their cells after walking out, {} waiting for their cell", hung, handedPersistent.size());
		}
	}

	void RemoteCell::Update(float a_delta)
	{
#ifdef NO_ROOM_LOADING_DEV
		const Perf::Scope scope("remote update");
#endif
		if (IsExteriorAttaching()) {
			return;
		}
		if (!Healthy()) {
			return;
		}
		if (!landPending.empty()) {
			BuildLand(landPending.back());
			landPending.pop_back();
		}
		// Readiness. refsFullyLoaded is useless here: the engine sets it (ID 19146, which also fires
		// TESCellFullyLoadedEvent) only from its per-frame update of *current* cells (ID 18895). The
		// load queues alone aren't enough either: right after the attach they are still 0 because
		// nothing has been queued yet, and drawing then crashed on half-built geometry. So require
		// them to stay empty for a while.
		// The persistent references queued for their 3D (PersistentIn) are counted in their cells too.
		bool quiet = std::ranges::all_of(cells, [](RE::TESObjectCELL* a_cell) {
			auto* loaded = a_cell->GetRuntimeData().loadedData;
			return loaded && loaded->queuedRefCount == 0 && loaded->criticalQueuedRefCount == 0;
		});
		// A reference can stay queued for good in a cell the player isn't in (seen with actors of
		// a random encounter standing at Whiterun's gate: no 3D, ever); the doorway then never
		// opened. Queues that haven't moved for a while count as done.
		int queued = 0;
		for (auto* cell : cells) {
			if (auto* loaded = cell->GetRuntimeData().loadedData) {
				queued += static_cast<int>(loaded->queuedRefCount) + static_cast<int>(loaded->criticalQueuedRefCount);
			} else {
				queued = -1;
				break;
			}
		}
		stuckSeconds = queued > 0 && queued == lastQueued ? stuckSeconds + a_delta : 0.0f;
		lastQueued = queued;
		quiet |= stuckSeconds > 5.0f;
		quietSeconds = quiet ? quietSeconds + a_delta : 0.0f;
		// Ready once, ready until released. References loading later (someone walking into the
		// street) are drawn once the engine has attached their finished 3D; counting them as "not
		// loaded" again blanked the whole doorway until the queues had been quiet for a while.
		if (!ready && landPending.empty() && quietSeconds >= quietRequired) {
			ready = true;
			logger::info("preload: remote cell ready");
		}
		if (ready && (readySeconds += a_delta) > 2.0f && !std::exchange(itemsChecked, true)) {
			CheckLooseItems();
		}
		int late = 0;
		// Every quarter of a second each cell is looked over (Check, below): one cell per frame,
		// a round at a time. All nine of a street in one frame took ~2 ms, four times a second,
		// felt as judder. While the space is still loading every cell is looked over every frame.
		const bool loading = quietSeconds < 3.0f;
		// Once an interior settles, stop updating its visuals until the native handoff.
		if (paused && !loading) {
			return;
		}
		if (roundNext == 0 && (persistentCheck -= a_delta) <= 0.0f) {
			persistentCheck = 0.25f;
			roundNext = cells.size();
			int newlyQueued = 0;
			if (cells != persistentCandidates.cells) {
				FindPersistent(cells);
			}
			roundPersistent = PersistentIn(newlyQueued);
		}
		RE::TESObjectCELL* checked = nullptr;
		if (roundNext > 0) {
			checked = cells[cells.size() - roundNext--];
			AdoptPersistent(checked, roundPersistent);
		}
		for (auto* cell : cells) {
			// The engine fades references in only in the cells the player is in; in a remote cell
			// freshly loaded 3D would stay invisible (after loading a game indoors, most of the
			// village outside the door was missing).
			if (cell == checked || loading) {
				if (cell->IsInteriorCell() && cell != RE::PlayerCharacter::GetSingleton()->GetParentCell()) {
					HangAlwaysRender(cell);
				}
				if (auto* cell3D = Cell3D(cell)) {
					ShowFadedIn(cell3D);
				}
				if (!cell->IsInteriorCell()) {
					StillLooseObjects(cell);
					ShowLand(cell);
				}
			}
			if (cell->IsInteriorCell()) {
				AnimateReferences(cell);
			}
			late += LightScene::Adopt(scene.get(), Cell3D(cell));
			// The engine only animates the lights of references in current cells; a light that
			// flickers or pulses (most of a Lux interior) starts with a negative fade as "not
			// updated yet" and stays dark until its reference's light update runs.
			cell->ForEachReference([](RE::TESObjectREFR* a_ref) {
				auto* base = a_ref ? a_ref->GetBaseObject() : nullptr;
				if (base && base->Is(RE::FormType::Light) && a_ref->Get3D()) {
					a_ref->UpdateRefLight();
				}
				return RE::BSContainer::ForEachResult::kContinue;
			});
		}
		if (late) {
			adoptedLights += late;
			logger::info("preload: adopted {} late light(s), {} in total", late, adoptedLights);
		}
		auto* primary = cells.front();
		// A street's world's broadphase follows it from the moment it is attached, not from its
		// first step: never stepped indoors (no ground found yet), it lay outside at Winterhold
		// (x 110000), and walked out to, the engine's first steps broke its hanging signs and cart
		// wheels off their constraints. Not the player's own world (through a city gate), which the
		// engine centres on the player.
		auto* here = RE::PlayerCharacter::GetSingleton()->GetParentCell();
		if (!primary->IsInteriorCell() && (!here || primary->GetbhkWorld() != here->GetbhkWorld())) {
			Recenter(primary->GetbhkWorld(), primary);
		}
		if (ready && (preloadExterior || readySeconds > 1.0f) && !ExteriorPrewarmFinished()) {
			Prewarm();
		}
	}

	void RemoteCell::Prewarm()
	{
#ifdef NO_ROOM_LOADING_DEV
		const Perf::Scope scope("prewarm");
#endif
		auto* world = cells.front()->GetRuntimeData().worldSpace;
		// The change into an exterior loads the world map's clouds (ID 53142 + 0x272: Demand into a
		// global emptied indoors), ~25 ms from disk on the first walk out. Held here, the engine's
		// demand finds the model in the database. The path as ID 20495 picks it.
		if (std::exchange(prewarmModel, false)) {
			const char* path = R"(Meshes\Sky\SkyrimWorldMapCloudBank.nif)";
			if (auto* parent = world->parentWorld; parent && world->parentUseFlags.any(RE::TESWorldSpace::ParentUseFlag::kUseMapData) && !parent->model.empty()) {
				path = parent->model.c_str();
			} else if (!world->model.empty()) {
				path = world->model.c_str();
			}
			RE::BSModelDB::Demand(path, worldMapClouds, {});
			return;
		}
		// The engine's grid set up around the arrival cell (ID 13317 -> 13430 -> 13427 per cell)
		// reads each cell not yet in memory from the plugin files, attaches it, and loads and
		// builds every cell's land: ~110 ms on the first walk out of a shop after loading a game
		// (a city worldspace's cells take their land from the parent's, which AttachOne leaves
		// unloaded). Done here beforehand, the cell in one frame and its land in the next: 1-13 ms
		// each, depending on the disk. A cell beyond the street's is attached and detached again,
		// as one the player walked past: the engine keeps it loaded (kUnattached) and only
		// attaches it again. Reading the cells without briefly attaching them left state that
		// could crash the AI update (ID 36031, also after loading a game).
		if (auto* cell = std::exchange(prewarmLand, nullptr)) {
			// As 13427 does: GetLand makes the cell's land (from the parent worldspace's, or an
			// empty one where there is none), and LoadVertices leaves a land already built as it is.
			cell->GetLand()->LoadVertices(true, true);
			return;
		}
		const auto [x, y] = prewarmCells.back();
		prewarmCells.pop_back();
		auto* cell = world->LoadCell(x, y);
		if (!cell) {
			return;  // beyond the worldspace's edge
		}
		const auto state = cell->cellState.get();
		if (state == CellState::kUnloaded || state == CellState::kDataLoaded) {
			REL::Relocation<bool (*)(RE::TESObjectCELL*)>               loadTempData{ REL::RelocationID(18637, 19111) };
			REL::Relocation<void (*)(RE::TESObjectCELL*, RE::NiNode*)> attachCell{ REL::RelocationID(18518, 18976) };
			REL::Relocation<std::uint8_t (*)(RE::TESObjectCELL*, bool)> finishAttach{ REL::RelocationID(18594, 19063) };
			loadTempData(cell);
			attachingRemote = true;
			prewarming = true;
			attachCell(cell, scene.get());
			finishAttach(cell, true);
			attachingRemote = false;
			// Off our root before the engine's detach, as in Release.
			scene->DetachChild(Cell3D(cell));
			DetachCell(cell, true);
			prewarming = false;
		}
		prewarmLand = cell;
	}

	void RemoteCell::StillLooseObjects(RE::TESObjectCELL* a_cell)
	{
		int stilled = 0, replaced = 0;
		a_cell->ForEachReference([&](RE::TESObjectREFR* a_ref) {
			auto* object = a_ref ? a_ref->Get3D() : nullptr;
			if (!object || a_ref->As<RE::Actor>()) {
				return RE::BSContainer::ForEachResult::kContinue;  // skeletons keep their ragdoll and controller ties
			}
			bool newlyStilled = false;
			RE::BSVisit::TraverseScenegraphObjects(object, [&](RE::NiAVObject* a_object) {
				auto* collision = a_object->collisionObject ? netimmerse_cast<RE::bhkNiCollisionObject*>(a_object->collisionObject.get()) : nullptr;
				if (collision && collision->flags.any(RE::bhkNiCollisionObject::Flag::kActive)) {
					Still(a_object, collision);
					newlyStilled = true;
					++stilled;
				}
				return RE::BSVisit::BSVisitControl::kContinue;
			});
			// Where the item is recorded, 3D and body both (a warp moves the body too): already
			// moved by its body before it was stilled, and, handed back to the engine on walking out,
			// the body would carry it off again from wherever it was left.
			if (newlyStilled || object->world.translate.GetDistance(a_ref->GetPosition()) > 50.0f) {
				a_ref->Update3DPosition(true);
				++replaced;
			}
			return RE::BSContainer::ForEachResult::kContinue;
		});
		if (stilled || replaced) {
			logger::info("preload: {} collision object(s) in {:08X} made visual only, {} reference(s) placed where they are recorded", stilled, a_cell->GetFormID(), replaced);
		}
	}

	void RemoteCell::CheckLooseItems()
	{
		int total = 0, with3D = 0, fallen = 0, loaded = 0, stillMissing = 0, skippedQueued = 0;
		int details = 0;
		for (auto* cell : cells) {
			auto* data = cell->GetRuntimeData().loadedData;
			// Something still queued for this cell may be these very items, which the engine is about
			// to load: loading them a second time here could leave two 3D behind.
			const bool queued = !data || data->queuedRefCount != 0 || data->criticalQueuedRefCount != 0;
			cell->ForEachReference([&](RE::TESObjectREFR* a_ref) {
				auto* base = a_ref ? a_ref->GetBaseObject() : nullptr;
				if (!base || !base->IsInventoryObject() || a_ref->IsDisabled() || a_ref->IsDeleted()) {
					return RE::BSContainer::ForEachResult::kContinue;
				}
				++total;
				auto*      object = a_ref->Get3D();
				const auto pos = a_ref->GetPosition();
				if (object) {
					++with3D;
					if (object->world.translate.GetDistance(pos) > 200.0f) {
						++fallen;
						if (details++ < 10) {
							logger::info("preload:   item {:08X} '{}': 3D at ({:.0f},{:.0f},{:.0f}), the item at ({:.0f},{:.0f},{:.0f})", a_ref->GetFormID(), base->GetName(),
								object->world.translate.x, object->world.translate.y, object->world.translate.z, pos.x, pos.y, pos.z);
						}
					}
				} else if (queued) {
					++skippedQueued;
				} else {
					a_ref->Load3D(false);
					a_ref->Get3D() ? ++loaded : ++stillMissing;
					if (details++ < 10) {
						logger::info("preload:   item {:08X} '{}' at ({:.0f},{:.0f},{:.0f}) had no 3D: {}", a_ref->GetFormID(), base->GetName(), pos.x, pos.y, pos.z,
							a_ref->Get3D() ? "loaded now" : "still none");
					}
				}
				return RE::BSContainer::ForEachResult::kContinue;
			});
		}
		logger::info("preload: loose items in {}: {} total, {} with 3D ({} of them far from the item), {} loaded now, {} still without 3D, {} left to the engine's queue",
			Probe::DescribeCell(cells.front()), total, with3D, fallen, loaded, stillMissing, skippedQueued);

	}

	namespace
	{
		// The engine's attach (ID 18976) installs the cell's room graph in the world light scene
		// (ShadowSceneNode::SetPortalGraph), and a scene whose graph changes drops all its lights
		// (RemoveAllLights) for the engine to take in again, each with a cull of the scene for the
		// shapes it lights. AttachOne put the world's graph back (another drop) and every light back
		// with AddLight: walking into Understone Keep, its 153 lights went through that twice and
		// the next frame took ~40 ms; the same for the street's lights on walking out, and on each
		// door approached. Attaching a remote cell, the world's graph is left as it is.
		struct AttachGraphHook
		{
			static void Thunk(RE::ShadowSceneNode* a_scene, RE::BSPortalGraph* a_graph)
			{
				if (!attachingRemote) {
					func(a_scene, a_graph);
				}
			}
			static inline REL::Relocation<decltype(Thunk)> func;
		};

		// The cell attach and detach events of each reference (ID 19187 + 0x33A and ID 19188 + 0x86
		// send them, ID 19362), held back while Prewarm attaches a cell beyond the street and detaches
		// it again in the same call: every script (OnCellAttach, OnCellDetach) and mod's sink heard
		// each reference of 16 cells at uGrids 5 attached and detached, with the player indoors.
		// Neither is sent, so to them the cell stays as the engine left it.
		struct QuietAttachEventHook
		{
			using Send_t = void(RE::BSTEventSource<RE::TESCellAttachDetachEvent>*, const RE::TESCellAttachDetachEvent*);

			template <int kSite>
			static void Thunk(RE::BSTEventSource<RE::TESCellAttachDetachEvent>* a_source, const RE::TESCellAttachDetachEvent* a_event)
			{
				if (!prewarming) {
					sends[kSite](a_source, a_event);
				}
			}
			static inline std::array<Send_t*, 2> sends{};
		};

	}

	// TES::SetCurrentCell (ID 13316) + 0x66B: the cell walked into is attached under the engine's root
	// (ID 18976). For a room handed over attached (Release), only what that does beyond the attach:
	// the cell's 3D under the root, its Havok world active (18976 + 0xCE), its room graph in the
	// world scene (+0x140); then its lights, which the scene's update, later in the teleport, pairs
	// with the room's shapes as new geometry.
	struct RoomAttachHook
	{
		static void Thunk(RE::TESObjectCELL* a_cell, RE::NiNode* a_parent)
		{
			if (a_cell != RemoteCell::handedRoom) {
				func(a_cell, a_parent);
				return;
			}
			RemoteCell::handedRoom = nullptr;
			RemoteCell::roomTaken = a_cell;
			static REL::Relocation<std::uint8_t*> collisionOff{ REL::RelocationID(514184, 400334) };  // the console's tcl
			*(reinterpret_cast<std::uint8_t*>(a_cell->GetbhkWorld()) + 0xC701) = *collisionOff == 0;
			auto* worldScene = RE::BSShaderManager::State::GetSingleton().shadowSceneNode[0];
			if (!(a_cell->GetFormFlags() & 0x2000)) {  // as the engine: not for a cell with this flag
				worldScene->SetPortalGraph(a_cell->GetRuntimeData().loadedData->portalGraph.get());
			}
			RE::NiPointer<RE::NiAVObject> cell3D(a_cell->GetRuntimeData().loadedData->cell3D);
			cell3D->parent->DetachChild(cell3D.get());
			a_parent->AttachChild(cell3D.get(), true);
			const auto held = RemoteCell::handedRoomLights.size();
			const int  given = LightScene::Give(worldScene, RemoteCell::handedRoomLights);
			LightScene::Dispose(RemoteCell::handedRoomLights);
			for (auto& light : RemoteCell::handedRoomShadowLights) {
				worldScene->AddLight(light.get());
			}
			logger::info("preload: {} taken by the engine attached; {} of its {} light(s) moved into the world scene as they were, {} shadow light(s) queued", Probe::DescribeCell(a_cell),
				given, held, RemoteCell::handedRoomShadowLights.size());
			RemoteCell::handedRoomShadowLights.clear();
		}
		static inline REL::Relocation<decltype(Thunk)> func;
	};

	// The engine's attach of the space walked into tells every sink about each reference (the cell
	// attach event, 3D loaded, then the cell fully loaded). Scripts had those when the space came up
	// behind its door, the player still on the other side: one that looks for the player then (an
	// inn's bathing or serving scripts) found nobody and was never asked again. Papyrus alone is told
	// again on arrival: sent to all, DynDOLOD's and other DLLs' sinks did their attach work a
	// second time, ~10 ms of the crossing. No detach before it: scripts that delete or disable
	// on detach would take things away in front of the player.
	std::size_t TellScriptsOfArrival(RE::TESObjectCELL* a_cell)
	{
		auto* vm = RE::SkyrimVM::GetSingleton();
		auto* sources = RE::ScriptEventSourceHolder::GetSingleton();
		auto* attachSink = static_cast<RE::BSTEventSink<RE::TESCellAttachDetachEvent>*>(vm);
		auto* loadedSink = static_cast<RE::BSTEventSink<RE::TESObjectLoadedEvent>*>(vm);
		// Listed first: the sinks run outside the cell's lock, as when the engine sends them.
		std::vector<RE::NiPointer<RE::TESObjectREFR>> refs;
		a_cell->ForEachReference([&](RE::TESObjectREFR* a_ref) {
			refs.emplace_back(a_ref);
			return RE::BSContainer::ForEachResult::kContinue;
		});
		for (const auto& ref : refs) {
			const RE::TESCellAttachDetachEvent attached{ ref, true };
			attachSink->ProcessEvent(&attached, sources->GetEventSource<RE::TESCellAttachDetachEvent>());
			if (ref->Get3D()) {
				const RE::TESObjectLoadedEvent loaded{ ref->GetFormID(), true };
				loadedSink->ProcessEvent(&loaded, sources->GetEventSource<RE::TESObjectLoadedEvent>());
			}
		}
		const auto told = refs.size();
		// The engine sends this one itself, once, when a current cell's references have all loaded
		// (ID 19146): not again for a room that has been the player's before.
		if (a_cell->GetRuntimeData().loadedData->refsFullyLoaded) {
			const RE::TESCellFullyLoadedEvent full{ a_cell };
			static_cast<RE::BSTEventSink<RE::TESCellFullyLoadedEvent>*>(vm)->ProcessEvent(&full, sources->GetEventSource<RE::TESCellFullyLoadedEvent>());
		}
		return told;
	}

	// + 0x6AA: and the attach finished (ID 19063: its references' 3D queued, state Attached).
	struct RoomFinishHook
	{
		static std::uint8_t Thunk(RE::TESObjectCELL* a_cell, bool a_arg2)
		{
			if (a_cell == std::exchange(RemoteCell::roomTaken, nullptr)) {
				logger::info("preload: scripts told of the arrival in {}: {} reference(s)", Probe::DescribeCell(a_cell), TellScriptsOfArrival(a_cell));
				return 1;
			}
			return func(a_cell, a_arg2);
		}
		static inline REL::Relocation<decltype(Thunk)> func;
	};

	namespace
	{
		// Detaching an interior (ours on release, or the engine's on a change of space) puts it at
		// the front of the engine's buffer of recent interiors (ID 13435, TES::interiorBuffer) and
		// unloads the one that falls off the end (ID 13721). That can be a cell we still hold
		// attached: its 3D was detached from objRoot by the index it has under our root (0), which
		// took objRoot's first child, the temporary node manager, and the game crashed the next
		// frame in its update (ID 13292). A held cell is
		// left loaded and only drops out of the buffer; its own release puts it back in.
		// ID 13721 has some 25 callers, and hooked at the buffer's eviction alone the same crash
		// came from another (walking about Dawnstar with the White Hall kept behind its door): the
		// hook sits at its entry.
		//
		// The engine puts an interior in the buffer as the player enters it, so the one the player is
		// in is never the one falling off the end; ours puts in a room let go of while the player
		// stays. With a small buffer (uInterior Cell Buffer) that unloaded the interior the player
		// stood in, its Havok world with it, and the player's animation graph, still pointing at that
		// world, crashed the game on its next event (BShkbAnimationGraph + 0x238, ID 63591 + 0xED).
		// The player's interior is left loaded too then; the engine buffers it again when they leave.
		bool KeepHeld(RE::TESObjectCELL* a_cell)
		{
			if (detachingRemote && a_cell == RE::PlayerCharacter::GetSingleton()->GetParentCell()) {
				logger::info("preload: {} kept loaded, not unloaded by the engine (the player is in it)", Probe::DescribeCell(a_cell));
				return true;
			}
			if (!RemoteCell::Holds(a_cell)) {
				return false;
			}
			logger::info("preload: {} kept loaded, not unloaded by the engine (held behind a door)", Probe::DescribeCell(a_cell));
			return true;
		}

		bool MatchesUnloadEntry(std::uintptr_t a_address)
		{
			const auto* code = reinterpret_cast<const std::uint8_t*>(a_address);
			std::int32_t toEnd = 0;
			std::memcpy(&toEnd, code + 5, sizeof(toEnd));
			return code[0] == 0x48 && code[1] == 0x85 && code[2] == 0xD2 && code[3] == 0x0F && code[4] == 0x84 &&
				toEnd >= 0 && toEnd < 0x1000 && code[9 + toEnd] == 0xC3;
		}

		void InstallUnloadHook(std::uintptr_t a_address)
		{
			// The stub reissues test rdx, rdx / je for the first nine bytes.
			std::array<std::uint8_t, 59> stub{
				0x51, 0x52, 0x41, 0x50, 0x41, 0x51,  // push rcx, rdx, r8, r9
				0x48, 0x83, 0xEC, 0x28,              // sub rsp, 28h
				0x48, 0x89, 0xD1,                    // mov rcx, rdx (the cell)
				0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0,  // mov rax, KeepHeld
				0xFF, 0xD0,                          // call rax
				0x48, 0x83, 0xC4, 0x28,              // add rsp, 28h
				0x41, 0x59, 0x41, 0x58, 0x5A, 0x59,  // pop r9, r8, rdx, rcx
				0x84, 0xC0,                          // test al, al
				0x75, 0x13,                          // jnz ret
				0x48, 0x85, 0xD2,                    // test rdx, rdx (the original's)
				0x74, 0x0E,                          // jz ret
				0xFF, 0x25, 0, 0, 0, 0,              // jmp [rip]
				0, 0, 0, 0, 0, 0, 0, 0,              //   ID 13721 + 9
				0xC3                                 // ret
			};
			const auto keep = reinterpret_cast<std::uintptr_t>(&KeepHeld);
			const auto resume = a_address + 9;
			std::memcpy(stub.data() + 15, &keep, sizeof(keep));
			std::memcpy(stub.data() + 50, &resume, sizeof(resume));
			auto& trampoline = SKSE::GetTrampoline();
			auto* copy = trampoline.allocate(stub.size());
			std::memcpy(copy, stub.data(), stub.size());
			trampoline.write_branch<5>(a_address, reinterpret_cast<std::uintptr_t>(copy));
		}
	}

	bool RemoteCell::Holds(const RE::TESObjectCELL* a_cell)
	{
		return a_cell && (std::ranges::find(held, a_cell) != held.end() || a_cell == handedRoom);
	}

	bool RemoteCell::InstallInteriorHandoffHooks()
	{
		REL::Relocation<std::uintptr_t> unload{ REL::RelocationID(13623, 13721) };
		REL::Relocation<std::uintptr_t> graphSite{ REL::RelocationID(18518, 18976), REL::Relocate(0x135, 0x140) };
		REL::Relocation<std::uintptr_t> roomAttach{ REL::RelocationID(13171, 13316), REL::Relocate(0x4E4, 0x66B) };
		REL::Relocation<std::uintptr_t> roomFinish{ REL::RelocationID(13171, 13316), REL::Relocate(0x523, 0x6AA) };
		if (!MatchesUnloadEntry(unload.address()) || !Hooks::MatchesCall(graphSite.address(), REL::RelocationID(99741, 106385)) ||
			!Hooks::MatchesCall(roomAttach.address(), REL::RelocationID(18518, 18976)) ||
			!Hooks::MatchesCall(roomFinish.address(), REL::RelocationID(18594, 19063))) {
			return false;
		}
		auto& trampoline = SKSE::GetTrampoline();
		InstallUnloadHook(unload.address());
		AttachGraphHook::func = trampoline.write_call<5>(graphSite.address(), AttachGraphHook::Thunk);
		RoomAttachHook::func = trampoline.write_call<5>(roomAttach.address(), RoomAttachHook::Thunk);
		RoomFinishHook::func = trampoline.write_call<5>(roomFinish.address(), RoomFinishHook::Thunk);
		return true;
	}

	bool RemoteCell::InstallExteriorActorStagingHook()
	{
		const REL::Relocation<std::uintptr_t> site{ REL::ID(18976), 0x217 };
		REL::Relocation<std::uintptr_t> character{ RE::VTABLE_Character[0] };
		constexpr auto moveSlot = 0xC8;
		if (!Hooks::MatchesCall(site.address(), REL::RelocationID(19187, 19187)) ||
			reinterpret_cast<const std::uintptr_t*>(character.address())[moveSlot] != REL::ID(37507).address()) {
			logger::warn("Exterior preloading disabled: an actor staging hook site is already patched");
			return false;
		}
		StageReferenceHook::original = SKSE::GetTrampoline().write_call<5>(site.address(), StageReferenceHook::Thunk);
		StageActorMovementHook::original = character.write_vfunc(moveSlot, StageActorMovementHook::Thunk);
		exteriorActorStagingInstalled = true;
		return true;
	}

	bool RemoteCell::InstallExteriorPrewarmHooks()
	{
		// Keep the existing compatibility checks for native exterior entry. Preloaded
		// exteriors are released before entry, so the grid sites need no replacement hooks.
		REL::Relocation<std::uintptr_t> gridReady{ REL::RelocationID(13172, 13317), REL::Relocate(0x104, 0xF4) };
		REL::Relocation<std::uintptr_t> gridAttach{ REL::RelocationID(13276, 13427), REL::Relocate(0x153, 0x13A) };
		REL::Relocation<std::uintptr_t> attachEvent{ REL::RelocationID(18701, 19187), REL::Relocate(0x3B7, 0x33A) };
		REL::Relocation<std::uintptr_t> detachEvent{ REL::RelocationID(18702, 19188), REL::Relocate(0x84, 0x86) };
		if (!Hooks::MatchesCall(gridReady.address(), REL::RelocationID(15716, 15951)) ||
			!Hooks::MatchesCall(gridAttach.address(), REL::RelocationID(15727, 15962)) ||
			!Hooks::MatchesCall(attachEvent.address(), REL::RelocationID(18947, 19362)) ||
			!Hooks::MatchesCall(detachEvent.address(), REL::RelocationID(18947, 19362))) {
			return false;
		}

		auto& trampoline = SKSE::GetTrampoline();
		QuietAttachEventHook::sends[0] = reinterpret_cast<QuietAttachEventHook::Send_t*>(trampoline.write_call<5>(attachEvent.address(), QuietAttachEventHook::Thunk<0>));
		QuietAttachEventHook::sends[1] = reinterpret_cast<QuietAttachEventHook::Send_t*>(trampoline.write_call<5>(detachEvent.address(), QuietAttachEventHook::Thunk<1>));
		return true;
	}
}
