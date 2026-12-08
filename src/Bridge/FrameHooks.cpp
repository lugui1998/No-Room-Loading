#include "Bridge/FrameHooks.h"

#include "Paths.h"

#include "Bridge/Perf.h"
#include "Bridge/Sampler.h"

#include <d3d11.h>
#include <dxgi.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <directxtk/ScreenGrab.h>
#include <deque>

namespace
{
	using Clock = std::chrono::steady_clock;
	struct PoseTrace
	{
		bool recording = false;
		Clock::time_point started;
		RE::FormID source = 0;
		std::deque<json> frames;
		unsigned arrivalFrames = 0;
	} poseTrace;

	void SampleActorPoses(RE::PlayerCharacter* a_player)
	{
		auto* here = a_player->GetParentCell();
		auto* lists = RE::ProcessLists::GetSingleton();
		if (!poseTrace.recording || !here || !lists || poseTrace.arrivalFrames >= 160) {
			return;
		}
		const bool arrived = here->GetFormID() != poseTrace.source;
		if (arrived) {
			++poseTrace.arrivalFrames;
		} else if (poseTrace.frames.size() >= 16) {
			poseTrace.frames.pop_front();
		}
		json actors = json::array();
		auto* world = here->IsInteriorCell() ? nullptr : here->GetRuntimeData().worldSpace;
		for (const auto& handle : lists->highActorHandles) {
			const auto actor = handle.get();
			if (!actor || actor.get() == a_player || actor->IsDead() ||
				(world ? actor->GetWorldspace() != world : actor->GetParentCell() != here) ||
				actor->GetPosition().GetDistance(a_player->GetPosition()) > 2400.0f) {
				continue;
			}
			auto* root = actor->Get3D();
			auto* pelvis = root ? root->GetObjectByName("NPC Pelvis [Pelv]") : nullptr;
			auto* head = root ? root->GetObjectByName("NPC Head [Head]") : nullptr;
			auto* leftFoot = root ? root->GetObjectByName("NPC L Foot [Lft ]") : nullptr;
			auto* rightFoot = root ? root->GetObjectByName("NPC R Foot [Rft ]") : nullptr;
			const auto height = [](const RE::NiAVObject* a_node) -> json {
				return a_node ? json(a_node->world.translate.z) : json(nullptr);
			};
			const auto* controller = actor->GetCharController();
			bool graphInJump = false;
			const bool hasJumpVariable = actor->GetGraphVariableBool("bInJumpState", graphInJump);
			actors.push_back({{ "id", std::format("{:08X}", actor->GetFormID()) }, { "rootZ", height(root) },
				{ "pelvisZ", height(pelvis) }, { "headZ", height(head) },
				{ "feetZ", leftFoot && rightFoot ? json(std::min(leftFoot->world.translate.z, rightFoot->world.translate.z)) : json(nullptr) },
				{ "poseReady", pelvis && head && leftFoot && rightFoot }, { "sneaking", actor->IsSneaking() },
				{ "midair", actor->IsInMidair() },
				{ "characterState", controller ? json(static_cast<unsigned>(controller->context.currentState)) : json(nullptr) },
				{ "previousCharacterState", controller ? json(static_cast<unsigned>(controller->context.previousState)) : json(nullptr) },
				{ "graphInJump", hasJumpVariable ? json(graphInJump) : json(nullptr) },
				{ "fallTime", controller ? json(controller->fallTime) : json(nullptr) },
				{ "fallStartHeight", controller ? json(controller->fallStartHeight) : json(nullptr) },
				{ "groundSupport", controller && controller->flags.any(RE::CHARACTER_FLAGS::kSupport) }});
		}
		const auto fader = RE::UI::GetSingleton()->GetMenu<RE::FaderMenu>();
		RE::GFxValue alpha;
		const bool hasAlpha = fader && fader->uiMovie && fader->uiMovie->GetVariable(&alpha, "_root.mc_FaderMenu.mc_FadeRect._alpha") && alpha.IsNumber();
		auto* controls = RE::ControlMap::GetSingleton();
		poseTrace.frames.push_back({{ "t", std::chrono::duration<double, std::milli>(Clock::now() - poseTrace.started).count() },
			{ "cell", std::format("{:08X}", here->GetFormID()) }, { "fade", fader && fader->GetRuntimeData().isActive },
			{ "opacity", hasAlpha ? json(alpha.GetNumber() / 100.0) : json(nullptr) },
			{ "movementEnabled", controls && controls->IsMovementControlsEnabled() }, { "actors", std::move(actors) }});
	}

