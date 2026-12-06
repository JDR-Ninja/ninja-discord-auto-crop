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

#include "frame-capture.hpp"

#include <algorithm>
#include <cstring>

namespace dac {

namespace {

/* Never upscales; keeps aspect, even edges and at least 16 px. */
void ComputeAnalysisSize(uint32_t sourceWidth, uint32_t sourceHeight, int requestedWidth, uint32_t &outWidth,
			 uint32_t &outHeight)
{
	const uint32_t width = std::min<uint32_t>(static_cast<uint32_t>(std::max(requestedWidth, kMinAnalysisWidth)),
						  sourceWidth);

	const double scale = static_cast<double>(width) / static_cast<double>(sourceWidth);
	uint32_t height = static_cast<uint32_t>(static_cast<double>(sourceHeight) * scale + 0.5);

	outWidth = std::max<uint32_t>(width & ~1u, 16u);
	outHeight = std::max<uint32_t>(height & ~1u, 16u);
}

} // namespace

bool FrameCapture::Stage(obs_source_t *source, int analysisWidth, std::string &error)
{
	pending_ = false;

	if (!source) {
		error = "No input source";
		return false;
	}

	const uint32_t sourceWidth = obs_source_get_width(source);
	const uint32_t sourceHeight = obs_source_get_height(source);
	if (sourceWidth == 0 || sourceHeight == 0) {
		error = "Input source reports a zero size";
		return false;
	}

	uint32_t width = 0;
	uint32_t height = 0;
	ComputeAnalysisSize(sourceWidth, sourceHeight, analysisWidth, width, height);

	if (!RenderSourceScaled(render_, source, width, height)) {
		error = "Unable to render the input source into the analysis texture";
		return false;
	}

	gs_texture_t *texture = gs_texrender_get_texture(render_.Get());
	if (!texture) {
		error = "Analysis texture is unavailable";
		return false;
	}

	if (!stage_.Ensure(width, height, GS_RGBA)) {
		error = "Unable to allocate the staging surface";
		return false;
	}

	gs_stage_texture(stage_.Get(), texture);

	stagedWidth_ = width;
	stagedHeight_ = height;
	sourceWidth_ = sourceWidth;
	sourceHeight_ = sourceHeight;
	pending_ = true;
	return true;
}

bool FrameCapture::Retrieve(AnalysisFrame &frame, std::string &error)
{
	if (!pending_) {
		error = "No staged frame";
		return false;
	}

	pending_ = false;

	if (!stage_ || stagedWidth_ == 0 || stagedHeight_ == 0) {
		error = "Staging surface disappeared";
		return false;
	}

	StageSurfaceMap map(stage_.Get());
	if (!map.IsMapped()) {
		error = "Unable to map the staging surface";
		return false;
	}

	const uint32_t rowBytes = stagedWidth_ * 4u;
	const uint32_t linesize = map.LineSize();
	if (linesize < rowBytes) {
		error = "Staging surface stride is smaller than the row size";
		return false;
	}

	frame.width = stagedWidth_;
	frame.height = stagedHeight_;
	frame.sourceWidth = sourceWidth_;
	frame.sourceHeight = sourceHeight_;
	frame.rgba.resize(static_cast<size_t>(rowBytes) * stagedHeight_);

	const uint8_t *src = map.Data();
	uint8_t *dst = frame.rgba.data();
	for (uint32_t y = 0; y < stagedHeight_; ++y) {
		std::memcpy(dst, src, rowBytes);
		src += linesize;
		dst += rowBytes;
	}

	return true;
}

void FrameCapture::DestroyInContext()
{
	pending_ = false;
	render_.DestroyInContext();
	stage_.DestroyInContext();
	stagedWidth_ = 0;
	stagedHeight_ = 0;
}

void FrameCapture::Destroy()
{
	pending_ = false;
	render_.Destroy();
	stage_.Destroy();
	stagedWidth_ = 0;
	stagedHeight_ = 0;
}

} // namespace dac
