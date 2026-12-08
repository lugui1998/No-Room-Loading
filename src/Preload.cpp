#include "Preload.h"

#include "Hooks.h"
#include "Paths.h"
#include "Cell/RemoteCell.h"

#ifdef NO_ROOM_LOADING_DEV
#	include "Bridge/AgentMode.h"
#	include "Bridge/FrameHooks.h"
#endif

#include <RE/M/MapMenuMarker.h>

#include <list>

namespace
{
	using Clock = std::chrono::steady_clock;

	constexpr unsigned kInteriorLimit = 6;
	float preloadDistance = 1600.0f;
	unsigned maxInteriors = 3;
	bool exteriorHandoff = false;
	float scanIn = 0.0f;
	constexpr float kScanInterval = 0.15f;
	constexpr float kSwitchMargin = 100.0f;
	Clock::time_point nextAttach;
	constexpr float kFadeOutSeconds = 0.09f;
	constexpr float kFadeInSeconds = 0.10f;
	constexpr auto kDoorAnimationLead = 150ms;
	constexpr auto kDoorActivationTimeout = 3s;
	constexpr auto kFadeTimeout = 500ms;
	constexpr auto kLastLoadWindow = 200ms;
	std::uint32_t nextFade = 0;
	std::atomic<std::uint32_t> completedFade = 0;

	// Skyrim's IFadeDoneCallback is an MSVC deleting destructor and a completion method,
	// followed by the intrusive count at +8. ID 52848 retains and releases the callback.
	class FadeDoneCallback
	{
	public:
		explicit FadeDoneCallback(std::uint32_t a_ticket) : ticket(a_ticket) {}
		virtual ~FadeDoneCallback() = default;
		virtual void OnFadeDone() { completedFade.store(ticket); }

	private:
		[[maybe_unused]] std::uint32_t refCount = 0;
		std::uint32_t ticket;
	};
	static_assert(sizeof(FadeDoneCallback) == 0x10);

	void FadeOut(std::uint32_t a_ticket)
	{
		// TESObjectDOOR::HandleOpen uses this entry to call back at full black. Zero hold time
		// leaves the fade non-pausing. The room swap itself runs in Main::Update.
		REL::Relocation<void (*)(float, FadeDoneCallback*, float)> fade{ REL::ID(52848) };
		fade(kFadeOutSeconds, new FadeDoneCallback(a_ticket), 0.0f);
	}

	void FadeIn(float a_minimumBlackSeconds = 0.0f)
	{
		// Same reveal as the engine's loading-screen close, with a shorter duration.
		REL::Relocation<void (*)(bool, bool, float, bool, float)> fade{ REL::ID(52847) };
		fade(false, true, kFadeInSeconds, false, a_minimumBlackSeconds);
	}

	struct DoorTrip
	{
		RE::TESObjectCELL* source;
		RE::PLAYER_TARGET_LOC target;
		RE::FormID sourceDoor;
		Clock::time_point fadeStarted;
		std::uint32_t fadeTicket;
		bool revealNativeFade = false;
		bool preparedNativeFade = false;
#ifdef NO_ROOM_LOADING_DEV
		double animationLeadMs = 0.0;
#endif

		bool Matches(const RE::PLAYER_TARGET_LOC& a_queued) const
		{
			return a_queued.isValid && a_queued.world == target.world && a_queued.interior == target.interior &&
				a_queued.location.GetDistance(target.location) == 0.0f && a_queued.angle.GetDistance(target.angle) == 0.0f &&
				a_queued.arrivalFunc == target.arrivalFunc && a_queued.arrivalFuncData == target.arrivalFuncData &&
				a_queued.furnitureRef == target.furnitureRef && a_queued.fastTravelMarker == target.fastTravelMarker &&
				a_queued.resetWeather == target.resetWeather && a_queued.allowAutoSave == target.allowAutoSave;
		}
	};
	std::optional<DoorTrip> pendingTrip;
	struct PendingWarmup
	{
		DoorTrip trip;
		Clock::time_point lastUpdate;
	};
	std::optional<PendingWarmup> pendingWarmup;
	std::optional<bool> preTripSkipFlag;
	bool preparedExteriorTrip = false;
	double loadWaitMs = 0.0;
#ifdef NO_ROOM_LOADING_DEV
	bool installed = false;
	std::atomic<std::uint64_t> loadingMenuOpens = 0;
	double arrivalScriptMs = 0.0;
	json lastPreparedTrip;
	json lastDoorUse;
#endif

	// TES: show/hide the loading screen. Scope the skip flag to the verified engine trip.
	REL::Relocation<bool*> skipLoadScreen{ REL::RelocationID(514187, 400337) };
	REL::Relocation<bool*> loadScreenUp{ REL::RelocationID(514186, 400336) };

	void RunVanillaTeleport(void (*a_original)(RE::PlayerCharacter*), RE::PlayerCharacter* a_player)
	{
		if (!preTripSkipFlag) {
			a_original(a_player);
			return;
		}
		// A nested vanilla trip uses the engine's previous flag.
		const auto outer = std::exchange(preTripSkipFlag, std::nullopt);
		const bool active = std::exchange(*skipLoadScreen, *outer);
		a_original(a_player);
		*skipLoadScreen = active;
		preTripSkipFlag = outer;
	}

	struct Destination
	{
		RE::TESObjectCELL* interior = nullptr;
		RE::TESWorldSpace* world = nullptr;
		std::int16_t x = 0;
		std::int16_t y = 0;

		bool operator==(const Destination&) const = default;
		explicit operator bool() const { return interior || world; }
	};

	Destination AtMarker(RE::TESObjectCELL* a_interior, RE::TESWorldSpace* a_world, const RE::NiPoint3& a_marker)
	{
		if (!a_world) {
			return { a_interior };
		}
		if (!std::isfinite(a_marker.x) || !std::isfinite(a_marker.y)) {
			return {};
		}
		const auto cellCoordinate = [](float a_at) {
			return static_cast<std::int16_t>(std::clamp(std::floor(a_at / 4096.0f), -32768.0f, 32767.0f));
		};
		return { nullptr, a_world, cellCoordinate(a_marker.x), cellCoordinate(a_marker.y) };
	}

	Destination MapDestination(RE::TESObjectREFR* a_marker)
	{
		if (!a_marker || a_marker->IsDisabled() || !a_marker->extraList.GetByType<RE::ExtraMapMarker>()) {
			return {};
		}
		// Skyrim fast travel uses a linked arrival marker when the map icon provides one.
		auto* ref = a_marker->GetLinkedRef(nullptr);
		if (!ref) {
			ref = a_marker;
		}
		auto* cell = ref->GetParentCell();
		return cell && cell->IsInteriorCell() ? Destination{ cell } : AtMarker(nullptr, ref->GetWorldspace(), ref->GetPosition());
	}

