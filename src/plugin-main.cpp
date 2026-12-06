/*
Ninja Discord Auto Crop — module entry point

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

#include "discord-analysis-manager.hpp"
#include "obs-raii.hpp"
#include "participant-source.hpp"
#include "plugin-config.hpp"
#include "plugin-dock.hpp"
#include "plugin-support.h"
#include "plugin-types.hpp"

#include <obs-frontend-api.h>
#include <obs-module.h>

OBS_DECLARE_MODULE()
OBS_MODULE_USE_DEFAULT_LOCALE(PLUGIN_NAME, "en-US")

namespace {

dac::SplitterDock *g_dock = nullptr;
bool g_dockRegistered = false;
bool g_configApplied = false;

/* OBS UI thread, after the frontend finishes loading (so the input source usually exists). */
void ApplyPersistedConfig()
{
	dac::AnalysisManager *manager = dac::AnalysisManager::Instance();
	if (!manager)
		return;

	dac::PluginConfig config;
	dac::LoadPluginConfig(config);

	manager->UpdateSettings(config.analyzer);
	manager->SetTrackingConfig(config.tracking);

	if (!config.inputSourceName.empty())
		manager->SetInputSourceByName(config.inputSourceName.c_str());

	g_configApplied = true;
}

void PersistConfig()
{
	dac::AnalysisManager *manager = dac::AnalysisManager::Instance();
	if (!manager)
		return;

	dac::PluginConfig config;
	config.analyzer = manager->Settings();
	config.inputSourceName = manager->InputSourceName();
	config.tracking = manager->TrackingConfig();
	dac::SavePluginConfig(config);
}

void FrontendEvent(enum obs_frontend_event event, void *param)
{
	UNUSED_PARAMETER(param);

	dac::AnalysisManager *manager = dac::AnalysisManager::Instance();

	switch (event) {
	case OBS_FRONTEND_EVENT_FINISHED_LOADING:
		if (manager) {
			manager->Start();
			if (!g_configApplied)
				ApplyPersistedConfig();
			manager->ReacquireInputByName();
		}
		if (g_dock)
			g_dock->ReloadFromManager();
		break;

	case OBS_FRONTEND_EVENT_SCENE_COLLECTION_CHANGING:
		/* Drop strong refs so libobs can free the outgoing collection's sources. */
		dac::ReleaseParticipantSourceRefs();
		if (manager)
			manager->ResetLayout();
		break;

	case OBS_FRONTEND_EVENT_SCENE_COLLECTION_CHANGED:
		if (manager)
			manager->ReacquireInputByName();
		if (g_dock)
			g_dock->ReloadFromManager();
		break;

	case OBS_FRONTEND_EVENT_EXIT:
		PersistConfig();
		if (g_dockRegistered) {
			obs_frontend_remove_dock(dac::kDockId);
			g_dockRegistered = false;
			g_dock = nullptr;
		}
		dac::ReleaseParticipantSourceRefs();
		if (manager)
			manager->Shutdown();
		break;

	default:
		break;
	}
}

/* libobs frees loaded sources not placed in a scene, so we recreate participants from our own list. */
void FrontendSave(obs_data_t *saveData, bool saving, void *param)
{
	UNUSED_PARAMETER(param);

	if (!saveData)
		return;

	if (saving) {
		OBSDataAutoRelease payload = obs_data_create();
		dac::SaveParticipantSources(payload);
		obs_data_set_obj(saveData, dac::kSaveDataKey, payload);
	} else {
		OBSDataAutoRelease payload = obs_data_get_obj(saveData, dac::kSaveDataKey);
		if (payload)
			dac::LoadParticipantSources(payload);
	}
}

} // namespace

bool obs_module_load(void)
{
	dac::RegisterParticipantSourceType();
	dac::AnalysisManager::Create();

	g_dock = new dac::SplitterDock();
	g_dockRegistered = obs_frontend_add_dock_by_id(dac::kDockId, obs_module_text("Dock.Title"), g_dock);
	if (!g_dockRegistered) {
		obs_log(LOG_WARNING, "Unable to register the Discord Video Splitter dock");
		delete g_dock;
		g_dock = nullptr;
	}

	obs_frontend_add_event_callback(FrontendEvent, nullptr);
	obs_frontend_add_save_callback(FrontendSave, nullptr);

	obs_log(LOG_INFO, "plugin loaded successfully (version %s)", PLUGIN_VERSION);
	return true;
}

void obs_module_unload(void)
{
	obs_frontend_remove_save_callback(FrontendSave, nullptr);
	obs_frontend_remove_event_callback(FrontendEvent, nullptr);

	/* Normally done on the exit event; repeated in case unload skips it. */
	if (g_dockRegistered) {
		obs_frontend_remove_dock(dac::kDockId);
		g_dockRegistered = false;
		g_dock = nullptr;
	}

	dac::ReleaseParticipantSourceRefs();
	dac::AnalysisManager::Destroy();

	obs_log(LOG_INFO, "plugin unloaded");
}

MODULE_EXPORT const char *obs_module_description(void)
{
	return PLUGIN_DESCRIPTION;
}

MODULE_EXPORT const char *obs_module_name(void)
{
	return PLUGIN_DISPLAY_NAME;
}
