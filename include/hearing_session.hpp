#pragma once

#include "evidence.hpp"
#include "session.hpp"

#include <bit>

inline constexpr int maxHearingBeeps = 3;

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
    ChoiceScore<maxHearingBeeps + 1> accuracy;
    unsigned silentTrials = 0;
    unsigned falseAlarms = 0;
    unsigned correctCounts = 0;

    void record(int beeps, int response) {
        const bool correct = beeps == response;
        silentTrials += beeps == 0;
        falseAlarms += beeps == 0 && !correct;
        if (correct) correctCounts |= 1U << beeps;
        accuracy.record(correct);
    }

    bool detected(std::size_t familySize) const {
        // Correctly distinguishing two counts rules out a single repeated answer, even without a silent trial.
        return std::popcount(correctCounts) >= 2 && accuracy.adjustedP(familySize) <= evidenceThreshold;
    }
};

class HearingSession {
public:
    static constexpr unsigned defaultTrialsPerFrequency = 6;
    static constexpr unsigned maxTrialsPerFrequency = Session::maxTrialsPerLevel;

    struct Trial {
        std::size_t frequency;
        int beeps;
        std::optional<int> response;
    };

    HearingSession(Difficulty difficulty, unsigned enabled, std::mt19937_64& random,
                   unsigned ladderTrialsPerFrequency = defaultTrialsPerFrequency)
        : difficulty(difficulty),
          trialsPerFrequency(difficulty == Difficulty::Ladder ? std::clamp(ladderTrialsPerFrequency, 1U, maxTrialsPerFrequency)
                                                             : defaultTrialsPerFrequency),
          random(random) {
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

    bool submit(int response) {
        if (trial.response || response < 0 || response > maxHearingBeeps) return false;
        trial.response = response;
        scores[trial.frequency].record(trial.beeps, response);
        ++answered;
        return true;
    }

    bool advance() {
        if (!trial.response || complete()) return false;
        draw();
        return true;
    }

    const Difficulty difficulty;

private:
    const unsigned trialsPerFrequency;
    std::mt19937_64& random;
    std::vector<std::size_t> order;
    std::array<HearingScore, hearingFrequencies.size()> scores {};
    Trial trial {};
    unsigned answered = 0;

    void draw() {
        std::size_t index = answered / trialsPerFrequency;
        if (difficulty == Difficulty::Random) {
            index = answered % order.size();
            if (index == 0) std::shuffle(order.begin(), order.end(), random);
        }
        // Draw independently so the chance of guessing each count stays at 25% on every trial.
        trial = {order[index], std::uniform_int_distribution(0, maxHearingBeeps)(random), {}};
    }
};
