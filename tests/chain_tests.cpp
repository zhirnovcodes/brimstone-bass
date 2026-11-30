#include "ChainStage.h"
#include "OscBus.h"
#include "Rng.h"
#include "TestKit.h"

#include <algorithm>
#include <cmath>
#include <memory>
#include <vector>

using namespace bb;

namespace {

constexpr double kRate = 48000.0;
constexpr float kDt = static_cast<float>(1.0 / kRate);

void permutations() {
    const int ok[3] = {2, 0, 1};
    const int dup[3] = {0, 0, 1};
    const int range[3] = {0, 1, 3};
    CHECK(isPermutation(ok));
    CHECK(!isPermutation(dup));
    CHECK(!isPermutation(range));
}

ChainParams wetParams() {
    ChainParams p;
    p.delay.delayTime = 0.05f;
    p.delay.feedback = 0.5f;
    p.delay.mix = 0.5f;
    p.reverb.decay = 1.0f;
    p.reverb.mix = 0.5f;
    p.filter.type = ivandaw::fx::FilterType::Morph;
    p.filter.res = 0.3f;
    p.filter.mix = 0.8f;
    return p;
}

// Noise through a chain whose filter sweeps, so the order matters (all three effects are linear:
// with fixed settings their order would not change the sound).
std::vector<float> runSweep(const int order[3]) {
    ChainParams p = wetParams();
    auto chain = std::make_unique<Chain>(kRate, p);
    CHECK(chain->setOrder(order));
    Rng rng(7);
    std::vector<float> out;
    for (int i = 0; i < 24000; ++i) {
        p.filter.filterPosition = 0.2f + 0.6f * static_cast<float>(i) / 24000.0f;
        const float x = i < 4800 ? rng.bipolar() * 0.5f : 0.0f;
        out.push_back(chain->Apply({x, x}, kDt).l);
    }
    return out;
}

void order() {
    ChainParams p;
    auto chain = std::make_unique<Chain>(kRate, p);
    CHECK(chain->order(0) == kFilter && chain->order(1) == kDelay && chain->order(2) == kReverb);
    const int bad[3] = {1, 1, 2};
    CHECK(!chain->setOrder(bad));
    CHECK(chain->order(0) == kFilter);

    const int a[3] = {kFilter, kDelay, kReverb};
    const int b[3] = {kDelay, kReverb, kFilter};
    const std::vector<float> x = runSweep(a);
    const std::vector<float> y = runSweep(b);
    double diff = 0.0;
    for (size_t i = 0; i < x.size(); ++i) {
        diff = std::max(diff, static_cast<double>(std::fabs(x[i] - y[i])));
    }
    NOTE("order: largest difference with a sweeping filter %.4f\n", diff);
    CHECK(diff > 1e-3);
}

void resetLeavesNoTail() {
    ChainParams p = wetParams();
    auto chain = std::make_unique<Chain>(kRate, p);
    Rng rng(9);
    for (int i = 0; i < 9600; ++i) {
        const float x = rng.bipolar();
        chain->Apply({x, x}, kDt);
    }
    chain->Reset();
    float peak = 0.0f;
    for (int i = 0; i < 48000; ++i) {
        const Sample s = chain->Apply({0.0f, 0.0f}, kDt);
        peak = std::max({peak, std::fabs(s.l), std::fabs(s.r)});
    }
    CHECK_NEAR(peak, 0.0, 1e-9);
}

void busGate() {
    auto bus = std::make_unique<OscBus>(kRate);
    bus->fx = wetParams();
    // A steady tone through the bus; a reset closes the gate, resets, and reopens without a jump.
    float prev = 0.0f, maxStep = 0.0f;
    bool sawSilence = false;
    int resetAt = -1;
    for (int i = 0; i < 9600; ++i) {
        if (i == 4800) {
            const int order[3] = {kReverb, kFilter, kDelay};
            bus->setOrder(order);
            CHECK(bus->order(0) == kReverb); // shown at once, applied at silence
        }
        const float x = 0.3f * static_cast<float>(std::sin(2.0 * 3.14159265 * 220.0 * i / kRate));
        const float y = bus->process({x, x}, kDt).l;
        if (bus->takeJustReset()) {
            resetAt = i;
        }
        if (i > 4800 && y == 0.0f) {
            sawSilence = true;
        }
        if (i > 0) {
            maxStep = std::max(maxStep, std::fabs(y - prev));
        }
        prev = y;
    }
    CHECK(sawSilence);
    CHECK(resetAt > 4800 && resetAt <= 4800 + 241); // 5 ms at 48 kHz
    NOTE("bus: largest step through a reset %.4f\n", maxStep);
    CHECK(maxStep < 0.1f);

    // Off: silent, and stays so.
    bus->setOn(false);
    for (int i = 0; i < 480; ++i) {
        bus->process({0.5f, 0.5f}, kDt);
    }
    CHECK(bus->silent());
    CHECK_NEAR(bus->process({0.5f, 0.5f}, kDt).l, 0.0, 0.0);
}

// The effects as they were before stages could stop: filter, delay, reverb (the default order), always running.
struct AlwaysOn {
    ivandaw::fx::Filter filter;
    ivandaw::fx::Delay delay;
    ivandaw::fx::Reverb reverb;
    explicit AlwaysOn(double rate) : delay(rate, kMaxDelaySeconds), reverb(rate) {}
    Sample Apply(const ChainParams& p, Sample x) {
        x = filter.Apply(p.filter, x, kDt);
        x = delay.Apply(p.delay, x, kDt);
        return reverb.Apply(p.reverb, x, kDt);
    }
};

// Every mix at 0: the chain passes the input through untouched, and no effect runs.
void silenceSkip() {
    ChainParams p = wetParams();
    p.delay.mix = 0.0f;
    p.delay.feedback = 0.0f;
    p.reverb.mix = 0.0f;
    p.filter.mix = 0.0f;
    auto chain = std::make_unique<Chain>(kRate, p);
    Rng rng(3);
    float diff = 0.0f;
    for (int i = 0; i < 48000; ++i) {
        const Sample x{rng.bipolar() * 0.5f, rng.bipolar() * 0.5f};
        const Sample y = chain->Apply(x, kDt);
        diff = std::max({diff, std::fabs(y.l - x.l), std::fabs(y.r - x.r)});
    }
    CHECK(diff == 0.0f);
    CHECK(chain->allIdle());
}

// Noise, then silence, then noise again, through a wet chain: the output follows the always-running effects
// (tails included), the effects stop once their tails are silent, and wake without a jump.
void tailsRing() {
    ChainParams p = wetParams();
    p.filter.type = ivandaw::fx::FilterType::Low;
    p.filter.filterPosition = 0.7f;
    p.delay.delayTime = 0.3f;
    p.reverb.decay = 2.0f;
    p.reverb.feedback = 0.6f;
    auto chain = std::make_unique<Chain>(kRate, p);
    auto reference = std::make_unique<AlwaysOn>(kRate);
    Rng rng(11);
    const int noise = 9600;            // 0.2 s
    const int again = 48000 * 12;      // noise again after 12 s
    float diff = 0.0f, tailPeak = 0.0f, lateRef = 0.0f;
    int stoppedAt = -1;
    for (int i = 0; i < again + 4800; ++i) {
        const bool on = i < noise || i >= again;
        const float x = on ? rng.bipolar() * 0.5f : 0.0f;
        const Sample y = chain->Apply({x, x}, kDt);
        const Sample r = reference->Apply(p, {x, x});
        if (i < again) {
            diff = std::max({diff, std::fabs(y.l - r.l), std::fabs(y.r - r.r)});
        } else {
            // Woken from a clean state; the always-on reference still holds what is left of its tail.
            diff = std::max({diff, std::fabs(y.l - r.l) - lateRef, std::fabs(y.r - r.r) - lateRef});
        }
        if (i >= noise + 4800 && i < noise + 48000) {
            tailPeak = std::max(tailPeak, std::fabs(y.l));
        }
        if (stoppedAt < 0 && i >= noise && chain->allIdle()) {
            stoppedAt = i;
        }
        if (stoppedAt >= 0 && i < again) {
            lateRef = std::max({lateRef, std::fabs(r.l), std::fabs(r.r)});
        }
    }
    NOTE("tails: reverb + delay ring %.4f after the input stops; effects stop at %.2f s; always-on tail then %.3g; "
         "largest difference %.3g\n",
         tailPeak, stoppedAt / kRate, lateRef, diff);
    CHECK(tailPeak > 0.01f);           // the tail rings
    CHECK(stoppedAt > noise + 4800);   // not before the tail died
    CHECK(stoppedAt > 0 && stoppedAt < again);
    CHECK(lateRef < 1.0e-5f);          // what stopping leaves out is under -100 dB
    CHECK(diff < 1.0e-5f);
}

// A bus that went silent sleeps, outputs exact silence (no denormals left in its filters) and wakes on input.
void busSleeps() {
    auto bus = std::make_unique<OscBus>(kRate);
    bus->fx = wetParams();
    bool subnormal = false;
    for (int i = 0; i < 48000 * 10; ++i) {
        const float x = i < 4800 ? 0.3f * static_cast<float>(std::sin(2.0 * 3.14159265 * 80.0 * i / kRate)) : 0.0f;
        const Sample y = bus->process({x, x}, kDt);
        subnormal = subnormal || std::fpclassify(y.l) == FP_SUBNORMAL || std::fpclassify(y.r) == FP_SUBNORMAL;
    }
    CHECK(!subnormal);
    CHECK(bus->asleep());
    CHECK_NEAR(bus->process({0.0f, 0.0f}, kDt).l, 0.0, 0.0);
    const Sample woke = bus->process({0.3f, 0.3f}, kDt);
    CHECK(!bus->asleep());
    CHECK(std::fabs(woke.l) < 0.31f); // a filtered step from silence, no burst
}

} // namespace

void chainTests() {
    permutations();
    order();
    resetLeavesNoTail();
    busGate();
    silenceSkip();
    tailsRing();
    busSleeps();
}
