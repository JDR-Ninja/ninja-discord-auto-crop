/*
Ninja Discord Auto Crop — reduced-resolution frame acquisition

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

#include "obs-raii.hpp"
#include "plugin-types.hpp"
#include "source-renderer.hpp"

#include <string>

namespace dac {

/* Pulls a small RGBA image out of an OBS source. Graphics thread only: call from inside
 * a graphics context.
 *
 * Readback is split across two frames (Stage(), then Retrieve() on the next) because mapping
 * in the same frame would stall the CPU on the GPU. The extra latency is irrelevant at
 * analysis rates. */
class FrameCapture {
public:
	FrameCapture() = default;
	~FrameCapture() = default;

	FrameCapture(const FrameCapture &) = delete;
	FrameCapture &operator=(const FrameCapture &) = delete;

	/* Frame N: renders `source` at analysisWidth (aspect preserved) and starts the async copy. */
	bool Stage(obs_source_t *source, int analysisWidth, std::string &error);

	bool HasPendingStage() const { return pending_; }

	/* Frame N+1: maps and copies out. False and `error` when nothing is pending. */
	bool Retrieve(AnalysisFrame &frame, std::string &error);

	/* Drops any in-flight staging without touching the GPU. */
	void Cancel() { pending_ = false; }

	/* Graphics context required. */
	void DestroyInContext();
	void Destroy();

private:
	TexRender render_;
	StageSurface stage_;
	bool pending_ = false;
	uint32_t stagedWidth_ = 0;
	uint32_t stagedHeight_ = 0;
	uint32_t sourceWidth_ = 0;
	uint32_t sourceHeight_ = 0;
};

} // namespace dac
