/*
Ninja Discord Auto Crop — shared analysis manager

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License along
with this program. If not, see <https://www.gnu.org/licenses/>
*/

#pragma once

#include "frame-capture.hpp"
#include "layout-stabilizer.hpp"
#include "obs-raii.hpp"
#include "participant-tracker.hpp"
#include "plugin-types.hpp"
#include "source-renderer.hpp"
#include "tile-detector.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>

namespace dac {

/*
 * The single shared analyser. Threads:
 *  - Graphics thread: OnMainRender() and AcquireSharedInputTexture(); owns every GPU
 *    object and is the only place graphics APIs are touched.
 *  - Analysis worker: WorkerLoop(); runs TileDetector and LayoutStabilizer, never
 *    calls a graphics API.
 *  - Qt UI thread: settings, SetInputSource, RequestAnalysis, Status; only atomics
 *    and short mutex-protected members.
 *  - Participant sources: AppliedResult() and AcquireSharedInputTexture() from their
 *    tick and render callbacks.
 *
 * Single flight: one analysis at a time; a request arriving meanwhile sets one
 * pending flag and never queues.
 */
class AnalysisManager {
public:
	using Clock = std::chrono::steady_clock;

	/* Created and destroyed from obs_module_load / obs_module_unload. */
	static void Create();
	static void Destroy();
	static AnalysisManager *Instance();

	AnalysisManager();
	~AnalysisManager();

	AnalysisManager(const AnalysisManager &) = delete;
	AnalysisManager &operator=(const AnalysisManager &) = delete;

	void Start();

	/* Idempotent. Runs from OBS_FRONTEND_EVENT_EXIT, while the graphics subsystem is still alive. */
	void Shutdown();

	bool IsShuttingDown() const { return shuttingDown_.load(std::memory_order_acquire); }

	AnalyzerSettings Settings() const;
	void UpdateSettings(const AnalyzerSettings &settings);

	/* Qt UI thread. Each call takes only jobMutex_; the worker owns the tracker during detection. */
	void SetTrackingConfig(const ParticipantTrackingConfig &config);
	ParticipantTrackingConfig TrackingConfig() const;
	std::vector<ParticipantTrackingSlot> TrackingSlots(int count) const;
	uint64_t TrackingRevision() const { return trackingRevision_.load(std::memory_order_acquire); }
	int UnmatchedTileCount() const { return unmatchedTileCount_.load(); }

	/* Consumed by the worker on the next fresh frame; each triggers an analysis. Indexes are zero based. */
	void RequestReferenceCapture();
	bool RequestSlotReferenceCapture(int detectedTile, int logicalSlot);
	void SetParticipantLabel(int logicalSlot, const std::string &label);
	void ClearParticipantReferences(int logicalSlot);

	/* Video-producing input or scene that is not one of our own sources. */
	static bool IsCompatibleInput(obs_source_t *source);

	/* nullptr / empty clears the selection. */
	void SetInputSource(obs_source_t *source);
	void SetInputSourceByName(const char *name);

	std::string InputSourceName() const;

	/* Any thread. Empty when the source is gone. */
	OBSSourceAutoRelease AcquireInput() const;

	void ReacquireInputByName();

	/* `manual` restarts the automatic countdown (Analyze Now). */
	void RequestAnalysis(bool manual);

	/* Used when a scene collection is swapped out from under us. */
	void ResetLayout();

	DetectionResultPtr AppliedResult() const;

	/* Any thread. True briefly after an Automatic-mode input resize, and for a size the watcher
	 * has not seen yet (the input may resize in its own video_tick, after the watcher ran).
	 * Participant sources hide a crop measured at another size meanwhile. */
	bool ResizeHoldActive(uint32_t inputWidth, uint32_t inputHeight) const;
	uint64_t AppliedRevision() const { return appliedRevision_.load(std::memory_order_acquire); }
	AnalysisStatus Status() const;

	/* Graphics context required. Composites the input once per video frame for every participant source. */
	gs_texture_t *AcquireSharedInputTexture(uint32_t &width, uint32_t &height);

	bool DebugEnabled() const { return debugEnabled_.load(std::memory_order_relaxed); }

	/* Dock preview data; false when unavailable or debug is off. */
	bool CopyDebugSnapshot(AnalysisFrame &frame, DetectionResult &raw, DetectionDebug &debug) const;

private:
	static void MainRenderCallback(void *param, uint32_t cx, uint32_t cy);
	static void TickCallback(void *param, float seconds);
	static void OnSourceRenamed(void *param, calldata_t *data);
	static void OnSourceRemoved(void *param, calldata_t *data);

