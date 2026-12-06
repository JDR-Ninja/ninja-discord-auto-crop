/*
Ninja Discord Auto Crop — geometry based tile detector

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

#include "tile-detector.hpp"

#include <algorithm>
#include <cmath>

namespace dac {

namespace {

/* Pixel rectangle in analysis-image space, half open on x1/y1. */
struct IRect {
	int x0 = 0;
	int y0 = 0;
	int x1 = 0;
	int y1 = 0;

	int Width() const { return x1 - x0; }
	int Height() const { return y1 - y0; }
	int Area() const { return Width() * Height(); }
	bool Valid() const { return x1 > x0 && y1 > y0; }
	float CenterY() const { return 0.5f * static_cast<float>(y0 + y1); }
};

struct Run {
	int start = 0;
	int end = 0;       /* half open */
	float luma = 0.0f; /* brightest line mean inside the run */

	int Length() const { return end - start; }
};

enum class Axis { Rows, Columns };

/* Caps the recursion output so a pathological frame cannot allocate without bound. */
constexpr size_t kMaxLeaves = 256;

/* Share of the ROI whose low-luma end defines "background"; independent of overall scene brightness. */
constexpr float kBackgroundPercentile = 0.10f;

/* Binary content mask plus summed-area table: O(1) projection profile of any sub-rectangle. */
class ContentMask {
public:
	ContentMask(const AnalysisFrame &frame, const IRect &roi, float tolerance, DetectionDebug *debug)
		: width_(static_cast<int>(frame.width)), height_(static_cast<int>(frame.height))
	{
		BuildLuma(frame);
		const uint8_t background = EstimateBackground(roi);
		const int rawThreshold = static_cast<int>(background) +
					 static_cast<int>(std::lround(tolerance * 255.0f));
		threshold_ = static_cast<uint8_t>(std::min(rawThreshold, 254));
		BuildSat();

		if (debug) {
			debug->backgroundLuma = background;
			debug->contentThreshold = threshold_;
		}
	}

	int Width() const { return width_; }
	int Height() const { return height_; }

	int Count(int x0, int y0, int x1, int y1) const
	{
		x0 = Clamp(x0, 0, width_);
		x1 = Clamp(x1, 0, width_);
		y0 = Clamp(y0, 0, height_);
		y1 = Clamp(y1, 0, height_);
		if (x1 <= x0 || y1 <= y0)
			return 0;

		const int stride = width_ + 1;
		const uint32_t a = sat_[static_cast<size_t>(y1) * stride + x1];
		const uint32_t b = sat_[static_cast<size_t>(y0) * stride + x1];
		const uint32_t c = sat_[static_cast<size_t>(y1) * stride + x0];
		const uint32_t d = sat_[static_cast<size_t>(y0) * stride + x0];
		return static_cast<int>(a - b - c + d);
	}

	int Count(const IRect &r) const { return Count(r.x0, r.y0, r.x1, r.y1); }

	struct LineStats {
		float mean = 0.0f;
		float variance = 0.0f;
	};

	/* Mean and variance of luma over a half-open rectangle, O(1). */
	LineStats Stats(int x0, int y0, int x1, int y1) const
	{
		x0 = Clamp(x0, 0, width_);
		x1 = Clamp(x1, 0, width_);
		y0 = Clamp(y0, 0, height_);
		y1 = Clamp(y1, 0, height_);
		if (x1 <= x0 || y1 <= y0)
			return {};

		const int stride = width_ + 1;
		const size_t i11 = static_cast<size_t>(y1) * stride + x1;
		const size_t i01 = static_cast<size_t>(y0) * stride + x1;
		const size_t i10 = static_cast<size_t>(y1) * stride + x0;
		const size_t i00 = static_cast<size_t>(y0) * stride + x0;

		const uint64_t sum = lumaSat_[i11] + lumaSat_[i00] - lumaSat_[i01] - lumaSat_[i10];
		const uint64_t sumSq = lumaSqSat_[i11] + lumaSqSat_[i00] - lumaSqSat_[i01] - lumaSqSat_[i10];
		const double area = static_cast<double>(x1 - x0) * static_cast<double>(y1 - y0);

		LineStats out;
		const double mean = static_cast<double>(sum) / area;
		out.mean = static_cast<float>(mean);
		out.variance = static_cast<float>(std::max(0.0, static_cast<double>(sumSq) / area - mean * mean));
		return out;
	}

