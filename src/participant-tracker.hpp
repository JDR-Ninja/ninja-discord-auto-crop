/*
Ninja Discord Auto Crop — persistent visual participant tracking

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.
*/

#pragma once

#include "plugin-types.hpp"

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace dac {

inline constexpr size_t kParticipantFingerprintSize = 128;
inline constexpr size_t kMaximumReferencesPerParticipant = 6;
inline constexpr size_t kMaximumParticipantLabelBytes = 64;

/* A compact, non-reversible visual signature. It contains whole-tile and
 * centre-region colour cells, luma histograms, and uniform-background
 * statistics, never image pixels. */
struct ParticipantFingerprint {
	std::array<uint8_t, kParticipantFingerprintSize> values{};
	bool valid = false;

	/* Thread-agnostic pure serialization helpers. */
	std::string ToHex() const;
	static bool FromHex(const std::string &text, ParticipantFingerprint &out);
};

struct ParticipantProfile {
	std::string label;
	std::vector<ParticipantFingerprint> references;

	/* Thread-agnostic validation for persisted/UI-supplied data. */
	void Validate();
};

struct ParticipantTrackingConfig {
	std::vector<ParticipantProfile> profiles;

	/* Thread-agnostic validation for persisted data. */
	void Validate();
};

struct ParticipantTrackingSlot {
	int slot = 0; /* 1 based for the UI */
	std::string label;
	bool hasReference = false;
	bool assigned = false;
	float confidence = 0.0f;
	int detectedTile = -1; /* 0 based raw visual order */
};

/* Worker-thread-owned tracker. The manager serializes UI access with its
 * job mutex; this class deliberately has no internal locks. */
class ParticipantTracker {
public:
	void SetConfig(const ParticipantTrackingConfig &config);
	ParticipantTrackingConfig Config() const { return config_; }

	/* Captures one reference for each currently detected tile, assigning the
	 * visual order to logical slots 1..N. Existing references are retained. */
	int CaptureAll(const AnalysisFrame &frame, const DetectionResult &raw, int maximumSlots);

	/* Replaces a logical slot's references with the chosen detected tile.
	 * Used as the explicit correction path when automatic matching is wrong. */
	bool CaptureSlot(const AnalysisFrame &frame, const DetectionResult &raw, int detectedTile, int logicalSlot);

	void SetLabel(int logicalSlot, const std::string &label);
	void ClearReferences(int logicalSlot);
	void ResetTransient();

	/* Returns a copy whose tiles carry stable logicalSlot values. With no
	 * saved references the old positional behaviour is preserved exactly. */
	DetectionResult Assign(const AnalysisFrame &frame, const DetectionResult &raw, int maximumSlots);

	std::vector<ParticipantTrackingSlot> Slots(int count) const;
	int UnmatchedTileCount() const { return unmatchedTileCount_; }
	bool HasReferences() const { return TrackingEnabled(); }

	static ParticipantFingerprint Fingerprint(const AnalysisFrame &frame, const NormalizedRect &rect);
	static float Distance(const ParticipantFingerprint &a, const ParticipantFingerprint &b);

private:
	void EnsureSize(int count);
	bool TrackingEnabled() const;
	float ProfileDistance(size_t slot, const ParticipantFingerprint &candidate) const;
	void AddReference(size_t slot, const ParticipantFingerprint &fingerprint);

	ParticipantTrackingConfig config_;
	std::vector<ParticipantFingerprint> recent_;
	std::vector<ParticipantTrackingSlot> slotStatus_;
	int unmatchedTileCount_ = 0;
};

} // namespace dac