	Destination DoorDestination(RE::TESObjectREFR* a_ref, RE::TESObjectCELL* a_here, RE::TESWorldSpace* a_hereWorld)
	{
		auto* base = a_ref->GetBaseObject();
		auto* door = base ? base->As<RE::TESObjectDOOR>() : nullptr;
		if (!door || a_ref->IsDisabled() ||
			(a_hereWorld ? a_ref->GetWorldspace() != a_hereWorld : a_ref->GetParentCell() != a_here)) {
			return {};
		}
		auto* extra = a_ref->extraList.GetByType<RE::ExtraTeleport>();
		auto linked = extra && extra->teleportData ? extra->teleportData->linkedDoor.get() : nullptr;
		if (!linked || linked->IsDisabled()) {
			return {};
		}
		auto* cell = linked->GetParentCell();
		if (!cell) {
			cell = linked->GetSaveParentCell();
		}
		if (cell && cell->IsInteriorCell()) {
			return cell != a_here ? Destination{ cell } : Destination{};
		}
		auto* world = cell ? cell->GetRuntimeData().worldSpace : linked->GetWorldspace();
		return world ? AtMarker(nullptr, world, extra->teleportData->position) : Destination{};
	}

	// TESObjectDOOR::HandleOpen's native callback. It owns the teleport request at full black.
	struct NativeDoorCallback
	{
		void (**vtable)(NativeDoorCallback*, std::uint32_t);
		std::int32_t references;
		std::uint32_t pad0C;
		RE::TESObjectDOOR* base;
		RE::RefHandle door;

		void Retain() { std::atomic_ref(references).fetch_add(1); }
		void Release()
		{
			if (std::atomic_ref(references).fetch_sub(1) == 1) {
				vtable[0](this, 1);
			}
		}
	};
	static_assert(offsetof(NativeDoorCallback, door) == 0x18);

	struct NativeDoorFade
	{
		RE::TESObjectCELL* source;
		RE::FormID door;
		Destination destination;
		Clock::time_point activated;
		bool hasAnimation;
		Clock::time_point fadeStarted{};
		NativeDoorCallback* deferred = nullptr;
	};
	std::optional<NativeDoorFade> nativeDoorFade;

	void ClearNativeDoorFade()
	{
		if (const auto prior = std::exchange(nativeDoorFade, std::nullopt); prior && prior->deferred) {
			prior->deferred->Release();
		}
	}

	bool HasOpeningAnimation(RE::TESObjectREFR* a_door)
	{
		for (auto* controller = a_door->Get3D()->GetControllers(); controller; controller = controller->next.get()) {
			if (auto* manager = controller->AsNiControllerManager()) {
				return manager->GetSequenceByName("Open") && manager->GetSequenceByName("Close");
			}
		}
		return false;
	}

	struct PreparedSpace
	{
		Destination destination;
		Cell::RemoteCell room;
		RE::TESObjectCELL* cell = nullptr;
#ifdef NO_ROOM_LOADING_DEV
		std::vector<RE::FormID> doors;
#endif
		Clock::time_point retry;
		Clock::time_point keepForMapUntil;
		double longestAttachMs = 0.0;
	};

	std::list<PreparedSpace> preparedSpaces;

	PreparedSpace* Find(const Destination& a_destination)
	{
		const auto found = std::ranges::find(preparedSpaces, a_destination, &PreparedSpace::destination);
		return found == preparedSpaces.end() ? nullptr : std::addressof(*found);
	}

	bool ReferenceLoadsIdle(const RE::TESObjectCELL* a_cell)
	{
		const auto* data = a_cell->GetRuntimeData().loadedData;
		return data && data->queuedRefCount == 0 && data->criticalQueuedRefCount == 0;
	}

	bool RoomReady(const PreparedSpace* a_space)
	{
		return a_space && a_space->room.FullyLoaded() && a_space->room.Healthy() &&
			(!a_space->destination.world || a_space->room.ExteriorPrewarmFinished()) &&
			std::ranges::all_of(a_space->room.Cells(), ReferenceLoadsIdle);
	}

	enum class GridCheck { kReady, kOwnsDestination };

	RE::TESObjectCELL* LandingInPlayerGrid(const Destination& a_destination, RE::TESObjectCELL* a_here, GridCheck a_check = GridCheck::kReady)
	{
		const bool buffered = a_here->IsInteriorCell();
		if (!a_destination.world || (!buffered && a_here->GetRuntimeData().worldSpace != a_destination.world)) {
			return nullptr;
		}
		auto* tes = RE::TES::GetSingleton();
		auto* grid = tes->gridCells;
		if (!grid) {
			return nullptr;
		}
		if (a_check == GridCheck::kOwnsDestination) {
			const auto radius = static_cast<int>(grid->length / 2);
			for (std::uint32_t x = 0; x < grid->length; ++x) {
				for (std::uint32_t y = 0; y < grid->length; ++y) {
					auto* cell = grid->GetCell(x, y);
					const auto* at = cell ? cell->GetCoordinates() : nullptr;
					if (at && cell->GetRuntimeData().worldSpace == a_destination.world &&
						std::abs(at->cellX - a_destination.x) <= radius && std::abs(at->cellY - a_destination.y) <= radius) {
						return cell;
					}
				}
			}
			return nullptr;
		}
		if (buffered) {
			if (tes->saveGridX == std::numeric_limits<std::int32_t>::max() || tes->saveGridY == std::numeric_limits<std::int32_t>::max()) {
				return nullptr;
			}
			for (std::uint32_t x = 0; x < grid->length; ++x) {
				for (std::uint32_t y = 0; y < grid->length; ++y) {
					const auto* cell = grid->GetCell(x, y);
					if (cell && cell->cellState.get() != RE::TESObjectCELL::CellState::kUnattached) {
						return nullptr;
					}
				}
			}
		}
		// The live grid, or the grid Skyrim buffered when the player went indoors, already owns
		// these cells. Reuse its data without attaching it early and changing its actors' state.
		for (std::uint32_t x = 1; x + 1 < grid->length; ++x) {
			for (std::uint32_t y = 1; y + 1 < grid->length; ++y) {
				auto* cell = grid->GetCell(x, y);
				const auto* at = cell ? cell->GetCoordinates() : nullptr;
				if (!at || at->cellX != a_destination.x || at->cellY != a_destination.y || cell->GetRuntimeData().worldSpace != a_destination.world) {
					continue;
				}
				for (auto nx = x - 1; nx <= x + 1; ++nx) {
					for (auto ny = y - 1; ny <= y + 1; ++ny) {
						auto* neighbor = grid->GetCell(nx, ny);
						if (!neighbor || neighbor->GetRuntimeData().worldSpace != a_destination.world ||
							Cell::RemoteCell::Holds(neighbor) || !ReferenceLoadsIdle(neighbor)) {
							return nullptr;
						}
					const bool validState = buffered ? neighbor->cellState.get() == RE::TESObjectCELL::CellState::kUnattached : neighbor->IsAttached();
						const auto* land = neighbor->GetRuntimeData().cellLand;
						if (!validState || (buffered && (!land || !land->loadedData))) {
							return nullptr;
						}
					}
				}
				return cell;
			}
		}
		return nullptr;
	}

