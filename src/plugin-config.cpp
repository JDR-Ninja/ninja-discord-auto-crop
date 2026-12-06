/*
Ninja Discord Auto Crop — manager settings persistence and setting validation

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

#include "plugin-config.hpp"
#include "obs-raii.hpp"
#include "plugin-support.h"

#include <obs-module.h>
#include <util/platform.h>

#include <algorithm>
#include <cstring>

namespace dac {

const char *ToString(AnalysisMode mode)
{
	return mode == AnalysisMode::Manual ? "manual" : "automatic";
}

const char *ToString(AnalysisState state)
{
	switch (state) {
	case AnalysisState::Idle:
		return "Idle";
	case AnalysisState::Waiting:
		return "Waiting";
	case AnalysisState::Capturing:
		return "Capturing";
	case AnalysisState::Analyzing:
		return "Analyzing";
	case AnalysisState::PendingConfirmation:
		return "Pending confirmation";
	case AnalysisState::Applied:
		return "Applied";
	case AnalysisState::Error:
		return "Error";
	}
	return "Unknown";
}

AnalysisMode ParseAnalysisMode(const char *text)
{
	if (text && strcmp(text, "manual") == 0)
		return AnalysisMode::Manual;
	return AnalysisMode::Automatic;
}

void DetectorSettings::Validate()
{
	minimumTileWidth = Clamp(minimumTileWidth, 0.01f, 0.9f);
	minimumTileHeight = Clamp(minimumTileHeight, 0.01f, 0.9f);
	minimumAspectRatio = Clamp(minimumAspectRatio, 0.05f, 10.0f);
	maximumAspectRatio = Clamp(maximumAspectRatio, 0.06f, 40.0f);
	if (maximumAspectRatio <= minimumAspectRatio)
		maximumAspectRatio = minimumAspectRatio + 0.05f;

	minimumGapFraction = Clamp(minimumGapFraction, 0.0005f, 0.25f);
	maximumGapFraction = Clamp(maximumGapFraction, minimumGapFraction + 0.001f, 0.95f);
	backgroundTolerance = Clamp(backgroundTolerance, 0.005f, 0.5f);
	gapRelativeThreshold = Clamp(gapRelativeThreshold, 0.05f, 0.80f);
	gapMaxDeviation = Clamp(gapMaxDeviation, 0.002f, 0.40f);
	separatorLumaTolerance = Clamp(separatorLumaTolerance, 0.0f, 0.40f);
	separatorNearBlack = Clamp(separatorNearBlack, 0.0f, 0.40f);
	gapUniformityDelta = Clamp(gapUniformityDelta, 0.005f, 0.50f);
	minimumFillRatio = Clamp(minimumFillRatio, 0.0f, 1.0f);
	maximumCutDepth = Clamp(maximumCutDepth, 1, 10);

	roiX = Clamp(roiX, 0.0f, 0.95f);
	roiY = Clamp(roiY, 0.0f, 0.95f);
	roiWidth = Clamp(roiWidth, 0.05f, 1.0f - roiX);
	roiHeight = Clamp(roiHeight, 0.05f, 1.0f - roiY);
}

void AnalyzerSettings::Validate()
{
	intervalSeconds = Clamp(intervalSeconds, kMinIntervalSeconds, kMaxIntervalSeconds);
	confirmationsRequired = Clamp(confirmationsRequired, kMinConfirmations, kMaxConfirmations);
	disappearanceDelaySeconds =
		Clamp(disappearanceDelaySeconds, kMinDisappearanceSeconds, kMaxDisappearanceSeconds);
	maximumParticipantSources = Clamp(maximumParticipantSources, kMinParticipantSlots, kMaxParticipantSlots);
	minimumConfidence = Clamp(minimumConfidence, 0.0f, 1.0f);
	analysisWidth = Clamp(analysisWidth, kMinAnalysisWidth, kMaxAnalysisWidth);
	/* Keep the analysis width even so that the 4:2:0-ish downscale used by
	 * some capture paths does not produce a half-pixel column. */
	analysisWidth &= ~1;
	detector.Validate();
}

