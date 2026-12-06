/*
Ninja Discord Auto Crop — realistic Discord frame test

Reproduces a real 1920x1040 Discord call window (3 x 2 grid, title bar),
downscales it with a bilinear simulation of OBS's sampler (a box filter would
smear thin gaps), and runs the detector. Unlike detector-test.cpp it uses
Discord's real 8 to 12 px gaps, which are what break segmentation.

Build (from the repository root, in a Developer Command Prompt):

    cl /std:c++20 /EHsc /W4 /Isrc /Fe:discord-frame-test.exe ^
       tests\discord-frame-test.cpp src\tile-detector.cpp
*/

#include "tile-detector.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <vector>

using namespace dac;

namespace {

constexpr uint32_t kSourceWidth = 1920;
constexpr uint32_t kSourceHeight = 1040;

int g_failures = 0;

struct Rgb {
	uint8_t r, g, b;
};

struct Frame {
	uint32_t width = 0;
	uint32_t height = 0;
	std::vector<uint8_t> rgba;

	Frame(uint32_t w, uint32_t h) : width(w), height(h)
	{
		rgba.assign(static_cast<size_t>(w) * h * 4, 0);
		for (size_t i = 3; i < rgba.size(); i += 4)
			rgba[i] = 255;
	}

	void Set(int x, int y, Rgb c)
	{
		if (x < 0 || y < 0 || x >= static_cast<int>(width) || y >= static_cast<int>(height))
			return;
		const size_t i = (static_cast<size_t>(y) * width + x) * 4;
		rgba[i + 0] = c.r;
		rgba[i + 1] = c.g;
		rgba[i + 2] = c.b;
		rgba[i + 3] = 255;
	}

	Rgb Get(int x, int y) const
	{
		x = std::clamp(x, 0, static_cast<int>(width) - 1);
		y = std::clamp(y, 0, static_cast<int>(height) - 1);
		const size_t i = (static_cast<size_t>(y) * width + x) * 4;
		return {rgba[i + 0], rgba[i + 1], rgba[i + 2]};
	}

