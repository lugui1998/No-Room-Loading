#include "Bridge/Commands.h"

#include "Bridge/AgentMode.h"
#include "Bridge/FrameHooks.h"
#include "Bridge/GpuTrack.h"
#include "Bridge/Perf.h"
#include "Bridge/ReverseEngineering.h"
#include "Bridge/Sampler.h"
#include "Probe.h"
#include "Preload.h"

namespace
{
	std::string Hex(RE::FormID a_id)
	{
		return std::format("{:08X}", a_id);
	}

	// Accepts 0x16072, "0x16072", "16072" or "0001605E": form IDs are hex everywhere in modding.
	RE::FormID ParseFormID(const json& a_value)
	{
		if (a_value.is_number_unsigned() || a_value.is_number_integer()) {
			return a_value.get<RE::FormID>();
		}
		auto text = a_value.get<std::string>();
		if (text.starts_with("0x") || text.starts_with("0X")) {
			text.erase(0, 2);
		}
		return static_cast<RE::FormID>(std::stoul(text, nullptr, 16));
	}

	RE::TESObjectREFR* RequireRef(const json& a_args, const char* a_key = "ref")
	{
		const auto id = ParseFormID(a_args.at(a_key));
		auto*      ref = RE::TESForm::LookupByID<RE::TESObjectREFR>(id);
		if (!ref) {
			throw std::runtime_error(std::format("{:08X} is not a loaded reference", id));
		}
		return ref;
	}

	RE::PlayerCharacter* RequirePlayer()
	{
		auto* player = RE::PlayerCharacter::GetSingleton();
		if (!player || !player->GetParentCell()) {
			throw std::runtime_error("no player in the world (main menu or loading?)");
		}
		return player;
	}

	json Vec(const RE::NiPoint3& a_p)
	{
		return { a_p.x, a_p.y, a_p.z };
	}

	json CellJson(RE::TESObjectCELL* a_cell)
	{
		if (!a_cell) {
			return nullptr;
		}
		const char* edid = a_cell->GetFormEditorID();
		return {
			{ "id", Hex(a_cell->GetFormID()) },
			{ "editorId", edid ? edid : "" },
			{ "name", a_cell->GetFullName() },
			{ "interior", a_cell->IsInteriorCell() },
			{ "summary", Probe::DescribeCell(a_cell) },
		};
	}

	json DoorTarget(RE::TESObjectREFR* a_door)
	{
		auto* teleport = a_door->extraList.GetByType<RE::ExtraTeleport>();
		if (!teleport || !teleport->teleportData) {
			return nullptr;
		}
		auto linked = teleport->teleportData->linkedDoor.get();
		json target = { { "linkedDoor", linked ? Hex(linked->GetFormID()) : "" } };
		if (linked) {
			target["cell"] = CellJson(linked->GetParentCell());
			if (auto* world = linked->GetWorldspace()) {
				target["worldspace"] = Hex(world->GetFormID());
			}
		}
		return target;
	}

	// ---- commands ---------------------------------------------------------------------------

	json Ping(const json&)
	{
		return {
			{ "plugin", SKSE::GetPluginName() },
			{ "version", SKSE::GetPluginVersion().string() },
			{ "runtime", REL::Module::get().version().string() },
		};
	}

	json State(const json&)
	{
		auto* ui = RE::UI::GetSingleton();
		json  state = {
            { "mainMenu", ui && ui->IsMenuOpen(RE::MainMenu::MENU_NAME) },
            { "loading", ui && ui->IsMenuOpen(RE::LoadingMenu::MENU_NAME) },
            { "fader", ui && ui->IsMenuOpen(RE::FaderMenu::MENU_NAME) },
            { "console", ui && ui->IsMenuOpen(RE::Console::MENU_NAME) },
            { "paused", ui && ui->GameIsPaused() },
            { "walk", FrameHooks::WalkStatus() },
		};
		if (auto* controls = RE::ControlMap::GetSingleton()) {
			const auto& data = controls->GetRuntimeData();
			json contexts = json::array();
			for (const auto context : data.contextPriorityStack) {
				contexts.push_back(static_cast<int>(context));
			}
			state["controls"] = {
				{ "movement", controls->IsMovementControlsEnabled() },
				{ "looking", controls->IsLookingControlsEnabled() },
				{ "activate", controls->IsActivateControlsEnabled() },
				{ "ignoreKeyboardMouse", data.ignoreKeyboardMouse },
				{ "contexts", std::move(contexts) },
			};
		}
		if (ui) {
			const auto fader = ui->GetMenu<RE::FaderMenu>();
			state["faderActive"] = fader && fader->GetRuntimeData().isActive;
			json menus = json::array();
			for (const auto& [name, entry] : ui->menuMap) {
				if (entry.menu && entry.menu->OnStack()) {
					menus.push_back(name.c_str());
				}
			}
			state["menus"] = menus;
			if (ui->IsMenuOpen(RE::MessageBoxMenu::MENU_NAME)) {
				if (const auto* message = RE::MessageBoxMenu::GetCurrentMessageBoxData()) {
					json buttons = json::array();
					for (const auto& text : message->buttonText) {
						buttons.push_back(text.c_str());
					}
					state["message"] = { { "text", message->bodyText.c_str() }, { "buttons", std::move(buttons) } };
				}
			}
		}
		// A conversation can't be seen in a picture when the load order hides the HUD: the speaker,
		// the topics on offer and whether a line is waiting to end.
		if (auto* topics = RE::MenuTopicManager::GetSingleton(); topics && topics->speaker) {
			json offered = json::array();
			if (topics->dialogueList) {
				for (auto* dialogue : *topics->dialogueList) {
					offered.push_back(dialogue->topicText.c_str());
				}
			}
			auto speaker = topics->speaker.get();
			state["dialogue"] = {
				{ "speaker", speaker ? Hex(speaker->GetFormID()) : "gone" },
				{ "menuOpen", topics->menuOpen },
				{ "greeting", topics->isGreetingPlayer },
				{ "line", topics->currentTopicInfo ? Hex(topics->currentTopicInfo->GetFormID()) : "" },
				{ "waitingToAdvance", topics->waitingToAdvance },
				{ "topics", offered },
			};
		}
		auto* player = RE::PlayerCharacter::GetSingleton();
		auto* cell = player ? player->GetParentCell() : nullptr;
		state["inGame"] = cell && !state["mainMenu"].get<bool>() && !state["loading"].get<bool>();
		if (cell) {
			auto* world = player->GetWorldspace();
			state["player"] = {
				{ "pos", Vec(player->GetPosition()) },
				{ "moving", player->IsMoving() },
				// Degrees, Skyrim convention: 0 = north (+Y), clockwise.
				{ "headingDeg", player->GetAngleZ() * 180.0f / std::numbers::pi_v<float> },
				{ "cell", CellJson(cell) },
				{ "worldspace", world ? Hex(world->GetFormID()) : "" },
			};
			// The Havok world each of the player's animation graphs sends its events through, against
			// their cell's: a graph left with a world the engine has since destroyed crashes the game on
			// the player's next animation event (BShkbAnimationGraph + 0x238, ID 63591 + 0xED).
			RE::BSTSmartPointer<RE::BSAnimationGraphManager> manager;
			json                                             graphs = json::array();
			if (player->GetAnimationGraphManager(manager) && manager) {
				for (const auto& graph : manager->graphs) {
					graphs.push_back(std::format("{:X}", reinterpret_cast<std::uintptr_t>(graph->physicsWorld)));
				}
			}
			state["player"]["havok"] = { { "cellWorld", std::format("{:X}", reinterpret_cast<std::uintptr_t>(cell->GetbhkWorld())) }, { "graphWorlds", graphs } };
		}
		return state;
	}

	json Console(const json& a_args)
	{
		const auto command = a_args.at("command").get<std::string>();
		auto*      factory = RE::IFormFactory::GetConcreteFormFactoryByType<RE::Script>();
		auto*      script = factory ? factory->Create() : nullptr;
		if (!script) {
			throw std::runtime_error("cannot create a console script");
		}
		script->SetCommand(command);
		// Commands that need a reference either name it ("player." / "<refid>.") or pass "ref".
		script->CompileAndRun(a_args.contains("ref") ? RequireRef(a_args) : nullptr);
		delete script;
		logger::info("bridge: console '{}'", command);
		return { { "executed", command } };
	}

	json LoadGame(const json& a_args)
	{
		const auto name = a_args.at("name").get<std::string>();
		RE::BGSSaveLoadManager::GetSingleton()->Load(name.c_str());
		return { { "loading", name } };
	}

	json SaveGame(const json& a_args)
	{
		RequirePlayer();
		const auto name = a_args.at("name").get<std::string>();
		RE::BGSSaveLoadManager::GetSingleton()->Save(name.c_str());
		return { { "saved", name } };
	}

	json RefsNear(const json& a_args)
	{
		auto*       player = RequirePlayer();
		const float radius = a_args.value("radius", 2000.0f);
		const auto  kind = a_args.value("kind", std::string("all"));
		const auto  limit = a_args.value("limit", 50u);

		struct Entry
		{
			float distance;
			json  data;
		};
		std::vector<Entry> entries;
		RE::TES::GetSingleton()->ForEachReferenceInRange(player, radius, [&](RE::TESObjectREFR* a_ref) {
			auto* base = a_ref ? a_ref->GetBaseObject() : nullptr;
			if (!base || a_ref == player || a_ref->IsDisabled()) {
				return RE::BSContainer::ForEachResult::kContinue;
			}
			const bool isDoor = base->Is(RE::FormType::Door);
			const bool isActor = a_ref->Is(RE::FormType::ActorCharacter);
			if ((kind == "doors" && !isDoor) || (kind == "actors" && !isActor)) {
				return RE::BSContainer::ForEachResult::kContinue;
			}
			const float distance = player->GetPosition().GetDistance(a_ref->GetPosition());
			json        data = {
                { "id", Hex(a_ref->GetFormID()) },
                { "base", Hex(base->GetFormID()) },
                { "type", RE::FormTypeToString(base->GetFormType()) },
                { "name", a_ref->GetDisplayFullName() },
                { "pos", Vec(a_ref->GetPosition()) },
                { "distance", distance },
			};
			if (isDoor) {
				data["teleport"] = DoorTarget(a_ref);
				data["locked"] = a_ref->IsLocked();
			}
			entries.push_back({ distance, std::move(data) });
			return RE::BSContainer::ForEachResult::kContinue;
		});

		std::ranges::sort(entries, {}, &Entry::distance);
		json result = json::array();
		for (std::size_t i = 0; i < entries.size() && i < limit; ++i) {
			result.push_back(std::move(entries[i].data));
		}
		return { { "count", entries.size() }, { "refs", result } };
	}

	json SceneObjects(const json& a_args)
	{
		auto* player = RequirePlayer();
		auto* root = RE::Main::WorldRootNode();
		const auto position = player->GetPosition();
		const auto radius = std::clamp(a_args.value("radius", 2200.0f), 100.0f, 3500.0f);
		using Type = RE::FormType;
		std::unordered_set<RE::FormID> seen;
		json objects = json::array();
		const auto visit = [&](RE::TESObjectREFR* a_ref) {
			auto* base = a_ref->GetBaseObject();
			if (!base || a_ref->IsDisabled() || a_ref->GetPosition().GetDistance(position) > radius ||
				!base->Is(Type::Static, Type::StaticCollection, Type::MovableStatic, Type::Tree,
					Type::Flora, Type::Furniture, Type::Activator, Type::Door) || !seen.insert(a_ref->GetFormID()).second) {
				return RE::BSContainer::ForEachResult::kContinue;
			}
			auto* object = a_ref->Get3D();
			bool inScene = false, culled = false;
			for (auto* node = object; node; node = node->parent) {
				culled |= node->GetAppCulled();
				if (node == root) {
					inScene = true;
					break;
				}
			}
			const auto* editorID = base->GetFormEditorID();
			objects.push_back({ { "ref", Hex(a_ref->GetFormID()) }, { "base", Hex(base->GetFormID()) }, { "editorId", editorID ? editorID : "" },
				{ "position", Vec(a_ref->GetPosition()) }, { "has3D", object != nullptr }, { "inScene", inScene }, { "culled", culled } });
			return RE::BSContainer::ForEachResult::kContinue;
		};
		RE::TES::GetSingleton()->ForEachReferenceInRange(player, radius, visit);
		if (auto* world = player->GetWorldspace(); world && world->persistentCell) {
			world->persistentCell->ForEachReferenceInRange(position, radius, visit);
		}
		return { { "objects", std::move(objects) } };
	}

