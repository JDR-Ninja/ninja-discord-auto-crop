/*
Ninja Discord Auto Crop — geometry based tile detector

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

#include <vector>

namespace dac {

struct DetectionDebug {
	uint8_t backgroundLuma = 0;
	uint8_t contentThreshold = 0;
	int rawLeafCount = 0;
	int rejectedLeafCount = 0;
	std::vector<NormalizedRect> rejected;
};

/*
 * Detects the participant tiles of a Discord grid layout with a recursive XY-cut
 * over a per-rectangle separator test (pure image geometry).
 *
 * Thread ownership: pure function of its inputs; the manager runs it on the
 * analysis worker thread. It touches no OBS API and no shared state.
 */
class TileDetector {
public:
	DetectionResult Detect(const AnalysisFrame &frame, const DetectorSettings &settings,
			       DetectionDebug *debug = nullptr) const;
};

} // namespace dac
