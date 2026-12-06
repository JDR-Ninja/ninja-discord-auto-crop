/*
Ninja Discord Auto Crop — "Discord Participant" OBS source type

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

#include "participant-source.hpp"
#include "discord-analysis-manager.hpp"
#include "obs-raii.hpp"
#include "plugin-support.h"
#include "source-renderer.hpp"

#include <obs-frontend-api.h>
#include <obs-module.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <map>
#include <mutex>

namespace dac {

namespace {

constexpr const char *kSettingSlot = "slot";
constexpr const char *kSettingUnassigned = "unassigned_behavior";
constexpr const char *kSettingPadding = "padding";
constexpr const char *kSettingAspectMode = "aspect_mode";
constexpr const char *kSettingAspectRatio = "aspect_ratio";
constexpr const char *kSettingBackgroundMode = "background_mode";
constexpr const char *kSettingBackgroundColor = "background_color";
constexpr const char *kSettingPlaceholderWidth = "placeholder_width";
constexpr const char *kSettingPlaceholderHeight = "placeholder_height";
constexpr const char *kSettingSizeMode = "size_mode";
constexpr const char *kSettingOutputWidth = "output_width";
constexpr const char *kSettingOutputHeight = "output_height";

constexpr const char *kSizeFollowTile = "tile";
constexpr const char *kSizeFixed = "fixed";

constexpr const char *kUnassignedTransparent = "transparent";
constexpr const char *kUnassignedHold = "hold";
constexpr const char *kUnassignedFull = "full";

constexpr const char *kAspectNone = "none";
constexpr const char *kAspectFixed = "fixed";

constexpr const char *kBackgroundTransparent = "transparent";
constexpr const char *kBackgroundColor = "color";

constexpr uint32_t kDefaultPlaceholderWidth = 640;
constexpr uint32_t kDefaultPlaceholderHeight = 360;

enum class UnassignedBehavior { Transparent, HoldLast, FullSource };
enum class AspectMode { None, Fixed };
enum class BackgroundMode { Transparent, Color };
/* FollowTile: source size tracks the crop (the scene item resizes with Discord's layout).
 * Fixed: constant size, crop scaled to fit inside it. */
enum class SizeMode { FollowTile, Fixed };

constexpr uint32_t kDefaultOutputWidth = 1280;
constexpr uint32_t kDefaultOutputHeight = 720;

UnassignedBehavior ParseUnassigned(const char *value)
{
	if (value && strcmp(value, kUnassignedHold) == 0)
		return UnassignedBehavior::HoldLast;
	if (value && strcmp(value, kUnassignedFull) == 0)
		return UnassignedBehavior::FullSource;
	return UnassignedBehavior::Transparent;
}

struct ParticipantSource {
	obs_source_t *self = nullptr;

	/* Written by update() on the main thread, read by tick/render. */
	std::atomic<int> slotIndex{0}; /* 0 based */
	std::atomic<UnassignedBehavior> unassigned{UnassignedBehavior::Transparent};
	std::atomic<float> padding{0.0f};
	std::atomic<AspectMode> aspectMode{AspectMode::None};
	std::atomic<float> aspectRatio{16.0f / 9.0f};
	std::atomic<BackgroundMode> backgroundMode{BackgroundMode::Transparent};
	std::atomic<uint32_t> backgroundColor{0xFF000000};
	std::atomic<uint32_t> placeholderWidth{kDefaultPlaceholderWidth};
	std::atomic<uint32_t> placeholderHeight{kDefaultPlaceholderHeight};
	std::atomic<SizeMode> sizeMode{SizeMode::FollowTile};
	std::atomic<uint32_t> outputWidth{kDefaultOutputWidth};
	std::atomic<uint32_t> outputHeight{kDefaultOutputHeight};

	/* Published by video_tick(), read by video_render() and get_width()/get_height().
	 * Packed into 64-bit words so readers never see a half-updated rectangle without a lock.
	 * packedDest is where the crop is drawn in the output (whole output in FollowTile,
	 * fitted rectangle in Fixed). */
	std::atomic<uint64_t> packedCrop{0};
	std::atomic<uint64_t> packedSize{0};
	std::atomic<uint64_t> packedDest{0};
	std::atomic<bool> drawEnabled{false};
	std::atomic<bool> haveLastCrop{false};