namespace {

constexpr const char *kConfigFileName = "config.json";

/* Bumped when detector tuning changes meaning: an older file keeps its analyser
 * settings but its detector block is discarded, so stale tuning cannot override a fix. */
constexpr int kConfigVersion = 2;

/* Returns an owned path, or nullptr. Caller frees with bfree(). */
char *ConfigFilePath()
{
	char *dir = obs_module_config_path("");
	if (dir) {
		os_mkdirs(dir);
		bfree(dir);
	}
	return obs_module_config_path(kConfigFileName);
}

void ApplyDetectorFromData(obs_data_t *data, DetectorSettings &out)
{
	if (!data)
		return;

	/* Defaults come from the struct, so older configs lacking newer keys still load. */
	const DetectorSettings fallback;
	obs_data_set_default_double(data, "gapRelativeThreshold", fallback.gapRelativeThreshold);
	obs_data_set_default_double(data, "gapMaxDeviation", fallback.gapMaxDeviation);
	obs_data_set_default_double(data, "separatorLumaTolerance", fallback.separatorLumaTolerance);
	obs_data_set_default_double(data, "separatorNearBlack", fallback.separatorNearBlack);
	obs_data_set_default_double(data, "gapUniformityDelta", fallback.gapUniformityDelta);
	obs_data_set_default_double(data, "minimumGapFraction", fallback.minimumGapFraction);
	obs_data_set_default_double(data, "backgroundTolerance", fallback.backgroundTolerance);

	out.minimumTileWidth = static_cast<float>(obs_data_get_double(data, "minimumTileWidth"));
	out.minimumTileHeight = static_cast<float>(obs_data_get_double(data, "minimumTileHeight"));
	out.minimumAspectRatio = static_cast<float>(obs_data_get_double(data, "minimumAspectRatio"));
	out.maximumAspectRatio = static_cast<float>(obs_data_get_double(data, "maximumAspectRatio"));
	out.minimumGapFraction = static_cast<float>(obs_data_get_double(data, "minimumGapFraction"));
	out.maximumGapFraction = static_cast<float>(obs_data_get_double(data, "maximumGapFraction"));
	out.backgroundTolerance = static_cast<float>(obs_data_get_double(data, "backgroundTolerance"));
	out.gapRelativeThreshold = static_cast<float>(obs_data_get_double(data, "gapRelativeThreshold"));
	out.gapMaxDeviation = static_cast<float>(obs_data_get_double(data, "gapMaxDeviation"));
	out.separatorLumaTolerance = static_cast<float>(obs_data_get_double(data, "separatorLumaTolerance"));
	out.separatorNearBlack = static_cast<float>(obs_data_get_double(data, "separatorNearBlack"));
	out.gapUniformityDelta = static_cast<float>(obs_data_get_double(data, "gapUniformityDelta"));
	out.minimumFillRatio = static_cast<float>(obs_data_get_double(data, "minimumFillRatio"));
	out.maximumCutDepth = static_cast<int>(obs_data_get_int(data, "maximumCutDepth"));
	out.roiX = static_cast<float>(obs_data_get_double(data, "roiX"));
	out.roiY = static_cast<float>(obs_data_get_double(data, "roiY"));
	out.roiWidth = static_cast<float>(obs_data_get_double(data, "roiWidth"));
	out.roiHeight = static_cast<float>(obs_data_get_double(data, "roiHeight"));
}

obs_data_t *DetectorToData(const DetectorSettings &in)
{
	obs_data_t *data = obs_data_create();
	obs_data_set_double(data, "minimumTileWidth", in.minimumTileWidth);
	obs_data_set_double(data, "minimumTileHeight", in.minimumTileHeight);
	obs_data_set_double(data, "minimumAspectRatio", in.minimumAspectRatio);
	obs_data_set_double(data, "maximumAspectRatio", in.maximumAspectRatio);
	obs_data_set_double(data, "minimumGapFraction", in.minimumGapFraction);
	obs_data_set_double(data, "maximumGapFraction", in.maximumGapFraction);
	obs_data_set_double(data, "backgroundTolerance", in.backgroundTolerance);
	obs_data_set_double(data, "gapRelativeThreshold", in.gapRelativeThreshold);
	obs_data_set_double(data, "gapMaxDeviation", in.gapMaxDeviation);
	obs_data_set_double(data, "separatorLumaTolerance", in.separatorLumaTolerance);
	obs_data_set_double(data, "separatorNearBlack", in.separatorNearBlack);
	obs_data_set_double(data, "gapUniformityDelta", in.gapUniformityDelta);
	obs_data_set_double(data, "minimumFillRatio", in.minimumFillRatio);
	obs_data_set_int(data, "maximumCutDepth", in.maximumCutDepth);
	obs_data_set_double(data, "roiX", in.roiX);
	obs_data_set_double(data, "roiY", in.roiY);
	obs_data_set_double(data, "roiWidth", in.roiWidth);
	obs_data_set_double(data, "roiHeight", in.roiHeight);
	return data;
}

void ApplyTrackingFromData(obs_data_t *data, ParticipantTrackingConfig &out)
{
	out = ParticipantTrackingConfig{};
	if (!data)
		return;

	OBSDataArrayAutoRelease profiles = obs_data_get_array(data, "profiles");
	if (!profiles)
		return;

	const size_t profileCount = std::min(obs_data_array_count(profiles), static_cast<size_t>(kMaxParticipantSlots));
	out.profiles.resize(profileCount);
	for (size_t slot = 0; slot < profileCount; ++slot) {
		OBSDataAutoRelease item = obs_data_array_item(profiles, slot);
		if (!item)
			continue;

		ParticipantProfile &profile = out.profiles[slot];
		const char *label = obs_data_get_string(item, "label");
		profile.label = label ? label : "";

		OBSDataArrayAutoRelease references = obs_data_get_array(item, "references");
		if (!references)
			continue;
		const size_t referenceCount =
			std::min(obs_data_array_count(references), kMaximumReferencesPerParticipant);
		for (size_t index = 0; index < referenceCount; ++index) {
			OBSDataAutoRelease referenceData = obs_data_array_item(references, index);
			if (!referenceData)
				continue;
			const char *encoded = obs_data_get_string(referenceData, "fingerprint");
			ParticipantFingerprint fingerprint;
			if (encoded && ParticipantFingerprint::FromHex(encoded, fingerprint))
				profile.references.push_back(fingerprint);
		}
	}
	out.Validate();
}

obs_data_t *TrackingToData(const ParticipantTrackingConfig &in)
{
	obs_data_t *data = obs_data_create();
	OBSDataArrayAutoRelease profiles = obs_data_array_create();

	for (const ParticipantProfile &profile : in.profiles) {
		OBSDataAutoRelease item = obs_data_create();
		obs_data_set_string(item, "label", profile.label.c_str());

		OBSDataArrayAutoRelease references = obs_data_array_create();
		for (const ParticipantFingerprint &fingerprint : profile.references) {
			const std::string encoded = fingerprint.ToHex();
			if (encoded.empty())
				continue;
			OBSDataAutoRelease referenceData = obs_data_create();
			obs_data_set_string(referenceData, "fingerprint", encoded.c_str());
			obs_data_array_push_back(references, referenceData);
		}
		obs_data_set_array(item, "references", references);
		obs_data_array_push_back(profiles, item);
	}

	obs_data_set_array(data, "profiles", profiles);
	return data;
}

} // namespace