	void DropPreparedExcept(const PreparedSpace* a_keep)
	{
		preparedSpaces.remove_if([&](PreparedSpace& a_space) {
			if (std::addressof(a_space) == a_keep) {
				return false;
			}
			a_space.room.Release();
			return true;
		});
	}

	void ScanNearby(RE::PlayerCharacter* a_player, RE::TESObjectCELL* a_here)
	{
		struct Candidate
		{
			Destination destination;
			float rank;
#ifdef NO_ROOM_LOADING_DEV
			std::vector<RE::FormID> doors;
#endif
		};
		std::vector<Candidate> candidates;
		const auto position = a_player->GetPosition();
		const auto now = Clock::now();
		auto* world = a_here->IsInteriorCell() ? nullptr : a_here->GetRuntimeData().worldSpace;
		RE::TES::GetSingleton()->ForEachReferenceInRange(a_player, preloadDistance + kSwitchMargin, [&](RE::TESObjectREFR* a_ref) {
			if (const auto destination = DoorDestination(a_ref, a_here, world); destination) {
				const bool held = Find(destination) != nullptr;
				const auto distance = position.GetDistance(a_ref->GetPosition());
				if (distance <= preloadDistance || held) {
					const float rank = distance - (held ? kSwitchMargin : 0.0f) + (a_ref->IsLocked() ? 200.0f : 0.0f);
					const auto seen = std::ranges::find(candidates, destination, &Candidate::destination);
					if (seen != candidates.end()) {
						seen->rank = std::min(seen->rank, rank);
#ifdef NO_ROOM_LOADING_DEV
						seen->doors.push_back(a_ref->GetFormID());
#endif
					} else {
						candidates.emplace_back(destination, rank);
#ifdef NO_ROOM_LOADING_DEV
						candidates.back().doors.push_back(a_ref->GetFormID());
#endif
					}
				}
			}
			return RE::BSContainer::ForEachResult::kContinue;
		});
		std::ranges::stable_sort(candidates, {}, &Candidate::rank);
		unsigned interiors = 0, exteriors = 0;
		for (const auto& space : preparedSpaces) {
			if (space.keepForMapUntil > now) {
				space.destination.world ? ++exteriors : ++interiors;
			}
		}
		std::erase_if(candidates, [&](const Candidate& a_candidate) {
			const auto& destination = a_candidate.destination;
			const auto* existing = Find(destination);
			if (existing && existing->keepForMapUntil > now) {
				return false;
			}
			if (destination.interior) {
				return interiors++ >= maxInteriors;
			}
			if (destination.world == world) {
				return !LandingInPlayerGrid(destination, a_here);
			}
			return !exteriorHandoff || exteriors++ > 0;
		});

		preparedSpaces.remove_if([&](PreparedSpace& a_space) {
			if (a_space.keepForMapUntil > now || std::ranges::find(candidates, a_space.destination, &Candidate::destination) != candidates.end()) {
				return false;
			}
			a_space.room.Release();
			return true;
		});
		// Put the closest target first without moving any RemoteCell objects.
		for (auto& candidate : candidates | std::views::reverse) {
			const auto held = std::ranges::find(preparedSpaces, candidate.destination, &PreparedSpace::destination);
			if (held == preparedSpaces.end()) {
				auto& added = preparedSpaces.emplace_front();
				added.destination = candidate.destination;
				added.cell = candidate.destination.interior;
#ifdef NO_ROOM_LOADING_DEV
				added.doors = std::move(candidate.doors);
#endif
			} else {
#ifdef NO_ROOM_LOADING_DEV
				held->doors = std::move(candidate.doors);
#endif
				preparedSpaces.splice(preparedSpaces.begin(), preparedSpaces, held);
			}
		}
	}

	Destination selectedMapDestination;
	Clock::time_point mapSelectionStarted;
	Clock::time_point lastMapUpdate;
	void AdvancePreparation(RE::TESObjectCELL* a_here, float a_delta);

	void UpdateMapPreload(RE::TESObjectCELL* a_here)
	{
		auto* ui = RE::UI::GetSingleton();
		if (!ui->IsMenuOpen(RE::MapMenu::MENU_NAME)) {
			selectedMapDestination = {};
			return;
		}
		const auto menu = ui->GetMenu<RE::MapMenu>();
		if (!menu) {
			return;
		}
		const auto& map = *menu->GetRuntimeData2();
		auto marker = ui->IsMenuOpen(RE::MessageBoxMenu::MENU_NAME) ? menu->GetRuntimeData()->mapMarker.get() : nullptr;
		if (!marker && map.selectedMarker >= 0 && static_cast<std::uint32_t>(map.selectedMarker) < map.mapMarkers.size()) {
			marker = RE::TESObjectREFR::LookupByHandle(map.mapMarkers[map.selectedMarker].ref);
		}
		auto* extra = marker ? marker->extraList.GetByType<RE::ExtraMapMarker>() : nullptr;
		const auto destination = extra && extra->mapData && extra->mapData->flags.any(RE::MapMarkerData::Flag::kCanTravelTo) ?
			MapDestination(marker.get()) : Destination{};
		const auto now = Clock::now();
		const float delta = std::clamp(std::chrono::duration<float>(now - lastMapUpdate).count(), 0.0f, 0.1f);
		lastMapUpdate = now;
		if (destination != std::exchange(selectedMapDestination, destination)) {
			mapSelectionStarted = now;
		}
		if (!destination || now - mapSelectionStarted < 200ms || destination.interior == a_here ||
			(destination.world && (!exteriorHandoff || (!a_here->IsInteriorCell() && a_here->GetRuntimeData().worldSpace == destination.world))) ||
			(destination.interior && !maxInteriors)) {
			return;
		}
		if (auto* known = Find(destination)) {
			known->keepForMapUntil = now + 2s;
		} else {
			// Reuse one slot for the selection and keep preparation bounded while browsing.
			unsigned limit = destination.world ? 1 : maxInteriors;
			for (auto it = preparedSpaces.begin(); it != preparedSpaces.end();) {
				const bool sameKind = (it->destination.world != nullptr) == (destination.world != nullptr);
				if (sameKind && (it->keepForMapUntil > now || !--limit)) {
					it->room.Release();
					it = preparedSpaces.erase(it);
					break;
				}
				++it;
			}
			auto& space = preparedSpaces.emplace_front();
			space.destination = destination;
			space.cell = destination.interior;
			space.keepForMapUntil = now + 2s;
		}
		AdvancePreparation(a_here, delta);
	}