	json Activate(const json& a_args)
	{
		auto* player = RequirePlayer();
		auto* ref = RequireRef(a_args);
		const bool activated = ref->ActivateRef(player, 0, nullptr, 1, false);
		return { { "activated", activated }, { "ref", Hex(ref->GetFormID()) } };
	}

	json MoveTo(const json& a_args)
	{
		auto* player = RequirePlayer();
		if (a_args.contains("ref")) {
			player->MoveTo(RequireRef(a_args));
		} else {
			const auto& p = a_args.at("pos");
			player->SetPosition(RE::NiPoint3{ p.at(0).get<float>(), p.at(1).get<float>(), p.at(2).get<float>() }, true);
		}
		return { { "pos", Vec(player->GetPosition()) } };
	}

	json WalkTo(const json& a_args)
	{
		RequirePlayer();
		FrameHooks::WalkRequest request;
		if (a_args.contains("ref")) {
			request.target = RequireRef(a_args)->GetHandle();
		} else {
			const auto& p = a_args.at("pos");
			// Steering is 2D, so z is optional.
			request.point = { p.at(0).get<float>(), p.at(1).get<float>(), p.size() > 2 ? p.at(2).get<float>() : 0.0f };
		}
		request.stopDistance = a_args.value("stopDistance", 64.0f);
		request.run = a_args.value("run", false);
		request.backwards = a_args.value("backwards", false);
		request.timeoutSeconds = a_args.value("timeoutSeconds", 30.0f);
		FrameHooks::StartWalk(request);
		return FrameHooks::WalkStatus();
	}

	json WalkStop(const json&)
	{
		FrameHooks::StopWalk("stopped by request");
		return FrameHooks::WalkStatus();
	}

	// Trigger a capture through the loaded RenderDoc API and list captures already written.
	json RenderDocCapture(const json&)
	{
		auto* module = GetModuleHandleW(L"renderdoc.dll");
		using GetApi_t = int (*)(int, void**);
		auto* getApi = module ? reinterpret_cast<GetApi_t>(GetProcAddress(module, "RENDERDOC_GetAPI")) : nullptr;
		void** api = nullptr;
		constexpr int kVersion_1_1_2 = 10102;
		if (!getApi || !getApi(kVersion_1_1_2, reinterpret_cast<void**>(&api)) || !api) {
			throw std::runtime_error("RenderDoc is not loaded. Enable RenderDoc Capture in Community Shaders or launch Skyrim through RenderDoc.");
		}
		// RENDERDOC_API_1_1_2, in renderdoc_app.h's order: GetNumCaptures 13, GetCapture 14, TriggerCapture 15.
		using GetNumCaptures_t = std::uint32_t (*)();
		using GetCapture_t = std::uint32_t (*)(std::uint32_t, char*, std::uint32_t*, std::uint64_t*);
		using TriggerCapture_t = void (*)();
		reinterpret_cast<TriggerCapture_t>(api[15])();
		json captures = json::array();
		const auto count = reinterpret_cast<GetNumCaptures_t>(api[13])();
		for (std::uint32_t i = 0; i < count; ++i) {
			char          path[1024]{};
			std::uint32_t length = sizeof(path);
			if (reinterpret_cast<GetCapture_t>(api[14])(i, path, &length, nullptr)) {
				captures.push_back(path);
			}
		}
		return { { "triggered", true }, { "captures", captures } };
	}

	json Screenshot(const json& a_args)
	{
		const auto path = a_args.at("path").get<std::string>();
		return FrameHooks::CaptureScreenshot(std::filesystem::path(path).wstring(), 5s);
	}

	// Describe actors' process lists, scene graph attachment and current pose.
	json Actors3D(const json& a_args)
	{
		auto* player = RequirePlayer();
		auto* cell = player->GetParentCell();
		if (a_args.contains("cell")) {
			cell = RE::TESForm::LookupByID<RE::TESObjectCELL>(ParseFormID(a_args.at("cell")));
			if (!cell) {
				throw std::runtime_error("no such cell");
			}
		}
		auto*      loaded = cell->GetRuntimeData().loadedData;
		auto*      worldScene = RE::BSShaderManager::State::GetSingleton().shadowSceneNode[0];
		auto*      worldGraph = worldScene ? worldScene->GetRuntimeData().portalGraph : nullptr;
		auto*      cellGraph = loaded ? loaded->portalGraph.get() : nullptr;
		auto*      cell3D = loaded ? loaded->cell3D.get() : nullptr;
		auto*      worldRoot = RE::Main::WorldRootNode();
		const auto ptr = [](const void* a_p) { return std::format("{:X}", reinterpret_cast<std::uintptr_t>(a_p)); };
		json       actors = json::array();
		cell->ForEachReference([&](RE::TESObjectREFR* a_ref) {
			auto* actor = a_ref ? a_ref->As<RE::Actor>() : nullptr;
			if (!actor || actor->IsPlayerRef()) {
				return RE::BSContainer::ForEachResult::kContinue;
			}
			auto* object = actor->Get3D();
			json  entry = {
                { "id", Hex(actor->GetFormID()) },
                { "name", actor->GetDisplayFullName() },
                { "disabled", actor->IsDisabled() },
                { "dead", actor->IsDead() },
                { "distance", player->GetPosition().GetDistance(actor->GetPosition()) },
                { "high", actor->GetActorRuntimeData().currentProcess && actor->GetActorRuntimeData().currentProcess->InHighProcess() },
                // Which of the process lists' arrays hold it: the engine updates an actor by these,
                // whatever its process says.
                { "lists", [&] {
					 auto*       lists = RE::ProcessLists::GetSingleton();
					 std::string in;
					 const auto  look = [&](const RE::BSTArray<RE::ActorHandle>& a_handles, const char* a_name) {
						 if (std::ranges::any_of(a_handles, [&](const RE::ActorHandle& a_handle) { return a_handle.get().get() == actor; })) {
							 in += a_name;
						 }
					 };
					 look(lists->highActorHandles, "H");
					 look(lists->middleHighActorHandles, "M");
					 look(lists->middleLowActorHandles, "m");
					 look(lists->lowActorHandles, "L");
					 return in;
				 }() },
                { "has3D", object != nullptr },
                { "room", [&] {
					 auto* room = actor->extraList.GetByType<RE::ExtraRoom>();
					 return room && room->room ? json(room->room->name.c_str()) : json(nullptr);
				 }() },
			};
			if (object) {
				json chain = json::array();
				bool underCell = false;
				for (auto* node = object; node; node = node->parent) {
					underCell |= node == cell3D;
					const auto& b = node->worldBound;
					chain.push_back(std::format("{}{} flags {:X} bound ({:.0f},{:.0f},{:.0f}) r {:.0f}", node->name.c_str(), node->GetAppCulled() ? " [culled]" : "",
						node->GetFlags().underlying(), b.center.x, b.center.y, b.center.z, b.radius));
				}
				RE::NiAVObject* top = object;
				while (top->parent) {
					top = top->parent;
				}
				auto* fade = object->AsFadeNode();
				entry["chain"] = chain;
				entry["underCell3D"] = underCell;
				entry["underWorldRoot"] = top == worldRoot;
				if (fade) {
					const auto& f = fade->GetRuntimeData();
					entry["fade"] = { f.unk128, f.unk12C, f.currentFade, f.unk134, f.unk138, f.unk13C, f.unk140, f.unk144, f.unk148, f.unk14C, f.unk150, f.unk152, f.unk153, f.unk154,
						f.unk155 };
				}
				entry["fadeAmount"] = object->GetFadeAmount();
				// Whether the skeleton is being posed: a bone's world position and when it was updated.
				entry["rootWorld"] = Vec(object->world.translate - actor->GetPosition());
				if (auto* spine = object->GetObjectByName("NPC Spine [Spn0]")) {
					entry["spineWorld"] = Vec(spine->world.translate - actor->GetPosition());
					entry["spineUpdated"] = *reinterpret_cast<const std::uint32_t*>(reinterpret_cast<const std::uint8_t*>(spine) + 0x104);
				}
				entry["rootUpdated"] = *reinterpret_cast<const std::uint32_t*>(reinterpret_cast<const std::uint8_t*>(object) + 0x104);
				entry["boundRadius"] = object->worldBound.radius;
				entry["boundCenterOffset"] = Vec(object->worldBound.center - actor->GetPosition());
				// Shapes under the actor that a cull would skip on their own flags.
				std::uint32_t shapes = 0, culledShapes = 0;
				json          skins = json::array();
				RE::BSVisit::TraverseScenegraphGeometries(object, [&](RE::BSGeometry* a_geometry) {
					++shapes;
					culledShapes += a_geometry->GetAppCulled() ? 1 : 0;
					if (auto* shader = a_geometry->GetGeometryRuntimeData().shaderProperty.get()) {
						skins.push_back(std::format("{}: flags {:X} shader alpha {:.2f} material alpha {:.2f}", a_geometry->name.c_str(), a_geometry->GetFlags().underlying(),
							shader->alpha, shader->QMaterialAlpha()));
					}
					auto* skin = a_geometry->GetGeometryRuntimeData().skinInstance.get();
					if (auto* dismember = skin ? netimmerse_cast<RE::BSDismemberSkinInstance*>(skin) : nullptr) {
						const auto& d = dismember->GetRuntimeData();
						int         visible = 0;
						for (int i = 0; i < d.numPartitions; ++i) {
							visible += d.partitions[i].visible ? 1 : 0;
						}
						skins.push_back(std::format("{}: {}/{} visible, unk98 {}", a_geometry->name.c_str(), visible, d.numPartitions, d.unk98));
					}
					return RE::BSVisit::BSVisitControl::kContinue;
				});
				entry["skins"] = skins;
				entry["shapes"] = shapes;
				entry["culledShapes"] = culledShapes;
				entry["flags"] = std::format("{:X}", object->GetFlags().underlying());
			}
			actors.push_back(std::move(entry));
			return RE::BSContainer::ForEachResult::kContinue;
		});
		return {
			{ "cell", CellJson(cell) },
			{ "worldSceneGraph", ptr(worldGraph) },
			{ "cellGraph", ptr(cellGraph) },
			{ "cellRooms", cellGraph ? cellGraph->rooms.size() : 0 },
			{ "actors", actors },
		};
	}

	json NodeJson(RE::NiAVObject* a_object)
	{
		if (!a_object) {
			return nullptr;
		}
		auto* node = a_object->AsNode();
		std::size_t children = 0;
		if (node) {
			for (const auto& child : node->GetChildren()) {
				children += child ? 1 : 0;
			}
		}
		const auto& at = a_object->world.translate;
		return { { "name", a_object->name.c_str() }, { "culled", a_object->GetAppCulled() }, { "children", children },
			{ "parent", a_object->parent ? a_object->parent->name.c_str() : "" }, { "at", { at.x, at.y, at.z } } };
	}