bool LoadPluginConfig(PluginConfig &config)
{
	config = PluginConfig{};

	char *path = ConfigFilePath();
	if (!path) {
		config.Validate();
		return false;
	}

	OBSDataAutoRelease data = obs_data_create_from_json_file_safe(path, "bak");
	bfree(path);

	if (!data) {
		/* First run: keep defaults and write them out so the file is hand-editable. */
		config.Validate();
		SavePluginConfig(config);
		return false;
	}

	AnalyzerSettings &a = config.analyzer;

	obs_data_set_default_string(data, "analysisMode", "automatic");
	obs_data_set_default_int(data, "intervalSeconds", kDefaultIntervalSeconds);
	obs_data_set_default_int(data, "confirmationsRequired", kDefaultConfirmations);
	obs_data_set_default_int(data, "disappearanceDelaySeconds", kDefaultDisappearanceSeconds);
	obs_data_set_default_int(data, "maximumParticipantSources", kDefaultParticipantSlots);
	obs_data_set_default_double(data, "minimumConfidence", 0.75);
	obs_data_set_default_int(data, "analysisWidth", kDefaultAnalysisWidth);
	obs_data_set_default_bool(data, "debugEnabled", false);

	a.mode = ParseAnalysisMode(obs_data_get_string(data, "analysisMode"));
	a.intervalSeconds = static_cast<int>(obs_data_get_int(data, "intervalSeconds"));
	a.confirmationsRequired = static_cast<int>(obs_data_get_int(data, "confirmationsRequired"));
	a.disappearanceDelaySeconds = static_cast<int>(obs_data_get_int(data, "disappearanceDelaySeconds"));
	a.maximumParticipantSources = static_cast<int>(obs_data_get_int(data, "maximumParticipantSources"));
	a.minimumConfidence = static_cast<float>(obs_data_get_double(data, "minimumConfidence"));
	a.analysisWidth = static_cast<int>(obs_data_get_int(data, "analysisWidth"));
	a.debugEnabled = obs_data_get_bool(data, "debugEnabled");

	const char *inputName = obs_data_get_string(data, "inputSourceName");
	config.inputSourceName = inputName ? inputName : "";

	obs_data_set_default_int(data, "configVersion", 1);
	const int version = static_cast<int>(obs_data_get_int(data, "configVersion"));

	OBSDataAutoRelease detector = obs_data_get_obj(data, "detector");
	if (detector && version >= kConfigVersion) {
		ApplyDetectorFromData(detector, a.detector);
	} else if (version < kConfigVersion) {
		obs_log(LOG_INFO, "Configuration is version %d; resetting detector tuning to the v%d defaults", version,
			kConfigVersion);
	}

	OBSDataAutoRelease tracking = obs_data_get_obj(data, "participantTracking");
	ApplyTrackingFromData(tracking, config.tracking);

	config.Validate();
	return true;
}