	ParticipantSource()
	{
		packedSize.store(PackRect(PixelRect{0, 0, kDefaultPlaceholderWidth, kDefaultPlaceholderHeight}));
	}
};

/* OBS video-tick thread. */
void PublishCrop(ParticipantSource *context, const PixelRect &crop)
{
	context->packedCrop.store(PackRect(crop));
	if (context->sizeMode.load() == SizeMode::Fixed) {
		const uint32_t width = context->outputWidth.load();
		const uint32_t height = context->outputHeight.load();
		const FitRect fit = FitInside(crop.cx, crop.cy, width, height);
		context->packedSize.store(PackRect(PixelRect{0, 0, width, height}));
		context->packedDest.store(PackRect(PixelRect{fit.x, fit.y, fit.cx, fit.cy}));
	} else {
		context->packedSize.store(PackRect(PixelRect{0, 0, crop.cx, crop.cy}));
		context->packedDest.store(PackRect(PixelRect{0, 0, crop.cx, crop.cy}));
	}
}

/* OBS video-tick thread. Size reported while nothing is drawn: the fixed size, else the
 * last crop size (so the scene item does not collapse), else the placeholder. */
void PublishIdleSize(ParticipantSource *context)
{
	if (context->sizeMode.load() == SizeMode::Fixed) {
		context->packedSize.store(
			PackRect(PixelRect{0, 0, context->outputWidth.load(), context->outputHeight.load()}));
		return;
	}
	if (!context->haveLastCrop.load())
		context->packedSize.store(
			PackRect(PixelRect{0, 0, context->placeholderWidth.load(), context->placeholderHeight.load()}));
}

constexpr float kDiscordBorderInsetPixels = 3.0f;

/* OBS video-tick thread. Strips Discord's tile stroke and active-speaker ring before padding. */
void ApplyDiscordBorderInset(NormalizedRect &rect, uint32_t inputWidth, uint32_t inputHeight)
{
	if (inputWidth == 0 || inputHeight == 0)
		return;

	const float insetX = kDiscordBorderInsetPixels / static_cast<float>(inputWidth);
	const float insetY = kDiscordBorderInsetPixels / static_cast<float>(inputHeight);
	rect.x += insetX;
	rect.y += insetY;
	rect.width = std::max(0.001f, rect.width - insetX * 2.0f);
	rect.height = std::max(0.001f, rect.height - insetY * 2.0f);
}

/* Negative values expand, to recover pixels the detector trimmed. */
void ApplyPadding(NormalizedRect &rect, float padding)
{
	if (padding == 0.0f)
		return;

	const float insetX = rect.width * padding;
	const float insetY = rect.height * padding;

	rect.x += insetX;
	rect.y += insetY;
	rect.width -= insetX * 2.0f;
	rect.height -= insetY * 2.0f;

	rect.x = Clamp(rect.x, 0.0f, 1.0f);
	rect.y = Clamp(rect.y, 0.0f, 1.0f);
	rect.width = Clamp(rect.width, 0.001f, 1.0f - rect.x);
	rect.height = Clamp(rect.height, 0.001f, 1.0f - rect.y);
}

/* Only removes area, so the result stays inside the tile. */
void ApplyAspect(NormalizedRect &rect, float ratio, uint32_t inputWidth, uint32_t inputHeight)
{
	if (ratio <= 0.0f || inputWidth == 0 || inputHeight == 0)
		return;

	const float pixelWidth = rect.width * static_cast<float>(inputWidth);
	const float pixelHeight = rect.height * static_cast<float>(inputHeight);
	if (pixelWidth <= 0.0f || pixelHeight <= 0.0f)
		return;

	const float current = pixelWidth / pixelHeight;
	if (std::fabs(current - ratio) < 0.001f)
		return;

	const float centerX = rect.CenterX();
	const float centerY = rect.CenterY();

	if (current > ratio) {
		const float targetPixelWidth = pixelHeight * ratio;
		rect.width = targetPixelWidth / static_cast<float>(inputWidth);
	} else {
		const float targetPixelHeight = pixelWidth / ratio;
		rect.height = targetPixelHeight / static_cast<float>(inputHeight);
	}

	rect.x = Clamp(centerX - rect.width * 0.5f, 0.0f, 1.0f);
	rect.y = Clamp(centerY - rect.height * 0.5f, 0.0f, 1.0f);
	rect.width = Clamp(rect.width, 0.001f, 1.0f - rect.x);
	rect.height = Clamp(rect.height, 0.001f, 1.0f - rect.y);
}

