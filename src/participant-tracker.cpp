/*
Ninja Discord Auto Crop — persistent visual participant tracking

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.
*/

#include "participant-tracker.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <string_view>

namespace dac {

namespace {

constexpr int kCellColumns = 4;
constexpr int kCellRows = 4;
constexpr int kWholeHistogramBins = 16;
constexpr int kCentreHistogramBins = 8;
constexpr size_t kWholeColourOffset = 0;
constexpr size_t kWholeHistogramOffset = 48;
constexpr size_t kBackgroundOffset = 64;
constexpr size_t kCentreColourOffset = 72;
constexpr size_t kCentreHistogramOffset = 120;
constexpr uint8_t kUniformBackgroundMaximumDeviation = 14;
constexpr uint8_t kDescriptorMarker = 0xd2;
constexpr std::string_view kFingerprintPrefix = "v2:";
constexpr float kMaximumMatchDistance = 0.32f;
constexpr float kAmbiguityMargin = 0.025f;
constexpr float kMinimumAmbiguityMargin = 0.004f;
constexpr float kRelativeAmbiguityMargin = 0.75f;

struct SampleRegion {
	float left = 0.0f;
	float top = 0.0f;
	float right = 0.0f;
	float bottom = 0.0f;
};

int HexNibble(char value)
{
	if (value >= '0' && value <= '9')
		return value - '0';
	if (value >= 'a' && value <= 'f')
		return value - 'a' + 10;
	if (value >= 'A' && value <= 'F')
		return value - 'A' + 10;
	return -1;
}

uint8_t Luma(const uint8_t *pixel)
{
	return static_cast<uint8_t>((54u * pixel[0] + 183u * pixel[1] + 19u * pixel[2]) >> 8u);
}

/* Thread-agnostic pure helper: sample a fixed colour grid and luma histogram. */
bool SampleDescriptorRegion(const AnalysisFrame &frame, const SampleRegion &region, size_t colourOffset,
			    size_t histogramOffset, int histogramBins, ParticipantFingerprint &out)
{
	if (region.right <= region.left || region.bottom <= region.top)
		return false;

	std::array<uint32_t, kWholeHistogramBins> histogram{};
	uint32_t histogramTotal = 0;
	int descriptorIndex = 0;

	for (int cellY = 0; cellY < kCellRows; ++cellY) {
		for (int cellX = 0; cellX < kCellColumns; ++cellX) {
			const float u0 =
				region.left + (region.right - region.left) * static_cast<float>(cellX) / kCellColumns;
			const float u1 = region.left +
					 (region.right - region.left) * static_cast<float>(cellX + 1) / kCellColumns;
			const float v0 =
				region.top + (region.bottom - region.top) * static_cast<float>(cellY) / kCellRows;
			const float v1 =
				region.top + (region.bottom - region.top) * static_cast<float>(cellY + 1) / kCellRows;

			const int x0 = Clamp(static_cast<int>(u0 * frame.width), 0, static_cast<int>(frame.width) - 1);
			const int x1 = Clamp(static_cast<int>(std::ceil(u1 * frame.width)), x0 + 1,
					     static_cast<int>(frame.width));
			const int y0 =
				Clamp(static_cast<int>(v0 * frame.height), 0, static_cast<int>(frame.height) - 1);
			const int y1 = Clamp(static_cast<int>(std::ceil(v1 * frame.height)), y0 + 1,
					     static_cast<int>(frame.height));

			uint64_t sums[3]{};
			uint32_t samples = 0;
			for (int y = y0; y < y1; ++y) {
				for (int x = x0; x < x1; ++x) {
					const size_t offset = (static_cast<size_t>(y) * frame.width + x) * 4;
					const uint8_t *pixel = frame.rgba.data() + offset;
					sums[0] += pixel[0];
					sums[1] += pixel[1];
					sums[2] += pixel[2];
					const int bin = std::min(histogramBins - 1, Luma(pixel) * histogramBins / 256);
					++histogram[static_cast<size_t>(bin)];
					++histogramTotal;
					++samples;
				}
			}

			if (samples == 0)
				return false;
			for (int channel = 0; channel < 3; ++channel) {
				out.values[colourOffset + static_cast<size_t>(descriptorIndex++)] =
					static_cast<uint8_t>(sums[channel] / samples);
			}
		}
	}

	if (histogramTotal == 0)
		return false;
	for (int bin = 0; bin < histogramBins; ++bin) {
		out.values[histogramOffset + static_cast<size_t>(bin)] = static_cast<uint8_t>(
			(histogram[static_cast<size_t>(bin)] * 255u + histogramTotal / 2u) / histogramTotal);
	}
	return true;
}

/* Thread-agnostic pure helper: describe the tile background while excluding
 * the central avatar region. */
bool SampleBackground(const AnalysisFrame &frame, const SampleRegion &whole, const SampleRegion &centre,
		      ParticipantFingerprint &out)
{
	const int x0 = Clamp(static_cast<int>(whole.left * frame.width), 0, static_cast<int>(frame.width) - 1);
	const int x1 =
		Clamp(static_cast<int>(std::ceil(whole.right * frame.width)), x0 + 1, static_cast<int>(frame.width));
	const int y0 = Clamp(static_cast<int>(whole.top * frame.height), 0, static_cast<int>(frame.height) - 1);
	const int y1 =
		Clamp(static_cast<int>(std::ceil(whole.bottom * frame.height)), y0 + 1, static_cast<int>(frame.height));
	const int centreX0 = static_cast<int>(centre.left * frame.width);
	const int centreX1 = static_cast<int>(std::ceil(centre.right * frame.width));
	const int centreY0 = static_cast<int>(centre.top * frame.height);
	const int centreY1 = static_cast<int>(std::ceil(centre.bottom * frame.height));

	uint64_t sums[3]{};
	uint64_t squareSums[3]{};
	uint32_t samples = 0;
	for (int y = y0; y < y1; ++y) {
		for (int x = x0; x < x1; ++x) {
			if (x >= centreX0 && x < centreX1 && y >= centreY0 && y < centreY1)
				continue;
			const size_t offset = (static_cast<size_t>(y) * frame.width + x) * 4;
			const uint8_t *pixel = frame.rgba.data() + offset;
			for (int channel = 0; channel < 3; ++channel) {
				sums[channel] += pixel[channel];
				squareSums[channel] += static_cast<uint64_t>(pixel[channel]) * pixel[channel];
			}
			++samples;
		}
	}
	if (samples == 0)
		return false;

	uint32_t totalDeviation = 0;
	for (int channel = 0; channel < 3; ++channel) {
		const double mean = static_cast<double>(sums[channel]) / samples;
		const double variance = std::max(0.0, static_cast<double>(squareSums[channel]) / samples - mean * mean);
		const uint8_t deviation = static_cast<uint8_t>(std::min(255.0, std::sqrt(variance)));
		out.values[kBackgroundOffset + static_cast<size_t>(channel)] = static_cast<uint8_t>(mean);
		out.values[kBackgroundOffset + 3 + static_cast<size_t>(channel)] = deviation;
		totalDeviation += deviation;
	}
	out.values[kBackgroundOffset + 6] = static_cast<uint8_t>(totalDeviation / 3u);
	out.values[kBackgroundOffset + 7] = kDescriptorMarker;
	return true;
}

/* Thread-agnostic pure helper. */
float NormalizedDifference(const ParticipantFingerprint &a, const ParticipantFingerprint &b, size_t offset,
			   size_t count)
{
	uint32_t difference = 0;
	for (size_t index = offset; index < offset + count; ++index)
		difference += static_cast<uint32_t>(std::abs(static_cast<int>(a.values[index]) - b.values[index]));
	return static_cast<float>(difference) / (static_cast<float>(count) * 255.0f);
}

/* Thread-agnostic pure helper. Very close matches need proportionally less
 * separation: a distance of .005 versus .029 is strong evidence, even though
 * its absolute gap is just below the ordinary .025 ambiguity margin. */
bool IsAmbiguous(float best, float alternative)
{
	const float required =
		std::min(kAmbiguityMargin, std::max(kMinimumAmbiguityMargin, best * kRelativeAmbiguityMargin));
	return alternative - best < required;
}

struct MatchCandidate {
	int slot = -1;
	int tile = -1;
	float distance = 1.0f;
};

void TruncateUtf8(std::string &text, size_t maximumBytes)
{
	if (text.size() <= maximumBytes)
		return;

	size_t offset = 0;
	size_t validEnd = 0;
	while (offset < text.size() && offset < maximumBytes) {
		const uint8_t lead = static_cast<uint8_t>(text[offset]);
		size_t length = 1;
		if ((lead & 0xe0u) == 0xc0u)
			length = 2;
		else if ((lead & 0xf0u) == 0xe0u)
			length = 3;
		else if ((lead & 0xf8u) == 0xf0u)
			length = 4;

		if (offset + length > text.size() || offset + length > maximumBytes)
			break;
		bool valid = length == 1 || lead >= 0xc2u;
		for (size_t index = 1; valid && index < length; ++index)
			valid = (static_cast<uint8_t>(text[offset + index]) & 0xc0u) == 0x80u;
		if (!valid)
			length = 1;

		offset += length;
		validEnd = offset;
	}
	text.resize(validEnd);
}

} // namespace

std::string ParticipantFingerprint::ToHex() const
{
	if (!valid)
		return {};

	static constexpr char digits[] = "0123456789abcdef";
	std::string text(kFingerprintPrefix);
	text.resize(kFingerprintPrefix.size() + values.size() * 2);
	for (size_t i = 0; i < values.size(); ++i) {
		text[kFingerprintPrefix.size() + i * 2] = digits[values[i] >> 4u];
		text[kFingerprintPrefix.size() + i * 2 + 1] = digits[values[i] & 0x0fu];
	}
	return text;
}

bool ParticipantFingerprint::FromHex(const std::string &text, ParticipantFingerprint &out)
{
	out = ParticipantFingerprint{};
	if (!text.starts_with(kFingerprintPrefix) ||
	    text.size() != kFingerprintPrefix.size() + kParticipantFingerprintSize * 2)
		return false;

	for (size_t i = 0; i < out.values.size(); ++i) {
		const size_t offset = kFingerprintPrefix.size() + i * 2;
		const int high = HexNibble(text[offset]);
		const int low = HexNibble(text[offset + 1]);
		if (high < 0 || low < 0) {
			out = ParticipantFingerprint{};
			return false;
		}
		out.values[i] = static_cast<uint8_t>((high << 4) | low);
	}

	out.valid = true;
	return true;
}

void ParticipantProfile::Validate()
{
	TruncateUtf8(label, kMaximumParticipantLabelBytes);

	references.erase(std::remove_if(references.begin(), references.end(),
					[](const ParticipantFingerprint &reference) { return !reference.valid; }),
			 references.end());
	if (references.size() > kMaximumReferencesPerParticipant)
		references.erase(references.begin(), references.end() - kMaximumReferencesPerParticipant);
}

void ParticipantTrackingConfig::Validate()
{
	if (profiles.size() > static_cast<size_t>(kMaxParticipantSlots))
		profiles.resize(kMaxParticipantSlots);
	for (ParticipantProfile &profile : profiles)
		profile.Validate();
}

void ParticipantTracker::SetConfig(const ParticipantTrackingConfig &config)
{
	config_ = config;
	config_.Validate();
	recent_.assign(config_.profiles.size(), ParticipantFingerprint{});
	slotStatus_.clear();
	unmatchedTileCount_ = 0;
}

void ParticipantTracker::EnsureSize(int count)
{
	count = Clamp(count, kMinParticipantSlots, kMaxParticipantSlots);
	const size_t wanted = static_cast<size_t>(count);
	if (config_.profiles.size() < wanted)
		config_.profiles.resize(wanted);
	if (recent_.size() < wanted)
		recent_.resize(wanted);
	if (slotStatus_.size() < wanted)
		slotStatus_.resize(wanted);
}

bool ParticipantTracker::TrackingEnabled() const
{
	for (const ParticipantProfile &profile : config_.profiles) {
		if (!profile.references.empty())
			return true;
	}
	return false;
}

ParticipantFingerprint ParticipantTracker::Fingerprint(const AnalysisFrame &frame, const NormalizedRect &rect)
{
	ParticipantFingerprint out;
	if (!frame.IsValid() || !rect.IsValid())
		return out;

	/* Ignore Discord's border and bottom name/control strip. The centre square
	 * is sized in pixels so it remains square when Discord changes grid shape. */
	const SampleRegion whole{rect.x + rect.width * 0.06f, rect.y + rect.height * 0.06f,
				 rect.Right() - rect.width * 0.06f, rect.Bottom() - rect.height * 0.14f};
	const float tilePixelWidth = rect.width * frame.width;
	const float tilePixelHeight = rect.height * frame.height;
	const float centreSidePixels = std::min(tilePixelWidth, tilePixelHeight) * 0.40f;
	const float centreHalfWidth = centreSidePixels / frame.width * 0.5f;
	const float centreHalfHeight = centreSidePixels / frame.height * 0.5f;
	const SampleRegion centre{rect.x + rect.width * 0.5f - centreHalfWidth,
				  rect.y + rect.height * 0.5f - centreHalfHeight,
				  rect.x + rect.width * 0.5f + centreHalfWidth,
				  rect.y + rect.height * 0.5f + centreHalfHeight};
	if (whole.right <= whole.left || whole.bottom <= whole.top)
		return out;

	if (!SampleDescriptorRegion(frame, whole, kWholeColourOffset, kWholeHistogramOffset, kWholeHistogramBins,
				    out) ||
	    !SampleBackground(frame, whole, centre, out) ||
	    !SampleDescriptorRegion(frame, centre, kCentreColourOffset, kCentreHistogramOffset, kCentreHistogramBins,
				    out))
		return ParticipantFingerprint{};

	out.valid = true;
	return out;
}

float ParticipantTracker::Distance(const ParticipantFingerprint &a, const ParticipantFingerprint &b)
{
	if (!a.valid || !b.valid)
		return 1.0f;

	if (a.values[kBackgroundOffset + 7] != kDescriptorMarker ||
	    b.values[kBackgroundOffset + 7] != kDescriptorMarker)
		return 1.0f;

	const bool aUniform = a.values[kBackgroundOffset + 6] <= kUniformBackgroundMaximumDeviation;
	const bool bUniform = b.values[kBackgroundOffset + 6] <= kUniformBackgroundMaximumDeviation;
	if (aUniform != bUniform)
		return 0.60f;

	const float wholeColour = NormalizedDifference(a, b, kWholeColourOffset, 48);
	const float wholeHistogram = NormalizedDifference(a, b, kWholeHistogramOffset, kWholeHistogramBins);
	if (!aUniform)
		return wholeColour * 0.72f + wholeHistogram * 0.28f;

	const float backgroundColour = NormalizedDifference(a, b, kBackgroundOffset, 3);
	const float centreColour = NormalizedDifference(a, b, kCentreColourOffset, 48);
	const float centreHistogram = NormalizedDifference(a, b, kCentreHistogramOffset, kCentreHistogramBins);
	return backgroundColour * 0.30f + centreColour * 0.52f + centreHistogram * 0.18f;
}

void ParticipantTracker::AddReference(size_t slot, const ParticipantFingerprint &fingerprint)
{
	if (!fingerprint.valid || slot >= config_.profiles.size())
		return;

	auto &references = config_.profiles[slot].references;
	for (const ParticipantFingerprint &existing : references) {
		if (Distance(existing, fingerprint) < 0.01f)
			return;
	}
	if (references.size() >= kMaximumReferencesPerParticipant)
		references.erase(references.begin());
	references.push_back(fingerprint);
}

int ParticipantTracker::CaptureAll(const AnalysisFrame &frame, const DetectionResult &raw, int maximumSlots)
{
	EnsureSize(maximumSlots);
	const int count = std::min({static_cast<int>(raw.tiles.size()), maximumSlots, kMaxParticipantSlots});
	int captured = 0;
	for (int index = 0; index < count; ++index) {
		const ParticipantFingerprint fingerprint =
			Fingerprint(frame, raw.tiles[static_cast<size_t>(index)].rect);
		if (!fingerprint.valid)
			continue;
		AddReference(static_cast<size_t>(index), fingerprint);
		recent_[static_cast<size_t>(index)] = fingerprint;
		++captured;
	}
	return captured;
}

bool ParticipantTracker::CaptureSlot(const AnalysisFrame &frame, const DetectionResult &raw, int detectedTile,
				     int logicalSlot)
{
	if (logicalSlot < 0 || logicalSlot >= kMaxParticipantSlots || detectedTile < 0 ||
	    detectedTile >= static_cast<int>(raw.tiles.size()))
		return false;

	EnsureSize(logicalSlot + 1);
	const ParticipantFingerprint fingerprint =
		Fingerprint(frame, raw.tiles[static_cast<size_t>(detectedTile)].rect);
	if (!fingerprint.valid)
		return false;

	/* A manual assignment is authoritative. Remove effectively identical
	 * references from other profiles so the correction cannot remain tied. */
	for (size_t index = 0; index < config_.profiles.size(); ++index) {
		if (index == static_cast<size_t>(logicalSlot))
			continue;
		auto &references = config_.profiles[index].references;
		references.erase(
			std::remove_if(references.begin(), references.end(),
				       [&](const auto &existing) { return Distance(existing, fingerprint) < 0.02f; }),
			references.end());
		if (index < recent_.size() && Distance(recent_[index], fingerprint) < 0.02f)
			recent_[index] = ParticipantFingerprint{};
	}

	auto &profile = config_.profiles[static_cast<size_t>(logicalSlot)];
	profile.references.clear();
	profile.references.push_back(fingerprint);
	recent_[static_cast<size_t>(logicalSlot)] = fingerprint;
	return true;
}

void ParticipantTracker::SetLabel(int logicalSlot, const std::string &label)
{
	if (logicalSlot < 0 || logicalSlot >= kMaxParticipantSlots)
		return;
	EnsureSize(logicalSlot + 1);
	auto &stored = config_.profiles[static_cast<size_t>(logicalSlot)].label;
	stored = label;
	TruncateUtf8(stored, kMaximumParticipantLabelBytes);
}

void ParticipantTracker::ClearReferences(int logicalSlot)
{
	if (logicalSlot < 0 || logicalSlot >= static_cast<int>(config_.profiles.size()))
		return;
	config_.profiles[static_cast<size_t>(logicalSlot)].references.clear();
	if (logicalSlot < static_cast<int>(recent_.size()))
		recent_[static_cast<size_t>(logicalSlot)] = ParticipantFingerprint{};
}

void ParticipantTracker::ResetTransient()
{
	std::fill(recent_.begin(), recent_.end(), ParticipantFingerprint{});
	slotStatus_.clear();
	unmatchedTileCount_ = 0;
}

float ParticipantTracker::ProfileDistance(size_t slot, const ParticipantFingerprint &candidate) const
{
	if (slot >= config_.profiles.size() || !candidate.valid)
		return 1.0f;

	float best = 1.0f;
	for (const ParticipantFingerprint &reference : config_.profiles[slot].references)
		best = std::min(best, Distance(reference, candidate));
	if (slot < recent_.size() && recent_[slot].valid)
		best = std::min(best, Distance(recent_[slot], candidate));
	return best;
}

DetectionResult ParticipantTracker::Assign(const AnalysisFrame &frame, const DetectionResult &raw, int maximumSlots)
{
	maximumSlots = Clamp(maximumSlots, kMinParticipantSlots, kMaxParticipantSlots);
	EnsureSize(maximumSlots);

	DetectionResult out = raw;
	slotStatus_.assign(static_cast<size_t>(maximumSlots), ParticipantTrackingSlot{});
	for (int slot = 0; slot < maximumSlots; ++slot) {
		auto &status = slotStatus_[static_cast<size_t>(slot)];
		status.slot = slot + 1;
		status.label = config_.profiles[static_cast<size_t>(slot)].label;
		status.hasReference = !config_.profiles[static_cast<size_t>(slot)].references.empty();
	}

	const int tileCount = std::min(static_cast<int>(out.tiles.size()), maximumSlots);
	out.tiles.resize(static_cast<size_t>(tileCount));
	unmatchedTileCount_ = 0;

	if (!TrackingEnabled()) {
		for (int tile = 0; tile < tileCount; ++tile) {
			out.tiles[static_cast<size_t>(tile)].logicalSlot = tile;
			auto &status = slotStatus_[static_cast<size_t>(tile)];
			status.assigned = true;
			status.confidence = 1.0f;
			status.detectedTile = tile;
		}
		return out;
	}

	std::vector<ParticipantFingerprint> fingerprints;
	fingerprints.reserve(static_cast<size_t>(tileCount));
	for (int tile = 0; tile < tileCount; ++tile)
		fingerprints.push_back(Fingerprint(frame, out.tiles[static_cast<size_t>(tile)].rect));

	std::vector<std::vector<float>> distances(static_cast<size_t>(maximumSlots),
						  std::vector<float>(static_cast<size_t>(tileCount), 1.0f));
	std::vector<MatchCandidate> candidates;
	for (int slot = 0; slot < maximumSlots; ++slot) {
		if (config_.profiles[static_cast<size_t>(slot)].references.empty() &&
		    !recent_[static_cast<size_t>(slot)].valid)
			continue;
		for (int tile = 0; tile < tileCount; ++tile) {
			const float distance =
				ProfileDistance(static_cast<size_t>(slot), fingerprints[static_cast<size_t>(tile)]);
			distances[static_cast<size_t>(slot)][static_cast<size_t>(tile)] = distance;
			if (distance <= kMaximumMatchDistance)
				candidates.push_back({slot, tile, distance});
		}
	}

	std::sort(candidates.begin(), candidates.end(),
		  [](const MatchCandidate &a, const MatchCandidate &b) { return a.distance < b.distance; });

	std::vector<bool> usedSlots(static_cast<size_t>(maximumSlots), false);
	std::vector<bool> usedTiles(static_cast<size_t>(tileCount), false);
	std::vector<DetectedTile> assigned;
	assigned.reserve(static_cast<size_t>(tileCount));

	for (const MatchCandidate &candidate : candidates) {
		if (usedSlots[static_cast<size_t>(candidate.slot)] || usedTiles[static_cast<size_t>(candidate.tile)])
			continue;

		float nextForSlot = 1.0f;
		for (int tile = 0; tile < tileCount; ++tile) {
			if (tile != candidate.tile && !usedTiles[static_cast<size_t>(tile)])
				nextForSlot = std::min(
					nextForSlot,
					distances[static_cast<size_t>(candidate.slot)][static_cast<size_t>(tile)]);
		}
		float nextForTile = 1.0f;
		for (int slot = 0; slot < maximumSlots; ++slot) {
			if (slot != candidate.slot && !usedSlots[static_cast<size_t>(slot)])
				nextForTile = std::min(
					nextForTile,
					distances[static_cast<size_t>(slot)][static_cast<size_t>(candidate.tile)]);
		}

		if (IsAmbiguous(candidate.distance, nextForSlot) || IsAmbiguous(candidate.distance, nextForTile))
			continue;

		DetectedTile tile = out.tiles[static_cast<size_t>(candidate.tile)];
		tile.logicalSlot = candidate.slot;
		assigned.push_back(tile);
		usedSlots[static_cast<size_t>(candidate.slot)] = true;
		usedTiles[static_cast<size_t>(candidate.tile)] = true;
		recent_[static_cast<size_t>(candidate.slot)] = fingerprints[static_cast<size_t>(candidate.tile)];

		auto &status = slotStatus_[static_cast<size_t>(candidate.slot)];
		status.assigned = true;
		status.confidence = Clamp(1.0f - candidate.distance / kMaximumMatchDistance, 0.0f, 1.0f);
		status.detectedTile = candidate.tile;
	}

	for (bool used : usedTiles) {
		if (!used)
			++unmatchedTileCount_;
	}

	/* Keep unmatched rectangles in the published layout with logicalSlot -1.
	 * The stabilizer must see a real, plausible layout so it can replace stale
	 * crop coordinates; participant sources deliberately ignore these tiles. */
	for (int tile = 0; tile < tileCount; ++tile) {
		if (!usedTiles[static_cast<size_t>(tile)]) {
			DetectedTile unmatched = out.tiles[static_cast<size_t>(tile)];
			unmatched.logicalSlot = -1;
			assigned.push_back(unmatched);
		}
	}

	std::stable_sort(assigned.begin(), assigned.end(), [](const DetectedTile &a, const DetectedTile &b) {
		const int slotA = a.logicalSlot >= 0 ? a.logicalSlot : kMaxParticipantSlots;
		const int slotB = b.logicalSlot >= 0 ? b.logicalSlot : kMaxParticipantSlots;
		return slotA < slotB;
	});
	out.tiles = std::move(assigned);
	return out;
}

std::vector<ParticipantTrackingSlot> ParticipantTracker::Slots(int count) const
{
	count = Clamp(count, kMinParticipantSlots, kMaxParticipantSlots);
	std::vector<ParticipantTrackingSlot> result;
	result.reserve(static_cast<size_t>(count));
	for (int slot = 0; slot < count; ++slot) {
		if (slot < static_cast<int>(slotStatus_.size())) {
			ParticipantTrackingSlot status = slotStatus_[static_cast<size_t>(slot)];
			if (slot < static_cast<int>(config_.profiles.size())) {
				status.label = config_.profiles[static_cast<size_t>(slot)].label;
				status.hasReference = !config_.profiles[static_cast<size_t>(slot)].references.empty();
			}
			result.push_back(std::move(status));
			continue;
		}

		ParticipantTrackingSlot status;
		status.slot = slot + 1;
		if (slot < static_cast<int>(config_.profiles.size())) {
			status.label = config_.profiles[static_cast<size_t>(slot)].label;
			status.hasReference = !config_.profiles[static_cast<size_t>(slot)].references.empty();
		}
		result.push_back(std::move(status));
	}
	return result;
}

} // namespace dac