	LineStats RowStats(int y, int x0, int x1) const { return Stats(x0, y, x1, y + 1); }
	LineStats ColumnStats(int x, int y0, int y1) const { return Stats(x, y0, x + 1, y1); }

private:
	void BuildLuma(const AnalysisFrame &frame)
	{
		luma_.resize(static_cast<size_t>(width_) * height_);
		const uint8_t *src = frame.rgba.data();
		for (size_t i = 0, n = luma_.size(); i < n; ++i) {
			const uint32_t r = src[i * 4 + 0];
			const uint32_t g = src[i * 4 + 1];
			const uint32_t b = src[i * 4 + 2];
			/* BT.709 luma in fixed point: 0.2126 / 0.7152 / 0.0722 */
			luma_[i] = static_cast<uint8_t>((54u * r + 183u * g + 19u * b) >> 8);
		}
	}

	uint8_t EstimateBackground(const IRect &roi) const
	{
		uint32_t histogram[256] = {};
		uint64_t total = 0;

		for (int y = roi.y0; y < roi.y1; ++y) {
			const uint8_t *row = luma_.data() + static_cast<size_t>(y) * width_;
			for (int x = roi.x0; x < roi.x1; ++x) {
				++histogram[row[x]];
				++total;
			}
		}

		if (total == 0)
			return 0;

		const uint64_t target = static_cast<uint64_t>(static_cast<double>(total) * kBackgroundPercentile);
		uint64_t running = 0;
		for (int value = 0; value < 256; ++value) {
			running += histogram[value];
			if (running >= target)
				return static_cast<uint8_t>(value);
		}
		return 0;
	}

	void BuildSat()
	{
		const int stride = width_ + 1;
		sat_.assign(static_cast<size_t>(stride) * (height_ + 1), 0u);
		lumaSat_.assign(static_cast<size_t>(stride) * (height_ + 1), 0ull);
		lumaSqSat_.assign(static_cast<size_t>(stride) * (height_ + 1), 0ull);

		for (int y = 0; y < height_; ++y) {
			const uint8_t *row = luma_.data() + static_cast<size_t>(y) * width_;
			uint32_t rowCount = 0;
			uint64_t rowLuma = 0;
			uint64_t rowLumaSq = 0;
			const size_t above = static_cast<size_t>(y) * stride;
			const size_t current = static_cast<size_t>(y + 1) * stride;
			for (int x = 0; x < width_; ++x) {
				const uint64_t value = row[x];
				rowCount += (row[x] > threshold_) ? 1u : 0u;
				rowLuma += value;
				rowLumaSq += value * value;
				sat_[current + x + 1] = sat_[above + x + 1] + rowCount;
				lumaSat_[current + x + 1] = lumaSat_[above + x + 1] + rowLuma;
				lumaSqSat_[current + x + 1] = lumaSqSat_[above + x + 1] + rowLumaSq;
			}
		}
	}

	int width_ = 0;
	int height_ = 0;
	uint8_t threshold_ = 0;
	std::vector<uint8_t> luma_;
	std::vector<uint32_t> sat_;
	std::vector<uint64_t> lumaSat_;
	std::vector<uint64_t> lumaSqSat_;
};

float Percentile(std::vector<float> values, float fraction)
{
	if (values.empty())
		return 0.0f;
	size_t index = static_cast<size_t>(fraction * static_cast<float>(values.size() - 1) + 0.5f);
	index = std::min(index, values.size() - 1);
	std::nth_element(values.begin(), values.begin() + index, values.end());
	return values[index];
}

