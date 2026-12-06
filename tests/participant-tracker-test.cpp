/*
Ninja Discord Auto Crop — persistent participant tracker tests

Build (from a Developer Command Prompt):

    cl /std:c++20 /EHsc /W4 /Isrc /Fe:participant-tracker-test.exe ^
       tests\participant-tracker-test.cpp src\participant-tracker.cpp
*/

#include "participant-tracker.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <vector>

using namespace dac;

namespace {

int g_failures = 0;

void Check(bool condition, const char *message)
{
	std::printf("  %s  %s\n", condition ? "ok " : "BAD", message);
	if (!condition)
		++g_failures;
}

struct Rgb {
	uint8_t r, g, b;
};

AnalysisFrame MakeFrame(uint32_t width = 420, uint32_t height = 240)
{
	AnalysisFrame frame;
	frame.width = width;
	frame.height = height;
	frame.sourceWidth = width;
	frame.sourceHeight = height;
	frame.rgba.assign(static_cast<size_t>(width) * height * 4, 255);
	return frame;
}

void SetPixel(AnalysisFrame &frame, int x, int y, Rgb colour)
{
	if (x < 0 || y < 0 || x >= static_cast<int>(frame.width) || y >= static_cast<int>(frame.height))
		return;
	const size_t offset = (static_cast<size_t>(y) * frame.width + static_cast<size_t>(x)) * 4;
	frame.rgba[offset] = colour.r;
	frame.rgba[offset + 1] = colour.g;
	frame.rgba[offset + 2] = colour.b;
	frame.rgba[offset + 3] = 255;
}

void DrawParticipant(AnalysisFrame &frame, const NormalizedRect &rect, int identity)
{
	const int x0 = static_cast<int>(rect.x * frame.width);
	const int y0 = static_cast<int>(rect.y * frame.height);
	const int x1 = static_cast<int>(rect.Right() * frame.width);
	const int y1 = static_cast<int>(rect.Bottom() * frame.height);
	const Rgb baseColours[] = {{170, 45, 35}, {35, 145, 70}, {45, 75, 180}, {175, 135, 30}};
	const Rgb base = baseColours[identity % 4];

	for (int y = y0; y < y1; ++y) {
		for (int x = x0; x < x1; ++x) {
			const float u = static_cast<float>(x - x0) / std::max(1, x1 - x0);
			const float v = static_cast<float>(y - y0) / std::max(1, y1 - y0);
			const int stripe = ((static_cast<int>(u * 8) + identity * static_cast<int>(v * 7)) % 3) * 18;
			SetPixel(frame, x, y,
				 {static_cast<uint8_t>(std::min(255, base.r + stripe)),
				  static_cast<uint8_t>(std::min(255, base.g + static_cast<int>(v * 35))),
				  static_cast<uint8_t>(std::min(255, base.b + static_cast<int>(u * 25)))});
		}
	}
}

void DrawSolid(AnalysisFrame &frame, const NormalizedRect &rect, Rgb colour)
{
	const int x0 = static_cast<int>(rect.x * frame.width);
	const int y0 = static_cast<int>(rect.y * frame.height);
	const int x1 = static_cast<int>(rect.Right() * frame.width);
	const int y1 = static_cast<int>(rect.Bottom() * frame.height);
	for (int y = y0; y < y1; ++y)
		for (int x = x0; x < x1; ++x)
			SetPixel(frame, x, y, colour);
}

void DrawCameraOffParticipant(AnalysisFrame &frame, const NormalizedRect &rect, int identity, Rgb background)
{
	DrawSolid(frame, rect, background);
	const int centreX = static_cast<int>((rect.x + rect.width * 0.5f) * frame.width);
	const int centreY = static_cast<int>((rect.y + rect.height * 0.5f) * frame.height);
	const int radius = std::max(5, static_cast<int>(rect.height * frame.height * 0.11f));
	const Rgb avatarColours[] = {{210, 70, 55}, {50, 125, 220}, {125, 70, 190}, {220, 165, 45}};
	const Rgb avatar = avatarColours[identity % 4];

	for (int y = centreY - radius; y <= centreY + radius; ++y) {
		for (int x = centreX - radius; x <= centreX + radius; ++x) {
			const int dx = x - centreX;
			const int dy = y - centreY;
			if (dx * dx + dy * dy > radius * radius)
				continue;
			const int pattern = ((dx + radius) * (identity + 2) + (dy + radius) * 3) % 37;
			SetPixel(frame, x, y,
				 {static_cast<uint8_t>(std::min(255, avatar.r + pattern)),
				  static_cast<uint8_t>(std::min(255, avatar.g + pattern / 2)), avatar.b});
		}
	}
}

DetectionResult MakeLayout(const std::vector<NormalizedRect> &rectangles)
{
	DetectionResult result;
	result.sourceWidth = 420;
	result.sourceHeight = 240;
	result.analysisWidth = 420;
	result.analysisHeight = 240;
	result.overallConfidence = 0.95f;
	for (size_t index = 0; index < rectangles.size(); ++index) {
		DetectedTile tile;
		tile.rect = rectangles[index];
		tile.confidence = 0.95f;
		tile.row = static_cast<int>(index / 2);
		tile.column = static_cast<int>(index % 2);
		result.tiles.push_back(tile);
	}
	return result;
}

void RunPositionalFallback()
{
	std::printf("positional fallback\n");
	ParticipantTracker tracker;
	AnalysisFrame frame = MakeFrame();
	DetectionResult layout = MakeLayout({{0.02f, 0.05f, 0.45f, 0.40f}, {0.52f, 0.05f, 0.45f, 0.40f}});
	const DetectionResult assigned = tracker.Assign(frame, layout, 8);
	Check(assigned.tiles.size() == 2, "all tiles remain available before references are captured");
	Check(assigned.tiles[0].logicalSlot == 0 && assigned.tiles[1].logicalSlot == 1,
	      "unconfigured tracking preserves positional slots");
}

void RunPersistentDeparture()
{
	std::printf("persistent assignment after a departure\n");
	const std::vector<NormalizedRect> initialRects = {{0.02f, 0.04f, 0.46f, 0.42f},
							  {0.52f, 0.04f, 0.46f, 0.42f},
							  {0.02f, 0.53f, 0.46f, 0.42f},
							  {0.52f, 0.53f, 0.46f, 0.42f}};
	AnalysisFrame initialFrame = MakeFrame();
	for (int identity = 0; identity < 4; ++identity)
		DrawParticipant(initialFrame, initialRects[static_cast<size_t>(identity)], identity);
	DetectionResult initialLayout = MakeLayout(initialRects);

	ParticipantTracker tracker;
	Check(tracker.CaptureAll(initialFrame, initialLayout, 8) == 4, "forced snapshot captures every participant");
	DetectionResult initiallyAssigned = tracker.Assign(initialFrame, initialLayout, 8);
	Check(initiallyAssigned.tiles.size() == 4, "all snapshot participants are assigned");

	const std::vector<NormalizedRect> newRects = {{0.02f, 0.18f, 0.29f, 0.62f},
						      {0.355f, 0.18f, 0.29f, 0.62f},
						      {0.69f, 0.18f, 0.29f, 0.62f}};
	AnalysisFrame newFrame = MakeFrame();
	DrawParticipant(newFrame, newRects[0], 0);
	DrawParticipant(newFrame, newRects[1], 1);
	DrawParticipant(newFrame, newRects[2], 3);
	DetectionResult newLayout = MakeLayout(newRects);

	const DetectionResult reassigned = tracker.Assign(newFrame, newLayout, 8);
	std::vector<int> logicalSlots;
	for (const DetectedTile &tile : reassigned.tiles)
		logicalSlots.push_back(tile.logicalSlot);
	Check(logicalSlots == std::vector<int>({0, 1, 3}), "survivors keep slots 1, 2 and 4 after slot 3 leaves");
	Check(tracker.UnmatchedTileCount() == 0, "every surviving tile has a unique confident match");

	const std::vector<ParticipantTrackingSlot> statuses = tracker.Slots(4);
	Check(statuses[0].assigned && statuses[1].assigned && !statuses[2].assigned && statuses[3].assigned,
	      "the departed participant is explicitly unassigned");

	AnalysisFrame returnFrame = MakeFrame();
	for (int identity = 0; identity < 4; ++identity)
		DrawParticipant(returnFrame, initialRects[static_cast<size_t>(identity)], identity);
	const DetectionResult returned = tracker.Assign(returnFrame, initialLayout, 8);
	logicalSlots.clear();
	for (const DetectedTile &tile : returned.tiles)
		logicalSlots.push_back(tile.logicalSlot);
	Check(logicalSlots == std::vector<int>({0, 1, 2, 3}), "a returning participant reclaims the original slot");

	const NormalizedRect unknownRect{0.08f, 0.12f, 0.84f, 0.76f};
	AnalysisFrame unknownFrame = MakeFrame();
	DrawSolid(unknownFrame, unknownRect, {118, 118, 118});
	DetectionResult unknownLayout = MakeLayout({unknownRect});
	const DetectionResult unknown = tracker.Assign(unknownFrame, unknownLayout, 8);
	Check(unknown.tiles.size() == 1 && unknown.tiles[0].logicalSlot == -1 && tracker.UnmatchedTileCount() == 1,
	      "an unknown or ambiguous participant is left unassigned");

	Check(tracker.CaptureSlot(unknownFrame, unknownLayout, 0, 2),
	      "manual correction replaces the selected slot reference");
	const DetectionResult corrected = tracker.Assign(unknownFrame, unknownLayout, 8);
	Check(corrected.tiles.size() == 1 && corrected.tiles[0].logicalSlot == 2,
	      "the manually assigned tile is routed to the selected logical slot");
}

void RunFingerprintPersistence()
{
	std::printf("fingerprint persistence\n");
	AnalysisFrame frame = MakeFrame(200, 120);
	const NormalizedRect rect{0.05f, 0.05f, 0.90f, 0.90f};
	DrawParticipant(frame, rect, 1);
	const ParticipantFingerprint original = ParticipantTracker::Fingerprint(frame, rect);
	const std::string encoded = original.ToHex();
	ParticipantFingerprint decoded;
	Check(ParticipantFingerprint::FromHex(encoded, decoded), "a persisted fingerprint decodes");
	Check(ParticipantTracker::Distance(original, decoded) == 0.0f, "persistence is lossless");
	Check(!ParticipantFingerprint::FromHex("not-a-fingerprint", decoded), "malformed persisted data is rejected");
}

void RunCameraOffParticipants()
{
	std::printf("camera-off participants\n");
	const std::vector<NormalizedRect> initialRects = {{0.01f, 0.05f, 0.31f, 0.40f},
							  {0.345f, 0.05f, 0.31f, 0.40f},
							  {0.68f, 0.05f, 0.31f, 0.40f}};
	AnalysisFrame initialFrame = MakeFrame(600, 300);
	DrawCameraOffParticipant(initialFrame, initialRects[0], 0, {69, 62, 56});
	DrawCameraOffParticipant(initialFrame, initialRects[1], 1, {69, 62, 56});
	DrawCameraOffParticipant(initialFrame, initialRects[2], 2, {162, 159, 142});

	ParticipantTracker tracker;
	const DetectionResult initialLayout = MakeLayout(initialRects);
	Check(tracker.CaptureAll(initialFrame, initialLayout, 8) == 3,
	      "forced snapshot captures uniform tiles with central avatars");

	/* The first participant leaves; Discord enlarges and reflows the others. */
	const std::vector<NormalizedRect> newRects = {{0.02f, 0.18f, 0.46f, 0.62f}, {0.52f, 0.18f, 0.46f, 0.62f}};
	AnalysisFrame newFrame = MakeFrame(600, 300);
	DrawCameraOffParticipant(newFrame, newRects[0], 1, {69, 62, 56});
	DrawCameraOffParticipant(newFrame, newRects[1], 2, {162, 159, 142});
	const DetectionResult reassigned = tracker.Assign(newFrame, MakeLayout(newRects), 8);
	std::vector<int> logicalSlots;
	for (const DetectedTile &tile : reassigned.tiles)
		logicalSlots.push_back(tile.logicalSlot);
	Check(logicalSlots == std::vector<int>({1, 2}),
	      "avatars remain distinguishable after camera-off tiles resize and reflow");
	Check(tracker.UnmatchedTileCount() == 0, "camera-off survivors both receive confident matches");

	AnalysisFrame comparisonFrame = MakeFrame(600, 300);
	const NormalizedRect comparisonRect{0.10f, 0.10f, 0.80f, 0.80f};
	DrawCameraOffParticipant(comparisonFrame, comparisonRect, 1, {69, 62, 56});
	const ParticipantFingerprint original = ParticipantTracker::Fingerprint(initialFrame, initialRects[1]);
	const ParticipantFingerprint resized = ParticipantTracker::Fingerprint(comparisonFrame, comparisonRect);
	const ParticipantFingerprint otherAvatar = ParticipantTracker::Fingerprint(initialFrame, initialRects[0]);
	Check(ParticipantTracker::Distance(original, resized) < ParticipantTracker::Distance(original, otherAvatar),
	      "the central avatar outweighs a shared uniform background");
}

void RunSimilarFrozenShares()
{
	std::printf("similar frozen screen shares\n");
	const std::vector<NormalizedRect> initialRects = {{0.02f, 0.12f, 0.46f, 0.72f}, {0.52f, 0.12f, 0.46f, 0.72f}};
	AnalysisFrame initialFrame = MakeFrame(600, 300);
	/* Same central image in both, like Discord's Watch Stream overlay; only the background differs. */
	DrawCameraOffParticipant(initialFrame, initialRects[0], 0, {30, 31, 34});
	DrawCameraOffParticipant(initialFrame, initialRects[1], 0, {38, 39, 42});

	ParticipantTracker tracker;
	const DetectionResult initialLayout = MakeLayout(initialRects);
	Check(tracker.CaptureAll(initialFrame, initialLayout, 8) == 2, "both similar shares are captured");

	const std::vector<NormalizedRect> resizedRects = {{0.01f, 0.08f, 0.48f, 0.82f}, {0.51f, 0.08f, 0.48f, 0.82f}};
	AnalysisFrame resizedFrame = MakeFrame(600, 300);
	DrawCameraOffParticipant(resizedFrame, resizedRects[0], 0, {30, 31, 34});
	DrawCameraOffParticipant(resizedFrame, resizedRects[1], 0, {38, 39, 42});
	const DetectionResult assigned = tracker.Assign(resizedFrame, MakeLayout(resizedRects), 8);
	Check(assigned.tiles.size() == 2 && assigned.tiles[0].logicalSlot == 0 && assigned.tiles[1].logicalSlot == 1,
	      "very close but exact visual matches keep both logical slots");
	Check(tracker.UnmatchedTileCount() == 0, "neither frozen share is discarded as ambiguous");
}

} // namespace

int main()
{
	std::printf("Ninja Discord Auto Crop - participant tracker test\n\n");
	RunPositionalFallback();
	RunPersistentDeparture();
	RunCameraOffParticipants();
	RunSimilarFrozenShares();
	RunFingerprintPersistence();
	std::printf("\n%s (%d failure(s))\n", g_failures == 0 ? "PASSED" : "FAILED", g_failures);
	return g_failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