	// ---- walk_to ---------------------------------------------------------------------------

	struct WalkState
	{
		FrameHooks::WalkRequest request;
		bool                    active = false;
		std::string             status = "idle";
		float                   elapsed = 0.0f;
		float                   stuckTime = 0.0f;
		RE::NiPoint3            lastPos;
	} walk;

	// Below this many units per second for a while we're walking into a wall or a closed door.
	constexpr float kStuckSpeed = 20.0f;
	constexpr float kStuckSeconds = 1.5f;

	void SteerPlayer(RE::PlayerCharacter* a_player, float a_delta)
	{
		auto* controls = RE::PlayerControls::GetSingleton();
		if (!walk.active || !controls) {
			return;
		}

		RE::NiPoint3 goal = walk.request.point;
		if (walk.request.target) {
			auto ref = walk.request.target.get();
			if (!ref) {
				FrameHooks::StopWalk("target reference no longer loaded");
				return;
			}
			goal = ref->GetPosition();
		}

		const auto  pos = a_player->GetPosition();
		const float dx = goal.x - pos.x;
		const float dy = goal.y - pos.y;
		const float distance = std::sqrt(dx * dx + dy * dy);
		walk.elapsed += a_delta;

		if (distance <= walk.request.stopDistance) {
			FrameHooks::StopWalk("arrived");
			return;
		}
		if (walk.elapsed >= walk.request.timeoutSeconds) {
			FrameHooks::StopWalk("timeout");
			return;
		}
		const float moved = std::hypot(pos.x - walk.lastPos.x, pos.y - walk.lastPos.y);
		walk.lastPos = pos;
		walk.stuckTime = (a_delta > 0.0f && moved / a_delta < kStuckSpeed) ? walk.stuckTime + a_delta : 0.0f;
		if (walk.stuckTime >= kStuckSeconds) {
			FrameHooks::StopWalk("stuck");
			return;
		}

		// Skyrim's yaw: 0 faces +Y (north), increasing clockwise.
		a_player->SetHeading(walk.request.backwards ? std::atan2(-dx, -dy) : std::atan2(dx, dy));
		// Autorun is the engine's own "move forward" input, so movement goes through the normal
		// character controller, collision and animation instead of being faked.
		if (walk.request.backwards) {
			controls->data.moveInputVec = { 0.0f, -1.0f };
		} else {
			controls->data.autoMove = true;
		}
		controls->data.running = walk.request.run;
	}

	// Diagnostics: wall-clock time between player updates (= frame time), last 120 frames.
	std::mutex                                         frameLock;
	std::array<float, 120>                             frameMs{};
	std::size_t                                        frameIndex = 0;
	std::optional<std::chrono::steady_clock::time_point> lastFrame;

	struct PlayerUpdateHook
	{
		static void Thunk(RE::PlayerCharacter* a_this, float a_delta)
		{
			Sampler::SetMainThread();
			{
				const auto now = std::chrono::steady_clock::now();
				std::scoped_lock lock(frameLock);
				if (lastFrame) {
					frameMs[frameIndex++ % frameMs.size()] = std::chrono::duration<float, std::milli>(now - *lastFrame).count();
				}
				lastFrame = now;
			}
			func(a_this, a_delta);
			if (poseTrace.recording) {
				SampleActorPoses(a_this);
			}
			SteerPlayer(a_this, a_delta);
		}
		static inline REL::Relocation<decltype(Thunk)> func;
	};