	void FillRect(int x0, int y0, int x1, int y1, Rgb c)
	{
		for (int y = y0; y < y1; ++y)
			for (int x = x0; x < x1; ++x)
				Set(x, y, c);
	}
};

/* Webcam feed. Brightness varies along both axes: a column-only gradient made dark columns
 * indistinguishable from inter-tile gaps, which no real camera produces. */
void DrawWebcamTile(Frame &frame, int x0, int y0, int x1, int y1)
{
	const int width = x1 - x0;
	const int height = y1 - y0;

	const auto grain = [](int x, int y) {
		uint32_t h = static_cast<uint32_t>(x) * 374761393u + static_cast<uint32_t>(y) * 668265263u;
		h = (h ^ (h >> 13)) * 1274126177u;
		return static_cast<int>((h >> 24) % 11u) - 5;
	};

	for (int y = y0; y < y1; ++y) {
		for (int x = x0; x < x1; ++x) {
			const float u = static_cast<float>(x - x0) / static_cast<float>(width);
			const float v = static_cast<float>(y - y0) / static_cast<float>(height);

			int value;
			if (u < 0.58f) {
				/* Unlit room: never constant along a column. */
				value = 16 + static_cast<int>(18.0f * v * v);
				if (v > 0.70f && v < 0.74f)
					value += 26;
				if (u > 0.42f && u < 0.46f)
					value += 34;
			} else {
				value = 110 + static_cast<int>(55.0f * (u - 0.58f) / 0.42f) -
					static_cast<int>(25.0f * v);
			}

			const float dx = (u - 0.30f) * 1.6f;
			const float dy = (v - 0.55f);
			if (dx * dx + dy * dy < 0.045f)
				value = 88 + static_cast<int>(20.0f * dy);

			value += grain(x, y);

			const uint8_t g = static_cast<uint8_t>(std::clamp(value, 0, 255));
			frame.Set(x, y, {g, g, g});
		}
	}
}

/* Camera-off tile. `radiusDivisor` 8 is a small avatar, 4 a large one (what Discord shows in
 * small tiles): past a quarter of the rows the 75th-percentile line is an avatar line, so the
 * flat background reads as "dark". */
void DrawAvatarTile(Frame &frame, int x0, int y0, int x1, int y1, Rgb background, Rgb avatar, int radiusDivisor)
{
	frame.FillRect(x0, y0, x1, y1, background);

	const int cx = (x0 + x1) / 2;
	const int cy = (y0 + y1) / 2;
	const int radius = std::min(x1 - x0, y1 - y0) / radiusDivisor;

	for (int y = cy - radius; y <= cy + radius; ++y)
		for (int x = cx - radius; x <= cx + radius; ++x)
			if ((x - cx) * (x - cx) + (y - cy) * (y - cy) <= radius * radius)
				frame.Set(x, y, avatar);
}

struct TileBox {
	int x0, y0, x1, y1;
};

/* Deterministic noise: real captures jitter even between tiles, which bounds how low the
 * background tolerance can go; without it the sweep would favour synthetic-only values. */
void ApplyNoise(Frame &frame, int amplitude, uint32_t seed)
{
	if (amplitude <= 0)
		return;

	uint32_t state = seed | 1u;
	const auto next = [&state]() {
		state ^= state << 13;
		state ^= state >> 17;
		state ^= state << 5;
		return state;
	};

	for (size_t i = 0; i < frame.rgba.size(); i += 4) {
		const int jitter = static_cast<int>(next() % static_cast<uint32_t>(amplitude * 2 + 1)) - amplitude;
		for (int c = 0; c < 3; ++c) {
			const int v = static_cast<int>(frame.rgba[i + c]) + jitter;
			frame.rgba[i + c] = static_cast<uint8_t>(std::clamp(v, 0, 255));
		}
	}
}

/* `gap` is in source pixels. `bottomPanel` adds a panel behind a pure-black band the root
 * cuts at; a separator ceiling inherited from that cut alone would hide every inter-tile gap. */
Frame BuildDiscordFrame(int gap, int callBackground, int avatarDivisor, bool bottomPanel,
			std::vector<TileBox> &expected)
{
	Frame frame(kSourceWidth, kSourceHeight);
	expected.clear();

	/* Full-width bright title bar: used to hide every gap. */
	frame.FillRect(0, 0, kSourceWidth, 24, {30, 30, 30});

	constexpr int marginX = 10;
	constexpr int top = 172;
	constexpr int tileHeight = 352;

	/* Two black levels: with a single global estimate the letterbox sets it to 0 and every
	 * inter-tile gap reads as content, collapsing the grid into one tile. */
	if (callBackground > 0) {
		const uint8_t v = static_cast<uint8_t>(callBackground);
		frame.FillRect(0, top - 30, kSourceWidth, top + 2 * tileHeight + gap + 30, {v, v, v});
	}

	const int usableWidth = kSourceWidth - marginX * 2;
	const int tileWidth = (usableWidth - gap * 2) / 3;

	const Rgb brown{74, 63, 56};
	const Rgb beige{176, 171, 155};
	const Rgb avatarA{150, 120, 90};
	const Rgb avatarB{120, 90, 150};

	for (int row = 0; row < 2; ++row) {
		const int y0 = top + row * (tileHeight + gap);
		const int y1 = y0 + tileHeight;

		for (int column = 0; column < 3; ++column) {
			const int x0 = marginX + column * (tileWidth + gap);
			const int x1 = x0 + tileWidth;

			if (column == 0)
				DrawWebcamTile(frame, x0, y0, x1, y1);
			else if (column == 1)
				DrawAvatarTile(frame, x0, y0, x1, y1, brown, avatarA, avatarDivisor);
			else
				DrawAvatarTile(frame, x0, y0, x1, y1, beige, avatarB, avatarDivisor);

			expected.push_back({x0, y0, x1, y1});
		}
	}

	if (bottomPanel) {
		/* Rejected by aspect ratio; only needs height so the root splits at the band. */
		const int panelTop = top + 2 * tileHeight + gap + 30 + 20;
		frame.FillRect(marginX, panelTop, kSourceWidth - marginX, kSourceHeight, {44, 44, 48});
		for (int b = 0; b < 5; ++b) {
			const int bx = kSourceWidth / 2 - 280 + b * 120;
			frame.FillRect(bx, panelTop + 25, bx + 72, panelTop + 75, {180, 180, 190});
		}
	}

	return frame;
}

/* Mimics OBS: one bilinear tap per output pixel at the centre of its footprint. */
AnalysisFrame BilinearDownscale(const Frame &source, uint32_t targetWidth)
{
	const double scale = static_cast<double>(targetWidth) / static_cast<double>(source.width);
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

			const Rgb c00 = source.Get(x0, y0);
			const Rgb c10 = source.Get(x0 + 1, y0);
			const Rgb c01 = source.Get(x0, y0 + 1);
			const Rgb c11 = source.Get(x0 + 1, y0 + 1);

			auto mix = [&](uint8_t a, uint8_t b, uint8_t c, uint8_t d) {
				const double top = a + (b - a) * fx;
				const double bottom = c + (d - c) * fx;
				return static_cast<uint8_t>(std::clamp(top + (bottom - top) * fy, 0.0, 255.0));
			};

			const size_t i = (static_cast<size_t>(y) * targetWidth + x) * 4;
			out.rgba[i + 0] = mix(c00.r, c10.r, c01.r, c11.r);
			out.rgba[i + 1] = mix(c00.g, c10.g, c01.g, c11.g);
			out.rgba[i + 2] = mix(c00.b, c10.b, c01.b, c11.b);
			out.rgba[i + 3] = 255;
		}
	}

	return out;
}