const char *ps_get_name(void *)
{
	return obs_module_text("ParticipantSource.Name");
}

void ps_get_defaults(obs_data_t *settings)
{
	obs_data_set_default_int(settings, kSettingSlot, 1);
	obs_data_set_default_string(settings, kSettingUnassigned, kUnassignedTransparent);
	obs_data_set_default_double(settings, kSettingPadding, 0.0);
	obs_data_set_default_string(settings, kSettingAspectMode, kAspectNone);
	obs_data_set_default_double(settings, kSettingAspectRatio, 16.0 / 9.0);
	obs_data_set_default_string(settings, kSettingBackgroundMode, kBackgroundTransparent);
	obs_data_set_default_int(settings, kSettingBackgroundColor, 0xFF000000);
	obs_data_set_default_int(settings, kSettingPlaceholderWidth, kDefaultPlaceholderWidth);
	obs_data_set_default_int(settings, kSettingPlaceholderHeight, kDefaultPlaceholderHeight);
	obs_data_set_default_string(settings, kSettingSizeMode, kSizeFollowTile);
	obs_data_set_default_int(settings, kSettingOutputWidth, kDefaultOutputWidth);
	obs_data_set_default_int(settings, kSettingOutputHeight, kDefaultOutputHeight);
}

void ps_update(void *data, obs_data_t *settings)
{
	auto *context = static_cast<ParticipantSource *>(data);
	if (!context || !settings)
		return;

	const int slot = Clamp(static_cast<int>(obs_data_get_int(settings, kSettingSlot)), kMinParticipantSlots,
			       kMaxParticipantSlots);
	context->slotIndex.store(slot - 1);

	context->unassigned.store(ParseUnassigned(obs_data_get_string(settings, kSettingUnassigned)));
	context->padding.store(
		Clamp(static_cast<float>(obs_data_get_double(settings, kSettingPadding)), -0.25f, 0.25f));

	const char *aspectMode = obs_data_get_string(settings, kSettingAspectMode);
	context->aspectMode.store((aspectMode && strcmp(aspectMode, kAspectFixed) == 0) ? AspectMode::Fixed
											: AspectMode::None);
	context->aspectRatio.store(
		Clamp(static_cast<float>(obs_data_get_double(settings, kSettingAspectRatio)), 0.1f, 10.0f));

	const char *backgroundMode = obs_data_get_string(settings, kSettingBackgroundMode);
	context->backgroundMode.store((backgroundMode && strcmp(backgroundMode, kBackgroundColor) == 0)
					      ? BackgroundMode::Color
					      : BackgroundMode::Transparent);
	context->backgroundColor.store(static_cast<uint32_t>(obs_data_get_int(settings, kSettingBackgroundColor)));

	context->placeholderWidth.store(Clamp(
		static_cast<uint32_t>(obs_data_get_int(settings, kSettingPlaceholderWidth)), 16u, kMaxCropExtent));
	context->placeholderHeight.store(Clamp(
		static_cast<uint32_t>(obs_data_get_int(settings, kSettingPlaceholderHeight)), 16u, kMaxCropExtent));

	const char *sizeMode = obs_data_get_string(settings, kSettingSizeMode);
	context->sizeMode.store((sizeMode && strcmp(sizeMode, kSizeFixed) == 0) ? SizeMode::Fixed
										: SizeMode::FollowTile);
	context->outputWidth.store(
		Clamp(static_cast<uint32_t>(obs_data_get_int(settings, kSettingOutputWidth)), 16u, kMaxCropExtent));
	context->outputHeight.store(
		Clamp(static_cast<uint32_t>(obs_data_get_int(settings, kSettingOutputHeight)), 16u, kMaxCropExtent));
}