	// ---- screenshot -------------------------------------------------------------------------

	struct CaptureRequest
	{
		std::wstring                       path;
		std::shared_ptr<std::promise<json>> done;
	};

	std::mutex                    captureLock;
	std::optional<CaptureRequest> pendingCapture;

	// CaptureFrames: copies on the GPU while taking them (a frame each), written out after.
	struct FrameSequence
	{
		std::wstring                                        directory;
		int                                                 left = 0;
		std::chrono::steady_clock::time_point               start;
		std::vector<Microsoft::WRL::ComPtr<ID3D11Texture2D>> frames;
		std::vector<double>                                 ms;
	};
	FrameSequence frameSequence;  // under captureLock

	void TakeSequenceFrame(IDXGISwapChain* a_swapChain)
	{
		auto& sequence = frameSequence;
		Microsoft::WRL::ComPtr<ID3D11Texture2D> backBuffer;
		if (FAILED(a_swapChain->GetBuffer(0, IID_PPV_ARGS(backBuffer.GetAddressOf())))) {
			sequence = {};
			return;
		}
		Microsoft::WRL::ComPtr<ID3D11Device>        device;
		Microsoft::WRL::ComPtr<ID3D11DeviceContext> context;
		backBuffer->GetDevice(device.GetAddressOf());
		device->GetImmediateContext(context.GetAddressOf());
		D3D11_TEXTURE2D_DESC desc{};
		backBuffer->GetDesc(&desc);
		desc.Usage = D3D11_USAGE_DEFAULT;
		desc.BindFlags = 0;
		desc.CPUAccessFlags = 0;
		desc.MiscFlags = 0;
		Microsoft::WRL::ComPtr<ID3D11Texture2D> copy;
		if (SUCCEEDED(device->CreateTexture2D(&desc, nullptr, copy.GetAddressOf()))) {
			context->CopyResource(copy.Get(), backBuffer.Get());
			sequence.frames.push_back(copy);
			sequence.ms.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - sequence.start).count());
		}
		if (--sequence.left > 0) {
			return;
		}
		const HRESULT coInit = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
		for (std::size_t i = 0; i < sequence.frames.size(); ++i) {
			const auto path = std::format(L"{}\\frame_{:02}_{:05.0f}.jpg", sequence.directory, i, sequence.ms[i]);
			DirectX::SaveWICTextureToFile(context.Get(), sequence.frames[i].Get(), GUID_ContainerFormatJpeg, path.c_str(), &GUID_WICPixelFormat24bppBGR);
		}
		if (SUCCEEDED(coInit)) {
			CoUninitialize();
		}
		logger::info("frames: {} saved to {}", sequence.frames.size(), Paths::Utf8(sequence.directory));
		sequence = {};
	}

	using Present_t = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
	Present_t originalPresent = nullptr;

	json Capture(IDXGISwapChain* a_swapChain, const std::wstring& a_path)
	{
		ID3D11Texture2D* backBuffer = nullptr;
		if (FAILED(a_swapChain->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&backBuffer)))) {
			throw std::runtime_error("GetBuffer failed");
		}
		ID3D11Device*        device = nullptr;
		ID3D11DeviceContext* context = nullptr;
		backBuffer->GetDevice(&device);
		device->GetImmediateContext(&context);

		D3D11_TEXTURE2D_DESC desc{};
		backBuffer->GetDesc(&desc);

		// WIC needs COM on this thread; an already-initialized apartment is fine either way.
		const HRESULT coInit = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
		// Force 24-bit BGR: the back buffer may be 10-bit or HDR, which JPEG can't hold.
		const HRESULT saved = DirectX::SaveWICTextureToFile(context, backBuffer, GUID_ContainerFormatJpeg, a_path.c_str(), &GUID_WICPixelFormat24bppBGR);
		if (SUCCEEDED(coInit)) {
			CoUninitialize();
		}

		context->Release();
		device->Release();
		backBuffer->Release();
		if (FAILED(saved)) {
			throw std::runtime_error(std::format("SaveWICTextureToFile failed (0x{:08X}, format {})", static_cast<std::uint32_t>(saved), static_cast<int>(desc.Format)));
		}
		return { { "width", desc.Width }, { "height", desc.Height }, { "format", static_cast<int>(desc.Format) } };
	}

	// ---- brightness log -------------------------------------------------------------------------

	struct BrightnessSample
	{
		std::string time;  // as the log prints it
		float       ms;    // since the frame before
		float       value;
		bool        arrival;  // the first frame drawn in a new space (MarkArrivalFrame)
	};
	std::mutex                    brightnessLock;
	bool                          brightnessOn = false;
	std::vector<BrightnessSample> brightness;
	constexpr std::size_t         kMaxBrightnessSamples = 20000;

	// A few rows across the screen, copied to a staging texture and read two frames later, so the
	// GPU isn't waited for: three textures in turn.
	constexpr UINT kRows[] = { 4, 3, 2 };  // the row at height/kRows[i]
	struct Readback
	{
		Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
		std::string                     time;
		float                           ms = 0.0f;
		bool                            arrival = false;
		bool                            filled = false;
	};
	std::array<Readback, 3> readbacks;
	std::size_t             readbackIndex = 0;
	std::optional<std::chrono::steady_clock::time_point> lastPresent;

	float RowAverage(const D3D11_MAPPED_SUBRESOURCE& a_map, UINT a_width, DXGI_FORMAT a_format)
	{
		double sum = 0.0;
		for (UINT row = 0; row < std::size(kRows); ++row) {
			const auto* pixels = reinterpret_cast<const std::uint32_t*>(static_cast<const std::uint8_t*>(a_map.pData) + row * a_map.RowPitch);
			for (UINT x = 0; x < a_width; ++x) {
				const std::uint32_t p = pixels[x];
				if (a_format == DXGI_FORMAT_R10G10B10A2_UNORM) {
					sum += ((p & 0x3FF) + ((p >> 10) & 0x3FF) + ((p >> 20) & 0x3FF)) / (3.0 * 1023.0);
				} else {
					sum += ((p & 0xFF) + ((p >> 8) & 0xFF) + ((p >> 16) & 0xFF)) / (3.0 * 255.0);
				}
			}
		}
		return static_cast<float>(sum / (a_width * std::size(kRows)));
	}

	std::atomic<bool> arrivalPresent = false;

	void SampleBrightness(IDXGISwapChain* a_swapChain, bool a_arrival)
	{
		const auto now = std::chrono::steady_clock::now();
		const float ms = lastPresent ? std::chrono::duration<float, std::milli>(now - *lastPresent).count() : 0.0f;
		lastPresent = now;

		Microsoft::WRL::ComPtr<ID3D11Texture2D> backBuffer;
		if (FAILED(a_swapChain->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(backBuffer.GetAddressOf())))) {
			return;
		}
		D3D11_TEXTURE2D_DESC desc{};
		backBuffer->GetDesc(&desc);
		const bool known = desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM || desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM ||
		                   desc.Format == DXGI_FORMAT_R10G10B10A2_UNORM;
		if (!known || desc.SampleDesc.Count != 1) {
			logger::warn("brightness log: back buffer format {} ({} samples) not read; stopped", static_cast<int>(desc.Format), desc.SampleDesc.Count);
			brightnessOn = false;
			return;
		}
		Microsoft::WRL::ComPtr<ID3D11Device>        device;
		Microsoft::WRL::ComPtr<ID3D11DeviceContext> context;
		backBuffer->GetDevice(device.GetAddressOf());
		device->GetImmediateContext(context.GetAddressOf());

		auto& slot = readbacks[readbackIndex++ % readbacks.size()];
		if (slot.filled) {
			D3D11_MAPPED_SUBRESOURCE map{};
			if (SUCCEEDED(context->Map(slot.texture.Get(), 0, D3D11_MAP_READ, 0, &map))) {
				const float value = RowAverage(map, desc.Width, desc.Format);
				context->Unmap(slot.texture.Get(), 0);
				std::scoped_lock lock(brightnessLock);
				if (brightness.size() < kMaxBrightnessSamples) {
					brightness.push_back({ slot.time, slot.ms, value, slot.arrival });
				}
			}
		}
		D3D11_TEXTURE2D_DESC have{};
		if (slot.texture) {
			slot.texture->GetDesc(&have);
		}
		if (!slot.texture || have.Width != desc.Width || have.Format != desc.Format) {
			D3D11_TEXTURE2D_DESC staging{};
			staging.Width = desc.Width;
			staging.Height = static_cast<UINT>(std::size(kRows));
			staging.MipLevels = 1;
			staging.ArraySize = 1;
			staging.Format = desc.Format;
			staging.SampleDesc.Count = 1;
			staging.Usage = D3D11_USAGE_STAGING;
			staging.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
			slot.texture = nullptr;
			if (FAILED(device->CreateTexture2D(&staging, nullptr, slot.texture.GetAddressOf()))) {
				brightnessOn = false;
				return;
			}
		}
		for (UINT row = 0; row < std::size(kRows); ++row) {
			const UINT     y = desc.Height / kRows[row];
			const D3D11_BOX box{ 0, y, 0, desc.Width, y + 1, 1 };
			context->CopySubresourceRegion(slot.texture.Get(), 0, 0, row, 0, backBuffer.Get(), 0, &box);
		}
		const auto wall = std::chrono::system_clock::now();
		slot.time = std::format("{:%H:%M:%S}", std::chrono::current_zone()->to_local(std::chrono::floor<std::chrono::milliseconds>(wall)));
		slot.ms = ms;
		slot.arrival = a_arrival;
		slot.filled = true;
	}

	HRESULT STDMETHODCALLTYPE PresentThunk(IDXGISwapChain* a_swapChain, UINT a_syncInterval, UINT a_flags)
	{
		const bool arrival = arrivalPresent.exchange(false);
		if (brightnessOn) {
			SampleBrightness(a_swapChain, arrival);
		}
		std::optional<CaptureRequest> request;
		{
			std::scoped_lock lock(captureLock);
			request.swap(pendingCapture);
			if (frameSequence.left > 0) {
				TakeSequenceFrame(a_swapChain);
			}
		}
		if (request) {
			// Before Present: afterwards a flip-model back buffer's contents are undefined.
			try {
				request->done->set_value(Capture(a_swapChain, request->path));
			} catch (...) {
				request->done->set_exception(std::current_exception());
			}
		}
		Perf::FrameEnd();
		// Time spent waiting here is the GPU (or frame generation) holding the main thread back.
		const Perf::Scope scope("present");
		return originalPresent(a_swapChain, a_syncInterval, a_flags);
	}

	void InstallPresentHook()
	{
		auto* window = RE::BSGraphics::Renderer::GetCurrentRenderWindow();
		auto* swapChain = window ? reinterpret_cast<IDXGISwapChain*>(window->swapChain) : nullptr;
		if (!swapChain) {
			logger::error("frame hooks: no swap chain, screenshots disabled");
			return;
		}
		// Patching the shared vtable chains with any other Present hook (Community Shaders, ENB
		// helpers): we call whatever was installed before us.
		auto*           vtable = *reinterpret_cast<std::uintptr_t**>(swapChain);
		constexpr auto kPresentIndex = 8;
		originalPresent = reinterpret_cast<Present_t>(vtable[kPresentIndex]);
		REL::safe_write(reinterpret_cast<std::uintptr_t>(&vtable[kPresentIndex]), reinterpret_cast<std::uintptr_t>(&PresentThunk));
	}
}