	// Inspect the exterior cell grid, sky, terrain and scene graph maintained by the engine.
	json OutdoorsProbe(const json&)
	{
		json  result;
		auto* tes = RE::TES::GetSingleton();
		if (tes) {
			const auto* world = tes->GetRuntimeData2().worldSpace;
			std::size_t attached = 0, gridCount = 0;
			if (tes->gridCells) {
				for (std::uint32_t x = 0; x < tes->gridCells->length; ++x) {
					for (std::uint32_t y = 0; y < tes->gridCells->length; ++y) {
						if (auto* cell = tes->gridCells->GetCell(x, y)) {
							++gridCount;
							attached += cell->IsAttached() ? 1 : 0;
						}
					}
				}
			}
			result["tes"] = { { "worldSpace", world ? world->GetFormEditorID() : "" }, { "interiorCell", tes->interiorCell ? Hex(tes->interiorCell->GetFormID()) : "" },
				{ "gridCells", gridCount }, { "gridAttached", attached }, { "objRoot", NodeJson(tes->objRoot) }, { "lodLandRoot", NodeJson(tes->lodLandRoot) } };
		}
		if (auto* sky = RE::Sky::GetSingleton()) {
			result["sky"] = { { "mode", static_cast<int>(sky->mode.get()) }, { "root", NodeJson(sky->root.get()) },
				{ "weather", sky->currentWeather ? Hex(sky->currentWeather->GetFormID()) : "" }, { "hour", sky->currentGameHour },
				{ "calendarHour", RE::Calendar::GetSingleton() ? RE::Calendar::GetSingleton()->GetHour() : -1.0f } };
			const auto Rgb = [](const RE::NiColor& a_color) { return json::array({ a_color.red, a_color.green, a_color.blue }); };
			using Color = RE::TESWeather::ColorTypes;
			result["sky"]["sunlight"] = Rgb(sky->skyColor[Color::kSunlight]);
			result["sky"]["ambient"] = Rgb(sky->skyColor[Color::kAmbient]);
			result["sky"]["skyUpper"] = Rgb(sky->skyColor[Color::kSkyUpper]);
			json dalc = json::array();
			for (auto& axis : sky->directionalAmbientColors) {
				dalc.push_back({ Rgb(axis[0]), Rgb(axis[1]) });
			}
			result["sky"]["dalc"] = dalc;
			if (auto* sun = sky->sun; sun && sun->light) {
				result["sky"]["sunLight"] = Rgb(sun->light->GetLightRuntimeData().diffuse);
				result["sky"]["sunFade"] = sun->light->GetLightRuntimeData().fade;
			}
			json lod = json::object();
			const std::pair<const char*, RE::NiAVObject*> lodParts[] = { { "land", RE::BGSTerrainManager::GetLODLandRoot().get() },
				{ "objects", RE::BGSTerrainManager::GetLODObjectRoot().get() }, { "trees", RE::BGSTerrainManager::GetTreeNode().get() } };
			for (const auto& [name, node] : lodParts) {
				int total = 0;
				std::map<std::string, int> properties;
				if (node) {
					RE::BSVisit::TraverseScenegraphGeometries(node, [&](RE::BSGeometry* a_shape) {
						++total;
						auto* property = a_shape->GetGeometryRuntimeData().shaderProperty.get();
						++properties[property ? property->GetRTTI() ? property->GetRTTI()->name : "?" : "none"];
						return RE::BSVisit::BSVisitControl::kContinue;
					});
				}
				lod[name] = { { "shapes", total }, { "properties", properties } };
			}
			result["lod"] = lod;
			// The engine's sun shadow light: whether it exists and is among the active shadow
			// lights, its direction, and whether it shares the world's sun light.
			if (auto* world = RE::BSShaderManager::State::GetSingleton().shadowSceneNode[0]) {
				auto& data = world->GetRuntimeData();
				json  shadow = { { "exists", data.sunShadowDirLight != nullptr }, { "activeShadowLights", data.activeShadowLights.size() } };
				if (auto* dir = data.sunShadowDirLight) {
					const auto& v = dir->GetShadowDirectionalLightRuntimeData().sunVector;
					shadow["sunVector"] = { v.x, v.y, v.z };
					shadow["active"] = std::ranges::any_of(data.activeShadowLights, [&](const auto& a_light) { return a_light.get() == dir; });
					shadow["sameLightAsSun"] = data.sunLight && dir->light == data.sunLight->light;
					shadow["cascades"] = dir->GetRuntimeData().shadowmapDescriptors.size();
				}
				if (auto* sun = data.sunLight ? data.sunLight->light.get() : nullptr) {
					const auto& r = sun->world.rotate;
					shadow["sunLightDirection"] = { r.entry[0][0], r.entry[1][0], r.entry[2][0] };
				}
				result["sunShadow"] = shadow;
			}
		}
		const auto TerrainJson = [](const RE::BGSTerrainManager* a_manager) -> json {
			if (!a_manager) {
				return nullptr;
			}
			return { { "worldSpace", a_manager->worldSpace ? a_manager->worldSpace->GetFormEditorID() : "" }, { "hasLOD", a_manager->hasLOD },
				{ "staticDataLoaded", a_manager->staticDataLoaded }, { "rootNode", a_manager->rootNode != nullptr },
				{ "cull", { a_manager->cachedCullState.cullRoot, a_manager->cachedCullState.cullLand, a_manager->cachedCullState.cullTrees, a_manager->cachedCullState.cullObjects } } };
		};
		result["terrain"] = { { "active", TerrainJson(RE::BGSTerrainManager::GetActiveManager()) },
			{ "lodRoot", NodeJson(RE::BGSTerrainManager::GetLODRoot().get()) }, { "lodLandRoot", NodeJson(RE::BGSTerrainManager::GetLODLandRoot().get()) },
			{ "lodObjectRoot", NodeJson(RE::BGSTerrainManager::GetLODObjectRoot().get()) }, { "water", NodeJson(RE::BGSTerrainManager::GetWaterNode().get()) },
			{ "trees", NodeJson(RE::BGSTerrainManager::GetTreeNode().get()) } };
		json scene = json::array();
		if (auto* ssn = RE::BSShaderManager::State::GetSingleton().shadowSceneNode[0]) {
			for (const auto& child : ssn->GetChildren()) {
				if (child) {
					json entry = NodeJson(child.get());
					if (auto* node = child->AsNode()) {
						json inner = json::array();
						for (const auto& grandchild : node->GetChildren()) {
							if (grandchild) {
								inner.push_back(NodeJson(grandchild.get()));
							}
						}
						entry["childNodes"] = inner;
					}
					scene.push_back(entry);
				}
			}
		}
		result["worldScene"] = scene;
		return result;
	}

	// Distant shapes within 6000 units of the player, their culling state and hidden segments.
	json LODNear()
	{
		json  result = json::array();
		auto* lodRoot = RE::BGSTerrainManager::GetLODRoot().get();
		auto* root = lodRoot ? lodRoot->parent : nullptr;
		if (!root) {
			return result;
		}
		const auto toRoot = root->world.Invert();
		const auto point = toRoot * RE::PlayerCharacter::GetSingleton()->GetPosition();
		if (auto* tes = RE::TES::GetSingleton()) {
			result.push_back(std::format("point ({:.0f},{:.0f}) grid ({},{})", point.x, point.y, tes->currentGridX, tes->currentGridY));
		}
		for (auto* top : { RE::BGSTerrainManager::GetLODObjectRoot().get(), RE::BGSTerrainManager::GetLODLandRoot().get() }) {
			if (!top) {
				continue;
			}
			RE::BSVisit::TraverseScenegraphGeometries(top, [&](RE::BSGeometry* a_shape) {
				const auto c = toRoot * a_shape->worldBound.center;
				if (std::hypot(c.x - point.x, c.y - point.y) > a_shape->worldBound.radius + 6000.0f || result.size() > 80) {
					return RE::BSVisit::BSVisitControl::kContinue;
				}
				std::string chain;
				for (RE::NiAVObject* up = a_shape; up && up != top; up = up->parent) {
					chain += std::format("'{}'{}{} < ", up->name.c_str(), up->GetRTTI() ? std::format(" {}", up->GetRTTI()->GetName()) : "", up->GetAppCulled() ? " CULLED" : "");
				}
				std::string segments;
				if (auto* sub = netimmerse_cast<RE::BSSubIndexTriShape*>(a_shape)) {
					const auto& data = sub->GetSubIndexedTrishapeRuntimeData();
					int hidden = 0;
					for (std::uint32_t i = 0; data.segmentData && i < data.numSegments; ++i) {
						hidden += data.segmentData[i].unkFlags == 0 ? 1 : 0;
					}
					segments = std::format(" segments {} hidden {}", data.numSegments, hidden);
				}
				result.push_back(std::format("({:.0f},{:.0f}) r{:.0f}{}: {}", c.x, c.y, a_shape->worldBound.radius, segments, chain));
				return RE::BSVisit::BSVisitControl::kContinue;
			});
		}
		return result;
	}

	// Distant-object segments still drawn over attached cells within six cells of the player.
	json LODDoubles()
	{
		json  result = json::array();
		auto* manager = RE::BGSTerrainManager::GetActiveManager();
		auto* lodRoot = RE::BGSTerrainManager::GetLODRoot().get();
		auto* root = lodRoot ? lodRoot->parent : nullptr;
		auto* tes = RE::TES::GetSingleton();
		auto* world = tes ? tes->GetRuntimeData2().worldSpace : nullptr;
		if (!manager || !manager->rootNode || !root || !world) {
			return result;
		}
		const auto point = root->world.Invert() * RE::PlayerCharacter::GetSingleton()->GetPosition();
		const int  px = static_cast<int>(std::floor(point.x / 4096.0f)), py = static_cast<int>(std::floor(point.y / 4096.0f));
		const auto level = manager->segmentedBlockLevel;
		int        drawn = 0, hidden = 0, blocks = 0, shapes = 0, segments = 0, unattached = 0;
		std::function<void(RE::BGSTerrainNode*)> visit = [&](RE::BGSTerrainNode* a_node) {
			const int lod = static_cast<int>(a_node->GetLODLevel());
			if (a_node->baseCellX > px + 6 || a_node->baseCellX + lod < px - 6 || a_node->baseCellY > py + 6 || a_node->baseCellY + lod < py - 6) {
				return;
			}
			if (static_cast<std::uint32_t>(lod) == level) {
				++blocks;
				auto* block = a_node->objects ? reinterpret_cast<RE::BGSDistantObjectBlock*>(a_node->objects->block) : nullptr;
				auto* node = block ? block->node.get() : nullptr;
				if (!node) {
					return;
				}
				// Under the block's node, each in a multibound node of its own.
				RE::BSVisit::TraverseScenegraphGeometries(node, [&](RE::BSGeometry* a_shape) {
					auto* sub = netimmerse_cast<RE::BSSubIndexTriShape*>(a_shape);
					const auto* data = sub ? &sub->GetSubIndexedTrishapeRuntimeData() : nullptr;
					shapes += data ? 1 : 0;
					for (std::uint32_t i = 0; data && data->segmentData && i < data->numSegments && i < level * level; ++i) {
						const auto& segment = data->segmentData[i];
						if (segment.unkTriCount == 0) {
							continue;
						}
						++segments;
						const auto x = static_cast<std::int16_t>(a_node->baseCellX + i / level), y = static_cast<std::int16_t>(a_node->baseCellY + i % level);
						const auto it = world->cellMap.find(RE::CellID(y, x));
						auto*      cell = it != world->cellMap.end() ? it->second : nullptr;
						if (!cell || cell->cellState.get() != RE::TESObjectCELL::CellState::kAttached) {
							++unattached;
							continue;
						}
						if (segment.unkFlags == 0) {
							++hidden;
						} else if (++drawn <= 30) {
							result.push_back(std::format("drawn over attached cell ({},{}) {:08X} '{}': '{}' segment {} of block ({},{}) culled {}", x, y, cell->GetFormID(),
								cell->GetFormEditorID(), sub->name.c_str(), i, a_node->baseCellX, a_node->baseCellY, sub->GetAppCulled()));
						}
					}
					return RE::BSVisit::BSVisitControl::kContinue;
				});
				return;
			}
			if (a_node->children) {
				auto* kids = reinterpret_cast<RE::BGSTerrainNode*>(a_node->children);
				for (int k = 0; k < 4; ++k) {
					visit(&kids[k]);
				}
			}
		};
		visit(manager->rootNode);
		result.push_back(std::format("player cell ({},{}), root ({},{}) level {}, block level {}: {} block(s), {} shape(s), {} segment(s) with triangles, {} of cells not attached; of attached cells {} drawn, {} hidden",
			px, py, manager->rootNode->baseCellX, manager->rootNode->baseCellY, manager->rootNode->GetLODLevel(), level, blocks, shapes, segments, unattached, drawn, hidden));
		return result;
	}