	void AdvancePreparation(RE::TESObjectCELL* a_here, float a_delta)
	{
		const auto now = Clock::now();
		for (auto& space : preparedSpaces) {
			if (space.room.Attached() && !space.room.IsExteriorAttaching()) {
				space.room.Update(a_delta);
				if (!space.room.Healthy()) {
					space.room.Release();
					space.retry = now + 1s;
				}
			}
		}
		if (const auto it = std::ranges::find_if(preparedSpaces, [](const PreparedSpace& a_space) {
				return a_space.room.IsExteriorAttaching();
			}); it != preparedSpaces.end()) {
			const auto started = Clock::now();
			const bool complete = it->room.ContinueExteriorAttach();
			it->longestAttachMs = std::max(it->longestAttachMs,
				std::chrono::duration<double, std::milli>(Clock::now() - started).count());
			if (complete) {
				logger::info("Exterior {:08X} attached over multiple frames, longest slice {:.1f} ms",
					it->cell->GetFormID(), it->longestAttachMs);
			} else if (!it->room.IsExteriorAttaching()) {
				it->cell = nullptr;
				it->retry = now + 1s;
			}
			return;
		}
		if (now < nextAttach) {
			return;
		}
		for (auto& space : preparedSpaces) {
			if (space.room.Attached() || now < space.retry || LandingInPlayerGrid(space.destination, a_here, GridCheck::kOwnsDestination)) {
				continue;
			}
			if (space.destination.world && !a_here->IsInteriorCell() &&
				space.destination.world == a_here->GetRuntimeData().worldSpace) {
				continue;  // The live grid alone may attach cells of the player's world.
			}
			if (space.destination.world) {
				const auto started = Clock::now();
				space.cell = space.destination.world->LoadCell(space.destination.x, space.destination.y);
				if (space.cell && space.room.BeginExteriorAttach(space.cell)) {
					space.longestAttachMs = std::chrono::duration<double, std::milli>(Clock::now() - started).count();
				} else {
					space.cell = nullptr;
					space.retry = now + 1s;
				}
				return;
			}
			nextAttach = now + 120ms;
			const auto started = Clock::now();
			if (space.room.Attach(space.cell)) {
				space.room.SetPaused(true);
				logger::info("Preparing interior {:08X}: initial attach took {:.1f} ms", space.cell->GetFormID(),
					std::chrono::duration<double, std::milli>(Clock::now() - started).count());
			} else {
				space.retry = now + 1s;
			}
			return;
		}
	}

	void Update(RE::PlayerCharacter* a_player, float a_delta)
	{
		auto* here = a_player->GetParentCell();
		if (!here || a_player->GetPlayerRuntimeData().queuedTargetLoc.isValid ||
			(nativeDoorFade && nativeDoorFade->source == here) ||
			RE::UI::GetSingleton()->GameIsPaused()) {
			return;
		}
		if (exteriorHandoff && !here->IsInteriorCell()) {
			Cell::RemoteCell::HangHandedPersistent();
		}
		if ((scanIn -= a_delta) <= 0.0f) {
			scanIn = kScanInterval;
			ScanNearby(a_player, here);
		}
		AdvancePreparation(here, a_delta);
	}

	struct PlayerUpdateHook
	{
		static void Thunk(RE::PlayerCharacter* a_player, float a_delta)
		{
			original(a_player, a_delta);
			Update(a_player, a_delta);
		}
		static inline REL::Relocation<decltype(Thunk)> original;
	};

	struct DoorFadeHook
	{
		static void Begin(NativeDoorFade& a_door, NativeDoorCallback* a_callback)
		{
			a_door.fadeStarted = Clock::now();
			original(kFadeOutSeconds, a_callback, 0.0f);
		}

		static void Thunk(float a_duration, NativeDoorCallback* a_callback, float a_minimum)
		{
			const auto ref = a_callback ? RE::TESObjectREFR::LookupByHandle(a_callback->door) : nullptr;
			auto* player = RE::PlayerCharacter::GetSingleton();
			auto* here = player ? player->GetParentCell() : nullptr;
			auto* base = ref ? ref->GetBaseObject() : nullptr;
			if (!here || !base || base != a_callback->base || a_callback->base->flags.any(RE::TESObjectDOOR::Flag::kAutomatic) ||
				*loadScreenUp || player->GetPlayerRuntimeData().queuedTargetLoc.isValid ||
				(nativeDoorFade && (nativeDoorFade->deferred || nativeDoorFade->fadeStarted != Clock::time_point{}))) {
				original(a_duration, a_callback, a_minimum);
				return;
			}
			const auto destination = DoorDestination(ref.get(), here, here->IsInteriorCell() ? nullptr : here->GetRuntimeData().worldSpace);
			if (!destination || (!RoomReady(Find(destination)) && !LandingInPlayerGrid(destination, here))) {
				original(a_duration, a_callback, a_minimum);
				return;
			}
			const auto now = Clock::now();
			const auto id = ref->GetFormID();
			if (!nativeDoorFade || nativeDoorFade->source != here || nativeDoorFade->door != id || nativeDoorFade->destination != destination ||
				now - nativeDoorFade->activated >= kDoorActivationTimeout) {
				// A script or the door's animation event can request travel after activation.
				// At this call site Skyrim has already approved the request and reached its fade cue.
				nativeDoorFade = NativeDoorFade{ here, id, destination, now, false };
			}
			if (nativeDoorFade->hasAnimation && now < nativeDoorFade->activated + kDoorAnimationLead) {
				// HandleOpen leaves the callback at refcount zero until FaderMenu retains it.
				a_callback->Retain();
				nativeDoorFade->deferred = a_callback;
			} else {
				Begin(*nativeDoorFade, a_callback);
			}
		}
		static inline REL::Relocation<decltype(Thunk)> original;
	};