namespace FrameHooks
{
	void Install()
	{
		REL::Relocation<std::uintptr_t> vtable{ RE::VTABLE_PlayerCharacter[0] };
		PlayerUpdateHook::func = vtable.write_vfunc(0xAD, PlayerUpdateHook::Thunk);
		if (!originalPresent) {
			InstallPresentHook();
		}
		logger::info("frame hooks installed (Present hook: {})", originalPresent != nullptr);
	}

	void StartWalk(const WalkRequest& a_request)
	{
		walk = {};
		walk.request = a_request;
		walk.active = true;
		walk.status = "walking";
		walk.lastPos = RE::PlayerCharacter::GetSingleton()->GetPosition();
	}

	void StopWalk(std::string_view a_reason)
	{
		if (walk.active) {
			if (auto* controls = RE::PlayerControls::GetSingleton()) {
				controls->data.autoMove = false;
				if (walk.request.backwards) {
					controls->data.moveInputVec = {};
				}
			}
		}
		walk.active = false;
		walk.status = a_reason;
	}

	json FrameStats()
	{
		std::scoped_lock lock(frameLock);
		const auto       count = std::min(frameIndex, frameMs.size());
		if (!count) {
			return nullptr;
		}
		std::vector<float> sorted(frameMs.begin(), frameMs.begin() + count);
		std::ranges::sort(sorted);
		const float sum = std::accumulate(sorted.begin(), sorted.end(), 0.0f);
		return { { "frames", count }, { "avgMs", sum / count }, { "medianMs", sorted[count / 2] }, { "p95Ms", sorted[count * 95 / 100] }, { "maxMs", sorted.back() } };
	}

