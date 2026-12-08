#include "Preload.h"

#ifdef NO_ROOM_LOADING_DEV
#include "Bridge/AgentMode.h"
#include "Bridge/Bridge.h"
#include "Bridge/FrameHooks.h"
#endif

SKSEPluginInfo(
	.Version = REL::Version{ PLUGIN_VERSION_MAJOR, PLUGIN_VERSION_MINOR, PLUGIN_VERSION_PATCH, 0 },
	.Name = PLUGIN_NAME,
	.Author = "No Room Loading contributors",
	.StructCompatibility = SKSE::StructCompatibility::Independent,
	.RuntimeCompatibility = SKSE::PluginDeclaration::RuntimeCompatibility(SKSE::VersionIndependence::AddressLibrary))

namespace
{
	void OnMessage(SKSE::MessagingInterface::Message* a_message)
	{
		switch (a_message->type) {
		case SKSE::MessagingInterface::kDataLoaded:
			Preload::Install();
#ifdef NO_ROOM_LOADING_DEV
			if (AgentMode::Enabled()) {
				FrameHooks::Install();
				Bridge::ForceAlwaysActive();
				AgentMode::InstallInputGuards();
				AgentMode::InstallAutoLoad();
			}
#endif
			break;
		case SKSE::MessagingInterface::kPreLoadGame:
			Preload::ClearWorld();
			break;
		default:
			break;
		}
	}
}

SKSEPluginLoad(const SKSE::LoadInterface* a_skse)
{
	SKSE::Init(a_skse);
	const auto runtime = REL::Module::get().version();
	if (runtime != REL::Version{ 1, 7, 104, 0 }) {
		logger::warn("No Room Loading supports Skyrim 1.7.104. Detected {}; plugin inactive", runtime.string());
		return true;
	}
	SKSE::AllocTrampoline(2048);
	SKSE::GetMessagingInterface()->RegisterListener(OnMessage);
#ifdef NO_ROOM_LOADING_DEV
	if (AgentMode::Enabled()) {
		AgentMode::InstallFocusGuards();
		AgentMode::InstallMute();
		Bridge::Start();
		Bridge::ForceAlwaysActive();
	}
#endif
	return true;
}
