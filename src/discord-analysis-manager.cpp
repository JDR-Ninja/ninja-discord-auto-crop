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

#include "discord-analysis-manager.hpp"
#include "plugin-support.h"

#include <obs-module.h>
#include <util/threading.h>

#include <algorithm>
#include <cstring>
#include <utility>

namespace dac {

namespace {

std::atomic<AnalysisManager *> g_instance{nullptr};

int64_t ToNanoseconds(AnalysisManager::Clock::time_point point)
{
	return std::chrono::duration_cast<std::chrono::nanoseconds>(point.time_since_epoch()).count();
}

int64_t NowNanoseconds()
{
	return ToNanoseconds(AnalysisManager::Clock::now());
}

/* Re-analyse only once a resize has been stable this long: a drag-resize changes
 * size every frame and Discord needs a moment to reflow its grid. */
constexpr int64_t kResizeSettleNs = 300LL * 1000000LL;
/* How long sources may hide a stale crop after a resize: settle delay plus one
 * capture and detection, with margin. */
constexpr int64_t kResizeHoldNs = 3000LL * 1000000LL;

} // namespace

void AnalysisManager::Create()
{
	if (g_instance.load() != nullptr)
		return;
	g_instance.store(new AnalysisManager());
}

void AnalysisManager::Destroy()
{
	AnalysisManager *instance = g_instance.exchange(nullptr);
	if (!instance)
		return;

	instance->Shutdown();
	delete instance;
}

AnalysisManager *AnalysisManager::Instance()
{
	return g_instance.load(std::memory_order_acquire);
}

AnalysisManager::AnalysisManager()
{
	settings_.Validate();
	stabilizer_.UpdateSettings(settings_);
	mode_.store(settings_.mode);
	intervalSeconds_.store(settings_.intervalSeconds);
	analysisWidthSetting_.store(settings_.analysisWidth);
	debugEnabled_.store(settings_.debugEnabled);
}

AnalysisManager::~AnalysisManager()
{
	Shutdown();
}

void AnalysisManager::Start()
{
	bool expected = false;
	if (!started_.compare_exchange_strong(expected, true))
		return;

	{
		std::lock_guard<std::mutex> guard(jobMutex_);
		stopWorker_ = false;
	}

	worker_ = std::thread(&AnalysisManager::WorkerLoop, this);
	obs_add_tick_callback(&AnalysisManager::TickCallback, this);
	obs_add_main_render_callback(&AnalysisManager::MainRenderCallback, this);

	RestartCountdown();
	SetState(mode_.load() == AnalysisMode::Automatic ? AnalysisState::Waiting : AnalysisState::Idle);
	obs_log(LOG_INFO, "Analysis manager started");
}

void AnalysisManager::Shutdown()
{
	bool expected = false;
	if (!shuttingDown_.compare_exchange_strong(expected, true))
		return;

	if (started_.load()) {
		obs_remove_main_render_callback(&AnalysisManager::MainRenderCallback, this);
		obs_remove_tick_callback(&AnalysisManager::TickCallback, this);
	}

	{
		std::lock_guard<std::mutex> guard(jobMutex_);
		stopWorker_ = true;
		hasJob_ = false;
		job_ = AnalysisFrame{};
	}
	jobCv_.notify_all();

	if (worker_.joinable())
		worker_.join();

	{
		std::lock_guard<std::mutex> guard(sourceMutex_);
		DisconnectSourceSignalsLocked();

		if (showingIncremented_) {
			OBSSourceAutoRelease source = obs_weak_source_get_source(weakInput_);
			if (source)
				obs_source_dec_showing(source);
			showingIncremented_ = false;
		}

		weakInput_ = nullptr;
	}

	/* Free GPU objects while graphics is still alive (why the frontend EXIT event drives shutdown). */
	if (obs_get_video()) {
		GraphicsContext context;
		capture_.DestroyInContext();
		sharedTexture_.DestroyInContext();
	}

	{
		std::lock_guard<std::mutex> guard(resultMutex_);
		applied_.reset();
	}

	{
		std::lock_guard<std::mutex> guard(debugMutex_);
		debugFrame_ = AnalysisFrame{};
		debugRaw_ = DetectionResult{};
		debugInfo_ = DetectionDebug{};
		haveDebugSnapshot_ = false;
	}

	started_.store(false);
	obs_log(LOG_INFO, "Analysis manager stopped");
}

AnalyzerSettings AnalysisManager::Settings() const
{
	std::lock_guard<std::mutex> guard(settingsMutex_);
	return settings_;
}

void AnalysisManager::UpdateSettings(const AnalyzerSettings &settings)
{
	AnalyzerSettings validated = settings;
	validated.Validate();

	AnalysisMode previousMode;
	{
		std::lock_guard<std::mutex> guard(settingsMutex_);
		previousMode = settings_.mode;
		settings_ = validated;
	}

	mode_.store(validated.mode);
	intervalSeconds_.store(validated.intervalSeconds);
	analysisWidthSetting_.store(validated.analysisWidth);
	debugEnabled_.store(validated.debugEnabled);

	/* Worker-owned; it copies this at the start of each detection, so a one-pass-late change is harmless. */
	{
		std::lock_guard<std::mutex> guard(jobMutex_);
		stabilizer_.UpdateSettings(validated);
	}

	if (validated.mode == AnalysisMode::Automatic) {
		RestartCountdown();
		if (state_.load() == AnalysisState::Idle)
			SetState(AnalysisState::Waiting);
	} else if (previousMode != AnalysisMode::Manual) {
		if (state_.load() == AnalysisState::Waiting)
			SetState(appliedRevision_.load() > 0 ? AnalysisState::Applied : AnalysisState::Idle);
	}
}

void AnalysisManager::SetTrackingConfig(const ParticipantTrackingConfig &config)
{
	std::lock_guard<std::mutex> guard(jobMutex_);
	tracker_.SetConfig(config);
	unmatchedTileCount_.store(0);
}

ParticipantTrackingConfig AnalysisManager::TrackingConfig() const
{
	std::lock_guard<std::mutex> guard(jobMutex_);
	return tracker_.Config();
}

std::vector<ParticipantTrackingSlot> AnalysisManager::TrackingSlots(int count) const
{
	std::lock_guard<std::mutex> guard(jobMutex_);
	return tracker_.Slots(count);
}

void AnalysisManager::RequestReferenceCapture()
{
	captureReferencesRequested_.store(true, std::memory_order_release);
	RequestAnalysis(true);
}

bool AnalysisManager::RequestSlotReferenceCapture(int detectedTile, int logicalSlot)
{
	if (detectedTile < 0 || detectedTile >= kMaxParticipantSlots || logicalSlot < 0 ||
	    logicalSlot >= kMaxParticipantSlots)
		return false;

	const uint64_t request = (static_cast<uint64_t>(static_cast<uint32_t>(logicalSlot + 1)) << 32u) |
				 static_cast<uint32_t>(detectedTile + 1);
	slotReferenceRequest_.store(request, std::memory_order_release);
	RequestAnalysis(true);
	return true;
}

void AnalysisManager::SetParticipantLabel(int logicalSlot, const std::string &label)
{
	{
		std::lock_guard<std::mutex> guard(jobMutex_);
		tracker_.SetLabel(logicalSlot, label);
	}
	trackingRevision_.fetch_add(1, std::memory_order_release);
}

void AnalysisManager::ClearParticipantReferences(int logicalSlot)
{
	{
		std::lock_guard<std::mutex> guard(jobMutex_);
		tracker_.ClearReferences(logicalSlot);
	}
	trackingRevision_.fetch_add(1, std::memory_order_release);
}

bool AnalysisManager::IsCompatibleInput(obs_source_t *source)
{
	if (!source)
		return false;

	const char *id = obs_source_get_unversioned_id(source);
	if (id && strcmp(id, kParticipantSourceId) == 0)
		return false; /* never analyse our own output */

	const enum obs_source_type type = obs_source_get_type(source);
	if (type != OBS_SOURCE_TYPE_INPUT && type != OBS_SOURCE_TYPE_SCENE)
		return false;

	return (obs_source_get_output_flags(source) & OBS_SOURCE_VIDEO) != 0;
}

void AnalysisManager::SetInputSource(obs_source_t *source)
{
	if (source && !IsCompatibleInput(source)) {
		obs_log(LOG_WARNING, "Rejected an incompatible analyser input source");
		return;
	}

	{
		std::lock_guard<std::mutex> guard(sourceMutex_);

		OBSSourceAutoRelease previous = obs_weak_source_get_source(weakInput_);
		if (previous && source && previous.Get() == source)
			return;

		DisconnectSourceSignalsLocked();

		if (showingIncremented_) {
			if (previous)
				obs_source_dec_showing(previous);
			showingIncremented_ = false;
		}

		if (source) {
			weakInput_ = OBSGetWeakRef(source);
			const char *name = obs_source_get_name(source);
			inputName_ = name ? name : "";
			ConnectSourceSignalsLocked(source);
			obs_source_inc_showing(source);
			showingIncremented_ = true;
		} else {
			weakInput_ = nullptr;
			inputName_.clear();
		}
	}

	captureStage_.store(CaptureStage::Idle);

	{
		std::lock_guard<std::mutex> guard(jobMutex_);
		stabilizer_.Reset();
		tracker_.ResetTransient();
	}

	{
		std::lock_guard<std::mutex> guard(resultMutex_);
		applied_.reset();
	}
	appliedTileCount_.store(0);
	detectedTileCount_.store(0);
	pendingMatchCount_.store(0);

	if (source) {
		obs_log(LOG_INFO, "Analyser input set to '%s'", obs_source_get_name(source));
		SetStatusMessage("Input source selected");
		SetState(mode_.load() == AnalysisMode::Automatic ? AnalysisState::Waiting : AnalysisState::Idle);
		RestartCountdown();
	} else {
		SetStatusMessage("No input source selected");
		SetState(AnalysisState::Idle);
	}
}

void AnalysisManager::SetInputSourceByName(const char *name)
{
	if (!name || !*name) {
		SetInputSource(nullptr);
		{
			std::lock_guard<std::mutex> guard(sourceMutex_);
			inputName_.clear();
		}
		return;
	}

	OBSSourceAutoRelease source = obs_get_source_by_name(name);
	if (!source) {
		/* Remember the name anyway: the scene collection may still be loading. */
		{
			std::lock_guard<std::mutex> guard(sourceMutex_);
			inputName_ = name;
		}
		SetStatusMessage(std::string("Waiting for source '") + name + "'");
		return;
	}

	SetInputSource(source);
}

void AnalysisManager::ReacquireInputByName()
{
	std::string name;
	{
		std::lock_guard<std::mutex> guard(sourceMutex_);
		OBSSourceAutoRelease current = obs_weak_source_get_source(weakInput_);
		if (current)
			return;
		name = inputName_;
	}

	if (name.empty())
		return;

	OBSSourceAutoRelease source = obs_get_source_by_name(name.c_str());
	if (source) {
		SetInputSource(source);
		obs_log(LOG_INFO, "Re-attached the analyser to '%s'", name.c_str());
	}
}

std::string AnalysisManager::InputSourceName() const
{
	std::lock_guard<std::mutex> guard(sourceMutex_);
	return inputName_;
}

OBSSourceAutoRelease AnalysisManager::AcquireInput() const
{
	std::lock_guard<std::mutex> guard(sourceMutex_);
	return OBSSourceAutoRelease(obs_weak_source_get_source(weakInput_));
}

void AnalysisManager::ConnectSourceSignalsLocked(obs_source_t *source)
{
	signal_handler_t *handler = obs_source_get_signal_handler(source);
	if (!handler)
		return;

	signal_handler_connect(handler, "rename", &AnalysisManager::OnSourceRenamed, this);
	signal_handler_connect(handler, "remove", &AnalysisManager::OnSourceRemoved, this);
	signalsConnected_ = true;
}

void AnalysisManager::DisconnectSourceSignalsLocked()
{
	if (!signalsConnected_)
		return;

	OBSSourceAutoRelease source = obs_weak_source_get_source(weakInput_);
	if (source) {
		signal_handler_t *handler = obs_source_get_signal_handler(source);
		if (handler) {
			signal_handler_disconnect(handler, "rename", &AnalysisManager::OnSourceRenamed, this);
			signal_handler_disconnect(handler, "remove", &AnalysisManager::OnSourceRemoved, this);
		}
	}

	signalsConnected_ = false;
}

void AnalysisManager::OnSourceRenamed(void *param, calldata_t *data)
{
	auto *self = static_cast<AnalysisManager *>(param);
	if (!self || self->IsShuttingDown())
		return;

	const char *newName = calldata_string(data, "new_name");
	if (!newName)
		return;

	{
		std::lock_guard<std::mutex> guard(self->sourceMutex_);
		self->inputName_ = newName;
	}

	obs_log(LOG_INFO, "Analyser input renamed to '%s'", newName);
}

void AnalysisManager::OnSourceRemoved(void *param, calldata_t *data)
{
	UNUSED_PARAMETER(data);

	auto *self = static_cast<AnalysisManager *>(param);
	if (!self || self->IsShuttingDown())
		return;

	obs_log(LOG_INFO, "Analyser input source was removed");
	self->SetStatusMessage("Input source was removed");
	self->SetState(AnalysisState::Error);
}

void AnalysisManager::RequestAnalysis(bool manual)
{
	if (IsShuttingDown() || !started_.load())
		return;

	if (manual)
		RestartCountdown();

	{
		OBSSourceAutoRelease source = AcquireInput();
		if (!source) {
			ReacquireInputByName();
			OBSSourceAutoRelease retry = AcquireInput();
			if (!retry) {
				SetStatusMessage("No input source selected");
				SetState(AnalysisState::Idle);
				RestartCountdown();
				return;
			}
		}
	}

	bool expected = false;
	if (!analysisActive_.compare_exchange_strong(expected, true)) {
		pendingRequest_.store(true);
		if (manual)
			pendingIsManual_.store(true);
		return;
	}

	currentIsManual_.store(manual);
	captureStage_.store(CaptureStage::WantFrame);
	SetState(AnalysisState::Capturing);
}

void AnalysisManager::RestartCountdown()
{
	const int interval = Clamp(intervalSeconds_.load(), kMinIntervalSeconds, kMaxIntervalSeconds);
	nextDueNs_.store(NowNanoseconds() + static_cast<int64_t>(interval) * 1000000000LL);
}

void AnalysisManager::SetState(AnalysisState state)
{
	state_.store(state);
}

void AnalysisManager::SetStatusMessage(const std::string &message)
{
	std::lock_guard<std::mutex> guard(statusMutex_);
	statusMessage_ = message;
}

/* Graphics thread. */

void AnalysisManager::MainRenderCallback(void *param, uint32_t cx, uint32_t cy)
{
	UNUSED_PARAMETER(cx);
	UNUSED_PARAMETER(cy);

	auto *self = static_cast<AnalysisManager *>(param);
	if (self)
		self->OnMainRender();
}

void AnalysisManager::OnMainRender()
{
	if (IsShuttingDown())
		return;

	TickTimer();
	ProcessCapture();
}

/* Graphics thread. libobs runs tick callbacks before any source's video_tick, so a
 * resize is noticed before participant sources resolve their crops. */
void AnalysisManager::TickCallback(void *param, float seconds)
{
	UNUSED_PARAMETER(seconds);

	auto *self = static_cast<AnalysisManager *>(param);
	if (self && !self->IsShuttingDown())
		self->WatchInputSize();
}

/* Graphics thread. Rectangles are normalized, so after a resize the old layout lands on
 * the wrong pixels; re-analyse as soon as the new size settles. */
void AnalysisManager::WatchInputSize()
{
	OBSSourceAutoRelease source = AcquireInput();
	if (!source)
		return;

	const uint32_t width = obs_source_get_width(source);
	const uint32_t height = obs_source_get_height(source);
	if (width == 0 || height == 0)
		return;

	const int64_t now = NowNanoseconds();
	const bool automatic = mode_.load() == AnalysisMode::Automatic;

	if (width != watchedWidth_ || height != watchedHeight_) {
		const bool firstSight = watchedWidth_ == 0 || watchedHeight_ == 0;
		watchedWidth_ = width;
		watchedHeight_ = height;
		watchedSize_.store((static_cast<uint64_t>(width) << 32) | height);
		if (firstSight)
			return;
		resizeSettleDueNs_ = now + kResizeSettleNs;
		if (automatic)
			resizeHoldUntilNs_.store(now + kResizeSettleNs + kResizeHoldNs);
		return;
	}

	if (resizeSettleDueNs_ == 0 || now < resizeSettleDueNs_)
		return;
	resizeSettleDueNs_ = 0;

	if (!automatic)
		return;

	DetectionResultPtr applied = AppliedResult();
	if (applied && applied->sourceWidth == width && applied->sourceHeight == height) {
		resizeHoldUntilNs_.store(0);
		return;
	}

	obs_log(LOG_INFO, "Input resized to %ux%u; analysing now", width, height);
	resizeHoldUntilNs_.store(now + kResizeHoldNs);
	/* Like Analyze Now, and also skips the shrink delay: the old layout is known to be wrong. */
	RequestAnalysis(true);
}

bool AnalysisManager::ResizeHoldActive(uint32_t inputWidth, uint32_t inputHeight) const
{
	if (mode_.load() != AnalysisMode::Automatic)
		return false;

	const uint64_t watched = watchedSize_.load();
	if (watched != 0 && watched != ((static_cast<uint64_t>(inputWidth) << 32) | inputHeight))
		return true; /* resized this frame; the watcher starts the hold next tick */

	const int64_t until = resizeHoldUntilNs_.load();
	return until != 0 && NowNanoseconds() < until;
}

void AnalysisManager::TickTimer()
{
	if (mode_.load() != AnalysisMode::Automatic)
		return;
	if (analysisActive_.load())
		return;

	const int64_t due = nextDueNs_.load();
	if (due == 0) {
		RestartCountdown();
		return;
	}

	if (NowNanoseconds() >= due)
		RequestAnalysis(false);
}

void AnalysisManager::ProcessCapture()
{
	switch (captureStage_.load()) {
	case CaptureStage::Idle:
		return;

	case CaptureStage::WantFrame: {
		OBSSourceAutoRelease source = AcquireInput();
		if (!source) {
			captureStage_.store(CaptureStage::Idle);
			FailAnalysis("Input source is no longer available");
			return;
		}

		std::string error;
		if (!capture_.Stage(source, analysisWidthSetting_.load(), error)) {
			captureStage_.store(CaptureStage::Idle);
			FailAnalysis(error);
			return;
		}

		captureStage_.store(CaptureStage::Staged);
		return;
	}

	case CaptureStage::Staged: {
		captureStage_.store(CaptureStage::Idle);

		AnalysisFrame frame;
		std::string error;
		if (!capture_.Retrieve(frame, error)) {
			FailAnalysis(error);
			return;
		}

		lastAnalysisWidth_.store(frame.width);
		lastAnalysisHeight_.store(frame.height);

		SetState(AnalysisState::Analyzing);
		SubmitJob(std::move(frame));
		return;
	}
	}
}

gs_texture_t *AnalysisManager::AcquireSharedInputTexture(uint32_t &width, uint32_t &height)
{
	width = 0;
	height = 0;

	if (IsShuttingDown())
		return nullptr;

	/* A scene input could contain one of our participant sources and re-enter from
	 * obs_source_video_render(); refuse the nested call. */
	if (renderingShared_)
		return nullptr;

	OBSSourceAutoRelease source = AcquireInput();
	if (!source)
		return nullptr;

	renderingShared_ = true;
	gs_texture_t *texture = sharedTexture_.Acquire(source, width, height);
	renderingShared_ = false;

	return texture;
}

/* Worker thread. */

void AnalysisManager::SubmitJob(AnalysisFrame &&frame)
{
	{
		std::lock_guard<std::mutex> guard(jobMutex_);
		if (stopWorker_)
			return;
		job_ = std::move(frame);
		hasJob_ = true;
	}
	jobCv_.notify_one();
}

void AnalysisManager::WorkerLoop()
{
	os_set_thread_name("ninja-discord-auto-crop analysis");

	for (;;) {
		AnalysisFrame frame;

		{
			std::unique_lock<std::mutex> lock(jobMutex_);
			jobCv_.wait(lock, [this] { return hasJob_ || stopWorker_; });

			if (stopWorker_)
				return;

			frame = std::move(job_);
			job_ = AnalysisFrame{};
			hasJob_ = false;
		}

		RunDetection(std::move(frame));
	}
}

void AnalysisManager::RunDetection(AnalysisFrame &&frame)
{
	if (!frame.IsValid()) {
		FailAnalysis("Captured frame is empty");
		return;
	}

	const AnalyzerSettings settings = Settings();
	const bool debug = settings.debugEnabled;

	const auto started = Clock::now();

	DetectionDebug debugInfo;
	DetectionResult raw = detector_.Detect(frame, settings.detector, debug ? &debugInfo : nullptr);

	const auto finished = Clock::now();
	const int64_t durationMs = std::chrono::duration_cast<std::chrono::milliseconds>(finished - started).count();

	raw.analysisDurationMs = durationMs;

	lastDurationMs_.store(durationMs);
	lastConfidence_.store(raw.overallConfidence);
	detectedTileCount_.store(static_cast<int>(raw.tiles.size()));
	analysisCount_.fetch_add(1);

	/* Analyze Now bypasses the repeat counter and shrink delay so one press suffices. */
	const bool manual = currentIsManual_.exchange(false);

	LayoutStabilizer::Outcome outcome;
	DetectionResultPtr applied;
	{
		/* jobMutex_ also guards the stabilizer and tracker, which only this thread plus
		 * UpdateSettings/Reset touch. The tracker never calls OBS APIs. */
		std::lock_guard<std::mutex> guard(jobMutex_);

		bool referencesChanged = false;
		if (captureReferencesRequested_.exchange(false, std::memory_order_acq_rel)) {
			const int captured = tracker_.CaptureAll(frame, raw, settings.maximumParticipantSources);
			referencesChanged = captured > 0;
			if (captured > 0)
				obs_log(LOG_INFO, "Captured %d persistent participant reference(s)", captured);
		}

		const uint64_t slotRequest = slotReferenceRequest_.exchange(0, std::memory_order_acq_rel);
		if (slotRequest != 0) {
			const int logicalSlot = static_cast<int>((slotRequest >> 32u) & 0xffffffffu) - 1;
			const int detectedTile = static_cast<int>(slotRequest & 0xffffffffu) - 1;
			if (tracker_.CaptureSlot(frame, raw, detectedTile, logicalSlot)) {
				referencesChanged = true;
				obs_log(LOG_INFO, "Replaced participant reference for slot %d from detected tile %d",
					logicalSlot + 1, detectedTile + 1);
			}
		}

		if (referencesChanged)
			trackingRevision_.fetch_add(1, std::memory_order_release);

		DetectionResult tracked = tracker_.Assign(frame, raw, settings.maximumParticipantSources);
		unmatchedTileCount_.store(tracker_.UnmatchedTileCount());
		stabilizer_.UpdateSettings(settings);
		/* A confident tracker knows which participant is absent; the ordinary shrink delay
		 * could show the wrong person after Discord reflows the grid. */
		applied = stabilizer_.Submit(tracked, finished, outcome, manual, tracker_.HasReferences());
	}

	pendingMatchCount_.store(outcome.pendingMatches);

	if (applied) {
		{
			std::lock_guard<std::mutex> guard(resultMutex_);
			applied_ = applied;
		}
		const int assignedTiles =
			static_cast<int>(std::count_if(applied->tiles.begin(), applied->tiles.end(),
						       [](const DetectedTile &tile) { return tile.logicalSlot >= 0; }));
		appliedTileCount_.store(assignedTiles);
		appliedRevision_.store(applied->revision, std::memory_order_release);

		obs_log(LOG_INFO, "Applied layout revision %llu with %d tile(s), confidence %.2f",
			static_cast<unsigned long long>(applied->revision), static_cast<int>(applied->tiles.size()),
			static_cast<double>(applied->overallConfidence));

		SetStatusMessage("Layout applied");
		SetState(AnalysisState::Applied);
	} else if (outcome.accepted) {
		SetStatusMessage(outcome.reason);
		SetState(appliedRevision_.load() > 0 ? AnalysisState::Applied : AnalysisState::PendingConfirmation);
	} else {
		SetStatusMessage(outcome.reason.empty() ? std::string("Detection rejected") : outcome.reason);
		if (appliedRevision_.load() == 0)
			SetState(AnalysisState::PendingConfirmation);
	}

	if (debug) {
		std::lock_guard<std::mutex> guard(debugMutex_);
		debugFrame_ = std::move(frame);
		debugRaw_ = raw;
		debugInfo_ = std::move(debugInfo);
		haveDebugSnapshot_ = true;
	} else {
		std::lock_guard<std::mutex> guard(debugMutex_);
		if (haveDebugSnapshot_) {
			debugFrame_ = AnalysisFrame{};
			debugRaw_ = DetectionResult{};
			debugInfo_ = DetectionDebug{};
			haveDebugSnapshot_ = false;
		}
	}

	FinishAnalysis();
}

void AnalysisManager::FinishAnalysis()
{
	analysisActive_.store(false);

	if (pendingRequest_.exchange(false)) {
		RequestAnalysis(pendingIsManual_.exchange(false));
		return;
	}

	RestartCountdown();

	if (mode_.load() == AnalysisMode::Automatic && state_.load() != AnalysisState::Error &&
	    appliedRevision_.load() == 0) {
		SetState(AnalysisState::Waiting);
	}
}

void AnalysisManager::FailAnalysis(const std::string &message)
{
	failureCount_.fetch_add(1);
	SetStatusMessage(message);
	SetState(AnalysisState::Error);

	/* Log only the first failure of a run. */
	if (failureCount_.load() % 20 == 1)
		obs_log(LOG_WARNING, "Analysis failed: %s", message.c_str());

	analysisActive_.store(false);
	pendingRequest_.store(false);
	RestartCountdown();
}

void AnalysisManager::ResetLayout()
{
	{
		std::lock_guard<std::mutex> guard(jobMutex_);
		stabilizer_.Reset();
		tracker_.ResetTransient();
	}
	{
		std::lock_guard<std::mutex> guard(resultMutex_);
		applied_.reset();
	}

	appliedTileCount_.store(0);
	detectedTileCount_.store(0);
	pendingMatchCount_.store(0);
	SetState(mode_.load() == AnalysisMode::Automatic ? AnalysisState::Waiting : AnalysisState::Idle);
}

DetectionResultPtr AnalysisManager::AppliedResult() const
{
	std::lock_guard<std::mutex> guard(resultMutex_);
	return applied_;
}

AnalysisStatus AnalysisManager::Status() const
{
	AnalysisStatus status;

	status.state = state_.load();
	status.mode = mode_.load();

	{
		std::lock_guard<std::mutex> guard(statusMutex_);
		status.message = statusMessage_;
	}

	{
		std::lock_guard<std::mutex> guard(sourceMutex_);
		status.inputSourceName = inputName_;
	}

	OBSSourceAutoRelease source = AcquireInput();
	status.inputValid = source != nullptr;
	if (source) {
		status.inputWidth = obs_source_get_width(source);
		status.inputHeight = obs_source_get_height(source);
	}

	status.analysisWidth = lastAnalysisWidth_.load();
	status.analysisHeight = lastAnalysisHeight_.load();
	status.detectedTileCount = detectedTileCount_.load();
	status.appliedTileCount = appliedTileCount_.load();
	status.pendingMatchCount = pendingMatchCount_.load();
	status.lastConfidence = lastConfidence_.load();
	status.lastAnalysisDurationMs = lastDurationMs_.load();
	status.appliedRevision = appliedRevision_.load();
	status.analysisCount = analysisCount_.load();
	status.failureCount = failureCount_.load();

	{
		std::lock_guard<std::mutex> guard(settingsMutex_);
		status.confirmationsRequired = settings_.confirmationsRequired;
	}

	if (status.mode == AnalysisMode::Automatic) {
		const int64_t remaining = nextDueNs_.load() - NowNanoseconds();
		status.secondsUntilNextAnalysis = remaining > 0 ? static_cast<double>(remaining) / 1e9 : 0.0;
	} else {
		status.secondsUntilNextAnalysis = 0.0;
	}

	return status;
}

bool AnalysisManager::CopyDebugSnapshot(AnalysisFrame &frame, DetectionResult &raw, DetectionDebug &debug) const
{
	std::lock_guard<std::mutex> guard(debugMutex_);
	if (!haveDebugSnapshot_ || !debugFrame_.IsValid())
		return false;

	frame = debugFrame_;
	raw = debugRaw_;
	debug = debugInfo_;
	return true;
}

} // namespace dac
