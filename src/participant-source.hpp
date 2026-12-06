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

#pragma once

#include "plugin-types.hpp"

#include <obs.h>

#include <string>
#include <vector>

namespace dac {

struct ParticipantSlotInfo {
	int slot = 0; /* 1 based, as shown to the user */
	std::string name;
	std::string label;
	bool exists = false;
	bool assigned = false;
	bool hasReference = false;
	float trackingConfidence = 0.0f;
	bool inCurrentScene = false;
};

/* Call once from obs_module_load(). */
void RegisterParticipantSourceType();

/* Creates participant sources 1..count (never duplicates) and holds a strong reference to
 * each: libobs destroys sources with no scene item or reference (obs_load_sources()
 * releases everything), so unplaced ones would vanish on scene collection reload.
 * Returns the number created. Main thread only. */
int EnsureParticipantSources(int count);

/* Adds sources 1..count to the current frontend scene only, skipping existing items
 * (creating a source does not place it). Returns items created; `alreadyPresent` gets the
 * rest. Main thread only. */
int AddParticipantSourcesToCurrentScene(int count, int &alreadyPresent);

/* Main thread only. */
void RemoveAllParticipantSources();

/* Used when a scene collection is torn down and libobs is about to free the sources. */
void ReleaseParticipantSourceRefs();

/* Scene-collection persistence, driven by obs_frontend_add_save_callback(). */
void SaveParticipantSources(obs_data_t *saveData);
void LoadParticipantSources(obs_data_t *saveData);

/* Snapshot for the dock. Main thread only. */
std::vector<ParticipantSlotInfo> ListParticipantSlots(int count);

} // namespace dac
