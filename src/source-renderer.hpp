/*
Ninja Discord Auto Crop — shared GPU rendering helpers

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

namespace dac {

struct PixelRect {
	uint32_t x = 0;
	uint32_t y = 0;
	uint32_t cx = 0;
	uint32_t cy = 0;

	bool IsEmpty() const { return cx == 0 || cy == 0; }
};

/* Packs a crop rect into one 64-bit word (16 bits per component, kMaxCropExtent) so the
 * render thread can publish it lock-free with no torn reads. */
uint64_t PackRect(const PixelRect &rect);
PixelRect UnpackRect(uint64_t packed);

/* Clamps to the image; returns an empty rect when degenerate. */
PixelRect NormalizedToPixels(const NormalizedRect &rect, uint32_t width, uint32_t height);

/* Renders one OBS source into an owned texrender at native resolution, cached for the rest of
 * the video frame so the Discord capture is composed once however many participant sources
 * are visible. Graphics thread only. */
class SharedSourceTexture {
public:
	SharedSourceTexture() = default;
	~SharedSourceTexture() = default;

	SharedSourceTexture(const SharedSourceTexture &) = delete;
	SharedSourceTexture &operator=(const SharedSourceTexture &) = delete;

	/* Graphics context required. Returns nullptr when the source cannot be rendered. */
	gs_texture_t *Acquire(obs_source_t *source, uint32_t &widthOut, uint32_t &heightOut);

	uint32_t Width() const { return width_; }
	uint32_t Height() const { return height_; }

	/* Graphics context required. */
	void DestroyInContext();
	void Destroy();

private:
	TexRender render_;
	uint32_t width_ = 0;
	uint32_t height_ = 0;
	uint64_t lastFrameTime_ = 0;
	bool haveTexture_ = false;
};

/* Graphics context required. */
bool RenderSourceScaled(TexRender &target, obs_source_t *source, uint32_t targetWidth, uint32_t targetHeight);

/* Draws a sub-rectangle of `texture` 1:1 with the default effect. Graphics context required. */
void DrawTextureSubRegion(gs_texture_t *texture, const PixelRect &rect);

/* Solid fill; colour is 0xAABBGGRR, the layout obs_data colour properties use. */
void DrawSolidRect(uint32_t width, uint32_t height, uint32_t color);

} // namespace dac