void *ps_create(obs_data_t *settings, obs_source_t *source)
{
	auto *context = new ParticipantSource();
	context->self = source;
	ps_update(context, settings);
	return context;
}

void ps_destroy(void *data)
{
	delete static_cast<ParticipantSource *>(data);
}

/* Graphics thread, once per frame. Does the expensive work so video_render() is one draw call. */
void ps_video_tick(void *data, float seconds)
{
	UNUSED_PARAMETER(seconds);

	auto *context = static_cast<ParticipantSource *>(data);
	if (!context)
		return;

	const UnassignedBehavior behavior = context->unassigned.load();

	AnalysisManager *manager = AnalysisManager::Instance();

	uint32_t inputWidth = 0;
	uint32_t inputHeight = 0;
	DetectionResultPtr result;
	bool resizeHold = false;

	if (manager && !manager->IsShuttingDown()) {
		OBSSourceAutoRelease input = manager->AcquireInput();
		if (input) {
			inputWidth = obs_source_get_width(input);
			inputHeight = obs_source_get_height(input);
		}
		result = manager->AppliedResult();
		resizeHold = manager->ResizeHoldActive(inputWidth, inputHeight);
	}

	/* Layout was measured at another input size and a re-analysis is coming: draw nothing and
	 * keep the size so the scene item does not jump twice. */
	const bool staleLayout = result && inputWidth > 0 && inputHeight > 0 &&
				 (result->sourceWidth != inputWidth || result->sourceHeight != inputHeight);
	if (staleLayout && resizeHold) {
		context->drawEnabled.store(false);
		PublishIdleSize(context);
		return;
	}

	const int slot = std::max(0, context->slotIndex.load());
	const DetectedTile *assignedTile = nullptr;
	if (result) {
		for (const DetectedTile &tile : result->tiles) {
			if (tile.logicalSlot == slot) {
				assignedTile = &tile;
				break;
			}
		}
	}
	const bool assigned = assignedTile && inputWidth > 0 && inputHeight > 0;

	if (assigned) {
		NormalizedRect rect = assignedTile->rect;
		ApplyDiscordBorderInset(rect, inputWidth, inputHeight);
		ApplyPadding(rect, context->padding.load());
		if (context->aspectMode.load() == AspectMode::Fixed)
			ApplyAspect(rect, context->aspectRatio.load(), inputWidth, inputHeight);

		const PixelRect crop = NormalizedToPixels(rect, inputWidth, inputHeight);
		if (!crop.IsEmpty()) {
			PublishCrop(context, crop);
			context->haveLastCrop.store(true);
			context->drawEnabled.store(true);
			return;
		}
	}

	switch (behavior) {
	case UnassignedBehavior::HoldLast:
		if (context->haveLastCrop.load()) {
			PublishCrop(context, UnpackRect(context->packedCrop.load()));
			context->drawEnabled.store(true);
			return;
		}
		break;

	case UnassignedBehavior::FullSource:
		if (inputWidth > 0 && inputHeight > 0) {
			const PixelRect full{0, 0, std::min(inputWidth, kMaxCropExtent),
					     std::min(inputHeight, kMaxCropExtent)};
			PublishCrop(context, full);
			context->drawEnabled.store(true);
			return;
		}
		break;

	case UnassignedBehavior::Transparent:
		break;
	}

	context->drawEnabled.store(false);

	/* Keep the last geometry so the scene item does not collapse when a participant leaves. */
	PublishIdleSize(context);
}