	json DumpWorld(const json&)
	{
		for (const auto& line : LODDoubles()) {
			logger::info("lod double: {}", line.get<std::string>());
		}
		for (const auto& line : LODNear()) {
			logger::info("lod near: {}", line.get<std::string>());
		}
		Probe::DumpWorldState("bridge request");
		logger::info("outdoors probe: {}", OutdoorsProbe({}).dump());
		return { { "logged", true } };
	}

	// What scripts and other mods' DLLs are told (EVENTS.md), counted from the sinks' side: cell
	// attach and detach and 3D load and unload of references, by the cell they are in, and the
	// activations, since the last reset. Registered at the first request.
	class ScriptEvents final :
		public RE::BSTEventSink<RE::TESCellAttachDetachEvent>,
		public RE::BSTEventSink<RE::TESObjectLoadedEvent>,
		public RE::BSTEventSink<RE::TESMoveAttachDetachEvent>,
		public RE::BSTEventSink<RE::TESActivateEvent>
	{
	public:
		struct Counts
		{
			std::uint32_t attached = 0, detached = 0, loaded = 0, unloaded = 0, moveAttached = 0, moveDetached = 0;
		};

		RE::BSEventNotifyControl ProcessEvent(const RE::TESCellAttachDetachEvent* a_event, RE::BSTEventSource<RE::TESCellAttachDetachEvent>*) override
		{
			std::scoped_lock lock(mutex);
			auto& counts = ByCell(a_event->reference.get());
			++(a_event->attached ? counts.attached : counts.detached);
			return RE::BSEventNotifyControl::kContinue;
		}

		RE::BSEventNotifyControl ProcessEvent(const RE::TESObjectLoadedEvent* a_event, RE::BSTEventSource<RE::TESObjectLoadedEvent>*) override
		{
			std::scoped_lock lock(mutex);
			auto& counts = ByCell(RE::TESForm::LookupByID<RE::TESObjectREFR>(a_event->formID));
			++(a_event->loaded ? counts.loaded : counts.unloaded);
			return RE::BSEventNotifyControl::kContinue;
		}

		RE::BSEventNotifyControl ProcessEvent(const RE::TESMoveAttachDetachEvent* a_event, RE::BSTEventSource<RE::TESMoveAttachDetachEvent>*) override
		{
			std::scoped_lock lock(mutex);
			auto& counts = ByCell(a_event->movedRef.get());
			++(a_event->isCellAttached ? counts.moveAttached : counts.moveDetached);
			return RE::BSEventNotifyControl::kContinue;
		}

		RE::BSEventNotifyControl ProcessEvent(const RE::TESActivateEvent* a_event, RE::BSTEventSource<RE::TESActivateEvent>*) override
		{
			std::scoped_lock lock(mutex);
			activations.push_back(std::format("{} by {}", a_event->objectActivated ? Hex(a_event->objectActivated->GetFormID()) : "none",
				a_event->actionRef ? Hex(a_event->actionRef->GetFormID()) : "none"));
			return RE::BSEventNotifyControl::kContinue;
		}

		json Report(bool a_reset)
		{
			std::scoped_lock lock(mutex);
			json  cells = json::object();
			Counts total;
			for (const auto& [cell, c] : byCell) {
				cells[Hex(cell)] = { { "attached", c.attached }, { "detached", c.detached }, { "loaded", c.loaded }, { "unloaded", c.unloaded },
					{ "moveAttached", c.moveAttached }, { "moveDetached", c.moveDetached } };
				total.attached += c.attached;
				total.detached += c.detached;
				total.loaded += c.loaded;
				total.unloaded += c.unloaded;
				total.moveAttached += c.moveAttached;
				total.moveDetached += c.moveDetached;
			}
			json result{ { "attached", total.attached }, { "detached", total.detached }, { "loaded", total.loaded }, { "unloaded", total.unloaded },
				{ "moveAttached", total.moveAttached }, { "moveDetached", total.moveDetached }, { "cells", cells }, { "activations", activations } };
			if (a_reset) {
				byCell.clear();
				activations.clear();
			}
			return result;
		}

	private:
		Counts& ByCell(RE::TESObjectREFR* a_ref)
		{
			auto* cell = a_ref ? a_ref->GetParentCell() : nullptr;
			const auto id = cell ? cell->GetFormID() : 0;
			const auto it = std::ranges::find(byCell, id, &std::pair<RE::FormID, Counts>::first);
			return it != byCell.end() ? it->second : byCell.emplace_back(id, Counts{}).second;
		}

		std::mutex                                  mutex;
		std::vector<std::pair<RE::FormID, Counts>> byCell;
		std::vector<std::string>                    activations;
	};

	json ScriptEventCounts(const json& a_args)
	{
		static ScriptEvents* events = [] {
			auto* sink = new ScriptEvents();
			auto* sources = RE::ScriptEventSourceHolder::GetSingleton();
			sources->AddEventSink<RE::TESCellAttachDetachEvent>(sink);
			sources->AddEventSink<RE::TESObjectLoadedEvent>(sink);
			sources->AddEventSink<RE::TESMoveAttachDetachEvent>(sink);
			sources->AddEventSink<RE::TESActivateEvent>(sink);
			return sink;
		}();
		return events->Report(a_args.value("reset", false));
	}
}

