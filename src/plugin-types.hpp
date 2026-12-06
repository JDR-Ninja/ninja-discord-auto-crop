/*
Ninja Discord Auto Crop — shared value types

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

#include <algorithm>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace dac {

inline constexpr const char *kParticipantSourceId = "discord_participant_source";
inline constexpr const char *kDockId = "discord_video_splitter_dock";
inline constexpr const char *kSaveDataKey = "discord_auto_crop";
inline constexpr const char *kParticipantNamePrefix = "Discord Participant ";

inline constexpr int kMinIntervalSeconds = 1;
inline constexpr int kMaxIntervalSeconds = 60;
inline constexpr int kDefaultIntervalSeconds = 5;

inline constexpr int kMinConfirmations = 1;
inline constexpr int kMaxConfirmations = 10;
inline constexpr int kDefaultConfirmations = 2;

inline constexpr int kMinDisappearanceSeconds = 0;
inline constexpr int kMaxDisappearanceSeconds = 120;
inline constexpr int kDefaultDisappearanceSeconds = 10;

inline constexpr int kMinParticipantSlots = 1;
inline constexpr int kMaxParticipantSlots = 32;
inline constexpr int kDefaultParticipantSlots = 8;

inline constexpr int kMinAnalysisWidth = 160;
inline constexpr int kMaxAnalysisWidth = 1280;
inline constexpr int kDefaultAnalysisWidth = 480;

/* Hard ceiling for a single tile edge, in pixels. Crop rectangles are packed
 * into 16 bits per component for lock-free publication to the render thread. */
inline constexpr uint32_t kMaxCropExtent = 65535;

template<typename T> constexpr T Clamp(T value, T low, T high)
{
	return (value < low) ? low : ((value > high) ? high : value);
}

/* Destination of a content x content image scaled to fit inside a box while
 * keeping its aspect ratio, centred ("contain"). Pure; any thread. */
struct FitRect {
	uint32_t x = 0;
	uint32_t y = 0;
	uint32_t cx = 0;
	uint32_t cy = 0;
};

inline FitRect FitInside(uint32_t contentWidth, uint32_t contentHeight, uint32_t boxWidth, uint32_t boxHeight)
{
	FitRect fit;
	if (contentWidth == 0 || contentHeight == 0 || boxWidth == 0 || boxHeight == 0)
		return fit;

	const uint64_t contentByBox = static_cast<uint64_t>(contentWidth) * boxHeight;
	const uint64_t boxByContent = static_cast<uint64_t>(boxWidth) * contentHeight;
	if (contentByBox >= boxByContent) {
		/* Content is wider than the box: full width, bars above and below. */
		fit.cx = boxWidth;
		fit.cy = static_cast<uint32_t>((boxByContent + contentWidth / 2) / contentWidth);
	} else {
		fit.cy = boxHeight;
		fit.cx = static_cast<uint32_t>((contentByBox + contentHeight / 2) / contentHeight);
	}
	fit.cx = Clamp(fit.cx, 1u, boxWidth);
	fit.cy = Clamp(fit.cy, 1u, boxHeight);
	fit.x = (boxWidth - fit.cx) / 2;
	fit.y = (boxHeight - fit.cy) / 2;
	return fit;
}

enum class AnalysisMode { Manual, Automatic };

enum class AnalysisState {
	Idle,                /* nothing configured / nothing to do        */
	Waiting,             /* automatic mode, counting down             */
	Capturing,           /* a reduced frame is being fetched from GPU */
	Analyzing,           /* worker thread is running the detector     */
	PendingConfirmation, /* a layout was detected, awaiting N matches */
	Applied,             /* a layout is live                          */
	Error                /* see AnalysisStatus::message               */
};

const char *ToString(AnalysisMode mode);
const char *ToString(AnalysisState state);
AnalysisMode ParseAnalysisMode(const char *text);

struct NormalizedRect {
	float x = 0.0f;
	float y = 0.0f;
	float width = 0.0f;
	float height = 0.0f;

	constexpr float Right() const { return x + width; }
	constexpr float Bottom() const { return y + height; }
	constexpr float Area() const { return width * height; }
	constexpr float CenterX() const { return x + width * 0.5f; }
	constexpr float CenterY() const { return y + height * 0.5f; }

	bool IsValid() const
	{
		return width > 0.0f && height > 0.0f && x >= -0.001f && y >= -0.001f && Right() <= 1.001f &&
		       Bottom() <= 1.001f;
	}
};

struct DetectedTile {
	NormalizedRect rect{};
	float confidence = 0.0f;
	int row = 0;
	int column = 0;
	/* Stable participant-source index set by ParticipantTracker; -1 from the detector. */
	int logicalSlot = -1;
};