/*
 * Finds runs of separator lines inside one rectangle, along one axis.
 *
 * There is deliberately no global background threshold: the test is relative to
 * the rectangle (darkest line = floor, 75th percentile line = reference). A line
 * separates only if it is both
 *   dark  within `gapRelativeThreshold` of the way from floor to reference, and
 *   flat  variance below `gapMaxDeviation`.
 * Darkness alone slices dark webcams into ribbons; flatness alone dissolves a
 * camera-off tile (one flat colour). If all lines are alike nothing qualifies.
 *
 * `lumaCeiling` (negative = none, used at the root) is a third test: when a
 * bright avatar covers over a quarter of the rows the relative tests misread the
 * tile background as a gap. A real gap has the luma of the separators that cut
 * the rectangle out, so brighter lines are never separators.
 */
std::vector<Run> FindEmptyRuns(const ContentMask &mask, const IRect &rect, Axis axis, const DetectorSettings &settings,
			       float lumaCeiling)
{
	const int begin = (axis == Axis::Rows) ? rect.y0 : rect.x0;
	const int end = (axis == Axis::Rows) ? rect.y1 : rect.x1;
	const int count = end - begin;
	if (count <= 0)
		return {};

	std::vector<ContentMask::LineStats> stats(static_cast<size_t>(count));
	std::vector<float> means(static_cast<size_t>(count));

	for (int i = 0; i < count; ++i) {
		const ContentMask::LineStats s = (axis == Axis::Rows)
							 ? mask.RowStats(begin + i, rect.x0, rect.x1)
							 : mask.ColumnStats(begin + i, rect.y0, rect.y1);
		stats[static_cast<size_t>(i)] = s;
		means[static_cast<size_t>(i)] = s.mean;
	}

	const float floorMean = *std::min_element(means.begin(), means.end());
	const float reference = Percentile(means, 0.75f);
	const float spread = reference - floorMean;

	if (spread < settings.gapUniformityDelta * 255.0f)
		return {};

	const float darkLimit = floorMean + settings.gapRelativeThreshold * spread;

	const float deviation = settings.gapMaxDeviation * 255.0f;
	const float varianceLimit = deviation * deviation;

	std::vector<Run> runs;
	int runStart = -1;
	float runLuma = 0.0f;
	for (int i = 0; i < count; ++i) {
		const ContentMask::LineStats &s = stats[static_cast<size_t>(i)];
		const bool separator = s.mean <= darkLimit && s.variance <= varianceLimit &&
				       (lumaCeiling < 0.0f || s.mean <= lumaCeiling);

		if (separator) {
			if (runStart < 0) {
				runStart = begin + i;
				runLuma = s.mean;
			} else {
				runLuma = std::max(runLuma, s.mean);
			}
		} else if (runStart >= 0) {
			runs.push_back({runStart, begin + i, runLuma});
			runStart = -1;
		}
	}
	if (runStart >= 0)
		runs.push_back({runStart, end, runLuma});

	return runs;
}

/* Runs twice: removing empty columns can empty a row and vice versa. */
bool TrimToContent(const ContentMask &mask, IRect &rect, const DetectorSettings &settings, float lumaCeiling)
{
	for (int pass = 0; pass < 2; ++pass) {
		if (!rect.Valid())
			return false;

		const auto rowRuns = FindEmptyRuns(mask, rect, Axis::Rows, settings, lumaCeiling);
		if (!rowRuns.empty()) {
			if (rowRuns.front().start == rect.y0)
				rect.y0 = rowRuns.front().end;
			if (!rect.Valid())
				return false;
			if (rowRuns.back().end == rect.y1 && rowRuns.back().start > rect.y0)
				rect.y1 = rowRuns.back().start;
		}

		if (!rect.Valid())
			return false;

		const auto columnRuns = FindEmptyRuns(mask, rect, Axis::Columns, settings, lumaCeiling);
		if (!columnRuns.empty()) {
			if (columnRuns.front().start == rect.x0)
				rect.x0 = columnRuns.front().end;
			if (!rect.Valid())
				return false;
			if (columnRuns.back().end == rect.x1 && columnRuns.back().start > rect.x0)
				rect.x1 = columnRuns.back().start;
		}
	}

	return rect.Valid();
}

