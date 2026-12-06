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

#include "source-renderer.hpp"
#include "plugin-support.h"

#include <graphics/vec4.h>

#include <cmath>

namespace dac {

uint64_t PackRect(const PixelRect &rect)
{
	const uint64_t x = rect.x > kMaxCropExtent ? kMaxCropExtent : rect.x;
	const uint64_t y = rect.y > kMaxCropExtent ? kMaxCropExtent : rect.y;
	const uint64_t cx = rect.cx > kMaxCropExtent ? kMaxCropExtent : rect.cx;
	const uint64_t cy = rect.cy > kMaxCropExtent ? kMaxCropExtent : rect.cy;
	return (x << 48) | (y << 32) | (cx << 16) | cy;
}

PixelRect UnpackRect(uint64_t packed)
{
	PixelRect rect;
	rect.x = static_cast<uint32_t>((packed >> 48) & 0xFFFF);
	rect.y = static_cast<uint32_t>((packed >> 32) & 0xFFFF);
	rect.cx = static_cast<uint32_t>((packed >> 16) & 0xFFFF);
	rect.cy = static_cast<uint32_t>(packed & 0xFFFF);
	return rect;
}

PixelRect NormalizedToPixels(const NormalizedRect &rect, uint32_t width, uint32_t height)
{
	PixelRect out;
	if (width == 0 || height == 0)
		return out;

	const float fw = static_cast<float>(width);
	const float fh = static_cast<float>(height);

	float x0 = std::floor(Clamp(rect.x, 0.0f, 1.0f) * fw);
	float y0 = std::floor(Clamp(rect.y, 0.0f, 1.0f) * fh);
	float x1 = std::ceil(Clamp(rect.Right(), 0.0f, 1.0f) * fw);
	float y1 = std::ceil(Clamp(rect.Bottom(), 0.0f, 1.0f) * fh);

	if (x1 <= x0 || y1 <= y0)
		return out;

	out.x = static_cast<uint32_t>(x0);
	out.y = static_cast<uint32_t>(y0);
	out.cx = static_cast<uint32_t>(x1 - x0);
	out.cy = static_cast<uint32_t>(y1 - y0);

	if (out.x >= width || out.y >= height)
		return PixelRect{};
	if (out.x + out.cx > width)
		out.cx = width - out.x;
	if (out.y + out.cy > height)
		out.cy = height - out.y;
	if (out.cx > kMaxCropExtent)
		out.cx = kMaxCropExtent;
	if (out.cy > kMaxCropExtent)
		out.cy = kMaxCropExtent;

	return out;
}

gs_texture_t *SharedSourceTexture::Acquire(obs_source_t *source, uint32_t &widthOut, uint32_t &heightOut)
{
	widthOut = 0;
	heightOut = 0;

	if (!source)
		return nullptr;

	const uint32_t sourceWidth = obs_source_get_width(source);
	const uint32_t sourceHeight = obs_source_get_height(source);
	if (sourceWidth == 0 || sourceHeight == 0)
		return nullptr;

	/* obs_get_video_frame_time() is constant within a frame, so it is the cache key: the
	 * first participant source to draw pays for the composite. */
	const uint64_t frameTime = obs_get_video_frame_time();
	const bool cacheHit = haveTexture_ && frameTime == lastFrameTime_ && sourceWidth == width_ &&
			      sourceHeight == height_;

	if (cacheHit) {
		gs_texture_t *cached = gs_texrender_get_texture(render_.Get());
		if (cached) {
			widthOut = width_;
			heightOut = height_;
			return cached;
		}
		haveTexture_ = false;
	}

	if (!render_.Ensure(GS_RGBA, GS_ZS_NONE)) {
		obs_log(LOG_WARNING, "Failed to create the shared input texrender");
		return nullptr;
	}

	gs_texrender_reset(render_.Get());
	if (!gs_texrender_begin(render_.Get(), sourceWidth, sourceHeight)) {
		haveTexture_ = false;
		return nullptr;
	}

	{
		const bool previousSrgb = gs_framebuffer_srgb_enabled();
		gs_enable_framebuffer_srgb(true);

		struct vec4 clear;
		vec4_zero(&clear);
		gs_clear(GS_CLEAR_COLOR, &clear, 0.0f, 0);

		gs_ortho(0.0f, static_cast<float>(sourceWidth), 0.0f, static_cast<float>(sourceHeight), -100.0f,
			 100.0f);

		/* Overwrite, do not blend, to preserve the source's alpha. */
		ScopedBlendState blend;
		gs_blend_function(GS_BLEND_ONE, GS_BLEND_ZERO);

		obs_source_video_render(source);

		gs_enable_framebuffer_srgb(previousSrgb);
	}

	gs_texrender_end(render_.Get());

	width_ = sourceWidth;
	height_ = sourceHeight;
	lastFrameTime_ = frameTime;
	haveTexture_ = true;

	gs_texture_t *texture = gs_texrender_get_texture(render_.Get());
	if (!texture) {
		haveTexture_ = false;
		return nullptr;
	}

	widthOut = width_;
	heightOut = height_;
	return texture;
}

void SharedSourceTexture::DestroyInContext()
{
	render_.DestroyInContext();
	haveTexture_ = false;
	width_ = 0;
	height_ = 0;
}

void SharedSourceTexture::Destroy()
{
	render_.Destroy();
	haveTexture_ = false;
	width_ = 0;
	height_ = 0;
}

bool RenderSourceScaled(TexRender &target, obs_source_t *source, uint32_t targetWidth, uint32_t targetHeight)
{
	if (!source || targetWidth == 0 || targetHeight == 0)
		return false;

	const uint32_t sourceWidth = obs_source_get_width(source);
	const uint32_t sourceHeight = obs_source_get_height(source);
	if (sourceWidth == 0 || sourceHeight == 0)
		return false;

	if (!target.Ensure(GS_RGBA, GS_ZS_NONE))
		return false;

	gs_texrender_reset(target.Get());
	if (!gs_texrender_begin(target.Get(), targetWidth, targetHeight))
		return false;

	{
		const bool previousSrgb = gs_framebuffer_srgb_enabled();
		gs_enable_framebuffer_srgb(true);

		struct vec4 clear;
		vec4_zero(&clear);
		gs_clear(GS_CLEAR_COLOR, &clear, 0.0f, 0);

		/* Viewport is target-sized while the projection spans the source, so the GPU downscales in one pass. */
		gs_ortho(0.0f, static_cast<float>(sourceWidth), 0.0f, static_cast<float>(sourceHeight), -100.0f,
			 100.0f);

		ScopedBlendState blend;
		gs_blend_function(GS_BLEND_ONE, GS_BLEND_ZERO);

		obs_source_video_render(source);

		gs_enable_framebuffer_srgb(previousSrgb);
	}

	gs_texrender_end(target.Get());
	return true;
}

void DrawTextureSubRegion(gs_texture_t *texture, const PixelRect &rect)
{
	if (!texture || rect.IsEmpty())
		return;

	gs_effect_t *effect = obs_get_base_effect(OBS_EFFECT_DEFAULT);
	if (!effect)
		return;

	gs_eparam_t *image = gs_effect_get_param_by_name(effect, "image");
	if (!image)
		return;

	const bool previousSrgb = gs_framebuffer_srgb_enabled();
	gs_enable_framebuffer_srgb(true);

	gs_effect_set_texture_srgb(image, texture);

	while (gs_effect_loop(effect, "Draw"))
		gs_draw_sprite_subregion(texture, 0, rect.x, rect.y, rect.cx, rect.cy);

	gs_enable_framebuffer_srgb(previousSrgb);
}

void DrawSolidRect(uint32_t width, uint32_t height, uint32_t color)
{
	if (width == 0 || height == 0)
		return;

	gs_effect_t *solid = obs_get_base_effect(OBS_EFFECT_SOLID);
	if (!solid)
		return;

	gs_eparam_t *colorParam = gs_effect_get_param_by_name(solid, "color");
	gs_technique_t *technique = gs_effect_get_technique(solid, "Solid");
	if (!colorParam || !technique)
		return;

	struct vec4 value;
	vec4_from_rgba(&value, color);
	gs_effect_set_vec4(colorParam, &value);

	gs_technique_begin(technique);
	gs_technique_begin_pass(technique, 0);
	gs_draw_sprite(nullptr, 0, width, height);
	gs_technique_end_pass(technique);
	gs_technique_end(technique);
}

} // namespace dac
