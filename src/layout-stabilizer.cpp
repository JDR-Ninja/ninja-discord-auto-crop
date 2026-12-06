/*
Ninja Discord Auto Crop — layout stabilization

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

#include "layout-stabilizer.hpp"

#include <algorithm>
#include <cmath>

namespace dac {

namespace {

/* Two rects are "the same tile" when every edge agrees within this fraction of the
 * frame (about 38 px at 1920 wide), absorbing hover animations but not a re-layout. */
constexpr float kMatchTolerance = 0.02f;

/* Rejects a detection whose tiles overlap: a real grid never does, so an
 * overlap means the segmentation went wrong somewhere. */
constexpr float kMaximumOverlapRatio = 0.20f;

bool RectsMatch(const NormalizedRect &a, const NormalizedRect &b, float tolerance)
{
	return std::fabs(a.x - b.x) <= tolerance && std::fabs(a.y - b.y) <= tolerance &&
	       std::fabs(a.width - b.width) <= tolerance && std::fabs(a.height - b.height) <= tolerance;
}

bool LayoutsMatch(const DetectionResult &a, const DetectionResult &b, float tolerance)
{
	if (a.tiles.size() != b.tiles.size())
		return false;

	for (size_t i = 0; i < a.tiles.size(); ++i) {
		if (a.tiles[i].logicalSlot != b.tiles[i].logicalSlot)
			return false;
		if (!RectsMatch(a.tiles[i].rect, b.tiles[i].rect, tolerance))
			return false;
	}
	return true;
}

float OverlapArea(const NormalizedRect &a, const NormalizedRect &b)
{
	const float x = std::max(0.0f, std::min(a.Right(), b.Right()) - std::max(a.x, b.x));
	const float y = std::max(0.0f, std::min(a.Bottom(), b.Bottom()) - std::max(a.y, b.y));
	return x * y;
}

/* Analysis worker thread. */
bool SameInputSize(const DetectionResult &a, const DetectionResult &b)
{
	return a.sourceWidth == b.sourceWidth && a.sourceHeight == b.sourceHeight;
}

bool IsPlausibleLayout(const DetectionResult &result, std::string &reason)
{
	if (result.tiles.empty()) {
		reason = "no tiles detected";
		return false;
	}

	if (result.sourceWidth == 0 || result.sourceHeight == 0) {
		reason = "detection carries no source dimensions";
		return false;
	}

	if (result.tiles.size() > static_cast<size_t>(kMaxParticipantSlots)) {
		reason = "more tiles than the plugin supports";
		return false;
	}

	for (const DetectedTile &tile : result.tiles) {
		if (!tile.rect.IsValid()) {
			reason = "a detected rectangle falls outside the frame";
			return false;
		}
	}

	for (size_t i = 0; i < result.tiles.size(); ++i) {
		for (size_t j = i + 1; j < result.tiles.size(); ++j) {
			const float overlap = OverlapArea(result.tiles[i].rect, result.tiles[j].rect);
			const float smaller = std::min(result.tiles[i].rect.Area(), result.tiles[j].rect.Area());
			if (smaller > 0.0f && overlap / smaller > kMaximumOverlapRatio) {
				reason = "detected rectangles overlap";
				return false;
			}
		}
	}

	return true;
}

} // namespace

void LayoutStabilizer::Reset()
{
	applied_.reset();
	pending_ = DetectionResult{};
	havePending_ = false;
	pendingCount_ = 0;
	haveFullDetection_ = false;
	/* revision_ deliberately keeps counting up: participant sources use it
	 * to notice that the layout changed, so it must never go backwards. */
}

DetectionResultPtr LayoutStabilizer::Submit(const DetectionResult &candidate, TimePoint now, Outcome &outcome,
					    bool applyImmediately, bool skipShrinkDelay)
{
	outcome = Outcome{};

	std::string reason;
	if (!IsPlausibleLayout(candidate, reason)) {
		outcome.reason = reason;
		havePending_ = false;
		pendingCount_ = 0;
		return nullptr;
	}

	if (candidate.overallConfidence < settings_.minimumConfidence) {
		outcome.reason = "confidence below the configured minimum";
		havePending_ = false;
		pendingCount_ = 0;
		return nullptr;
	}

	outcome.accepted = true;

	/* Any accepted detection that still shows the full house resets the
	 * shrink timer, even before it has been confirmed. */
	const size_t appliedCount = applied_ ? applied_->tiles.size() : 0;
	if (candidate.tiles.size() >= appliedCount) {
		lastFullDetection_ = now;
		haveFullDetection_ = true;
	}

	/* Normalized rectangles are only comparable for the same input size: a
	 * resized window means Discord reflowed, even if the proportions match. */
	if (havePending_ && SameInputSize(pending_, candidate) && LayoutsMatch(pending_, candidate, kMatchTolerance)) {
		++pendingCount_;
	} else {
		pending_ = candidate;
		pendingCount_ = 1;
		havePending_ = true;
	}
	outcome.pendingMatches = pendingCount_;

	if (!applyImmediately && pendingCount_ < settings_.confirmationsRequired) {
		outcome.reason = "awaiting confirmation";
		return nullptr;
	}

	/* An identical layout at a new input size must still be published, or the
	 * participant sources would keep treating the applied result as stale. */
	if (applied_ && SameInputSize(*applied_, pending_) && LayoutsMatch(*applied_, pending_, kMatchTolerance)) {
		outcome.reason = "layout unchanged";
		return nullptr;
	}

	if (!applyImmediately && !skipShrinkDelay && applied_ && pending_.tiles.size() < appliedCount) {
		const auto delay = std::chrono::seconds(settings_.disappearanceDelaySeconds);
		if (!haveFullDetection_) {
			lastFullDetection_ = now;
			haveFullDetection_ = true;
		}
		if (now - lastFullDetection_ < delay) {
			const auto remaining =
				std::chrono::duration_cast<std::chrono::seconds>(delay - (now - lastFullDetection_));
			outcome.reason = "holding " + std::to_string(appliedCount) + " tiles for another " +
					 std::to_string(remaining.count()) + "s";
			return nullptr;
		}
	}

	auto applied = std::make_shared<DetectionResult>(pending_);
	applied->revision = ++revision_;

	applied_ = applied;
	havePending_ = false;
	pendingCount_ = 0;
	lastFullDetection_ = now;
	haveFullDetection_ = true;

	outcome.applied = true;
	outcome.reason = "layout applied";
	return applied;
}

} // namespace dac