	struct DoorActivateHook
	{
		static bool Thunk(RE::TESObjectDOOR* a_door, RE::TESObjectREFR* a_target, RE::TESObjectREFR* a_activator,
			std::uint8_t a_flag, RE::TESBoundObject* a_object, std::int32_t a_count)
		{
			auto* player = RE::PlayerCharacter::GetSingleton();
			if (a_target && player && a_activator == player) {
				const auto id = a_target->GetFormID();
				if ((pendingTrip && pendingTrip->sourceDoor == id) ||
					(nativeDoorFade && nativeDoorFade->door == id && nativeDoorFade->source == player->GetParentCell())) {
					return true;
				}
				auto* here = player->GetParentCell();
				auto& queued = player->GetPlayerRuntimeData().queuedTargetLoc;
				if (here && !queued.isValid && !a_target->IsLocked() && !a_target->IsActivationBlocked() &&
					a_target->Get3D() && !a_door->IsMarker() && !a_door->flags.any(RE::TESObjectDOOR::Flag::kAutomatic)) {
					auto* world = here->IsInteriorCell() ? nullptr : here->GetRuntimeData().worldSpace;
					const auto destination = DoorDestination(a_target, here, world);
					if (!nativeDoorFade && destination && (RoomReady(Find(destination)) || LandingInPlayerGrid(destination, here))) {
						// Skyrim starts the animation and sound. HandleOpen will contact DoorFadeHook
						// when the object is ready to transition.
						nativeDoorFade = NativeDoorFade{ here, id, destination, Clock::now(), HasOpeningAnimation(a_target) };
						const bool activated = original(a_door, a_target, a_activator, a_flag, a_object, a_count);
						if (!activated && nativeDoorFade && nativeDoorFade->door == id && !nativeDoorFade->deferred &&
							nativeDoorFade->fadeStarted == Clock::time_point{}) {
							ClearNativeDoorFade();
						}
						return activated;
					}
				}
			}
			return original(a_door, a_target, a_activator, a_flag, a_object, a_count);
		}
		static inline REL::Relocation<decltype(Thunk)> original;
	};

	bool LeavesInterior(RE::PlayerCharacter* a_player)
	{
		const auto& queued = a_player->GetPlayerRuntimeData().queuedTargetLoc;
		return queued.isValid &&
			(queued.world || (queued.interior && queued.interior != a_player->GetParentCell()) ||
			 RE::TESObjectREFR::LookupByHandle(queued.fastTravelMarker));
	}

	bool IsNativeDoorTrip(const RE::PLAYER_TARGET_LOC& a_queued)
	{
		// The native door queue assigns TESObjectDOOR's arrival callback. Console travel,
		// arbitrary Papyrus MoveTo and fast travel have their own arrival callbacks.
		static const REL::Relocation<RE::PLAYER_TARGET_LOC::ArrivalFunc_t*> doorArrived{ REL::ID(17927) };
		return a_queued.isValid && a_queued.arrivalFunc == doorArrived.get();
	}

	bool FinishingPreparedDestination(PreparedSpace* a_space, RE::TESObjectCELL* a_here, const RE::PLAYER_TARGET_LOC& a_queued)
	{
		if (!a_space || !a_space->room.Healthy() || !a_space->room.NearlyPrepared(0.2f) || *loadScreenUp) {
			return false;
		}
		const auto now = Clock::now();
		if (!pendingWarmup || pendingWarmup->trip.source != a_here || !pendingWarmup->trip.Matches(a_queued)) {
			pendingWarmup = PendingWarmup{ DoorTrip{ a_here, a_queued, 0, now, 0 }, now };
		}
		const auto delta = std::clamp(std::chrono::duration<float>(now - pendingWarmup->lastUpdate).count(), 0.0f, 0.1f);
		pendingWarmup->lastUpdate = now;
		a_space->room.Update(delta);
		return !RoomReady(a_space) && now - pendingWarmup->trip.fadeStarted < kLastLoadWindow;
	}

