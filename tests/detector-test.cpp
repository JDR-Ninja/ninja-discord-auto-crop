/*
Ninja Discord Auto Crop — standalone tile detector test

Runs the OBS-free detector on synthetic Discord grid frames and checks tile
count, reading order and confidence.

Build (from the repository root, in a Developer Command Prompt):

    cl /std:c++20 /EHsc /W4 /Isrc /Fe:detector-test.exe ^
       tests\detector-test.cpp src\tile-detector.cpp

Run:

    detector-test.exe
*/

#include "tile-detector.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

using namespace dac;

namespace {

constexpr uint32_t kWidth = 480;
constexpr uint32_t kHeight = 270;

int g_failures = 0;

struct Image {
	AnalysisFrame frame;

	Image()
	{
		frame.width = kWidth;
		frame.height = kHeight;
		frame.sourceWidth = 1920;
		frame.sourceHeight = 1080;
		frame.rgba.assign(static_cast<size_t>(kWidth) * kHeight * 4, 0);
		for (size_t i = 3; i < frame.rgba.size(); i += 4)
			frame.rgba[i] = 255;
	}

	void Fill(int x0, int y0, int x1, int y1, int base, int span)
	{
		for (int y = y0; y < y1; ++y) {
			for (int x = x0; x < x1; ++x) {
				if (x < 0 || y < 0 || x >= static_cast<int>(kWidth) ||
				    y >= static_cast<int>(kHeight))
					continue;
				/* Gradient: stays above the content threshold but is not a flat block. */
				const int value =
					base + (span * ((x - x0) + (y - y0))) / std::max(1, (x1 - x0) + (y1 - y0));
				const size_t index = (static_cast<size_t>(y) * kWidth + x) * 4;
				frame.rgba[index + 0] = static_cast<uint8_t>(value);
				frame.rgba[index + 1] = static_cast<uint8_t>(value);
				frame.rgba[index + 2] = static_cast<uint8_t>(value);
				frame.rgba[index + 3] = 255;
			}
		}
	}

	/* Tall strip that must be rejected on aspect ratio. */
	void AddSidebar() { Fill(0, 0, 40, kHeight, 40, 12); }

