#pragma once

enum class EvidenceLevel { Little, WeakOrInconclusive, Evidence, Strong, VeryStrong };

inline constexpr double littleEvidenceThreshold = 0.10;
inline constexpr double evidenceThreshold = 0.05;
inline constexpr double strongEvidenceThreshold = 0.01;
inline constexpr double veryStrongEvidenceThreshold = 0.001;

constexpr EvidenceLevel evidenceLevel(double adjustedP) {
    if (adjustedP <= veryStrongEvidenceThreshold) return EvidenceLevel::VeryStrong;
    if (adjustedP <= strongEvidenceThreshold) return EvidenceLevel::Strong;
    if (adjustedP < evidenceThreshold) return EvidenceLevel::Evidence;
    if (adjustedP < littleEvidenceThreshold) return EvidenceLevel::WeakOrInconclusive;
    return EvidenceLevel::Little;
}