	struct ProcessTeleportHook
	{
		static void Thunk(RE::PlayerCharacter* a_player)
		{
			// While processing a trip, an engine callback may itself request another move.
			if (preTripSkipFlag) {
				RunVanillaTeleport(original.get(), a_player);
				return;
			}
			const auto& queued = a_player->GetPlayerRuntimeData().queuedTargetLoc;
			auto* here = a_player->GetParentCell();
			if (nativeDoorFade && (here != nativeDoorFade->source || Clock::now() - nativeDoorFade->activated >= kDoorActivationTimeout)) {
				ClearNativeDoorFade();
			}
			if (nativeDoorFade && nativeDoorFade->deferred) {
				if (queued.isValid) {
					ClearNativeDoorFade();
				} else if (Clock::now() >= nativeDoorFade->activated + kDoorAnimationLead) {
					auto* callback = std::exchange(nativeDoorFade->deferred, nullptr);
					DoorFadeHook::Begin(*nativeDoorFade, callback);
					callback->Release();
				}
			}
			if (here && !queued.isValid && !pendingTrip) {
				UpdateMapPreload(here);
			}
			const bool nativeDoor = IsNativeDoorTrip(queued);
			const auto mapMarker = here && queued.isValid ? RE::TESObjectREFR::LookupByHandle(queued.fastTravelMarker) : nullptr;
			// MoveTo carries its target reference in furnitureRef even for an ordinary door marker.
			const bool nativeMove = queued.isValid && !queued.arrivalFunc && !queued.fastTravelMarker;
			const auto destination = mapMarker ? MapDestination(mapMarker.get()) :
				here && queued.isValid ? AtMarker(queued.interior, queued.world, queued.location) : Destination{};
			auto* space = destination ? Find(destination) : nullptr;
			// The regular player update pauses preparation once the native travel queue is valid.
			// Give an almost-ready destination a short window to finish on the main thread.
			if (!pendingTrip && (nativeDoor || mapMarker || nativeMove) && !RoomReady(space) && FinishingPreparedDestination(space, here, queued)) {
				return;
			}
			pendingWarmup.reset();
			const bool roomReady = RoomReady(space);
			auto* liveGridCell = destination && !roomReady ? LandingInPlayerGrid(destination, here) : nullptr;
			const bool ready = (roomReady || liveGridCell) && !*loadScreenUp;
#ifdef NO_ROOM_LOADING_DEV
			if (AgentMode::Enabled() && nativeDoor && nativeDoorFade && !ready) {
				logger::info("Door lost preload during the fade: held={}, healthy={}, fully loaded={}, exterior warmup finished={}, loading menu up={}",
					space != nullptr, space && space->room.Healthy(), space && space->room.FullyLoaded(),
					space && space->room.ExteriorPrewarmFinished(), *loadScreenUp);
			}
#endif
			if (!pendingTrip && (nativeDoor || mapMarker || nativeMove) && ready) {
				// Normal activation already handled locks, quest hooks, and automatic doors.
				// Supply the short fade when the engine hasn't started one for this trip.
				auto* ui = RE::UI::GetSingleton();
				const bool nativeMist = ui->IsMenuOpen(RE::MistMenu::MENU_NAME);
				const auto fader = ui->GetMenu<RE::FaderMenu>();
				const bool preparedFade = nativeDoor && nativeDoorFade && nativeDoorFade->destination == destination &&
					nativeDoorFade->fadeStarted != Clock::time_point{};
				const bool covering = preparedFade || (fader && fader->GetRuntimeData().unk39 != 0);
				const auto fadeTicket = !nativeMist && !covering && (!fader || !fader->GetRuntimeData().isActive) ? ++nextFade : 0;
				pendingTrip = DoorTrip{ here, queued, preparedFade ? nativeDoorFade->door : 0,
					preparedFade ? nativeDoorFade->fadeStarted : Clock::now(), fadeTicket, covering && !nativeMist, preparedFade };
#ifdef NO_ROOM_LOADING_DEV
				if (preparedFade && nativeDoorFade->hasAnimation) {
					pendingTrip->animationLeadMs = std::chrono::duration<double, std::milli>(nativeDoorFade->fadeStarted - nativeDoorFade->activated).count();
				}
#endif
				if (fadeTicket) {
					FadeOut(fadeTicket);
				}
			}
			const bool matches = pendingTrip && here == pendingTrip->source && pendingTrip->Matches(queued) && ready;
			const bool waitingForBlack = matches && pendingTrip->fadeTicket && completedFade.load() != pendingTrip->fadeTicket;
			if (waitingForBlack && Clock::now() - pendingTrip->fadeStarted < kFadeTimeout) {
				return;
			}
			const auto trip = std::exchange(pendingTrip, std::nullopt);
			if (queued.isValid) {
				ClearNativeDoorFade();
			}
			if (!matches || waitingForBlack) {
				if (waitingForBlack) {
					logger::warn("Using native travel after the transition fade did not reach black");
				}
				if (nativeDoor) {
					const auto* target = destination.interior ? static_cast<RE::TESForm*>(destination.interior) : destination.world;
					logger::info("Stock door transition to {:08X} ({}, {}): {}", target ? target->GetFormID() : 0,
						destination.x, destination.y, space ? "destination not ready" : "destination not in preload cache");
				}
				if (mapMarker) {
					logger::info("Stock map travel to marker {:08X}: destination not ready", mapMarker->GetFormID());
				}
				if (trip && trip->fadeTicket && !*loadScreenUp) {
					FadeIn();
				}
				if (LeavesInterior(a_player)) {
					Preload::Clear();
				}
#ifdef NO_ROOM_LOADING_DEV
				if (nativeDoor && AgentMode::Enabled()) {
					lastDoorUse = { { "prepared", false }, { "exterior", destination.world != nullptr } };
				}
#endif
				original(a_player);
				return;
			}

			const auto started = Clock::now();
			const bool faded = trip->preparedNativeFade || (trip->fadeTicket && completedFade.load() == trip->fadeTicket);
			const bool bufferedExterior = liveGridCell && here->IsInteriorCell();
			auto* arrivalCell = roomReady ? space->cell : liveGridCell;
			const auto arrivalID = arrivalCell->GetFormID();
			DropPreparedExcept(roomReady ? space : nullptr);
			if (roomReady) {
				// Release siblings first. Release updates the singleton engine handoff data.
				if (!destination.world) {
					Cell::LightScene::PrepareForHandoff(space->room.Scene());
				}
				// Exterior assets were warmed without activating actors. Native attach creates them.
				space->room.Release(!destination.world);
				preparedSpaces.clear();
			}
#ifdef NO_ROOM_LOADING_DEV
			arrivalScriptMs = 0.0;
#endif
			loadWaitMs = 0.0;
			preparedExteriorTrip = destination.world != nullptr;
			preTripSkipFlag = std::exchange(*skipLoadScreen, true);
			original(a_player);
			*skipLoadScreen = *std::exchange(preTripSkipFlag, std::nullopt);
			Cell::RemoteCell::ReturnHandedRoom();
			preparedExteriorTrip = false;
			if (destination.world && roomReady) {
				Cell::RemoteCell::HangHandedPersistent();
			}
			scanIn = kScanInterval;
			auto* actual = a_player->GetParentCell();
			const bool arrived = actual && (actual == arrivalCell ||
				(destination.world && !actual->IsInteriorCell() && actual->GetRuntimeData().worldSpace == destination.world &&
					AtMarker(nullptr, destination.world, a_player->GetPosition()) == destination));
			if (trip->fadeTicket || trip->revealNativeFade) {
				// After buffered exterior travel, native actors take a few frames to reach their own
				// scene positions. The screen stays black briefly while controls and physics stay live.
				FadeIn(arrived && faded && bufferedExterior ? 0.07f : 0.0f);
			}
			const auto elapsed = std::chrono::duration<double, std::milli>(Clock::now() - started).count();
			const auto* kind = mapMarker ? "map" : nativeMove ? "move" : "door";
#ifdef NO_ROOM_LOADING_DEV
			if (AgentMode::Enabled()) {
				if (arrived) {
					FrameHooks::MarkArrivalFrame();
				}
				lastPreparedTrip = { { "cell", std::format("{:08X}", arrivalID) }, { "kind", kind },
					{ "arrived", arrived }, { "elapsedMs", elapsed },
					{ "arrivalScriptMs", arrivalScriptMs }, { "loadWaitMs", loadWaitMs },
					{ "bufferedExterior", bufferedExterior },
					{ "fadeOutMs", std::chrono::duration<double, std::milli>(started - trip->fadeStarted).count() } };
				if (trip->fadeTicket || trip->preparedNativeFade) {
					lastPreparedTrip["fadeCompleted"] = faded;
				}
				if (trip->animationLeadMs > 0) {
					lastPreparedTrip["animationLeadMs"] = trip->animationLeadMs;
				}
				if (nativeDoor || trip->sourceDoor) {
					lastDoorUse = { { "prepared", true }, { "exterior", destination.world != nullptr } };
				}
			}
#endif
			logger::info("Prepared {} to {:08X}: {}, {:.1f} ms ({:.1f} ms waiting for loads)", kind,
				arrivalID, arrived ? "arrived" : "destination not entered", elapsed, loadWaitMs);
		}
		static inline REL::Relocation<decltype(Thunk)> original;
	};