/* Trims onto content, then peels thin bands of window chrome (header, control bar,
 * status strip) off the edges. A full-width header adds content pixels to every
 * column and hides every inter-tile gap. The cut-off is 90 % of the minimum tile
 * size, so a real tile is never removed. */
bool NormalizeRegion(const ContentMask &mask, IRect &rect, const DetectorSettings &settings, int minSegmentX,
		     int minSegmentY, float lumaCeiling)
{
	for (int iteration = 0; iteration < 6; ++iteration) {
		if (!TrimToContent(mask, rect, settings, lumaCeiling))
			return false;

		bool stripped = false;

		const auto rowRuns = FindEmptyRuns(mask, rect, Axis::Rows, settings, lumaCeiling);
		if (!rowRuns.empty()) {
			const Run &first = rowRuns.front();
			if (first.start > rect.y0 && (first.start - rect.y0) < minSegmentY) {
				rect.y0 = first.end;
				stripped = true;
			}

			const Run &last = rowRuns.back();
			if (!stripped && last.end < rect.y1 && (rect.y1 - last.end) < minSegmentY) {
				rect.y1 = last.start;
				stripped = true;
			}
		}

		if (!stripped) {
			const auto columnRuns = FindEmptyRuns(mask, rect, Axis::Columns, settings, lumaCeiling);
			if (!columnRuns.empty()) {
				const Run &first = columnRuns.front();
				if (first.start > rect.x0 && (first.start - rect.x0) < minSegmentX) {
					rect.x0 = first.end;
					stripped = true;
				}

				const Run &last = columnRuns.back();
				if (!stripped && last.end < rect.x1 && (rect.x1 - last.end) < minSegmentX) {
					rect.x1 = last.start;
					stripped = true;
				}
			}
		}

		if (!stripped)
			break;
	}

	return rect.Valid();
}

/* Picks the gaps to cut at. Requiring every segment to be at least `minSegment`
 * long stops a dark webcam tile being sliced into ribbons. */
std::vector<Run> SelectSplits(const std::vector<Run> &runs, int begin, int end, int minGap, int minSegment)
{
	std::vector<Run> chosen;
	int cursor = begin;

	for (const Run &run : runs) {
		if (run.start <= begin || run.end >= end)
			continue; /* touches a border: handled by trimming */
		if (run.Length() < minGap)
			continue;
		if (run.start - cursor < minSegment)
			continue;
		if (end - run.end < minSegment)
			continue;

		chosen.push_back(run);
		cursor = run.end;
	}

	return chosen;
}

int LongestRun(const std::vector<Run> &runs)
{
	int longest = 0;
	for (const Run &run : runs)
		longest = std::max(longest, run.Length());
	return longest;
}

struct CutContext {
	const ContentMask &mask;
	const DetectorSettings &settings;
	int minGap = 2;
	int minSegmentX = 4;
	int minSegmentY = 4;
};

/* `lumaCeiling`: brightest a separator may be inside `rect` (parent separator luma
 * plus `separatorLumaTolerance`); the root passes -1 for none. */