void ps_video_render(void *data, gs_effect_t *effect)
{
	UNUSED_PARAMETER(effect);

	auto *context = static_cast<ParticipantSource *>(data);
	if (!context)
		return;

	const PixelRect size = UnpackRect(context->packedSize.load());

	if (context->backgroundMode.load() == BackgroundMode::Color)
		DrawSolidRect(size.cx, size.cy, context->backgroundColor.load());

	if (!context->drawEnabled.load())
		return;

	AnalysisManager *manager = AnalysisManager::Instance();
	if (!manager || manager->IsShuttingDown())
		return;

	uint32_t inputWidth = 0;
	uint32_t inputHeight = 0;
	gs_texture_t *texture = manager->AcquireSharedInputTexture(inputWidth, inputHeight);
	if (!texture || inputWidth == 0 || inputHeight == 0)
		return;

	const PixelRect published = UnpackRect(context->packedCrop.load());
	const PixelRect dest = UnpackRect(context->packedDest.load());
	if (published.IsEmpty() || dest.IsEmpty())
		return;

	/* The input can resize between tick and draw; re-clamp against the texture we actually got. */
	PixelRect crop = published;
	if (crop.x >= inputWidth || crop.y >= inputHeight)
		return;
	crop.cx = std::min(crop.cx, inputWidth - crop.x);
	crop.cy = std::min(crop.cy, inputHeight - crop.y);
	if (crop.IsEmpty())
		return;

	/* Scale comes from the published crop so a re-clamped edge is cut, not stretched. */
	const bool identity = dest.x == 0 && dest.y == 0 && dest.cx == published.cx && dest.cy == published.cy;
	if (identity) {
		DrawTextureSubRegion(texture, crop);
		return;
	}

	gs_matrix_push();
	gs_matrix_translate3f(static_cast<float>(dest.x), static_cast<float>(dest.y), 0.0f);
	gs_matrix_scale3f(static_cast<float>(dest.cx) / static_cast<float>(published.cx),
			  static_cast<float>(dest.cy) / static_cast<float>(published.cy), 1.0f);
	DrawTextureSubRegion(texture, crop);
	gs_matrix_pop();
}

uint32_t ps_get_width(void *data)
{
	auto *context = static_cast<ParticipantSource *>(data);
	if (!context)
		return 0;
	return UnpackRect(context->packedSize.load()).cx;
}

uint32_t ps_get_height(void *data)
{
	auto *context = static_cast<ParticipantSource *>(data);
	if (!context)
		return 0;
	return UnpackRect(context->packedSize.load()).cy;
}

bool ps_aspect_mode_changed(obs_properties_t *props, obs_property_t *property, obs_data_t *settings)
{
	UNUSED_PARAMETER(property);

	const char *mode = obs_data_get_string(settings, kSettingAspectMode);
	const bool fixed = mode && strcmp(mode, kAspectFixed) == 0;
	obs_property_set_visible(obs_properties_get(props, kSettingAspectRatio), fixed);
	return true;
}

bool ps_background_mode_changed(obs_properties_t *props, obs_property_t *property, obs_data_t *settings)
{
	UNUSED_PARAMETER(property);

	const char *mode = obs_data_get_string(settings, kSettingBackgroundMode);
	const bool solid = mode && strcmp(mode, kBackgroundColor) == 0;
	obs_property_set_visible(obs_properties_get(props, kSettingBackgroundColor), solid);
	return true;
}

/* Qt UI thread (properties view). */
bool ps_size_mode_changed(obs_properties_t *props, obs_property_t *property, obs_data_t *settings)
{
	UNUSED_PARAMETER(property);

	const char *mode = obs_data_get_string(settings, kSettingSizeMode);
	const bool fixed = mode && strcmp(mode, kSizeFixed) == 0;
	obs_property_set_visible(obs_properties_get(props, kSettingOutputWidth), fixed);
	obs_property_set_visible(obs_properties_get(props, kSettingOutputHeight), fixed);
	obs_property_set_visible(obs_properties_get(props, kSettingPlaceholderWidth), !fixed);
	obs_property_set_visible(obs_properties_get(props, kSettingPlaceholderHeight), !fixed);
	return true;
}

