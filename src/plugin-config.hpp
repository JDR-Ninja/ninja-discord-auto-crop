/*
Ninja Discord Auto Crop — manager settings persistence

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

#include "participant-tracker.hpp"
#include "plugin-types.hpp"

#include <string>

namespace dac {

/* Everything the manager restores on the next OBS launch; stored as JSON in the
 * module config directory. */
struct PluginConfig {
	AnalyzerSettings analyzer{};
	std::string inputSourceName;
	ParticipantTrackingConfig tracking{};

	void Validate()
	{
		analyzer.Validate();
		tracking.Validate();
	}
};

/* Both functions are safe to call before the frontend exists and never throw.
 * A missing or malformed file yields defaults and returns false. */
bool LoadPluginConfig(PluginConfig &config);
bool SavePluginConfig(const PluginConfig &config);

} // namespace dac