	struct ConsoleTeleportHook
	{
		static void Thunk(RE::PlayerCharacter* a_player)
		{
			if (LeavesInterior(a_player)) {
				Preload::Clear();
			}
			RunVanillaTeleport(original.get(), a_player);
		}
		static inline REL::Relocation<decltype(Thunk)> original;
	};

	struct CloseLoadingScreenHook
	{
		static bool Thunk(bool a_show, void* a_context, bool a_arg3, bool a_arg4)
		{
			if (preTripSkipFlag && !a_show && !*loadScreenUp) {
				// Automatic doors use the Mist Menu even without a loading screen. The native
				// close also clears that menu, which blocks the HUD and pause menu while open.
				auto* ui = RE::UI::GetSingleton();
				if (ui && !ui->IsMenuOpen(RE::MistMenu::MENU_NAME)) {
					return false;
				}
			}
			return original(a_show, a_context, a_arg3, a_arg4);
		}
		static inline REL::Relocation<decltype(Thunk)> original;
	};

#ifdef NO_ROOM_LOADING_DEV
	struct PostLoadScriptsHook
	{
		static void Thunk(RE::SkyrimVM* a_vm, float a_budgetMs)
		{
			if (!preTripSkipFlag) {
				original(a_vm, a_budgetMs);
				return;
			}
			const auto started = Clock::now();
			original(a_vm, a_budgetMs);
			arrivalScriptMs += std::chrono::duration<double, std::milli>(Clock::now() - started).count();
		}
		static inline REL::Relocation<decltype(Thunk)> original;
	};
#endif

	struct WaitForLoadsHook
	{
		static std::uint64_t Thunk(void* a_taskPool, std::uint32_t a_level)
		{
			if (!preTripSkipFlag) {
				return original(a_taskPool, a_level);
			}
			// An attached exterior grid can still be waiting for terrain textures and fringe objects.
			// Let the engine drain those jobs before revealing the arrival.
			if (!preparedExteriorTrip) {
				return 0;
			}
			const auto started = Clock::now();
			const auto result = original(a_taskPool, a_level);
			loadWaitMs += std::chrono::duration<double, std::milli>(Clock::now() - started).count();
			return result;
		}
		static inline REL::Relocation<decltype(Thunk)> original;
	};

	struct ExtraFrameHook
	{
		static void Thunk(RE::Main* a_main)
		{
			if (!preTripSkipFlag) {
				original(a_main);
			}
		}
		static inline REL::Relocation<decltype(Thunk)> original;
	};

	struct ResetGameHook
	{
		static constexpr std::array<std::uint8_t, 5> entry{ 0x48, 0x8B, 0xC4, 0x56, 0x57 };

		static void Thunk(RE::Main* a_main)
		{
			Preload::ClearWorld();
			original(a_main);
		}
		static inline void (*original)(RE::Main*) = nullptr;
	};

#ifdef NO_ROOM_LOADING_DEV
	struct LoadingMenuObserver : RE::BSTEventSink<RE::MenuOpenCloseEvent>
	{
		RE::BSEventNotifyControl ProcessEvent(const RE::MenuOpenCloseEvent* a_event,
			RE::BSTEventSource<RE::MenuOpenCloseEvent>*) override
		{
			if (a_event && a_event->opening && a_event->menuName == RE::LoadingMenu::MENU_NAME) {
				++loadingMenuOpens;
			}
			return RE::BSEventNotifyControl::kContinue;
		}
	};
#endif
}

namespace Preload
{
	void Clear()
	{
		ClearNativeDoorFade();
		const auto trip = std::exchange(pendingTrip, std::nullopt);
		if (trip && trip->fadeTicket && !*loadScreenUp) {
			FadeIn();
		}
		DropPreparedExcept(nullptr);
			pendingWarmup.reset();
		scanIn = kScanInterval;
		nextAttach = {};
		selectedMapDestination = {};
	}

	void ClearWorld()
	{
		Clear();
		if (exteriorHandoff) {
			Cell::RemoteCell::UnloadDetachedExteriors();
		}
	}