obs_properties_t *ps_get_properties(void *data)
{
	UNUSED_PARAMETER(data);

	obs_properties_t *props = obs_properties_create();

	obs_properties_add_int_slider(props, kSettingSlot, obs_module_text("ParticipantSource.Slot"),
				      kMinParticipantSlots, kMaxParticipantSlots, 1);

	obs_property_t *unassigned = obs_properties_add_list(props, kSettingUnassigned,
							     obs_module_text("ParticipantSource.Unassigned"),
							     OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_STRING);
	obs_property_list_add_string(unassigned, obs_module_text("ParticipantSource.Unassigned.Transparent"),
				     kUnassignedTransparent);
	obs_property_list_add_string(unassigned, obs_module_text("ParticipantSource.Unassigned.Hold"), kUnassignedHold);
	obs_property_list_add_string(unassigned, obs_module_text("ParticipantSource.Unassigned.Full"), kUnassignedFull);

	obs_properties_add_float_slider(props, kSettingPadding, obs_module_text("ParticipantSource.Padding"), -0.25,
					0.25, 0.005);

	obs_property_t *aspect = obs_properties_add_list(props, kSettingAspectMode,
							 obs_module_text("ParticipantSource.AspectMode"),
							 OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_STRING);
	obs_property_list_add_string(aspect, obs_module_text("ParticipantSource.AspectMode.None"), kAspectNone);
	obs_property_list_add_string(aspect, obs_module_text("ParticipantSource.AspectMode.Fixed"), kAspectFixed);
	obs_property_set_modified_callback(aspect, ps_aspect_mode_changed);

	obs_properties_add_float(props, kSettingAspectRatio, obs_module_text("ParticipantSource.AspectRatio"), 0.1,
				 10.0, 0.01);

	obs_property_t *background = obs_properties_add_list(props, kSettingBackgroundMode,
							     obs_module_text("ParticipantSource.Background"),
							     OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_STRING);
	obs_property_list_add_string(background, obs_module_text("ParticipantSource.Background.Transparent"),
				     kBackgroundTransparent);
	obs_property_list_add_string(background, obs_module_text("ParticipantSource.Background.Color"),
				     kBackgroundColor);
	obs_property_set_modified_callback(background, ps_background_mode_changed);

	obs_properties_add_color_alpha(props, kSettingBackgroundColor,
				       obs_module_text("ParticipantSource.BackgroundColor"));

	obs_property_t *sizeMode = obs_properties_add_list(props, kSettingSizeMode,
							   obs_module_text("ParticipantSource.SizeMode"),
							   OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_STRING);
	obs_property_list_add_string(sizeMode, obs_module_text("ParticipantSource.SizeMode.Tile"), kSizeFollowTile);
	obs_property_list_add_string(sizeMode, obs_module_text("ParticipantSource.SizeMode.Fixed"), kSizeFixed);
	obs_property_set_long_description(sizeMode, obs_module_text("ParticipantSource.SizeMode.Description"));
	obs_property_set_modified_callback(sizeMode, ps_size_mode_changed);

	obs_properties_add_int(props, kSettingOutputWidth, obs_module_text("ParticipantSource.OutputWidth"), 16, 7680,
			       2);
	obs_properties_add_int(props, kSettingOutputHeight, obs_module_text("ParticipantSource.OutputHeight"), 16,
			       4320, 2);

	obs_properties_add_int(props, kSettingPlaceholderWidth, obs_module_text("ParticipantSource.PlaceholderWidth"),
			       16, 7680, 2);
	obs_properties_add_int(props, kSettingPlaceholderHeight, obs_module_text("ParticipantSource.PlaceholderHeight"),
			       16, 4320, 2);

	obs_properties_add_text(props, "info", obs_module_text("ParticipantSource.Info"), OBS_TEXT_INFO);

	return props;
}

struct obs_source_info MakeParticipantSourceInfo()
{
	struct obs_source_info info = {};
	info.id = kParticipantSourceId;
	info.type = OBS_SOURCE_TYPE_INPUT;
	/* CUSTOM_DRAW: we run our own effect loop. SRGB: linear pipeline matching gs_effect_set_texture_srgb. */
	info.output_flags = OBS_SOURCE_VIDEO | OBS_SOURCE_CUSTOM_DRAW | OBS_SOURCE_SRGB;
	info.icon_type = OBS_ICON_TYPE_CAMERA;
	info.get_name = ps_get_name;
	info.create = ps_create;
	info.destroy = ps_destroy;
	info.update = ps_update;
	info.get_defaults = ps_get_defaults;
	info.get_properties = ps_get_properties;
	info.video_tick = ps_video_tick;
	info.video_render = ps_video_render;
	info.get_width = ps_get_width;
	info.get_height = ps_get_height;
	return info;
}