/* Pre-reduced so the sweep does not rebuild the frame per parameter set. */
struct Scenario {
	int gap = 0;
	int noise = 0;
	int callBackground = 0;
	AnalysisFrame reduced;
	std::vector<TileBox> expected;
};

std::vector<Scenario> BuildScenarios(int avatarDivisor, bool bottomPanel)
{
	std::vector<Scenario> scenarios;

	for (int gap : {6, 8, 12, 16}) {
		for (int noise : {0, 4, 8}) {
			for (int callBackground : {0, 8, 14, 22}) {
				std::vector<TileBox> expected;
				Frame source =
					BuildDiscordFrame(gap, callBackground, avatarDivisor, bottomPanel, expected);
				ApplyNoise(source, noise,
					   static_cast<uint32_t>(gap * 977 + noise * 31 + callBackground * 7 + 1));

				for (uint32_t width : {480u, 600u, 960u}) {
					Scenario scenario;
					scenario.gap = gap;
					scenario.noise = noise;
					scenario.callBackground = callBackground;
					scenario.expected = expected;
					scenario.reduced = BilinearDownscale(source, width);
					scenarios.push_back(std::move(scenario));
				}
			}
		}
	}

	return scenarios;
}

struct CaseResult {
	bool ok = false;
	size_t tiles = 0;
	float confidence = 0.0f;
	double worstEdge = 0.0;
};

CaseResult Evaluate(const Scenario &scenario, const DetectorSettings &settings)
{
	TileDetector detector;
	const DetectionResult result = detector.Detect(scenario.reduced, settings, nullptr);

	CaseResult out;
	out.tiles = result.tiles.size();
	out.confidence = result.overallConfidence;

	if (out.tiles != scenario.expected.size())
		return out;

	for (size_t i = 0; i < scenario.expected.size(); ++i) {
		const NormalizedRect &r = result.tiles[i].rect;
		const TileBox &want = scenario.expected[i];
		const auto delta = [&out](double got, double wanted) {
			out.worstEdge = std::max(out.worstEdge, std::fabs(got - wanted));
		};
		delta(static_cast<double>(r.x) * kSourceWidth, want.x0);
		delta(static_cast<double>(r.y) * kSourceHeight, want.y0);
		delta(static_cast<double>(r.Right()) * kSourceWidth, want.x1);
		delta(static_cast<double>(r.Bottom()) * kSourceHeight, want.y1);
	}

	out.ok = out.confidence >= 0.75f && out.worstEdge <= 24.0;
	return out;
}

int Score(const std::vector<Scenario> &scenarios, const DetectorSettings &settings, bool verbose)
{
	int good = 0;
	for (const Scenario &scenario : scenarios) {
		const CaseResult r = Evaluate(scenario, settings);
		if (r.ok)
			++good;
		if (verbose)
			std::printf("  gap %2d | noise %d | callBg %2d | %4ux%-4u | %zu tile(s) | conf %.2f | edge %5.1f px  %s\n",
				    scenario.gap, scenario.noise, scenario.callBackground, scenario.reduced.width,
				    scenario.reduced.height, r.tiles, static_cast<double>(r.confidence), r.worstEdge,
				    r.ok ? "ok" : "<-- BAD");
	}
	return good;
}

} // namespace