	void OnMainRender();
	void WatchInputSize();
	void TickTimer();
	void ProcessCapture();

	void WorkerLoop();
	void SubmitJob(AnalysisFrame &&frame);
	void RunDetection(AnalysisFrame &&frame);
	void FinishAnalysis();
	void FailAnalysis(const std::string &message);

	void SetState(AnalysisState state);
	void SetStatusMessage(const std::string &message);
	void RestartCountdown();

	/* Requires sourceMutex_ to be held. */
	void ConnectSourceSignalsLocked(obs_source_t *source);
	void DisconnectSourceSignalsLocked();

	enum class CaptureStage { Idle, WantFrame, Staged };

	/* Graphics thread only. */
	FrameCapture capture_;
	SharedSourceTexture sharedTexture_;
	bool renderingShared_ = false; /* re-entrancy guard for scene inputs */
	/* Previous-frame input size and settle deadline (0 = none). See WatchInputSize(). */
	uint32_t watchedWidth_ = 0;
	uint32_t watchedHeight_ = 0;
	int64_t resizeSettleDueNs_ = 0;

	/* Worker thread only. */
	TileDetector detector_;
	LayoutStabilizer stabilizer_;
	ParticipantTracker tracker_;

	mutable std::mutex settingsMutex_;
	AnalyzerSettings settings_{};

	mutable std::mutex sourceMutex_;
	OBSWeakSource weakInput_;
	std::string inputName_;
	bool signalsConnected_ = false;
	/* "Showing" reference so capture sources such as Window Capture keep producing frames outside a visible scene. */
	bool showingIncremented_ = false;

	mutable std::mutex resultMutex_;
	DetectionResultPtr applied_;

	mutable std::mutex statusMutex_;
	std::string statusMessage_;

	mutable std::mutex debugMutex_;
	AnalysisFrame debugFrame_;
	DetectionResult debugRaw_;
	DetectionDebug debugInfo_;
	bool haveDebugSnapshot_ = false;

	mutable std::mutex jobMutex_;
	std::condition_variable jobCv_;
	AnalysisFrame job_;
	bool hasJob_ = false;
	bool stopWorker_ = false;
	std::thread worker_;

	std::atomic<AnalysisState> state_{AnalysisState::Idle};
	std::atomic<CaptureStage> captureStage_{CaptureStage::Idle};
	std::atomic<bool> analysisActive_{false};
	std::atomic<bool> pendingRequest_{false};
	/* In-flight analysis came from Analyze Now: skip the stabilizer repeat confirmations. */
	std::atomic<bool> currentIsManual_{false};
	std::atomic<bool> pendingIsManual_{false};
	std::atomic<bool> shuttingDown_{false};
	std::atomic<bool> started_{false};
	std::atomic<bool> debugEnabled_{false};
	std::atomic<bool> captureReferencesRequested_{false};
	/* High 32 bits: logical slot + 1; low 32 bits: detected tile + 1. */
	std::atomic<uint64_t> slotReferenceRequest_{0};

	/* Hot-path mirrors of settings_ so the render callback avoids settingsMutex_. */
	std::atomic<AnalysisMode> mode_{AnalysisMode::Automatic};
	std::atomic<int> intervalSeconds_{kDefaultIntervalSeconds};
	std::atomic<int> analysisWidthSetting_{kDefaultAnalysisWidth};

	std::atomic<uint64_t> appliedRevision_{0};
	std::atomic<uint64_t> trackingRevision_{0};
	std::atomic<int> unmatchedTileCount_{0};
	std::atomic<int64_t> nextDueNs_{0};
	std::atomic<int64_t> resizeHoldUntilNs_{0};
	/* watchedWidth_ << 32 | watchedHeight_, mirrored for other threads. */
	std::atomic<uint64_t> watchedSize_{0};
	std::atomic<int> detectedTileCount_{0};
	std::atomic<int> pendingMatchCount_{0};
	std::atomic<int> appliedTileCount_{0};
	std::atomic<uint32_t> lastAnalysisWidth_{0};
	std::atomic<uint32_t> lastAnalysisHeight_{0};
	std::atomic<int64_t> lastDurationMs_{0};
	std::atomic<uint64_t> analysisCount_{0};
	std::atomic<uint64_t> failureCount_{0};
	std::atomic<float> lastConfidence_{0.0f};
};

} // namespace dac