std::mutex g_registryMutex;
std::map<std::string, OBSSource> g_registry;

std::string SlotName(int slot)
{
	return std::string(kParticipantNamePrefix) + std::to_string(slot);
}

bool IsParticipantSource(obs_source_t *source)
{
	if (!source)
		return false;
	const char *id = obs_source_get_unversioned_id(source);
	return id && strcmp(id, kParticipantSourceId) == 0;
}

} // namespace

void RegisterParticipantSourceType()
{
	static struct obs_source_info info = MakeParticipantSourceInfo();
	obs_register_source(&info);
}

int EnsureParticipantSources(int count)
{
	count = Clamp(count, kMinParticipantSlots, kMaxParticipantSlots);

	int created = 0;

	for (int slot = 1; slot <= count; ++slot) {
		const std::string name = SlotName(slot);

		OBSSourceAutoRelease existing = obs_get_source_by_name(name.c_str());
		if (existing) {
			if (!IsParticipantSource(existing)) {
				obs_log(LOG_WARNING,
					"A source named '%s' already exists and is not a participant source; "
					"leaving it alone",
					name.c_str());
				continue;
			}

			OBSDataAutoRelease settings = obs_source_get_settings(existing);
			if (static_cast<int>(obs_data_get_int(settings, kSettingSlot)) != slot) {
				obs_data_set_int(settings, kSettingSlot, slot);
				obs_source_update(existing, settings);
			}

			std::lock_guard<std::mutex> guard(g_registryMutex);
			g_registry[name] = OBSSource(existing.Get());
			continue;
		}

		OBSDataAutoRelease settings = obs_data_create();
		obs_data_set_int(settings, kSettingSlot, slot);

		OBSSourceAutoRelease source = obs_source_create(kParticipantSourceId, name.c_str(), settings, nullptr);
		if (!source) {
			obs_log(LOG_WARNING, "Failed to create '%s'", name.c_str());
			continue;
		}

		{
			std::lock_guard<std::mutex> guard(g_registryMutex);
			g_registry[name] = OBSSource(source.Get());
		}

		++created;
	}

	if (created > 0)
		obs_log(LOG_INFO, "Created %d participant source(s)", created);

	return created;
}

int AddParticipantSourcesToCurrentScene(int count, int &alreadyPresent)
{
	count = Clamp(count, kMinParticipantSlots, kMaxParticipantSlots);
	alreadyPresent = 0;

	OBSSourceAutoRelease sceneSource = obs_frontend_get_current_scene();
	if (!sceneSource) {
		obs_log(LOG_WARNING, "No current scene to add participant sources to");
		return 0;
	}

	obs_scene_t *scene = obs_scene_from_source(sceneSource);
	if (!scene) {
		obs_log(LOG_WARNING, "The current frontend selection is not a scene");
		return 0;
	}

	int added = 0;

	for (int slot = 1; slot <= count; ++slot) {
		const std::string name = SlotName(slot);

		OBSSourceAutoRelease source = obs_get_source_by_name(name.c_str());
		if (!source || !IsParticipantSource(source))
			continue;

		if (obs_scene_find_source(scene, name.c_str())) {
			++alreadyPresent;
			continue;
		}

		/* The scene owns the returned item; nothing to release. */
		if (obs_scene_add(scene, source))
			++added;
	}

	if (added > 0)
		obs_log(LOG_INFO, "Added %d participant source(s) to scene '%s'", added,
			obs_source_get_name(sceneSource));

	return added;
}

void RemoveAllParticipantSources()
{
	std::map<std::string, OBSSource> registry;
	{
		std::lock_guard<std::mutex> guard(g_registryMutex);
		registry.swap(g_registry);
	}

	for (auto &entry : registry) {
		if (entry.second)
			obs_source_remove(entry.second);
	}

	/* Dropping `registry` releases our references; libobs frees each source once its scene items are gone. */
	obs_log(LOG_INFO, "Removed %d participant source(s)", static_cast<int>(registry.size()));
}