	void Install()
	{
#ifdef NO_ROOM_LOADING_DEV
		if (AgentMode::Enabled()) {
			static LoadingMenuObserver observer;
			RE::UI::GetSingleton()->AddEventSink<RE::MenuOpenCloseEvent>(&observer);
		}
#endif
		const auto ini = Paths::PluginDirectory() / "NoRoomLoading.ini";
		if (::GetPrivateProfileIntW(L"Preload", L"bEnabled", 1, ini.c_str()) == 0 ||
			::GetModuleHandleW(L"SeamlessSkyrim.dll")) {
			logger::info("No Room Loading inactive (disabled or SeamlessSkyrim loaded)");
			return;
		}
		preloadDistance = static_cast<float>(std::clamp(
			::GetPrivateProfileIntW(L"Preload", L"iDistance", 1600, ini.c_str()), 200u, 3500u));
		maxInteriors = std::min(::GetPrivateProfileIntW(L"Preload", L"iMaxInteriors", 3, ini.c_str()), kInteriorLimit);
		auto& trampoline = SKSE::GetTrampoline();
		REL::Relocation<std::uintptr_t> reset{ REL::ID(36601) };
		if (std::memcmp(reinterpret_cast<const void*>(reset.address()), ResetGameHook::entry.data(), ResetGameHook::entry.size()) != 0) {
			logger::warn("No Room Loading inactive: Main::ResetGame has already been patched or differs from the supported build");
			return;
		}

		REL::Relocation<std::uintptr_t> process{ REL::ID(36564), 0x6E };
		REL::Relocation<std::uintptr_t> console{ REL::ID(40437), 0x270 };
		REL::Relocation<std::uintptr_t> closeScreen{ REL::ID(40438), 0x952 };
		REL::Relocation<std::uintptr_t> waits{ REL::ID(40438), 0x8B2 };
		REL::Relocation<std::uintptr_t> extraFrame{ REL::ID(13316), 0x273 };
		REL::Relocation<std::uintptr_t> doorFade{ REL::ID(17926), 0xC9 };
		REL::Relocation<std::uintptr_t> doorVtable{ RE::VTABLE_TESObjectDOOR[0] };
		constexpr std::size_t activateSlot = 0x37;
		const auto* doorFunctions = reinterpret_cast<const std::uintptr_t*>(doorVtable.address());
		if (doorFunctions[activateSlot] != REL::ID(17922).address()) {
			logger::warn("No Room Loading inactive: another plugin has changed door activation");
			return;
		}
		if (!Hooks::MatchesCall(process.address(), REL::RelocationID(39366, 40438)) ||
			!Hooks::MatchesCall(console.address(), REL::RelocationID(39366, 40438)) ||
			!Hooks::MatchesCall(closeScreen.address(), REL::RelocationID(13214, 13363))) {
			logger::warn("No Room Loading inactive: a travel hook site was patched or differs from the supported build");
			return;
		}
		auto* player = RE::PlayerCharacter::GetSingleton();
		if (!player || reinterpret_cast<std::uintptr_t>(&player->GetPlayerRuntimeData().queuedTargetLoc.isValid) -
			reinterpret_cast<std::uintptr_t>(player) != 0x692) {
			logger::warn("No Room Loading inactive: the player travel queue layout differs from the supported build");
			return;
		}
		if (!Cell::RemoteCell::InstallInteriorHandoffHooks()) {
			logger::warn("No Room Loading inactive: an interior handoff hook site was patched or differs from the supported build");
			return;
		}
		exteriorHandoff = ::GetPrivateProfileIntW(L"Preload", L"bPreloadExteriors", 1, ini.c_str()) != 0 &&
			Cell::RemoteCell::InstallExteriorActorStagingHook() && Cell::RemoteCell::InstallExteriorPrewarmHooks();

		// Reissue the overwritten prologue, then jump to the rest of Main::ResetGame.
		constexpr std::array<std::uint8_t, 6> jump{ 0xFF, 0x25, 0, 0, 0, 0 };
		const auto resume = reset.address() + ResetGameHook::entry.size();
		auto* stub = static_cast<std::uint8_t*>(trampoline.allocate(ResetGameHook::entry.size() + jump.size() + sizeof(resume)));
		std::memcpy(stub, ResetGameHook::entry.data(), ResetGameHook::entry.size());
		std::memcpy(stub + ResetGameHook::entry.size(), jump.data(), jump.size());
		std::memcpy(stub + ResetGameHook::entry.size() + jump.size(), &resume, sizeof(resume));
		ResetGameHook::original = reinterpret_cast<decltype(ResetGameHook::original)>(stub);
		trampoline.write_branch<5>(reset.address(), ResetGameHook::Thunk);
		ProcessTeleportHook::original = trampoline.write_call<5>(process.address(), ProcessTeleportHook::Thunk);
		ConsoleTeleportHook::original = trampoline.write_call<5>(console.address(), ConsoleTeleportHook::Thunk);
		CloseLoadingScreenHook::original = trampoline.write_call<5>(closeScreen.address(), CloseLoadingScreenHook::Thunk);
		// These speedups are independent. Let any existing patch own the call it changed.
		if (Hooks::MatchesCall(waits.address(), REL::RelocationID(73972, 75708))) {
			WaitForLoadsHook::original = trampoline.write_call<5>(waits.address(), WaitForLoadsHook::Thunk);
#ifdef NO_ROOM_LOADING_DEV
			// Both sites use the same task-pool routine as the post-teleport wait.
			if (AgentMode::Enabled()) {
				for (const auto offset : { 0x4A0, 0x4D5 }) {
					const REL::Relocation<std::uintptr_t> gridWait{ REL::ID(13317), offset };
					if (Hooks::MatchesCall(gridWait.address(), REL::RelocationID(73972, 75708))) {
						trampoline.write_call<5>(gridWait.address(), WaitForLoadsHook::Thunk);
					}
				}
			}
#endif
		}
#ifdef NO_ROOM_LOADING_DEV
		const REL::Relocation<std::uintptr_t> vmArrival{ REL::ID(54005), 0x18 };
		if (AgentMode::Enabled() && Hooks::MatchesCall(vmArrival.address(), REL::RelocationID(53930, 53930))) {
			PostLoadScriptsHook::original = trampoline.write_call<5>(vmArrival.address(), PostLoadScriptsHook::Thunk);
		}
#endif
		if (Hooks::MatchesCall(extraFrame.address(), REL::RelocationID(35556, 36555))) {
			ExtraFrameHook::original = trampoline.write_call<5>(extraFrame.address(), ExtraFrameHook::Thunk);
		}
		REL::Relocation<std::uintptr_t> playerVtable{ RE::VTABLE_PlayerCharacter[0] };
		PlayerUpdateHook::original = playerVtable.write_vfunc(0xAD, PlayerUpdateHook::Thunk);
		if (Hooks::MatchesCall(doorFade.address(), REL::RelocationID(52848, 52848))) {
			DoorFadeHook::original = trampoline.write_call<5>(doorFade.address(), DoorFadeHook::Thunk);
			DoorActivateHook::original = doorVtable.write_vfunc(activateSlot, DoorActivateHook::Thunk);
		} else {
			logger::warn("Prepared doors will use native animation and fade timing because HandleOpen's fade is already patched");
		}
#ifdef NO_ROOM_LOADING_DEV
		installed = true;
#endif
		logger::info("No Room Loading active, preload distance {:.0f}, {} interiors, exterior preloading {}",
			preloadDistance, maxInteriors, exteriorHandoff ? "enabled" : "disabled");
	}

#ifdef NO_ROOM_LOADING_DEV
	json Status()
	{
		const auto* player = RE::PlayerCharacter::GetSingleton();
		auto* here = player ? player->GetParentCell() : nullptr;
		json destinations = json::array();
		for (auto& space : preparedSpaces) {
			auto* live = here ? LandingInPlayerGrid(space.destination, here) : nullptr;
			auto* cell = live ? live : space.cell;
			json doors = json::array();
			for (const auto door : space.doors) {
				doors.push_back(std::format("{:08X}", door));
			}
			destinations.push_back({
				{ "cell", cell ? json(std::format("{:08X}", cell->GetFormID())) : json(nullptr) },
				{ "ready", live || RoomReady(&space) },
				{ "cachedByEngine", live != nullptr },
				{ "exterior", space.destination.world != nullptr },
				{ "mapSelection", space.keepForMapUntil > Clock::now() },
				{ "doors", std::move(doors) }
			});
		}
		return {
			{ "active", installed },
			{ "preparedCell", destinations.empty() ? json(nullptr) : destinations.front()["cell"] },
			{ "ready", !destinations.empty() && destinations.front()["ready"].get<bool>() },
			{ "preparedDestinations", std::move(destinations) },
			{ "lastDoorUse", lastDoorUse },
			{ "loadingMenuOpens", loadingMenuOpens.load() },
			{ "lastPreparedTrip", lastPreparedTrip }
		};
	}
#endif
}
