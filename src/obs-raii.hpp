/*
Ninja Discord Auto Crop — RAII helpers for OBS and graphics resources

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

#include <obs.h>
#include <obs.hpp>

namespace dac {

/* <obs.hpp> already wraps sources and data (OBSSource copies take a new reference,
 * *AutoRelease adopts one). This covers the graphics objects it does not; create and
 * destroy them inside a graphics context. */

/* Recursive, so safe inside a render callback that already holds the context. */
class GraphicsContext {
public:
	GraphicsContext() { obs_enter_graphics(); }
	~GraphicsContext() { obs_leave_graphics(); }

	GraphicsContext(const GraphicsContext &) = delete;
	GraphicsContext &operator=(const GraphicsContext &) = delete;
};

class ScopedBlendState {
public:
	ScopedBlendState() { gs_blend_state_push(); }
	~ScopedBlendState() { gs_blend_state_pop(); }

	ScopedBlendState(const ScopedBlendState &) = delete;
	ScopedBlendState &operator=(const ScopedBlendState &) = delete;
};

/* Destroy() must run on the graphics thread; the destructor enters the context itself as a safety net. */
class TexRender {
public:
	TexRender() = default;

	~TexRender() { Destroy(); }

	TexRender(const TexRender &) = delete;
	TexRender &operator=(const TexRender &) = delete;

	/* Graphics context required. */
	bool Ensure(gs_color_format format = GS_RGBA, gs_zstencil_format zs = GS_ZS_NONE)
	{
		if (!texrender_)
			texrender_ = gs_texrender_create(format, zs);
		return texrender_ != nullptr;
	}

	/* Graphics context required. */
	void DestroyInContext()
	{
		if (texrender_) {
			gs_texrender_destroy(texrender_);
			texrender_ = nullptr;
		}
	}

	void Destroy()
	{
		if (!texrender_)
			return;
		GraphicsContext ctx;
		DestroyInContext();
	}

	gs_texrender_t *Get() const { return texrender_; }
	explicit operator bool() const { return texrender_ != nullptr; }

private:
	gs_texrender_t *texrender_ = nullptr;
};

class StageSurface {
public:
	StageSurface() = default;

	~StageSurface() { Destroy(); }

	StageSurface(const StageSurface &) = delete;
	StageSurface &operator=(const StageSurface &) = delete;

	/* Graphics context required. Recreates the surface when the size changes. */
	bool Ensure(uint32_t width, uint32_t height, gs_color_format format = GS_RGBA)
	{
		if (width == 0 || height == 0)
			return false;

		if (surface_ && width_ == width && height_ == height && format_ == format)
			return true;

		DestroyInContext();

		surface_ = gs_stagesurface_create(width, height, format);
		if (!surface_)
			return false;

		width_ = width;
		height_ = height;
		format_ = format;
		return true;
	}

	/* Graphics context required. */
	void DestroyInContext()
	{
		if (surface_) {
			gs_stagesurface_destroy(surface_);
			surface_ = nullptr;
		}
		width_ = 0;
		height_ = 0;
	}

	void Destroy()
	{
		if (!surface_)
			return;
		GraphicsContext ctx;
		DestroyInContext();
	}

	gs_stagesurf_t *Get() const { return surface_; }
	uint32_t Width() const { return width_; }
	uint32_t Height() const { return height_; }
	explicit operator bool() const { return surface_ != nullptr; }

private:
	gs_stagesurf_t *surface_ = nullptr;
	uint32_t width_ = 0;
	uint32_t height_ = 0;
	gs_color_format format_ = GS_RGBA;
};

class StageSurfaceMap {
public:
	explicit StageSurfaceMap(gs_stagesurf_t *surface) : surface_(surface)
	{
		if (surface_ && !gs_stagesurface_map(surface_, &data_, &linesize_)) {
			surface_ = nullptr;
			data_ = nullptr;
			linesize_ = 0;
		}
	}

	~StageSurfaceMap()
	{
		if (surface_)
			gs_stagesurface_unmap(surface_);
	}

	StageSurfaceMap(const StageSurfaceMap &) = delete;
	StageSurfaceMap &operator=(const StageSurfaceMap &) = delete;

	bool IsMapped() const { return data_ != nullptr; }
	const uint8_t *Data() const { return data_; }
	uint32_t LineSize() const { return linesize_; }

private:
	gs_stagesurf_t *surface_ = nullptr;
	uint8_t *data_ = nullptr;
	uint32_t linesize_ = 0;
};

} // namespace dac