void ReleaseParticipantSourceRefs()
{
	std::lock_guard<std::mutex> guard(g_registryMutex);
	g_registry.clear();
}

void SaveParticipantSources(obs_data_t *saveData)
{
	if (!saveData)
		return;

	OBSDataArrayAutoRelease array = obs_data_array_create();

	std::map<std::string, OBSSource> registry;
	{
		std::lock_guard<std::mutex> guard(g_registryMutex);
		registry = g_registry;
	}

	for (auto &entry : registry) {
		obs_source_t *source = entry.second;
		if (!source || obs_source_removed(source))
			continue;

		OBSDataAutoRelease item = obs_data_create();
		obs_data_set_string(item, "name", obs_source_get_name(source));

		OBSDataAutoRelease settings = obs_source_get_settings(source);
		obs_data_set_obj(item, "settings", settings);

		obs_data_array_push_back(array, item);
	}

	obs_data_set_array(saveData, "participants", array);
}

void LoadParticipantSources(obs_data_t *saveData)
{
	if (!saveData)
		return;

	OBSDataArrayAutoRelease array = obs_data_get_array(saveData, "participants");
	if (!array)
		return;

	const size_t count = obs_data_array_count(array);
	int restored = 0;

	for (size_t i = 0; i < count; ++i) {
		OBSDataAutoRelease item = obs_data_array_item(array, i);
		if (!item)
			continue;

		const char *name = obs_data_get_string(item, "name");
		if (!name || !*name)
			continue;

		OBSDataAutoRelease settings = obs_data_get_obj(item, "settings");

		OBSSourceAutoRelease existing = obs_get_source_by_name(name);
		if (existing) {
			if (!IsParticipantSource(existing))
				continue;

			std::lock_guard<std::mutex> guard(g_registryMutex);
			g_registry[name] = OBSSource(existing.Get());
			continue;
		}

		OBSSourceAutoRelease source = obs_source_create(kParticipantSourceId, name, settings, nullptr);
		if (!source) {
			obs_log(LOG_WARNING, "Failed to restore participant source '%s'", name);
			continue;
		}

		{
			std::lock_guard<std::mutex> guard(g_registryMutex);
			g_registry[name] = OBSSource(source.Get());
		}
		++restored;
	}

	if (restored > 0)
		obs_log(LOG_INFO, "Restored %d participant source(s)", restored);
}

std::vector<ParticipantSlotInfo> ListParticipantSlots(int count)
{
	count = Clamp(count, kMinParticipantSlots, kMaxParticipantSlots);

	DetectionResultPtr applied;
	std::vector<ParticipantTrackingSlot> tracking;
	if (AnalysisManager *manager = AnalysisManager::Instance()) {
		applied = manager->AppliedResult();
		tracking = manager->TrackingSlots(count);
	}

	OBSSourceAutoRelease sceneSource = obs_frontend_get_current_scene();
	obs_scene_t *scene = sceneSource ? obs_scene_from_source(sceneSource) : nullptr;

	std::vector<ParticipantSlotInfo> result;
	result.reserve(static_cast<size_t>(count));

	for (int slot = 1; slot <= count; ++slot) {
		ParticipantSlotInfo info;
		info.slot = slot;
		info.name = SlotName(slot);
		if (slot <= static_cast<int>(tracking.size())) {
			const ParticipantTrackingSlot &trackingInfo = tracking[static_cast<size_t>(slot - 1)];
			info.label = trackingInfo.label;
			info.hasReference = trackingInfo.hasReference;
			info.trackingConfidence = trackingInfo.confidence;
		}

		OBSSourceAutoRelease source = obs_get_source_by_name(info.name.c_str());
		info.exists = source != nullptr && IsParticipantSource(source);
		if (applied) {
			for (const DetectedTile &tile : applied->tiles) {
				if (tile.logicalSlot == slot - 1) {
					info.assigned = true;
					break;
				}
			}
		}
		info.inCurrentScene = scene && obs_scene_find_source(scene, info.name.c_str()) != nullptr;

		result.push_back(std::move(info));
	}

	return result;
}

} // namespace dac
