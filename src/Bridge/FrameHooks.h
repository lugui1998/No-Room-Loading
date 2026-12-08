#pragma once

// Per-frame hooks the bridge needs: steering the player (walk_to) and grabbing the back buffer
// (screenshot). Both run inside the engine's own frame so they see consistent state.
namespace FrameHooks
{
	void Install();

	struct WalkRequest
	{
		RE::ObjectRefHandle target;  // followed if valid, otherwise `point` is used
		RE::NiPoint3        point;
		float               stopDistance = 64.0f;
		bool                run = false;
		bool                backwards = false;  // facing away from the goal, the "back" input held
		float               timeoutSeconds = 30.0f;
	};

	// Main thread only.
	void StartWalk(const WalkRequest& a_request);
	void StopWalk(std::string_view a_reason);
	json WalkStatus();

	// Diagnostics: frame times of the last 120 frames (average, median, 95th percentile, worst).
	json FrameStats();

	// Any thread except the main/render thread: blocks until the next Present wrote the file.
	json CaptureScreenshot(const std::wstring& a_path, std::chrono::milliseconds a_timeout);

	// Diagnostics: the next a_frames presented frames, each one, saved to a_directory as
	// frame_<index>_<ms since the request>.jpg once the last is taken. A flash lasting one frame
	// falls between screenshots, which are taken one at a time and slowly. False without the
	// Present hook.
	bool CaptureFrames(const std::wstring& a_directory, int a_frames);

	// Diagnostics: the next frame presented is the first in a new space (marked in the brightness log).
	void MarkArrivalFrame();

	// Diagnostics: average brightness (0..1) of every presented frame while recording, with its
	// wall-clock time (as in the log) and the time since the frame before. A flash lasting a frame
	// or two falls between screenshots; this sees each frame. a_start: clears and records anew.
	void RecordBrightness(bool a_start);
	json BrightnessLog();
	// Main-thread gameplay-frame bone positions during the next cell transition.
	json ActorPoseTrace(bool a_start);
}
