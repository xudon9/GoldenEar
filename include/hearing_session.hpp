#pragma once

#include "session.hpp"

struct HearingFrequency {
    int hz;
    int ageBandStart = 0;
};

// Lawton (2001), HSE CRR 343/2001, Table 15: smoothed upper-frequency limits by age band.
inline constexpr std::array<HearingFrequency, 12> hearingFrequencies {{
    {20}, {250}, {1000}, {4000}, {8000}, {12800, 70}, {13800, 60}, {14800, 50},
    {15700, 40}, {16700, 30}, {17900, 20}, {20000}
}};
inline constexpr unsigned hearingFrequencyMask = (1U << hearingFrequencies.size()) - 1;
inline constexpr unsigned defaultHearingFrequencies = [] {
    unsigned enabled = 0;
    for (std::size_t i = 0; i < hearingFrequencies.size(); ++i) {
        if (hearingFrequencies[i].hz == 1000 || hearingFrequencies[i].ageBandStart) enabled |= 1U << i;
    }
    return enabled;
}();

struct HearingScore {
    Score accuracy;
    unsigned tones = 0;
    unsigned hits = 0;
    unsigned falseAlarms = 0;

    void record(bool tonePresent, bool heard) {
        tones += tonePresent;
        hits += tonePresent && heard;
        falseAlarms += !tonePresent && heard;
        accuracy.record(tonePresent == heard);
    }

    unsigned silentTrials() const { return accuracy.total - tones; }

    bool detected(std::size_t familySize) const {
        return hits > 0 && silentTrials() > falseAlarms && accuracy.adjustedP(familySize) <= 0.05;
    }
};

class HearingSession {
public:
    static constexpr unsigned trialsPerFrequency = 12;

    struct Trial {
        std::size_t frequency;
        bool tonePresent;
        std::optional<bool> response;
    };

    HearingSession(unsigned enabled, std::mt19937_64& random) : random(random) {
        enabled &= hearingFrequencyMask;
        if (!enabled) enabled = defaultHearingFrequencies;
        for (std::size_t i = 0; i < hearingFrequencies.size(); ++i) {
            if (enabled & (1U << i)) order.push_back(i);
        }
        draw();
    }

    const Trial& current() const { return trial; }
    const auto& results() const { return scores; }
    bool includes(std::size_t frequency) const { return std::find(order.begin(), order.end(), frequency) != order.end(); }
    std::size_t frequencyCount() const { return order.size(); }
    std::size_t totalTrials() const { return frequencyCount() * trialsPerFrequency; }
    unsigned answers() const { return answered; }
    bool complete() const { return answered == totalTrials(); }

    bool submit(bool heard) {
        if (trial.response) return false;
        trial.response = heard;
        scores[trial.frequency].record(trial.tonePresent, heard);
        ++answered;
        return true;
    }

    bool advance() {
        if (!trial.response || complete()) return false;
        draw();
        return true;
    }

private:
    std::mt19937_64& random;
    std::vector<std::size_t> order;
    std::array<HearingScore, hearingFrequencies.size()> scores {};
    Trial trial {};
    unsigned answered = 0;

    void draw() {
        const auto index = answered % order.size();
        if (index == 0) std::shuffle(order.begin(), order.end(), random);
        // Draw independently so previous answers never reveal the remaining tone/silence ratio.
        trial = {order[index], std::bernoulli_distribution(0.5)(random), {}};
    }
};