/* Everything a participant source needs to render one crop. Published as a
 * shared_ptr<const DetectionResult>, never mutated, so any thread may read it. */
struct DetectionResult {
	uint64_t revision = 0;
	uint32_t sourceWidth = 0;
	uint32_t sourceHeight = 0;
	uint32_t analysisWidth = 0;
	uint32_t analysisHeight = 0;
	float overallConfidence = 0.0f;
	int rowCount = 0;
	int columnCount = 0;
	int64_t analysisDurationMs = 0;
	std::vector<DetectedTile> tiles;
};

using DetectionResultPtr = std::shared_ptr<const DetectionResult>;

/* All geometry values are normalized (0..1) against the analysis image so that
 * the detector is independent of the Discord window resolution. */
struct DetectorSettings {
	float minimumTileWidth = 0.08f;   /* reject candidates narrower than this  */
	float minimumTileHeight = 0.08f;  /* reject candidates shorter than this   */
	float minimumAspectRatio = 0.55f; /* w/h — rejects sidebars                */
	float maximumAspectRatio = 3.20f; /* w/h — rejects title/control bars      */
	/* Separators are found per rectangle, relative to the content inside it: a single
	 * global background luma fails because the pure-black letterbox and the lighter
	 * call area are two different blacks, and locking onto the letterbox turns every
	 * inter-tile gap into content and collapses the grid into one tile. */
	float minimumGapFraction = 0.0015f; /* smallest accepted inter-tile gap  */
	float maximumGapFraction = 0.40f;   /* used when scoring gap regularity  */
	float gapRelativeThreshold = 0.12f; /* share of the rect's luma spread   */
	float gapMaxDeviation = 0.020f;     /* a separator must also be flat     */
	float gapUniformityDelta = 0.05f;   /* below this spread: no separators  */
	/* Inside a rect cut out by separators, a separator line may be at most the parent
	 * separators' luma plus this share of 255 (keeps a camera-off avatar tile from passing as a gap). */
	float separatorLumaTolerance = 0.04f;
	/* The ceiling never drops below this share of 255 (see Cut in tile-detector.cpp). */
	float separatorNearBlack = 0.14f;
	float backgroundTolerance = 0.022f; /* content mask, used for fill ratio */
	float minimumFillRatio = 0.45f;     /* content pixels inside an accepted tile*/
	int maximumCutDepth = 6;            /* recursion limit for the XY-cut        */

	/* Region of interest, normalized against the full input frame. */
	float roiX = 0.0f;
	float roiY = 0.0f;
	float roiWidth = 1.0f;
	float roiHeight = 1.0f;

	void Validate();
};

struct AnalyzerSettings {
	AnalysisMode mode = AnalysisMode::Automatic;
	int intervalSeconds = kDefaultIntervalSeconds;
	int confirmationsRequired = kDefaultConfirmations;
	int disappearanceDelaySeconds = kDefaultDisappearanceSeconds;
	int maximumParticipantSources = kDefaultParticipantSlots;
	float minimumConfidence = 0.75f;
	int analysisWidth = kDefaultAnalysisWidth;
	bool debugEnabled = false;
	DetectorSettings detector{};

	void Validate();
};

struct AnalysisStatus {
	AnalysisState state = AnalysisState::Idle;
	AnalysisMode mode = AnalysisMode::Automatic;
	std::string message;
	std::string inputSourceName;
	bool inputValid = false;
	uint32_t inputWidth = 0;
	uint32_t inputHeight = 0;
	uint32_t analysisWidth = 0;
	uint32_t analysisHeight = 0;
	int detectedTileCount = 0; /* tiles in the last raw detection  */
	int appliedTileCount = 0;  /* tiles in the live layout         */
	int pendingMatchCount = 0; /* consecutive matching detections  */
	int confirmationsRequired = 0;
	float lastConfidence = 0.0f;
	int64_t lastAnalysisDurationMs = 0;
	uint64_t appliedRevision = 0;
	double secondsUntilNextAnalysis = 0.0;
	uint64_t analysisCount = 0;
	uint64_t failureCount = 0;
};

struct AnalysisFrame {
	std::vector<uint8_t> rgba; /* tightly packed, analysisWidth * 4 stride */
	uint32_t width = 0;
	uint32_t height = 0;
	uint32_t sourceWidth = 0;
	uint32_t sourceHeight = 0;

	bool IsValid() const
	{
		return width > 0 && height > 0 && rgba.size() >= static_cast<size_t>(width) * height * 4;
	}
};

} // namespace dac