void Cut(const CutContext &ctx, IRect rect, int depth, std::vector<IRect> &leaves, float lumaCeiling)
{
	if (leaves.size() >= kMaxLeaves)
		return;

	if (!NormalizeRegion(ctx.mask, rect, ctx.settings, ctx.minSegmentX, ctx.minSegmentY, lumaCeiling))
		return;

	if (depth >= ctx.settings.maximumCutDepth) {
		leaves.push_back(rect);
		return;
	}

	const auto rowRuns = FindEmptyRuns(ctx.mask, rect, Axis::Rows, ctx.settings, lumaCeiling);
	const auto columnRuns = FindEmptyRuns(ctx.mask, rect, Axis::Columns, ctx.settings, lumaCeiling);

	const auto rowSplits = SelectSplits(rowRuns, rect.y0, rect.y1, ctx.minGap, ctx.minSegmentY);
	const auto columnSplits = SelectSplits(columnRuns, rect.x0, rect.x1, ctx.minGap, ctx.minSegmentX);

	const int bestRow = LongestRun(rowSplits);
	const int bestColumn = LongestRun(columnSplits);

	if (bestRow == 0 && bestColumn == 0) {
		leaves.push_back(rect);
		return;
	}

	const bool splitRows = bestRow >= bestColumn;
	const std::vector<Run> &splits = splitRows ? rowSplits : columnSplits;

	float splitLuma = 0.0f;
	for (const Run &run : splits)
		splitLuma = std::max(splitLuma, run.luma);
	float childCeiling = splitLuma + ctx.settings.separatorLumaTolerance * 255.0f;
	if (lumaCeiling >= 0.0f)
		childCeiling = std::min(childCeiling, lumaCeiling);
	/* Never below near-black: a pure-black letterbox split alone would otherwise
	 * hide every inter-tile gap below it and merge the grid into one tile. This
	 * floors the ceiling only; lines still have to be dark and flat. */
	childCeiling = std::max(childCeiling, ctx.settings.separatorNearBlack * 255.0f);

	int cursor = splitRows ? rect.y0 : rect.x0;
	const int limit = splitRows ? rect.y1 : rect.x1;

	for (const Run &run : splits) {
		if (run.start > cursor) {
			IRect child = rect;
			if (splitRows) {
				child.y0 = cursor;
				child.y1 = run.start;
			} else {
				child.x0 = cursor;
				child.x1 = run.start;
			}
			Cut(ctx, child, depth + 1, leaves, childCeiling);
		}
		cursor = run.end;
	}

	if (cursor < limit) {
		IRect child = rect;
		if (splitRows) {
			child.y0 = cursor;
			child.y1 = limit;
		} else {
			child.x0 = cursor;
			child.x1 = limit;
		}
		Cut(ctx, child, depth + 1, leaves, childCeiling);
	}
}

float Mean(const std::vector<float> &values)
{
	if (values.empty())
		return 0.0f;
	double sum = 0.0;
	for (float v : values)
		sum += v;
	return static_cast<float>(sum / static_cast<double>(values.size()));
}

/* Coefficient of variation folded into a 0..1 "these are all alike" score. */
float ConsistencyScore(const std::vector<float> &values)
{
	if (values.size() < 2)
		return 1.0f;

	const float mean = Mean(values);
	if (mean <= 0.0001f)
		return 0.0f;

	double variance = 0.0;
	for (float v : values) {
		const double delta = static_cast<double>(v) - static_cast<double>(mean);
		variance += delta * delta;
	}
	variance /= static_cast<double>(values.size());

	const float deviation = static_cast<float>(std::sqrt(variance));
	return 1.0f - Clamp(deviation / mean, 0.0f, 1.0f);
}

float Median(std::vector<float> values)
{
	if (values.empty())
		return 0.0f;
	const size_t middle = values.size() / 2;
	std::nth_element(values.begin(), values.begin() + middle, values.end());
	return values[middle];
}

} // namespace