namespace Bridge
{
	const std::unordered_map<std::string, Command>& GetCommands()
	{
		static const std::unordered_map<std::string, Command> commands{
			{ "ping", { Ping, false } },
			// What scripts and sinks were told since the last {"reset": true} (EVENTS.md).
			{ "script_events", { ScriptEventCounts } },
			{ "state", { State } },
			{ "no_room_loading", { [](const json&) { return Preload::Status(); } } },
			{ "terrain_grid", { [](const json&) {
				 auto* grid = RE::TES::GetSingleton()->gridCells;
				 auto* root = RE::Main::WorldRootNode();
				 json cells = json::array();
				 for (std::uint32_t x = 0; grid && x < grid->length; ++x) {
					 for (std::uint32_t y = 0; y < grid->length; ++y) {
						 auto* cell = grid->GetCell(x, y);
						 if (!cell) {
							 cells.push_back({ { "gridX", x }, { "gridY", y }, { "cell", nullptr } });
							 continue;
						 }
						 const auto& data = cell->GetRuntimeData();
						 auto* land = data.cellLand;
						 auto* landscape = land ? land->loadedData : nullptr;
						 unsigned built = 0, inScene = 0;
						 if (landscape) {
							 for (auto* mesh : landscape->mesh) {
								 built += mesh != nullptr;
								 for (RE::NiAVObject* node = mesh; node; node = node->parent) {
									 if (node == root) {
										 ++inScene;
										 break;
									 }
								 }
							 }
						 }
						 cells.push_back({ { "gridX", x }, { "gridY", y }, { "cell", Hex(cell->GetFormID()) },
							 { "attached", cell->IsAttached() }, { "landQuadsBuilt", built }, { "landQuadsInScene", inScene },
							 { "queuedTextures", land && land->queuedTextures },
							 { "queuedReferences", data.loadedData ? static_cast<std::int32_t>(data.loadedData->queuedRefCount) : -1 } });
					 }
				 }
				 return json{ { "cells", std::move(cells) } };
			 } } },
			{ "answer_message", { [](const json& a_args) {
				 auto* message = RE::MessageBoxMenu::GetCurrentMessageBoxData();
				 const auto expected = a_args.at("text").get<std::string>();
				 if (!message || expected.empty() || !std::string_view(message->bodyText.c_str()).contains(expected)) {
					 return json{ { "answered", false } };
				 }
				 const auto button = a_args.at("button").get<std::string>();
				 for (std::uint32_t i = 0; i < message->buttonText.size(); ++i) {
					 if (button == message->buttonText[i].c_str()) {
						 RE::MessageBoxMenu::SelectOption(static_cast<std::int32_t>(i));
						 return json{ { "answered", true } };
					 }
				 }
				 return json{ { "answered", false } };
			 } } },
			{ "select_map_marker", { [](const json& a_args) {
				 auto* ui = RE::UI::GetSingleton();
				 auto menu = ui->GetMenu<RE::MapMenu>();
				 if (!menu || !ui->IsMenuOpen(RE::MapMenu::MENU_NAME) || ui->IsMenuOpen(RE::MessageBoxMenu::MENU_NAME)) {
					 throw std::runtime_error("open the world map and close any dialog first");
				 }
				 const auto name = a_args.at("name").get<std::string>();
				 const auto& map = *menu->GetRuntimeData2();
				 for (std::uint32_t index = 0; index < map.mapMarkers.size(); ++index) {
					 const auto& entry = map.mapMarkers[index];
					 auto ref = RE::TESObjectREFR::LookupByHandle(entry.ref);
					 auto* extra = ref ? ref->extraList.GetByType<RE::ExtraMapMarker>() : nullptr;
					 if (!extra || !extra->mapData || name != extra->mapData->locationName.GetFullName()) {
						 continue;
					 }
					 // Execute MapMenu's ordinary Scaleform marker click, including its eligibility check and confirmation dialog.
					 using Handler = RE::FxDelegateHandler::CallbackFn;
					 static REL::Relocation<Handler*> select{ REL::ID(53095) };
					 const RE::GFxValue argument(static_cast<double>(index));
					 const RE::FxDelegateArgs params({}, menu.get(), menu->uiMovie.get(), &argument, 1);
					 select(params);
					 return json{ { "selected", true }, { "marker", Hex(ref->GetFormID()) } };
				 }
				 return json{ { "selected", false } };
			 } } },
			{ "console", { Console } },
			{ "load_game", { LoadGame } },
			{ "save_game", { SaveGame } },
			{ "refs_near", { RefsNear } },
			{ "scene_objects", { SceneObjects } },
			// Actors in the high process, including actors outside the current cell.
			{ "actors", { [](const json&) {
				 json list = json::array();
				 for (auto& handle : RE::ProcessLists::GetSingleton()->highActorHandles) {
					 auto actor = handle.get();
					 if (!actor) {
						 continue;
					 }
					 const auto pos = actor->GetPosition();
					 auto*      cell = actor->GetParentCell();
					 list.push_back({ { "id", Hex(actor->GetFormID()) }, { "name", actor->GetDisplayFullName() }, { "cell", cell ? Hex(cell->GetFormID()) : "" },
						 { "pos", { pos.x, pos.y, pos.z } }, { "has3D", actor->Get3D() != nullptr } });
				 }
				 return list;
			 } } },
			{ "activate", { Activate } },
			{ "move_to", { MoveTo } },
			{ "walk_to", { WalkTo } },
			{ "walk_stop", { WalkStop } },
			// Off the main thread: XAudio2 takes volume changes from any thread, so this also works
			// while the game is busy loading.
			{ "audio", { [](const json& a) { AgentMode::SetMuted(a.at("muted").get<bool>()); return json{ { "muted", AgentMode::Muted() } }; }, false } },
			// Diagnostics: third-person camera zoom and where the camera ends up relative to the player.
			{ "camera", { [](const json& a) {
				 auto* camera = RE::PlayerCamera::GetSingleton();
				 auto* third = camera ? skyrim_cast<RE::ThirdPersonState*>(camera->currentState.get()) : nullptr;
				 if (third && a.contains("zoom")) {
					 third->targetZoomOffset = a.at("zoom").get<float>();
				 }
				 auto*      player = RE::PlayerCharacter::GetSingleton();
				 auto*      world = RE::Main::WorldRootCamera();
				 const auto eye = world ? world->world.translate : RE::NiPoint3{};
				 const auto forward = world ? world->world.rotate * RE::NiPoint3{ 1.0f, 0.0f, 0.0f } : RE::NiPoint3{};
				 const auto pos = player->GetPosition();
				 return json{
					 { "state", camera && camera->currentState ? static_cast<int>(camera->currentState->id) : -1 },
					 { "targetZoom", third ? third->targetZoomOffset : 0.0f },
					 { "currentZoom", third ? third->currentZoomOffset : 0.0f },
					 { "posOffsetActual", third ? json{ third->posOffsetActual.x, third->posOffsetActual.y, third->posOffsetActual.z } : json() },
					 { "camera", { eye.x, eye.y, eye.z } },
					 { "forward", Vec(forward) },
					 { "horizontalDistance", std::hypot(eye.x - pos.x, eye.y - pos.y) },
					 { "heightAbovePlayer", eye.z - pos.z },
				 };
			 } } },
			// Tests: the camera at the player's head or behind them, without a key press (which would
			// need the game window in front).
			{ "camera_view", { [](const json& a) {
				 auto* camera = RE::PlayerCamera::GetSingleton();
				 if (a.value("firstPerson", true)) {
					 camera->ForceFirstPerson();
				 } else {
					 camera->ForceThirdPerson();
				 }
				 return json{ { "firstPerson", camera->IsInFirstPerson() } };
			 } } },
			// Tests: the activate key, without the game window in front (PlayerCharacter::ActivatePickRef,
			// on whatever the crosshair is on).
			{ "use_pick", { [](const json&) {
				 auto* player = RequirePlayer();
				 auto* pick = RE::CrosshairPickData::GetSingleton();
				 const auto target = pick ? pick->GetActiveTarget().get() : nullptr;
				 static REL::Relocation<void (*)(RE::PlayerCharacter*)> activatePickRef{ REL::RelocationID(39471, 40548) };
				 activatePickRef(player);
				 return json{ { "target", target ? std::format("{:08X}", target->GetFormID()) : "" } };
			 } } },
			// Trace a ray between two points in the player's Havok world.
			{ "ray", { [](const json& a) {
				 auto* player = RequirePlayer();
				 auto* world = player->GetParentCell() ? player->GetParentCell()->GetbhkWorld() : nullptr;
				 if (!world) {
					 throw std::runtime_error("no Havok world");
				 }
				 const auto&     f = a.at("from");
				 const auto&     t = a.at("to");
				 const float     scale = RE::bhkWorld::GetWorldScale();
				 RE::bhkPickData pick;
				 pick.rayInput.from = RE::hkVector4(f.at(0).get<float>() * scale, f.at(1).get<float>() * scale, f.at(2).get<float>() * scale, 0.0f);
				 pick.rayInput.to = RE::hkVector4(t.at(0).get<float>() * scale, t.at(1).get<float>() * scale, t.at(2).get<float>() * scale, 0.0f);
				 pick.rayInput.filterInfo.SetCollisionLayer(RE::COL_LAYER::kCharController);
				 if (!world->PickObject(pick) || !pick.rayOutput.HasHit()) {
					 return json{ { "hit", false } };
				 }
				 auto*       ref = RE::TESHavokUtilities::FindCollidableRef(*pick.rayOutput.rootCollidable);
				 const auto* collidable = pick.rayOutput.rootCollidable;
				 return json{ { "hit", true }, { "fraction", pick.rayOutput.hitFraction },
					 { "layer", collidable ? static_cast<int>(collidable->GetCollisionLayer()) : -1 },
					 { "ref", ref ? std::format("{:08X} cell {:08X}", ref->GetFormID(), ref->GetParentCell() ? ref->GetParentCell()->GetFormID() : 0) : "" } };
			 } } },
			// Tests: what the player's Havok world has under a point (the player's by default).
			{ "ray_down", { [](const json& a) {
				 auto* player = RequirePlayer();
				 auto* world = player->GetParentCell() ? player->GetParentCell()->GetbhkWorld() : nullptr;
				 if (!world) {
					 throw std::runtime_error("no Havok world");
				 }
				 RE::NiPoint3 at = player->GetPosition();
				 if (a.contains("pos")) {
					 const auto& p = a.at("pos");
					 at = { p.at(0).get<float>(), p.at(1).get<float>(), p.at(2).get<float>() };
				 }
				 const float     scale = RE::bhkWorld::GetWorldScale();
				 RE::bhkPickData pick;
				 pick.rayInput.from = RE::hkVector4(at.x * scale, at.y * scale, (at.z + 100.0f) * scale, 0.0f);
				 pick.rayInput.to = RE::hkVector4(at.x * scale, at.y * scale, (at.z - 1000.0f) * scale, 0.0f);
				 pick.rayInput.filterInfo.SetCollisionLayer(RE::COL_LAYER::kCharController);
				 if (!world->PickObject(pick) || !pick.rayOutput.HasHit()) {
					 return json{ { "hit", false } };
				 }
				 auto* ref = RE::TESHavokUtilities::FindCollidableRef(*pick.rayOutput.rootCollidable);
				 return json{ { "hit", true }, { "z", at.z + 100.0f - 1100.0f * pick.rayOutput.hitFraction },
					 { "ref", ref ? std::format("{:08X} cell {:08X}", ref->GetFormID(), ref->GetParentCell() ? ref->GetParentCell()->GetFormID() : 0) : "" } };
			 } } },
			// Tests: GPU textures and buffers still alive, grouped by the code that made them. The
			// first call starts tracking ({"start": true}); "since": a mark from an earlier call, to
			// list only what was made after it (what a trip left behind); "groups", "frames".
			{ "gpu_live", { [](const json& a) {
				 Bridge::GpuTrack::Start();
				 return Bridge::GpuTrack::Live(a.value("since", 0ull), a.value("groups", 15), a.value("frames", 8));
			 } } },
			{ "gpu_holders", { [](const json& a) {
				 Bridge::GpuTrack::Start();
				 if (a.value("orphans", false)) {
					 return json{ { "resources", Bridge::GpuTrack::OrphanHolders(a.value("since", 0ull), a.value("samples", 4)) } };
				 }
				 return json{ { "textures", Bridge::GpuTrack::Holders(a.value("since", 0ull), a.value("samples", 4)) } };
			 }, false } },
			// Tests: where in memory each of "values" (hex addresses) is kept, and the class of the
			// object keeping it: to follow a leaked object to what holds it, one step at a time.
			{ "mem_holders", { [](const json& a) {
				 std::vector<std::uintptr_t> values;
				 for (const auto& value : a.at("values")) {
					 values.push_back(std::stoull(value.get<std::string>(), nullptr, 16));
				 }
				 const auto holders = Bridge::GpuTrack::Scan(values);
				 json       result = json::object();
				 for (std::size_t i = 0; i < values.size(); ++i) {
					 result[std::format("{:X}", values[i])] = holders[i];
				 }
				 return result;
			 }, false } },
			// A key press handed to the game's input directly ({"code": DirectInput scan code,
			// "repeat"}): no window focus needed, nothing typed into other windows.
			{ "key", { [](const json& a) {
				 AgentMode::QueueKey(a.at("code").get<std::uint32_t>(), a.value("repeat", 1));
				 return json{ { "queued", a.at("code").get<std::uint32_t>() } };
			 }, false } },
			{ "mouse_move", { [](const json& a) {
				 AgentMode::QueueMouseMove(a.at("dx").get<std::int32_t>(), a.at("dy").get<std::int32_t>());
				 return json{ { "queued", true } };
			 }, false } },
			// Waits for the next Present; running it on the main thread would deadlock the frame.
			{ "screenshot", { Screenshot, false } },
			{ "renderdoc_capture", { RenderDocCapture } },
			{ "dump_world", { DumpWorld } },
			{ "outdoors_probe", { OutdoorsProbe } },
			{ "actors_3d", { Actors3D } },
			// Diagnostics: the world scene's graph's occlusion shapes. "list"; "clear": its list emptied
			// (kept aside); "restore": put back. The list: first, last, count at the graph's +0x10, each
			// node next, prev, shape (as ShadowSceneNode::SetPortalGraph, ID 106385, walks it).
			{ "world_occluders", { [](const json& a) {
				 struct Node
				 {
					 Node*                 next;
					 Node*                 prev;
					 RE::BSOcclusionShape* shape;
				 };
				 struct List
				 {
					 Node*         first;
					 Node*         last;
					 std::uint32_t count;
				 };
				 static std::optional<std::pair<List*, List>> aside;
				 auto* world = RE::BSShaderManager::State::GetSingleton().shadowSceneNode[0];
				 auto* graph = world->GetRuntimeData().portalGraph;
				 auto* list = graph ? reinterpret_cast<List*>(reinterpret_cast<std::uintptr_t>(graph) + 0x10) : nullptr;
				 const auto action = a.value("action", std::string("list"));
				 if (action == "clear" && list && !aside) {
					 aside = std::pair{ list, *list };
					 *list = {};
				 } else if (action == "restore" && aside) {
					 *aside->first = aside->second;
					 aside.reset();
				 }
				 json shapes = json::array();
				 for (auto* node = list ? list->first : nullptr; node; node = node->next) {
					 const auto& t = node->shape->translation;
					 shapes.push_back(std::format("{} ({:.0f} {:.0f} {:.0f}) state {}", node->shape->IsOcclusionPlane() ? "plane" : "box", t.x, t.y, t.z, node->shape->visibilityState));
				 }
				 return json{ { "graph", std::format("{:X}", reinterpret_cast<std::uintptr_t>(graph)) }, { "count", list ? list->count : 0 }, { "aside", aside.has_value() }, { "shapes", shapes } };
			 } } },
			// Diagnostics: references (temporary and persistent) within a radius of a point in a
			// worldspace, with where their 3D hangs.
			{ "refs_at", { [](const json& a) {
				 auto*       world = RE::TESForm::LookupByID<RE::TESWorldSpace>(ParseFormID(a.at("world")));
				 const auto& p = a.at("pos");
				 const RE::NiPoint3 at{ p.at(0).get<float>(), p.at(1).get<float>(), p.at(2).get<float>() };
				 const float radius = a.value("radius", 400.0f);
				 if (!world) {
					 throw std::runtime_error("no such worldspace");
				 }
				 json        refs = json::array();
				 auto*       persistentLoaded = world->persistentCell ? world->persistentCell->GetRuntimeData().loadedData : nullptr;
				 const auto* persistent3D = persistentLoaded ? persistentLoaded->cell3D.get() : nullptr;
				 std::vector<RE::TESObjectCELL*> parents;
				 const auto  visit = [&](RE::TESObjectCELL* a_cell, const char* a_kind) {
					 if (!a_cell) {
						 return;
					 }
					 a_cell->ForEachReference([&](RE::TESObjectREFR* a_ref) {
						 if (!a_ref || a_ref->GetPosition().GetDistance(at) > radius) {
							 return RE::BSContainer::ForEachResult::kContinue;
						 }
						 auto*           object = a_ref->Get3D();
						 if (auto* parentCell = a_ref->GetParentCell(); parentCell && std::ranges::find(parents, parentCell) == parents.end()) {
							 parents.push_back(parentCell);
						 }
						 RE::NiAVObject* top = object;
						 bool            inPersistent3D = false;
						 while (top && top->parent) {
							 top = top->parent;
							 inPersistent3D |= top == persistent3D;
						 }
						 auto* model = a_ref->GetBaseObject() ? a_ref->GetBaseObject()->As<RE::TESModel>() : nullptr;
						 refs.push_back(std::format("{}{} {:08X} '{}' at ({:.0f} {:.0f} {:.0f}) 3D {} top '{}'{} flags {:X} parentCell {:08X}", a_kind, a_ref->Is(RE::FormType::ActorCharacter) ? "A" : "", a_ref->GetFormID(),
							 model ? model->GetModel() : "", a_ref->GetPositionX(), a_ref->GetPositionY(), a_ref->GetPositionZ(), object != nullptr, top ? top->name.c_str() : "",
							 inPersistent3D ? " (in the persistent cell's 3D)" : "", object ? object->GetFlags().underlying() : 0, a_ref->GetParentCell() ? a_ref->GetParentCell()->GetFormID() : 0));
						 return RE::BSContainer::ForEachResult::kContinue;
					 });
				 };
				 visit(world->persistentCell, "persistent");
				 const auto x = static_cast<std::int16_t>(std::floor(at.x / 4096.0f)), y = static_cast<std::int16_t>(std::floor(at.y / 4096.0f));
				 const auto it = world->cellMap.find(RE::CellID(y, x));
				 visit(it != world->cellMap.end() ? it->second : nullptr, "cell");
				 // The worldspace's persistent cell: where the engine hangs its references' 3D outdoors.
				 json persistent = nullptr;
				 if (auto* cell = world->persistentCell) {
					 auto* loaded = cell->GetRuntimeData().loadedData;
					 auto* cell3D = loaded ? loaded->cell3D.get() : nullptr;
					 json  slots = json::array();
					 if (auto* node = cell3D ? cell3D->AsNode() : nullptr) {
						 for (auto& child : node->GetChildren()) {
							 slots.push_back(child && child->AsNode() ? static_cast<int>(child->AsNode()->GetChildren().size()) : -1);
						 }
					 }
					 persistent = { { "cell", std::format("{:08X}", cell->GetFormID()) }, { "state", static_cast<int>(cell->cellState.get()) }, { "has3D", cell3D != nullptr },
						 { "parent", cell3D && cell3D->parent ? cell3D->parent->name.c_str() : "" }, { "slots", slots } };
				 }
				 // The cells the references found say they are in, and where each one's 3D hangs.
				 json parentCells = json::array();
				 for (auto* cell : parents) {
					 auto* loaded = cell->GetRuntimeData().loadedData;
					 auto* cell3D = loaded ? loaded->cell3D.get() : nullptr;
					 auto* cellWorld = cell->IsInteriorCell() ? nullptr : cell->GetRuntimeData().worldSpace;
					 parentCells.push_back(std::format("{} world {:08X}{} 3D parent '{}'", Probe::DescribeCell(cell), cellWorld ? cellWorld->GetFormID() : 0,
						 cellWorld && cellWorld->persistentCell == cell ? " (its persistent cell)" : "", cell3D && cell3D->parent ? cell3D->parent->name.c_str() : "-"));
				 }
				 return json{ { "refs", refs }, { "persistentCell", persistent }, { "parentCells", parentCells } };
			 } } },
			// Report candle flame emitters and their owners in the player's cell.
			{ "flames", { [](const json&) {
				 std::vector<RE::BSMasterParticleSystem*> systems;
				 auto* loaded = RequirePlayer()->GetParentCell()->GetRuntimeData().loadedData;
				 if (auto* root = loaded ? loaded->cell3D.get() : nullptr) {
					 RE::BSVisit::TraverseScenegraphObjects(root, [&](RE::NiAVObject* a_object) {
						 auto* node = netimmerse_cast<RE::BSValueNode*>(a_object);
						 auto* system = node ? node->associatedObject.get() : nullptr;
						 if (system && std::ranges::find(systems, system) == systems.end()) {
							 systems.push_back(system);
						 }
						 return RE::BSVisit::BSVisitControl::kContinue;
					 });
				 }
				 json out = json::array();
				 for (auto* system : systems) {
					 json emitters = json::array();
					 for (const auto& emitter : system->GetMasterParticleSystemRuntimeData().emitterObjs) {
						 RE::TESObjectREFR* owner = nullptr;
						 for (auto* up = emitter.get(); up && !owner; up = up->parent) {
							 owner = up->GetUserData();
						 }
						 const auto& at = emitter->world.translate;
						 emitters.push_back(std::format("({:.0f},{:.0f},{:.0f}) of {:08X} in {}{}", at.x, at.y, at.z, owner ? owner->GetFormID() : 0,
							 owner && owner->GetParentCell() ? Probe::DescribeCell(owner->GetParentCell()) : "-", emitter->GetAppCulled() ? " (hidden)" : ""));
					 }
					 out.push_back({ { "system", system->name.c_str() }, { "emitters", emitters } });
				 }
				 return out;
			 } } },
			// Find references with detached 3D and report the selected cell's scene graph.
			{ "orphans", { [](const json& a) {
				 auto* cell = a.contains("cell") ? RE::TESForm::LookupByID<RE::TESObjectCELL>(ParseFormID(a.at("cell"))) : RequirePlayer()->GetParentCell();
				 if (!cell) {
					 throw std::runtime_error("no such cell");
				 }
				 json found = json::array();
				 cell->ForEachReference([&](RE::TESObjectREFR* a_ref) {
					 auto* object = a_ref ? a_ref->Get3D() : nullptr;
					 if (object && !object->parent && found.size() < 100) {
						 auto* model = a_ref->GetBaseObject() ? a_ref->GetBaseObject()->As<RE::TESModel>() : nullptr;
						 found.push_back(std::format("{:08X} '{}' cell {:08X} disabled {} formFlags {:X} 3D {:X} flags {:X} refcount {}", a_ref->GetFormID(), model ? model->GetModel() : "",
							 cell->GetFormID(), a_ref->IsDisabled(), a_ref->GetFormFlags(), reinterpret_cast<std::uintptr_t>(object), object->GetFlags().underlying(),
							 object->GetRefCount()));
					 }
					 return RE::BSContainer::ForEachResult::kContinue;
				 });
				 json graphs = json::array();
				 auto* loaded = cell->GetRuntimeData().loadedData;
				 if (auto* graph = loaded ? loaded->portalGraph.get() : nullptr) {
					 graphs.push_back(std::format("{:08X}: {} rooms, {} always drawn, {} to add, {} to remove", cell->GetFormID(), graph->rooms.size(), graph->alwaysRenderChildren.size(),
						 graph->pendingAlwaysRenderAdds.size(), graph->pendingAlwaysRenderRemoves.size()));
					 for (const auto* list : { &graph->alwaysRenderChildren, &graph->pendingAlwaysRenderAdds, &graph->pendingAlwaysRenderRemoves }) {
						 for (const auto& object : *list) {
							 auto* owner = object ? object->GetUserData() : nullptr;
							 graphs.push_back(std::format("  {} '{}' owner {:08X} parent '{}'", list == &graph->alwaysRenderChildren ? "always" : list == &graph->pendingAlwaysRenderAdds ? "add" : "remove",
								 object ? object->name.c_str() : "", owner ? owner->GetFormID() : 0, object && object->parent ? object->parent->name.c_str() : "-"));
						 }
					 }
				 }
				 return json{ { "orphans", found }, { "graphs", graphs } };
			 } } },
			// What hangs in the world's scene, counted per cell (or per node under the engine's root):
			// shapes, and those not hidden. To compare two ways of getting to the same place: a cell
			// drawn twice, or one that lost its things, shows as a different count.
			{ "scene_shapes", { [](const json&) {
				 std::vector<std::pair<const RE::NiAVObject*, std::string>> cells;
				 const auto                                                 note = [&](RE::TESObjectCELL* a_cell) {
					 auto* loaded = a_cell ? a_cell->GetRuntimeData().loadedData : nullptr;
					 if (loaded && loaded->cell3D) {
						 std::string under;
						 for (auto* up = loaded->cell3D->parent; up; up = up->parent) {
							 under += std::format(" < '{}'", up->name.c_str());
						 }
						 cells.emplace_back(loaded->cell3D.get(), std::format("{:08X} state {}{}", a_cell->GetFormID(), static_cast<int>(a_cell->cellState.get()), under));
					 }
				 };
				 auto* tes = RE::TES::GetSingleton();
				 note(tes->interiorCell);
				 if (tes->gridCells) {
					 for (std::uint32_t i = 0; i < tes->gridCells->length * tes->gridCells->length; ++i) {
						 note(tes->gridCells->cells[i]);
					 }
				 }
				 struct Count
				 {
					 int shapes = 0, shown = 0;
				 };
				 std::map<std::string, Count> counts;
				 const std::function<void(RE::NiAVObject*, const std::string&, bool, int)> walk = [&](RE::NiAVObject* a_object, const std::string& a_key, bool a_shown, int a_depth) {
					 const bool shown = a_shown && !a_object->GetAppCulled();
					 auto       key = a_key;
					 if (const auto cell = std::ranges::find(cells, a_object, [](const auto& a_entry) { return a_entry.first; }); cell != cells.end()) {
						 key = cell->second;
					 } else if (a_depth <= 2) {
						 key = std::format("{}/{}", a_key, a_object->name.c_str());
					 }
					 if (a_object->AsGeometry()) {
						 auto& count = counts[key];
						 ++count.shapes;
						 count.shown += shown ? 1 : 0;
					 }
					 if (auto* node = a_object->AsNode()) {
						 for (auto& child : node->GetChildren()) {
							 if (child) {
								 walk(child.get(), key, shown, a_depth + 1);
							 }
						 }
					 }
				 };
				 walk(RE::Main::WorldRootNode(), "", true, 0);
				 json out = json::object();
				 int  shapes = 0, shown = 0;
				 for (const auto& [key, count] : counts) {
					 out[key] = { count.shapes, count.shown };
					 shapes += count.shapes;
					 shown += count.shown;
				 }
				 return json{ { "shapes", shapes }, { "shown", shown }, { "by", out } };
			 } } },
			// The nodes of a cell's 3D whose bound is wider than {radius} (default 8000), with their
			// widest children: one stray child (a node left at the origin) makes every bound above it
			// span the world, and the engine's per-light walk of the scene can't skip any of it.
			{ "wide_bounds", { [](const json& a) {
				 auto*       cell = RE::TESForm::LookupByID<RE::TESObjectCELL>(ParseFormID(a.at("cell")));
				 auto*       loaded = cell ? cell->GetRuntimeData().loadedData : nullptr;
				 auto*       root = loaded ? loaded->cell3D.get() : nullptr;
				 const float wide = a.value("radius", 8000.0f);
				 json        found = json::array();
				 if (!root) {
					 return json{ { "error", "no 3D" } };
				 }
				 const auto describe = [](const RE::NiAVObject* a_object) {
					 const auto& b = a_object->worldBound;
					 return std::format("'{}' {} ({:.0f},{:.0f},{:.0f}) r {:.0f}", a_object->name.c_str(), a_object->GetRTTI() ? a_object->GetRTTI()->name : "?", b.center.x, b.center.y,
						 b.center.z, b.radius);
				 };
				 RE::BSVisit::TraverseScenegraphObjects(root, [&](RE::NiAVObject* a_object) {
					 if (a_object->worldBound.radius < wide || found.size() >= 60) {
						 return RE::BSVisit::BSVisitControl::kContinue;
					 }
					 std::vector<const RE::NiAVObject*> children;
					 if (auto* node = a_object->AsNode()) {
						 for (auto& child : node->GetChildren()) {
							 if (child) {
								 children.push_back(child.get());
							 }
						 }
					 }
					 // The children farthest from this node's centre: where the width comes from.
					 std::ranges::sort(children, std::greater{}, [&](const RE::NiAVObject* c) { return c->worldBound.center.GetDistance(a_object->worldBound.center) + c->worldBound.radius; });
					 json farthest = json::array();
					 for (std::size_t i = 0; i < std::min<std::size_t>(children.size(), 3); ++i) {
						 farthest.push_back(describe(children[i]));
					 }
					 found.push_back({ { "node", describe(a_object) }, { "children", children.size() }, { "farthest", farthest } });
					 return RE::BSVisit::BSVisitControl::kContinue;
				 });
				 return json{ { "cell3D", describe(root) }, { "wide", found } };
			 } } },
			// Find scene graph nodes whose name contains {name} and report their parent chains.
			{ "find_nodes", { [](const json& a) {
				 const auto needle = a.at("name").get<std::string>();
				 json       found = json::array();
				 if (auto* root = RE::Main::WorldRootNode()) {
					 RE::BSVisit::TraverseScenegraphObjects(root, [&](RE::NiAVObject* a_object) {
						 if (found.size() < 50 && std::string_view(a_object->name.c_str()).find(needle) != std::string_view::npos) {
							 std::string chain = "world";
							 for (auto* up = a_object->parent; up; up = up->parent) {
								 chain += std::format(" < {} '{}' {:X}", up->GetRTTI() ? up->GetRTTI()->name : "?", up->name.c_str(), up->GetFlags().underlying());
							 }
							 const auto& at = a_object->world.translate;
							 found.push_back(std::format("{} '{}' {:X} at ({:.0f} {:.0f} {:.0f}){}", a_object->GetRTTI() ? a_object->GetRTTI()->name : "?", a_object->name.c_str(),
								 a_object->GetFlags().underlying(), at.x, at.y, at.z, chain));
						 }
						 return RE::BSVisit::BSVisitControl::kContinue;
					 });
				 }
				 return json{ { "found", found } };
			 } } },
			// Diagnostics: hides or shows the nodes of one reference's 3D named {name}, to see which
			// shape draws what.
			{ "ref_node_cull", { [](const json& a) {
				 auto*       ref = RequireRef(a);
				 const auto  name = a.at("name").get<std::string>();
				 const bool  culled = a.value("culled", true);
				 json        changed = json::array();
				 RE::BSVisit::TraverseScenegraphObjects(ref->Get3D(), [&](RE::NiAVObject* a_object) {
					 if (name == a_object->name.c_str()) {
						 a_object->SetAppCulled(culled);
						 changed.push_back(a_object->name.c_str());
					 }
					 return RE::BSVisit::BSVisitControl::kContinue;
				 });
				 return json{ { "changed", changed } };
			 } } },
			// Diagnostics: the 3D of one reference, node by node (flags, fade, what each shape would draw).
			{ "ref_3d", { [](const json& a) {
				 auto* ref = RequireRef(a);
				 auto* base = ref->GetBaseObject();
				 auto* model = base ? base->As<RE::TESModel>() : nullptr;
				 json  nodes = json::array();
				 if (auto* root = ref->Get3D()) {
					 RE::BSVisit::TraverseScenegraphObjects(root, [&](RE::NiAVObject* a_object) {
						 int depth = 0;
						 for (auto* up = a_object; up && up != root; up = up->parent) {
							 ++depth;
						 }
						 std::string line = std::format("{}{} '{}' flags {:X}", std::string(depth * 2, ' '), a_object->GetRTTI() ? a_object->GetRTTI()->name : "?", a_object->name.c_str(),
							 a_object->GetFlags().underlying());
						 if (auto* fade = a_object->AsFadeNode()) {
							 const auto& data = fade->GetRuntimeData();
							 line += std::format(" fade {:.2f} {:.2f} cur {:.2f} | {:X} {:X} {:X} {:.2f} {:X} {:X} {:.2f} | {:X} {:X} {:X} {:X} {:X} {:X}", data.unk128, data.unk12C, data.currentFade,
								 data.unk134, data.unk138, data.unk13C, data.unk140, data.unk144, data.unk148, data.unk14C, data.unk150, data.unk152, data.unk153, data.unk154, data.unk155, data.unk156);
						 }
						 if (auto* shape = a_object->AsGeometry()) {
							 auto* shader = shape->GetGeometryRuntimeData().shaderProperty.get();
							 line += std::format(" shader {} alpha {:.2f} flags {:X} passes {}", shader != nullptr, shader ? shader->alpha : -1.0f,
								 shader ? shader->flags.underlying() : 0, shader && shader->renderPassList.head != nullptr);
						 }
						 line += std::format(" at ({:.0f} {:.0f} {:.0f}) x{:.2f} prev ({:.0f} {:.0f} {:.0f})", a_object->world.translate.x, a_object->world.translate.y, a_object->world.translate.z,
							 a_object->world.scale, a_object->previousWorld.translate.x, a_object->previousWorld.translate.y, a_object->previousWorld.translate.z);
						 // A model's axes needn't be the world's: a door modelled lying down and stood up
						 // by a node's rotation.
						 const auto& r = a_object->local.rotate.entry;
						 line += std::format(" local ({:.0f} {:.0f} {:.0f}) rot [{:.2f} {:.2f} {:.2f} | {:.2f} {:.2f} {:.2f} | {:.2f} {:.2f} {:.2f}]", a_object->local.translate.x,
							 a_object->local.translate.y, a_object->local.translate.z, r[0][0], r[0][1], r[0][2], r[1][0], r[1][1], r[1][2], r[2][0], r[2][1], r[2][2]);
						 if (auto* shape = a_object->AsGeometry()) {
							 if (auto* shader = shape->GetGeometryRuntimeData().shaderProperty.get()) {
								 line += " raw";
								 const auto* bytes = reinterpret_cast<const std::uint32_t*>(shader);
								 for (int i = 0x28 / 4; i < 0x160 / 4; ++i) {
									 line += std::format(" {:X}", bytes[i]);
								 }
								 line += std::format(" bound ({:.0f} {:.0f} {:.0f}) r{:.0f}", shape->worldBound.center.x, shape->worldBound.center.y, shape->worldBound.center.z, shape->worldBound.radius);
							 }
						 }
						 // Where the physics has the node's body, beside where the node is drawn: a
						 // sign swinging wildly or torn off its bracket is a body far from its node.
						 if (auto* collision = a_object->collisionObject ? a_object->collisionObject->AsBhkNiCollisionObject() : nullptr) {
							 auto* body = collision->body ? collision->body->AsBhkRigidBody() : nullptr;
							 auto* rigid = body ? body->GetRigidBody() : nullptr;
							 line += std::format(" | collision {} flags {:X}", collision->GetRTTI()->name, collision->flags.underlying());
							 if (rigid) {
								 const float scale = RE::bhkWorld::GetWorldScale();
								 const auto& at = rigid->motion.motionState.transform.translation;
								 line += std::format(" body motion {} at ({:.0f} {:.0f} {:.0f}) constraints {} world {:X}", static_cast<int>(rigid->motion.type.get()), at.quad.m128_f32[0] / scale,
									 at.quad.m128_f32[1] / scale, at.quad.m128_f32[2] / scale, body->unk28.size(), reinterpret_cast<std::uintptr_t>(rigid->world));
							 }
						 }
						 nodes.push_back(line);
						 return RE::BSVisit::BSVisitControl::kContinue;
					 });
				 }
				 std::string chain;
				 // With each node's slot in its parent: the engine's cull of a cell's 3D goes by slot
				 // (ID 36643 leaves out slots 0, 1 and 4, and the first child of slot 6).
				 const auto slotOf = [](const RE::NiAVObject* a_object) {
					 int slot = 0;
					 if (a_object->parent) {
						 for (const auto& child : a_object->parent->GetChildren()) {
							 if (child.get() == a_object) {
								 return slot;
							 }
							 ++slot;
						 }
					 }
					 return -1;
				 };
				 for (const auto* below = ref->Get3D(); below && below->parent; below = below->parent) {
					 const auto* up = below->parent;
					 chain += std::format(" #{} < {} '{}' {:X} bound ({:.0f} {:.0f} {:.0f}) r{:.0f}", slotOf(below), up->GetRTTI() ? up->GetRTTI()->name : "?", up->name.c_str(),
						 up->GetFlags().underlying(), up->worldBound.center.x, up->worldBound.center.y, up->worldBound.center.z, up->worldBound.radius);
					 if (!up->parent) {
						 chain += up == RE::BSShaderManager::State::GetSingleton().shadowSceneNode[0] ? " (WORLD scene)" : std::format(" (root {:X})", reinterpret_cast<std::uintptr_t>(up));
					 }
				 }
				 return json{ { "model", model ? model->GetModel() : "" }, { "refFlags", ref->GetFormFlags() }, { "nodes", nodes }, { "chain", chain } };
			 } } },
			{ "frame_stats", { [](const json&) { return FrameHooks::FrameStats(); } } },
			{ "actor_pose_trace", { [](const json& a) { return FrameHooks::ActorPoseTrace(a.at("start").get<bool>()); } } },
			{ "perf", { Perf::Command, false } },
			// {"start": true} clears and records; {"start": false} stops; no argument just reads.
			{ "brightness", { [](const json& a) {
				 if (a.contains("start")) {
					 FrameHooks::RecordBrightness(a.at("start").get<bool>());
				 }
				 return FrameHooks::BrightnessLog();
			 } } },
			// The next `frames` presented frames, every one, as JPEGs in `directory` (which must
			// exist), written once the last is taken.
			{ "capture_frames", { [](const json& a) {
				 // Each frame is held as a copy of the back buffer until all are taken: 33 MB at 4K.
				 const int frames = std::clamp(a.value("frames", 16), 1, 60);
				 if (!FrameHooks::CaptureFrames(std::filesystem::path(a.at("directory").get<std::string>()).wstring(), frames)) {
					 throw std::runtime_error("screenshot hook not installed");
				 }
				 return json{ { "frames", frames } };
			 } } },
			// Diagnostics: put any loaded reference somewhere (also in a cell the player isn't in).
			{ "ref_set_position", { [](const json& a) {
				 auto*       ref = RequireRef(a);
				 const auto& p = a.at("pos");
				 ref->SetPosition(RE::NiPoint3{ p.at(0).get<float>(), p.at(1).get<float>(), p.at(2).get<float>() });
				 return json{ { "pos", Vec(ref->GetPosition()) } };
			 } } },
			// Diagnostics: the player's third-person geometry and whether each one is culled.
			{ "player_parts", { [](const json&) {
				 json  parts = json::array();
				 auto* root = RE::PlayerCharacter::GetSingleton()->Get3D(false);
				 if (root) {
					 RE::BSVisit::TraverseScenegraphGeometries(root, [&](RE::BSGeometry* a_geometry) {
						 bool culled = false;
						 for (RE::NiAVObject* node = a_geometry; node; node = node->parent) {
							 culled |= node->GetAppCulled();
						 }
						 parts.push_back(std::format("{}{}", a_geometry->name.c_str(), culled ? " [culled]" : ""));
						 return RE::BSVisit::BSVisitControl::kContinue;
					 });
				 }
				 auto* first = RE::PlayerCharacter::GetSingleton()->Get3D(true);
				 return json{ { "rootCulled", root && root->GetAppCulled() }, { "rootFlags", root ? std::format("{:08X}", root->GetFlags().underlying()) : "" },
							  { "firstFlags", first ? std::format("{:08X}", first->GetFlags().underlying()) : "" }, { "parts", parts }, { "firstPersonSame", first == root } };
			 } } },
			// Diagnostics: what the HUD's activation prompt says right now (screenshots don't show
			// the HUD), and what is under the crosshair.
			{ "hud_prompt", { [](const json&) {
				 json  result;
				 auto* ui = RE::UI::GetSingleton();
				 auto  menu = ui ? ui->GetMenu(RE::HUDMenu::MENU_NAME) : nullptr;
				 if (menu && menu->uiMovie) {
					 const auto read = [&](const char* a_path) -> json {
						 RE::GFxValue value;
						 if (!menu->uiMovie->GetVariable(&value, a_path)) {
							 return nullptr;
						 }
						 if (value.IsString()) {
							 return value.GetString();
						 }
						 if (value.IsNumber()) {
							 return value.GetNumber();
						 }
						 if (value.IsBool()) {
							 return value.GetBool();
						 }
						 return "?";
					 };
					 result["text"] = read("_root.HUDMovieBaseInstance.RolloverText.text");
					 result["htmlText"] = read("_root.HUDMovieBaseInstance.RolloverText.htmlText");
					 result["alpha"] = read("_root.HUDMovieBaseInstance.RolloverText._alpha");
					 result["visible"] = read("_root.HUDMovieBaseInstance.RolloverText._visible");
					 result["buttonAlpha"] = read("_root.HUDMovieBaseInstance.RolloverButton_tf._alpha");
					 result["buttonVisible"] = read("_root.HUDMovieBaseInstance.RolloverButton_tf._visible");
				 }
				 auto* pick = RE::CrosshairPickData::GetSingleton();
				 auto  target = pick ? pick->GetActiveTarget().get() : nullptr;
				 result["target"] = target ? std::format("{:08X}", target->GetFormID()) : "";
				 return result;
			 } } },
			// Diagnostics: the sky's precipitation (rain, snow) and where its geometry hangs.
			{ "precip", { [](const json&) {
				 auto* sky = RE::Sky::GetSingleton();
				 auto* precip = sky ? sky->precip : nullptr;
				 json  result{ { "mode", sky ? static_cast<int>(sky->mode.underlying()) : -1 }, { "precip", precip != nullptr },
					 { "density", precip ? json{ precip->currentParticleDensity, precip->lastParticleDensity, precip->lastCubeSize } : json() },
					 { "weather", sky && sky->currentWeather ? std::format("{:08X}", sky->currentWeather->GetFormID()) : "" },
					 { "wind", sky ? json{ sky->windSpeed, sky->windAngle } : json() } };
				 if (precip) {
					 for (const auto& [name, geometry] : { std::pair{ "current", precip->currentPrecip.get() }, std::pair{ "last", precip->lastPrecip.get() } }) {
						 if (!geometry) {
							 result[name] = nullptr;
							 continue;
						 }
						 std::string chain;
						 for (auto* up = geometry->parent; up; up = up->parent) {
							 chain += std::format(" < '{}'", up->name.c_str());
						 }
						 auto* shader = geometry->GetGeometryRuntimeData().shaderProperty.get();
						 if (auto* particle = netimmerse_cast<RE::BSParticleShaderProperty*>(shader); particle && particle->particleEmitter) {
							 auto* emitter = static_cast<RE::BSParticleShaderCubeEmitter*>(particle->particleEmitter);
							 result[std::string(name) + "Emitter"] = json{ { "alpha", emitter->alpha }, { "count", emitter->particleCount }, { "density", emitter->density },
								 { "cubeSize", emitter->cubeSize }, { "type", static_cast<int>(emitter->emitterType.underlying()) },
								 { "wind", { emitter->windVelocity.x, emitter->windVelocity.y, emitter->windVelocity.z } } };
						 }
						 result[name] = std::format("'{}' {} flags {:X} at ({:.0f},{:.0f},{:.0f}) culled {} shader {}{}", geometry->name.c_str(), geometry->GetRTTI() ? geometry->GetRTTI()->name : "?",
							 geometry->GetFlags().underlying(), geometry->world.translate.x, geometry->world.translate.y, geometry->world.translate.z, geometry->GetAppCulled(),
							 shader && shader->GetRTTI() ? shader->GetRTTI()->name : "-", chain);
					 }
				 }
				 // The sky's weather sounds (Sky::skySoundList, built by ID 26264, played by ID 26235).
				 struct SkySound
				 {
					 RE::BSSoundHandle handle;   // 00
					 RE::TESWeather*   weather;  // 10
					 std::uint32_t     type;     // 18, TESWeather::SoundType
					 RE::FormID        sound;    // 1C
					 std::uint32_t     state;    // 20, the top bit: done with
				 };
				 json sounds = json::array();
				 if (sky && sky->skySoundList) {
					 for (auto* entry : *sky->skySoundList) {
						 const auto* skySound = reinterpret_cast<const SkySound*>(entry);
						 // A sound's own conditions (an audio mod's "not in an interior") silence it however the sky plays it.
						 auto*       form = RE::TESForm::LookupByID<RE::BGSSoundDescriptorForm>(skySound->sound);
						 auto*       standard = form ? skyrim_cast<RE::BGSStandardSoundDef*>(form->soundDescriptor) : nullptr;
						 auto*       player = RE::PlayerCharacter::GetSingleton();
						 std::string conditions = !standard || !standard->conditions ? "none" : (*standard->conditions)(player, player) ? "pass" : "fail";
						 for (auto* item = standard && standard->conditions ? standard->conditions->head : nullptr; item; item = item->next) {
							 // Function 300 is IsInInterior.
							 conditions += std::format(" [function {} op {} {}]", static_cast<int>(item->data.functionData.function.get()), static_cast<int>(item->data.flags.opCode),
								 item->data.comparisonValue.f);
						 }
						 sounds.push_back(std::format("{:08X} type {} weather {:08X} playing {} state {:X} conditions {}", skySound->sound, skySound->type,
							 skySound->weather ? skySound->weather->GetFormID() : 0, skySound->handle.IsPlaying(), skySound->state, conditions));
					 }
				 }
				 result["skySounds"] = sounds;
				 return result;
			 } } },
			// Diagnostics: the directional light of each registered light scene, and the player cell's
			// directional settings (to check how rotation XY/Z map to a direction).
			{ "lighting", { [](const json&) {
				 json scenes = json::array();
				 for (auto* scene : RE::BSShaderManager::State::GetSingleton().shadowSceneNode) {
					 auto* sun = scene ? scene->GetRuntimeData().sunLight : nullptr;
					 auto* light = sun ? skyrim_cast<RE::NiDirectionalLight*>(sun->light.get()) : nullptr;
					 if (!light) {
						 scenes.push_back(nullptr);
						 continue;
					 }
					 const auto& r = light->GetLightRuntimeData();
					 const auto& rt = scene->GetRuntimeData();
					 scenes.push_back({ { "diffuse", { r.diffuse.red, r.diffuse.green, r.diffuse.blue } }, { "fade", r.fade }, { "direction", Vec(light->GetWorldDirection()) },
						 { "lights", rt.activeLights.size() }, { "shadowLights", rt.activeShadowLights.size() } });
				 }
				 auto* cell = RequirePlayer()->GetParentCell();
				 auto* own = cell->IsInteriorCell() ? cell->GetLighting() : nullptr;
				 auto* lt = cell->GetRuntimeData().lightingTemplate;
				 return json{
					 { "scenes", scenes },
					 { "cell", CellJson(cell) },
					 { "directional", own ? json{ { "xy", own->directionalXY }, { "z", static_cast<std::int32_t>(own->directionalZ) }, { "fade", own->directionalFade },
											   { "inherit", own->lightingTemplateInheritanceFlags.underlying() }, { "templateXY", lt ? lt->data.directionalXY : 0 },
											   { "templateZ", lt ? static_cast<std::int32_t>(lt->data.directionalZ) : 0 }, { "templateFade", lt ? lt->data.directionalFade : 0.0f } }
										: json(nullptr) },
				 };
			 } } },
			// The water system's lists: each water object with the reference its shape belongs to, and
			// each reflection with the material it holds and whether a listed water object still has it.
			// TESWaterObject: +0x20 shape, +0x40 reflection; TESWaterReflections: +0x14 plane, +0x40
			// material (from TESWaterSystem::AddWater / RemoveWater, IDs 32179 / 32182).
			{ "water", { [](const json&) {
				 auto*       system = RE::TESWaterSystem::GetSingleton();
				 const auto  at = [](const void* a_object, std::size_t a_offset) { return *reinterpret_cast<void* const*>(reinterpret_cast<const std::byte*>(a_object) + a_offset); };
				 const auto  refCount = [](const void* a_object) { return *reinterpret_cast<const std::uint32_t*>(reinterpret_cast<const std::byte*>(a_object) + 8); };
				 std::vector<const void*> materials;
				 json                     objects = json::array();
				 for (auto& object : system->waterObjects) {
					 auto* shape = static_cast<RE::NiAVObject*>(at(object.get(), 0x20));
					 auto* geometry = shape ? shape->AsGeometry() : nullptr;
					 auto* property = geometry ? geometry->GetGeometryRuntimeData().shaderProperty.get() : nullptr;
					 if (property) {
						 materials.push_back(property->material);
					 }
					 RE::TESObjectREFR* ref = nullptr;
					 for (auto* node = shape; node && !ref; node = node->parent) {
						 ref = node->GetUserData();
					 }
					 auto*       cell = ref ? ref->GetParentCell() : nullptr;
					 std::string above;
					 for (auto* node = shape ? shape->parent : nullptr; node && !ref; node = node->parent) {
						 above += std::format(" < {} '{}'", node->GetRTTI() ? node->GetRTTI()->name : "?", node->name.c_str());
					 }
					 objects.push_back(std::format("{:X} shape {:X} '{}' refs {} in scene {}{} | ref {:08X} {} | reflection {:X} material {:X}", reinterpret_cast<std::uintptr_t>(object.get()),
						 reinterpret_cast<std::uintptr_t>(shape), shape ? shape->name.c_str() : "", shape ? refCount(shape) : 0, shape && shape->parent != nullptr, above, ref ? ref->GetFormID() : 0,
						 cell ? Probe::DescribeCell(cell) : "", reinterpret_cast<std::uintptr_t>(at(object.get(), 0x40)), reinterpret_cast<std::uintptr_t>(property ? property->material : nullptr)));
				 }
				 json reflections = json::array();
				 for (auto& reflection : system->waterReflections) {
					 const auto* plane = reinterpret_cast<const float*>(reinterpret_cast<const std::byte*>(reflection.get()) + 0x14);
					 const void* material = at(reflection.get(), 0x40);
					 // Freed when its water went before the reflection: read it the way a debugger would.
					 std::uintptr_t head[2]{};
					 HMODULE        module = nullptr;
					 const bool     alive = ::ReadProcessMemory(::GetCurrentProcess(), material, head, sizeof(head), nullptr) &&
					                    ::GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(head[0]), &module);
					 reflections.push_back(std::format("{:X} refs {} plane ({:.2f} {:.2f} {:.2f} {:.1f}) material {:X} {}{}", reinterpret_cast<std::uintptr_t>(reflection.get()), refCount(reflection.get()),
						 plane[0], plane[1], plane[2], plane[3], reinterpret_cast<std::uintptr_t>(material), alive ? std::format("refs {}", static_cast<std::uint32_t>(head[1])) : "FREED",
						 std::ranges::find(materials, material) != materials.end() ? "" : " (no water object has it)"));
				 }
				 return json{ { "enabled", system->enabled }, { "worldSpace", system->worldSpace ? system->worldSpace->GetFormEditorID() : "" }, { "objects", objects },
					 { "reflections", reflections } };
			 } } },
			// The shader material manager's table (ID 403555; lookup ID 107719, release ID 107720):
			// +0x14 capacity, +0x30 entries of { key, material, next }, next null in a free slot. A
			// material freed without its entry taken out crashes the next lookup that hashes to its
			// key (a user's 1.6.1170, 2026-11-26, from AddWater). Lists entries whose material has no
			// vtable in a loaded module, or whose key (+0x2C) isn't the entry's. AE only.
			{ "materials", { [](const json&) {
				 struct Entry
				 {
					 std::uint32_t key;
					 const void*   material;
					 const void*   next;
				 };
				 REL::Relocation<std::byte**>      manager{ REL::ID(403555) };
				 REL::Relocation<RE::BSSpinLock*>  lock{ REL::ID(415284) };
				 // A plugin's own material classes (Community Shaders' PBR) have their vtable in its image.
				 const auto inAModule = [](std::uintptr_t a_address) {
					 HMODULE module = nullptr;
					 return ::GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(a_address), &module) != 0;
				 };
				 RE::BSSpinLockGuard               guard(*lock);
				 const auto                        capacity = *reinterpret_cast<const std::uint32_t*>(*manager + 0x14);
				 const auto*                       entries = *reinterpret_cast<const Entry* const*>(*manager + 0x30);
				 std::uint32_t                     used = 0;
				 json                              stale = json::array();
				 for (std::uint32_t i = 0; entries && i < capacity; ++i) {
					 const auto& entry = entries[i];
					 if (!entry.next) {
						 continue;
					 }
					 ++used;
					 // A freed material's page may be gone: read it the way a debugger would.
					 std::byte head[0x30]{};
					 const bool readable = ::ReadProcessMemory(::GetCurrentProcess(), entry.material, head, sizeof(head), nullptr) != 0;
					 const auto vtable = *reinterpret_cast<const std::uintptr_t*>(head);
					 const auto key = *reinterpret_cast<const std::uint32_t*>(head + 0x2C);
					 if (!readable || !inAModule(vtable) || key != entry.key) {
						 stale.push_back(std::format("slot {} key {:08X} material {:X} vtable {:X} its key {:08X} refs {}", i, entry.key, reinterpret_cast<std::uintptr_t>(entry.material), vtable, key,
							 *reinterpret_cast<const std::uint32_t*>(head + 8)));
					 }
				 }
				 return json{ { "capacity", capacity }, { "used", used }, { "stale", stale } };
			 } } },
			// Read-only and independent of game state, so they work even during loading screens.
			{ "re_export_ids", { ReverseEngineering::ExportIDs, false } },
			{ "re_read", { ReverseEngineering::ReadMemory, false } },
			{ "re_call", { ReverseEngineering::CallFunction } },
			// Sample the main thread for {seconds} (default 3) and write the report to {file}.
			{ "profile", { [](const json& a) {
				 const auto file = a.at("file").get<std::string>();
				 // Said, not passed over: a hang reported "sampled into" a file that never appeared.
				 if (!Sampler::Start(std::filesystem::path(file), a.value("seconds", 3.0), a.value("allThreads", false))) {
					 throw std::runtime_error("not sampling: a sample is already running, or the main thread isn't known yet (no player update so far)");
				 }
				 return json{ { "file", file } };
			 }, false } },
		};
		return commands;
	}
}
