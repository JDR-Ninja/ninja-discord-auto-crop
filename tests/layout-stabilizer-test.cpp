/*
Ninja Discord Auto Crop — layout stabilizer tests

Build (from a Developer Command Prompt):

    cl /std:c++20 /EHsc /W4 /Isrc /Fe:layout-stabilizer-test.exe ^
       tests\layout-stabilizer-test.cpp src\layout-stabilizer.cpp
*/

#include "layout-stabilizer.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>

using namespace dac;

namespace {

int g_failures = 0;

void Check(bool condition, const char *message)
{
	std::printf("  %s  %s\n", condition ? "ok " : "BAD", message);
	if (!condition)
		++g_failures;
}

DetectionResult Layout(int count)
{
	DetectionResult result;
	result.sourceWidth = 400;
	result.sourceHeight = 200;
	result.overallConfidence = 0.95f;
	for (int index = 0; index < count; ++index) {
		DetectedTile tile;
		tile.rect = {0.02f + index * 0.24f, 0.10f, 0.20f, 0.70f};
		tile.confidence = 0.95f;
		tile.logicalSlot = index;
		result.tiles.push_back(tile);
	}
	return result;
}

} // namespace

int main()
{
	std::printf("Ninja Discord Auto Crop - layout stabilizer test\n\n");

	AnalyzerSettings settings;
	settings.confirmationsRequired = 1;
	settings.disappearanceDelaySeconds = 60;

	LayoutStabilizer stabilizer;
	stabilizer.UpdateSettings(settings);
	const auto now = LayoutStabilizer::Clock::now();
	LayoutStabilizer::Outcome outcome;
	Check(stabilizer.Submit(Layout(2), now, outcome) != nullptr, "the initial layout is applied");
	Check(stabilizer.Submit(Layout(1), now + std::chrono::seconds(1), outcome) == nullptr,
	      "ordinary positional tracking still honours the shrink delay");

	stabilizer.Reset();
	Check(stabilizer.Submit(Layout(2), now, outcome) != nullptr, "the tracked scenario starts with two tiles");
	Check(stabilizer.Submit(Layout(1), now + std::chrono::seconds(1), outcome, false, true) != nullptr,
	      "persistent identity tracking bypasses stale-rectangle shrink holding");

	stabilizer.Reset();
	Check(stabilizer.Submit(Layout(1), now, outcome) != nullptr, "the assignment-change scenario starts assigned");
	DetectionResult unmatched = Layout(1);
	unmatched.tiles[0].logicalSlot = -1;
	const DetectionResultPtr unassigned =
		stabilizer.Submit(unmatched, now + std::chrono::seconds(1), outcome, false, true);
	Check(unassigned != nullptr && unassigned->tiles[0].logicalSlot == -1,
	      "a confidence failure at unchanged geometry publishes an unassigned tile");

	/* Resize: sources treat a layout from another input size as stale, so same proportions must republish. */
	stabilizer.Reset();
	Check(stabilizer.Submit(Layout(2), now, outcome) != nullptr, "the resize scenario starts at 400x200");
	Check(stabilizer.Submit(Layout(2), now + std::chrono::seconds(1), outcome) == nullptr,
	      "an identical layout at the same size is not re-published");
	DetectionResult resized = Layout(2);
	resized.sourceWidth = 800;
	resized.sourceHeight = 400;
	const DetectionResultPtr republished = stabilizer.Submit(resized, now + std::chrono::seconds(2), outcome);
	Check(republished != nullptr && republished->sourceWidth == 800,
	      "an identical layout at a new input size is published with the new size");

	AnalyzerSettings twoConfirmations = settings;
	twoConfirmations.confirmationsRequired = 2;
	stabilizer.UpdateSettings(twoConfirmations);
	stabilizer.Reset();
	stabilizer.Submit(Layout(3), now, outcome);
	stabilizer.Submit(Layout(3), now, outcome);
	DetectionResult otherSize = Layout(3);
	otherSize.sourceWidth = 640;
	Check(stabilizer.Submit(otherSize, now, outcome) == nullptr && outcome.pendingMatches == 1,
	      "a pending confirmation does not carry across input sizes");

	/* FitInside: fixed-size output scaling. */
	const FitRect wide = FitInside(1600, 400, 1280, 720);
	Check(wide.cx == 1280 && wide.cy == 320 && wide.x == 0 && wide.y == 200, "a wide crop fits by width, centred");
	const FitRect tall = FitInside(400, 800, 1280, 720);
	Check(tall.cx == 360 && tall.cy == 720 && tall.x == 460 && tall.y == 0, "a tall crop fits by height, centred");
	const FitRect same = FitInside(798, 446, 1280, 720);
	Check(same.cx == 1280 && same.cy == 715 && same.y == 2, "a near-16:9 tile fills the width");
	const FitRect empty = FitInside(0, 446, 1280, 720);
	Check(empty.cx == 0 && empty.cy == 0, "an empty crop gives an empty destination");

	std::printf("\n%s (%d failure(s))\n", g_failures == 0 ? "PASSED" : "FAILED", g_failures);
	return g_failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
