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

#pragma once

#include "plugin-types.hpp"

#include <chrono>
#include <string>

namespace dac {

/*
 * Turns noisy detections into a layout that only changes when Discord really did.
 * Brakes: a confidence gate; N consecutive matching detections before a new layout
 * applies; and a shrink delay (fewer tiles than live waits `disappearanceDelaySeconds`).
 * Growth is not delayed, so a camera turning on appears promptly while a tile
 * flickering out mid-transition does not tear the scene apart.
 *
 * Thread ownership: the analysis worker thread, one call at a time. The manager
 * owns the published copy of the result.
 */
class LayoutStabilizer {
public:
	using Clock = std::chrono::steady_clock;
	using TimePoint = Clock::time_point;

	struct Outcome {
		bool applied = false;
		bool accepted = false; /* passed the validity + confidence gates */
		int pendingMatches = 0;
		std::string reason;
	};

	void UpdateSettings(const AnalyzerSettings &settings) { settings_ = settings; }

	/* Feeds one raw detection in; returns the layout to publish or nullptr.
	 * `applyImmediately` skips confirmation and shrink delay (user pressed Analyze Now);
	 * the validity and confidence gates still apply.
	 * `skipShrinkDelay` bypasses only the old-layout hold: identity tracking needs it
	 * because stale rectangles can show the wrong participant after a reflow. */
	DetectionResultPtr Submit(const DetectionResult &candidate, TimePoint now, Outcome &outcome,
				  bool applyImmediately = false, bool skipShrinkDelay = false);

	/* Drops the live layout and all history (input source changed or vanished). */
	void Reset();

	int PendingMatches() const { return pendingCount_; }
	int AppliedTileCount() const { return applied_ ? static_cast<int>(applied_->tiles.size()) : 0; }
	DetectionResultPtr Applied() const { return applied_; }

private:
	AnalyzerSettings settings_{};

	DetectionResultPtr applied_;
	DetectionResult pending_{};
	bool havePending_ = false;
	int pendingCount_ = 0;
	uint64_t revision_ = 0;

	/* Last time a valid detection showed at least as many tiles as the live layout. */
	TimePoint lastFullDetection_{};
	bool haveFullDetection_ = false;
};

} // namespace dac