	/* Wide, thin strips above the accepted aspect ratio. */
	void AddHeaderAndControls()
	{
		Fill(44, 0, kWidth, 5, 48, 10);
		Fill(160, 266, 360, kHeight, 55, 10);
	}
};

struct Rect {
	int x0, y0, x1, y1;
};

/* Discord layout: rows filled left to right, each centred, last row holds the remainder. */
std::vector<Rect> GridLayout(int count, int columns)
{
	constexpr int regionX0 = 56;
	constexpr int regionY0 = 8;
	constexpr int regionX1 = 472;
	constexpr int regionY1 = 262;
	constexpr int gap = 6;

	const int rows = (count + columns - 1) / columns;
	const int tileWidth = (regionX1 - regionX0 - gap * (columns - 1)) / columns;
	const int tileHeight = (regionY1 - regionY0 - gap * (rows - 1)) / rows;

	std::vector<Rect> out;
	int remaining = count;

	for (int row = 0; row < rows; ++row) {
		const int inRow = std::min(columns, remaining);
		remaining -= inRow;

		const int rowWidth = inRow * tileWidth + (inRow - 1) * gap;
		const int startX = regionX0 + ((regionX1 - regionX0) - rowWidth) / 2;
		const int y0 = regionY0 + row * (tileHeight + gap);

		for (int column = 0; column < inRow; ++column) {
			const int x0 = startX + column * (tileWidth + gap);
			out.push_back({x0, y0, x0 + tileWidth, y0 + tileHeight});
		}
	}

	return out;
}

void Check(bool condition, const std::string &what)
{
	if (condition) {
		std::printf("    ok    %s\n", what.c_str());
	} else {
		std::printf("    FAIL  %s\n", what.c_str());
		++g_failures;
	}
}

void RunCase(const char *label, int count, int columns, bool withSidebar, bool withChrome = false)
{
	std::printf("  %s\n", label);

	Image image;
	if (withSidebar)
		image.AddSidebar();
	if (withChrome)
		image.AddHeaderAndControls();

	const std::vector<Rect> expected = GridLayout(count, columns);
	int shade = 70;
	for (const Rect &r : expected) {
		image.Fill(r.x0, r.y0, r.x1, r.y1, shade, 90);
		shade += 9;
	}

	DetectorSettings settings;
	DetectionDebug debug;
	TileDetector detector;

	const DetectionResult result = detector.Detect(image.frame, settings, &debug);

	std::printf("    detected %d tile(s), confidence %.2f, %d row(s) x %d column(s), rejected %d\n",
		    static_cast<int>(result.tiles.size()), static_cast<double>(result.overallConfidence),
		    result.rowCount, result.columnCount, debug.rejectedLeafCount);

	Check(result.tiles.size() == expected.size(),
	      "tile count is " + std::to_string(expected.size()));

	if (result.tiles.size() != expected.size())
		return;

	Check(result.overallConfidence >= 0.75f, "confidence reaches the default minimum of 0.75");

	bool orderOk = true;
	bool geometryOk = true;
	for (size_t i = 0; i < expected.size(); ++i) {
		const DetectedTile &tile = result.tiles[i];
		const Rect &want = expected[i];

		const float wantX = static_cast<float>(want.x0) / kWidth;
		const float wantY = static_cast<float>(want.y0) / kHeight;
		const float wantW = static_cast<float>(want.x1 - want.x0) / kWidth;
		const float wantH = static_cast<float>(want.y1 - want.y0) / kHeight;

		const float tolerance = 0.02f;
		if (std::fabs(tile.rect.x - wantX) > tolerance || std::fabs(tile.rect.y - wantY) > tolerance ||
		    std::fabs(tile.rect.width - wantW) > tolerance ||
		    std::fabs(tile.rect.height - wantH) > tolerance) {
			geometryOk = false;
			std::printf("      tile %zu: got %.3f,%.3f %.3fx%.3f  want %.3f,%.3f %.3fx%.3f\n", i,
				    tile.rect.x, tile.rect.y, tile.rect.width, tile.rect.height, wantX, wantY,
				    wantW, wantH);
		}

		if (i > 0) {
			const DetectedTile &previous = result.tiles[i - 1];
			const bool sameRow = tile.row == previous.row;
			if (sameRow && tile.rect.x <= previous.rect.x)
				orderOk = false;
			if (!sameRow && tile.rect.y <= previous.rect.y)
				orderOk = false;
		}
	}

	Check(geometryOk, "every rectangle matches the synthetic layout");
	Check(orderOk, "tiles are ordered top to bottom, then left to right");
}

void RunEmptyCase()
{
	std::printf("  empty call area\n");

	Image image;
	image.AddSidebar();

	DetectorSettings settings;
	TileDetector detector;
	const DetectionResult result = detector.Detect(image.frame, settings, nullptr);

	std::printf("    detected %d tile(s), confidence %.2f\n", static_cast<int>(result.tiles.size()),
		    static_cast<double>(result.overallConfidence));
	Check(result.tiles.empty(), "a sidebar on its own yields no participant tiles");
}

void RunInvalidCase()
{
	std::printf("  malformed input\n");

	AnalysisFrame frame;
	DetectorSettings settings;
	TileDetector detector;
	const DetectionResult result = detector.Detect(frame, settings, nullptr);

	Check(result.tiles.empty(), "an empty frame is rejected without crashing");
	Check(result.overallConfidence == 0.0f, "an empty frame scores zero confidence");
}

} // namespace

int main()
{
	std::printf("Ninja Discord Auto Crop - tile detector test\n\n");

	RunCase("1 participant", 1, 1, true);
	RunCase("2 participants (1 row)", 2, 2, true);
	RunCase("3 participants (2 + 1)", 3, 2, true);
	RunCase("4 participants (2 x 2)", 4, 2, true);
	RunCase("5 participants (3 + 2)", 5, 3, true);
	RunCase("6 participants (3 x 2)", 6, 3, true);
	RunCase("4 participants, no sidebar", 4, 2, false);
	RunCase("6 participants + sidebar, header and control bar", 6, 3, true, true);
	RunEmptyCase();
	RunInvalidCase();

	std::printf("\n%s (%d failure(s))\n", g_failures == 0 ? "PASSED" : "FAILED", g_failures);
	return g_failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