	json WalkStatus()
	{
		return { { "active", walk.active }, { "status", walk.status }, { "elapsed", walk.elapsed } };
	}

	bool CaptureFrames(const std::wstring& a_directory, int a_frames)
	{
		std::scoped_lock lock(captureLock);
		if (!originalPresent) {
			return false;
		}
		// Takes over from a run still being taken, whose frames are dropped.
		frameSequence = { a_directory, a_frames, std::chrono::steady_clock::now() };
		return true;
	}

	void MarkArrivalFrame()
	{
		arrivalPresent = true;
	}

	void RecordBrightness(bool a_start)
	{
		std::scoped_lock lock(brightnessLock);
		if (a_start) {
			brightness.clear();
			for (auto& slot : readbacks) {
				slot.filled = false;
			}
			lastPresent.reset();
		}
		brightnessOn = a_start;
	}

	json BrightnessLog()
	{
		std::scoped_lock lock(brightnessLock);
		json rows = json::array();
		for (const auto& s : brightness) {
			rows.push_back({ s.time, std::round(s.ms * 10.0f) / 10.0f, std::round(s.value * 1000.0f) / 1000.0f, s.arrival });
		}
		return { { "recording", brightnessOn }, { "frames", rows } };
	}

	json ActorPoseTrace(bool a_start)
	{
		if (a_start) {
			auto* player = RE::PlayerCharacter::GetSingleton();
			auto* source = player ? player->GetParentCell() : nullptr;
			poseTrace = {};
			if (source) {
				poseTrace.started = Clock::now();
				poseTrace.source = source->GetFormID();
				poseTrace.recording = true;
			}
		} else {
			poseTrace.recording = false;
		}
		return {{ "unit", "ms" }, { "recording", poseTrace.recording }, { "frames", poseTrace.frames }};
	}

	json CaptureScreenshot(const std::wstring& a_path, std::chrono::milliseconds a_timeout)
	{
		if (!originalPresent) {
			throw std::runtime_error("screenshot hook not installed");
		}
		auto done = std::make_shared<std::promise<json>>();
		auto future = done->get_future();
		{
			std::scoped_lock lock(captureLock);
			if (pendingCapture) {
				throw std::runtime_error("a screenshot is already pending");
			}
			pendingCapture = CaptureRequest{ a_path, done };
		}
		if (future.wait_for(a_timeout) != std::future_status::ready) {
			std::scoped_lock lock(captureLock);
			pendingCapture.reset();
			throw std::runtime_error("no frame presented in time (game minimized?)");
		}
		return future.get();
	}
}