DetectionResult TileDetector::Detect(const AnalysisFrame &frame, const DetectorSettings &settings,
				     DetectionDebug *debug) const
{
	DetectionResult result;
	result.sourceWidth = frame.sourceWidth;
	result.sourceHeight = frame.sourceHeight;
	result.analysisWidth = frame.width;
	result.analysisHeight = frame.height;

	if (!frame.IsValid())
		return result;

	const int width = static_cast<int>(frame.width);
	const int height = static_cast<int>(frame.height);

	IRect roi;
	roi.x0 = Clamp(static_cast<int>(std::lround(settings.roiX * width)), 0, width - 1);
	roi.y0 = Clamp(static_cast<int>(std::lround(settings.roiY * height)), 0, height - 1);
	roi.x1 = Clamp(static_cast<int>(std::lround((settings.roiX + settings.roiWidth) * width)), roi.x0 + 1, width);
	roi.y1 = Clamp(static_cast<int>(std::lround((settings.roiY + settings.roiHeight) * height)), roi.y0 + 1,
		       height);

	if (!roi.Valid())
		return result;

	const ContentMask mask(frame, roi, settings.backgroundTolerance, debug);

	CutContext ctx{mask, settings};
	/* Aspect ratio is preserved, so one width fraction suits both axes. Floor of 1:
	 * a real 8 px source gap can survive as a single line; 2 dropped it. */
	ctx.minGap = std::max(1, static_cast<int>(std::lround(settings.minimumGapFraction * width)));
	ctx.minSegmentX = std::max(4, static_cast<int>(std::lround(settings.minimumTileWidth * width * 0.9f)));
	ctx.minSegmentY = std::max(4, static_cast<int>(std::lround(settings.minimumTileHeight * height * 0.9f)));

	std::vector<IRect> leaves;
	Cut(ctx, roi, 0, leaves, -1.0f);

	if (debug)
		debug->rawLeafCount = static_cast<int>(leaves.size());

	struct Candidate {
		IRect rect;
		float fill = 0.0f;
	};

	std::vector<Candidate> candidates;
	candidates.reserve(leaves.size());

	const float fWidth = static_cast<float>(width);
	const float fHeight = static_cast<float>(height);

	for (const IRect &leaf : leaves) {
		const float normalizedWidth = static_cast<float>(leaf.Width()) / fWidth;
		const float normalizedHeight = static_cast<float>(leaf.Height()) / fHeight;

		bool rejected = false;
		if (normalizedWidth < settings.minimumTileWidth || normalizedHeight < settings.minimumTileHeight)
			rejected = true;

		const float aspect = static_cast<float>(leaf.Width()) / static_cast<float>(leaf.Height());
		if (!rejected && (aspect < settings.minimumAspectRatio || aspect > settings.maximumAspectRatio))
			rejected = true;

		float fill = 0.0f;
		if (!rejected) {
			const int area = leaf.Area();
			fill = area > 0 ? static_cast<float>(mask.Count(leaf)) / static_cast<float>(area) : 0.0f;
			if (fill < settings.minimumFillRatio)
				rejected = true;
		}

		if (rejected) {
			if (debug) {
				++debug->rejectedLeafCount;
				debug->rejected.push_back(NormalizedRect{static_cast<float>(leaf.x0) / fWidth,
									 static_cast<float>(leaf.y0) / fHeight,
									 normalizedWidth, normalizedHeight});
			}
			continue;
		}

		candidates.push_back({leaf, fill});
	}

	if (candidates.empty())
		return result;

	std::sort(candidates.begin(), candidates.end(), [](const Candidate &a, const Candidate &b) {
		if (a.rect.CenterY() != b.rect.CenterY())
			return a.rect.CenterY() < b.rect.CenterY();
		return a.rect.x0 < b.rect.x0;
	});

	std::vector<std::vector<Candidate>> rows;
	for (const Candidate &candidate : candidates) {
		bool placed = false;
		if (!rows.empty()) {
			std::vector<Candidate> &row = rows.back();

			int rowTop = row.front().rect.y0;
			int rowBottom = row.front().rect.y1;
			for (const Candidate &member : row) {
				rowTop = std::min(rowTop, member.rect.y0);
				rowBottom = std::max(rowBottom, member.rect.y1);
			}

			const int overlap =
				std::min(rowBottom, candidate.rect.y1) - std::max(rowTop, candidate.rect.y0);
			const int reference = std::min(rowBottom - rowTop, candidate.rect.Height());

			/* Over half the height shared = same visual row despite Discord staggering. */
			if (reference > 0 && overlap * 2 >= reference) {
				row.push_back(candidate);
				placed = true;
			}
		}

		if (!placed)
			rows.push_back({candidate});
	}

	int maximumColumns = 0;
	for (std::vector<Candidate> &row : rows) {
		std::sort(row.begin(), row.end(),
			  [](const Candidate &a, const Candidate &b) { return a.rect.x0 < b.rect.x0; });
		maximumColumns = std::max(maximumColumns, static_cast<int>(row.size()));
	}

	std::vector<float> aspects;
	std::vector<float> areas;
	std::vector<float> fills;
	aspects.reserve(candidates.size());
	areas.reserve(candidates.size());
	fills.reserve(candidates.size());

	for (const Candidate &candidate : candidates) {
		aspects.push_back(static_cast<float>(candidate.rect.Width()) /
				  static_cast<float>(candidate.rect.Height()));
		areas.push_back(static_cast<float>(candidate.rect.Area()));
		fills.push_back(candidate.fill);
	}

	const float medianArea = Median(areas);

	float rowAlignmentTotal = 0.0f;
	for (const std::vector<Candidate> &row : rows) {
		std::vector<float> heights;
		heights.reserve(row.size());
		for (const Candidate &member : row)
			heights.push_back(static_cast<float>(member.rect.Height()));
		rowAlignmentTotal += ConsistencyScore(heights);
	}
	const float alignmentScore = rows.empty() ? 0.0f : rowAlignmentTotal / static_cast<float>(rows.size());

	double tileAreaSum = 0.0;
	for (float area : areas)
		tileAreaSum += area;
	const double roiArea = static_cast<double>(roi.Area());
	const float coverage = roiArea > 0.0 ? static_cast<float>(tileAreaSum / roiArea) : 0.0f;
	/* Half the ROI covered is a full score. */
	const float coverageScore = Clamp(coverage / 0.5f, 0.0f, 1.0f);

	const float fillScore = Clamp(Mean(fills), 0.0f, 1.0f);
	const float aspectScore = ConsistencyScore(aspects);
	const float areaScore = ConsistencyScore(areas);

	result.overallConfidence = Clamp(0.30f * fillScore + 0.25f * aspectScore + 0.20f * areaScore +
						 0.15f * alignmentScore + 0.10f * coverageScore,
					 0.0f, 1.0f);

	result.rowCount = static_cast<int>(rows.size());
	result.columnCount = maximumColumns;
	result.tiles.reserve(candidates.size());

	for (size_t rowIndex = 0; rowIndex < rows.size(); ++rowIndex) {
		const std::vector<Candidate> &row = rows[rowIndex];
		for (size_t columnIndex = 0; columnIndex < row.size(); ++columnIndex) {
			const Candidate &candidate = row[columnIndex];

			DetectedTile tile;
			tile.rect.x = static_cast<float>(candidate.rect.x0) / fWidth;
			tile.rect.y = static_cast<float>(candidate.rect.y0) / fHeight;
			tile.rect.width = static_cast<float>(candidate.rect.Width()) / fWidth;
			tile.rect.height = static_cast<float>(candidate.rect.Height()) / fHeight;
			tile.row = static_cast<int>(rowIndex);
			tile.column = static_cast<int>(columnIndex);

			float sizeAgreement = 1.0f;
			if (medianArea > 0.0f) {
				const float area = static_cast<float>(candidate.rect.Area());
				sizeAgreement = 1.0f - Clamp(std::fabs(area - medianArea) / medianArea, 0.0f, 1.0f);
			}
			tile.confidence = Clamp(0.6f * candidate.fill + 0.4f * sizeAgreement, 0.0f, 1.0f);

			result.tiles.push_back(tile);
		}
	}

	return result;
}

} // namespace dac
