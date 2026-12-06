/*
Ninja Discord Auto Crop — run the detector offline on a fake Discord frame (PPM).

Diagnostic tool for tests/fake-discord: reduces the frame the way OBS does (one bilinear tap
per output pixel) and prints accepted tiles plus the leaves the detector rejected.

Build (from the repository root, in a Developer Command Prompt):
    cl /O2 /std:c++20 /EHsc /W4 /Isrc /Fe:detect-ppm.exe tests\fake-discord\detect-ppm.cpp src\tile-detector.cpp
Run:
    detect-ppm.exe frame.ppm [analysisWidth=480]
*/

#include "tile-detector.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>
#include <vector>

using namespace dac;

namespace {

struct Image {
	uint32_t width = 0;
	uint32_t height = 0;
	std::vector<uint8_t> rgb;

	const uint8_t *At(int x, int y) const
	{
		x = std::clamp(x, 0, static_cast<int>(width) - 1);
		y = std::clamp(y, 0, static_cast<int>(height) - 1);
		return &rgb[(static_cast<size_t>(y) * width + x) * 3];
	}
};

bool LoadPpm(const char *path, Image &image)
{
	std::ifstream in(path, std::ios::binary);
	std::string magic;
	int maxValue = 0;
	in >> magic >> image.width >> image.height >> maxValue;
	in.get();
	if (!in || magic != "P6" || maxValue != 255)
		return false;
	image.rgb.resize(static_cast<size_t>(image.width) * image.height * 3);
	in.read(reinterpret_cast<char *>(image.rgb.data()), static_cast<std::streamsize>(image.rgb.size()));
	return static_cast<bool>(in);
}

/* Same reduction as tests/discord-frame-test.cpp BilinearDownscale. */
AnalysisFrame Reduce(const Image &source, uint32_t targetWidth)
{
	const double scale = static_cast<double>(targetWidth) / source.width;
	uint32_t targetHeight = static_cast<uint32_t>(source.height * scale + 0.5);
	targetWidth &= ~1u;
	targetHeight &= ~1u;

	AnalysisFrame out;
	out.width = targetWidth;
	out.height = targetHeight;
	out.sourceWidth = source.width;
	out.sourceHeight = source.height;
	out.rgba.assign(static_cast<size_t>(targetWidth) * targetHeight * 4, 255);

	const double stepX = static_cast<double>(source.width) / targetWidth;
	const double stepY = static_cast<double>(source.height) / targetHeight;
	for (uint32_t y = 0; y < targetHeight; ++y) {
		const double sy = (y + 0.5) * stepY - 0.5;
		const int y0 = static_cast<int>(std::floor(sy));
		const double fy = sy - y0;
		for (uint32_t x = 0; x < targetWidth; ++x) {
			const double sx = (x + 0.5) * stepX - 0.5;
			const int x0 = static_cast<int>(std::floor(sx));
			const double fx = sx - x0;
			const uint8_t *c00 = source.At(x0, y0), *c10 = source.At(x0 + 1, y0);
			const uint8_t *c01 = source.At(x0, y0 + 1), *c11 = source.At(x0 + 1, y0 + 1);
			const size_t i = (static_cast<size_t>(y) * targetWidth + x) * 4;
			for (int k = 0; k < 3; ++k) {
				const double top = c00[k] + (c10[k] - c00[k]) * fx;
				const double bottom = c01[k] + (c11[k] - c01[k]) * fx;
				out.rgba[i + k] = static_cast<uint8_t>(std::clamp(top + (bottom - top) * fy, 0.0, 255.0));
			}
		}
	}
	return out;
}

void PrintRect(const char *label, const NormalizedRect &r, uint32_t w, uint32_t h)
{
	std::printf("  %-9s x=%5.0f y=%5.0f w=%5.0f h=%5.0f  (norm %.3f %.3f %.3f %.3f)\n", label, r.x * w, r.y * h,
		    r.width * w, r.height * h, r.x, r.y, r.width, r.height);
}

} // namespace

int main(int argc, char **argv)
{
	if (argc < 2) {
		std::fprintf(stderr, "usage: detect-ppm frame.ppm [analysisWidth]\n");
		return 2;
	}
	Image image;
	if (!LoadPpm(argv[1], image)) {
		std::fprintf(stderr, "cannot read %s (binary P6, maxval 255)\n", argv[1]);
		return 2;
	}
	const uint32_t width = argc > 2 ? static_cast<uint32_t>(std::atoi(argv[2])) : 480u;
	const AnalysisFrame frame = Reduce(image, width);

	const DetectorSettings settings; /* shipping defaults */
	DetectionDebug debug;
	const DetectionResult result = TileDetector().Detect(frame, settings, &debug);

	std::printf("%s  %ux%u -> %ux%u  confidence %.2f  tiles %zu  leaves %d (rejected %d)  bg %u thr %u\n",
		    argv[1], image.width, image.height, frame.width, frame.height, result.overallConfidence,
		    result.tiles.size(), debug.rawLeafCount, debug.rejectedLeafCount, debug.backgroundLuma,
		    debug.contentThreshold);
	for (const DetectedTile &tile : result.tiles)
		PrintRect("tile", tile.rect, image.width, image.height);
	for (const NormalizedRect &rect : debug.rejected)
		PrintRect("rejected", rect, image.width, image.height);
	return 0;
}