bool SavePluginConfig(const PluginConfig &config)
{
	char *path = ConfigFilePath();
	if (!path) {
		obs_log(LOG_WARNING, "Unable to resolve the module configuration path; settings not saved");
		return false;
	}

	PluginConfig copy = config;
	copy.Validate();

	OBSDataAutoRelease data = obs_data_create();
	const AnalyzerSettings &a = copy.analyzer;

	obs_data_set_int(data, "configVersion", kConfigVersion);
	obs_data_set_string(data, "analysisMode", ToString(a.mode));
	obs_data_set_int(data, "intervalSeconds", a.intervalSeconds);
	obs_data_set_int(data, "confirmationsRequired", a.confirmationsRequired);
	obs_data_set_int(data, "disappearanceDelaySeconds", a.disappearanceDelaySeconds);
	obs_data_set_int(data, "maximumParticipantSources", a.maximumParticipantSources);
	obs_data_set_double(data, "minimumConfidence", a.minimumConfidence);
	obs_data_set_int(data, "analysisWidth", a.analysisWidth);
	obs_data_set_bool(data, "debugEnabled", a.debugEnabled);
	obs_data_set_string(data, "inputSourceName", copy.inputSourceName.c_str());

	OBSDataAutoRelease detector = DetectorToData(a.detector);
	obs_data_set_obj(data, "detector", detector);

	OBSDataAutoRelease tracking = TrackingToData(copy.tracking);
	obs_data_set_obj(data, "participantTracking", tracking);

	const bool ok = obs_data_save_json_safe(data, path, "tmp", "bak");
	if (!ok)
		obs_log(LOG_WARNING, "Failed to write plugin configuration");

	bfree(path);
	return ok;
}

} // namespace dac
