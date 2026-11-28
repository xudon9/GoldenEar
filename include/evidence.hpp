#pragma once

enum class EvidenceLevel { Inconclusive, Evidence, Strong, VeryStrong };

inline constexpr double evidenceThreshold = 0.05;
inline constexpr double strongEvidenceThreshold = 0.01;
inline constexpr double veryStrongEvidenceThreshold = 0.001;

constexpr EvidenceLevel evidenceLevel(double adjustedP) {
    if (adjustedP <= veryStrongEvidenceThreshold) return EvidenceLevel::VeryStrong;
    if (adjustedP <= strongEvidenceThreshold) return EvidenceLevel::Strong;
    if (adjustedP <= evidenceThreshold) return EvidenceLevel::Evidence;
    return EvidenceLevel::Inconclusive;
}