int main()
{
	std::printf("Ninja Discord Auto Crop - realistic 1920x1040 Discord frame\n");
	std::printf("3 x 2 grid: dark webcam | brown camera-off | beige camera-off\n");

	/* Three sets of the same 144 scenarios: small avatar, large avatar, large avatar + bottom panel. */
	struct Set {
		const char *name;
		std::vector<Scenario> scenarios;
	};
	const std::vector<Set> sets = {{"small", BuildScenarios(8, false)},
				       {"large", BuildScenarios(4, false)},
				       {"panel", BuildScenarios(4, true)}};
	const int perSet = static_cast<int>(sets.front().scenarios.size());
	const int total = perSet * static_cast<int>(sets.size());
	std::printf("%d scenarios per set: gap 6/8/12/16 px x noise 0/4/8 x call background 0/8/14/22 "
		    "x analysis 480/600/960\n\n",
		    perSet);

	auto scoreAll = [&](const DetectorSettings &s, bool verbose, std::vector<int> &perSetScores) {
		perSetScores.clear();
		int sum = 0;
		for (const Set &set : sets) {
			if (verbose)
				std::printf("=== shipping defaults, %s ===\n", set.name);
			const int score = Score(set.scenarios, s, verbose);
			perSetScores.push_back(score);
			sum += score;
		}
		return sum;
	};

	const DetectorSettings shipping;
	std::vector<int> baselineSets;
	const int baseline = scoreAll(shipping, true, baselineSets);
	std::printf(
		"  gapRel %.2f, gapDev %.3f, sepTol %.3f, nearBlack %.3f -> small %d, large %d, panel %d (of %d)\n\n",
		static_cast<double>(shipping.gapRelativeThreshold), static_cast<double>(shipping.gapMaxDeviation),
		static_cast<double>(shipping.separatorLumaTolerance), static_cast<double>(shipping.separatorNearBlack),
		baselineSets[0], baselineSets[1], baselineSets[2], perSet);

	DetectorSettings best = shipping;
	int bestScore = baseline;
	std::vector<int> setScores;

	auto consider = [&](const DetectorSettings &s, const char *row) {
		const int score = scoreAll(s, false, setScores);
		if (score * 4 >= total * 3)
			std::printf("%s  %3d  %3d  %3d\n", row, setScores[0], setScores[1], setScores[2]);
		if (score > bestScore) {
			bestScore = score;
			best = s;
		}
	};

	std::printf("=== sweep 1: gapRel x gapDev x sepTol, shipping nearBlack (only >= 75%%) ===\n");
	std::printf("  gapRel  gapDev  sepTol  small large panel\n");
	for (float gapRel : {0.06f, 0.10f, 0.14f, 0.18f, 0.22f}) {
		for (float gapDev : {0.010f, 0.013f, 0.016f, 0.020f, 0.026f, 0.034f}) {
			for (float sepTol : {0.0f, 0.02f, 0.04f, 0.06f, 0.08f, 0.12f}) {
				DetectorSettings s;
				s.gapRelativeThreshold = gapRel;
				s.gapMaxDeviation = gapDev;
				s.separatorLumaTolerance = sepTol;
				char row[64];
				std::snprintf(row, sizeof(row), "  %.2f    %.3f   %.2f  ", static_cast<double>(gapRel),
					      static_cast<double>(gapDev), static_cast<double>(sepTol));
				consider(s, row);
			}
		}
	}

	std::printf("\n=== sweep 2: sepTol x nearBlack, shipping gapRel/gapDev (only >= 75%%) ===\n");
	std::printf("  sepTol  nearBlack  small large panel\n");
	for (float sepTol : {0.0f, 0.02f, 0.04f, 0.06f, 0.08f}) {
		for (float nearBlack : {0.0f, 0.04f, 0.08f, 0.10f, 0.12f, 0.14f, 0.16f, 0.18f, 0.22f}) {
			DetectorSettings s;
			s.separatorLumaTolerance = sepTol;
			s.separatorNearBlack = nearBlack;
			char row[64];
			std::snprintf(row, sizeof(row), "  %.2f    %.2f     ", static_cast<double>(sepTol),
				      static_cast<double>(nearBlack));
			consider(s, row);
		}
	}

	std::printf("\n=== best in sweep: gapRel %.2f, gapDev %.3f, sepTol %.2f, nearBlack %.2f -> %d/%d ===\n",
		    static_cast<double>(best.gapRelativeThreshold), static_cast<double>(best.gapMaxDeviation),
		    static_cast<double>(best.separatorLumaTolerance), static_cast<double>(best.separatorNearBlack),
		    bestScore, total);

	/* Gate on the shipping defaults; the sweep only shows their margin. */
	g_failures = (baseline == total) ? 0 : 1;
	std::printf("\nShipping defaults scored %d/%d (small %d/%d, large %d/%d, panel %d/%d).\n%s\n", baseline, total,
		    baselineSets[0], perSet, baselineSets[1], perSet, baselineSets[2], perSet,
		    g_failures == 0 ? "PASSED" : "FAILED - the shipping defaults no longer segment a real layout");
	return g_failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
