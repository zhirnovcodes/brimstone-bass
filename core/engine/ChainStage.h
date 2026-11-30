#pragma once

// The per-oscillator effect chain: Delay, Reverb and Filter behind one interface, run in a user-chosen order.

#include "ParamMap.h"

#include <ivandaw/fx.h>

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace bb {

using ivandaw::fx::Sample;

// What the engine resolves for one oscillator's chain every control tick. Stages read it by reference.
struct ChainParams {
    ivandaw::fx::DelayParams delay;
    ivandaw::fx::ReverbParams reverb;
    ivandaw::fx::FilterParams filter;
};

// One effect in the chain. Virtual calls need no RTTI.
class ChainStage {
public:
    virtual ~ChainStage() = default;
    virtual Sample Apply(Sample sample, float deltaTime) = 0;
    virtual void Reset() = 0;
    virtual bool idle() const = 0; // skipped now: its mix is 0, or its input and its tail are silent
};

// Below this a level is silence: -120 dB, far under anything a DAC plays.
inline constexpr float kSilence = 1.0e-6f;
// A mix at or below this is off: what the effect would add is 80 dB under the dry signal.
inline constexpr float kOffMix = 1.0e-4f;
// How long an effect's input and output must stay silent before it stops: longer than the reverb tank's
// longest loop (~38 ms) and the filter's ring. The delay adds its own delay time.
inline constexpr double kIdleSeconds = 0.1;

inline bool audible(Sample s) { return std::fabs(s.l) > kSilence || std::fabs(s.r) > kSilence; }

// Runs an effect only while it can be heard. The effect computes the fully wet signal (its own mix at 1) and
// the stage mixes it with the dry one, the same formula the effect uses, so silence can be told on the wet
// signal alone. An effect stops when its mix is off, or once its input and its wet output have both been
// silent for `holdFrames`; while stopped it costs nothing and the dry signal passes through. It restarts
// from a clean state (Reset) on the first audible input with the mix on. The engine glides every mix over
// 20 ms, so turning a mix up from 0 fades the effect in without a click.
template <typename Fx, typename Params>
class IdleSkip {
public:
    template <typename... Args>
    explicit IdleSkip(Args&&... args) : fx_(static_cast<Args&&>(args)...) {}

    Sample Apply(const Params& params, Sample sample, float deltaTime, int holdFrames) {
        const float mix = params.mix > 0.0f ? (params.mix < 1.0f ? params.mix : 1.0f) : 0.0f;
        if (mix <= kOffMix) {
            awake_ = false;
            return sample;
        }
        const bool loud = audible(sample);
        if (!awake_) {
            if (!loud) {
                return {sample.l - sample.l * mix, sample.r - sample.r * mix}; // the wet part is silence
            }
            fx_.Reset();
            awake_ = true;
            quiet_ = 0;
        }
        Params wetOnly = params;
        wetOnly.mix = 1.0f;
        const Sample wet = fx_.Apply(wetOnly, sample, deltaTime);
        if (loud || audible(wet)) {
            quiet_ = 0;
        } else if (++quiet_ >= holdFrames) {
            awake_ = false;
        }
        return {sample.l + (wet.l - sample.l) * mix, sample.r + (wet.r - sample.r) * mix};
    }

    void Reset() {
        fx_.Reset();
        awake_ = false;
        quiet_ = 0;
    }

    bool idle() const { return !awake_; }

private:
    Fx fx_;
    bool awake_ = false;
    int quiet_ = 0;
};

class DelayStage final : public ChainStage {
public:
    DelayStage(double sampleRate, const ivandaw::fx::DelayParams& params)
        : delay_(sampleRate, kMaxDelaySeconds), params_(params), rate_(static_cast<float>(sampleRate)) {}
    Sample Apply(Sample sample, float deltaTime) override {
        // Silent for the delay time and then some: every echo still in the line is silent too.
        const float delayFrames = params_.delayTime > 0.0f ? params_.delayTime * rate_ : 0.0f;
        const int hold = static_cast<int>(std::min(delayFrames, kMaxDelaySeconds * rate_)) + idleFrames();
        return delay_.Apply(params_, sample, deltaTime, hold);
    }
    void Reset() override { delay_.Reset(); }
    bool idle() const override { return delay_.idle(); }

private:
    int idleFrames() const { return static_cast<int>(kIdleSeconds * rate_); }
    IdleSkip<ivandaw::fx::Delay, ivandaw::fx::DelayParams> delay_;
    const ivandaw::fx::DelayParams& params_;
    float rate_;
};

class ReverbStage final : public ChainStage {
public:
    ReverbStage(double sampleRate, const ivandaw::fx::ReverbParams& params)
        : reverb_(sampleRate), params_(params), hold_(static_cast<int>(kIdleSeconds * sampleRate)) {}
    Sample Apply(Sample sample, float deltaTime) override { return reverb_.Apply(params_, sample, deltaTime, hold_); }
    void Reset() override { reverb_.Reset(); }
    bool idle() const override { return reverb_.idle(); }

private:
    IdleSkip<ivandaw::fx::Reverb, ivandaw::fx::ReverbParams> reverb_;
    const ivandaw::fx::ReverbParams& params_;
    int hold_;
};

class FilterStage final : public ChainStage {
public:
    FilterStage(double sampleRate, const ivandaw::fx::FilterParams& params)
        : params_(params), hold_(static_cast<int>(kIdleSeconds * sampleRate)) {}
    Sample Apply(Sample sample, float deltaTime) override { return filter_.Apply(params_, sample, deltaTime, hold_); }
    void Reset() override { filter_.Reset(); }
    bool idle() const override { return filter_.idle(); }

private:
    IdleSkip<ivandaw::fx::Filter, ivandaw::fx::FilterParams> filter_;
    const ivandaw::fx::FilterParams& params_;
    int hold_;
};

// Effect indexes used by the order arrays.
enum Effect : int { kDelay = 0, kReverb = 1, kFilter = 2, kEffectCount = 3 };

// True when order holds 0, 1 and 2 exactly once each.
inline bool isPermutation(const int order[kEffectCount]) {
    bool seen[kEffectCount] = {};
    for (int i = 0; i < kEffectCount; ++i) {
        if (order[i] < 0 || order[i] >= kEffectCount || seen[order[i]]) {
            return false;
        }
        seen[order[i]] = true;
    }
    return true;
}

class Chain {
public:
    // Filter, then delay, then reverb.
    static constexpr int kDefaultOrder[kEffectCount] = {kFilter, kDelay, kReverb};

    Chain(double sampleRate, const ChainParams& params)
        : delay_(sampleRate, params.delay), reverb_(sampleRate, params.reverb), filter_(sampleRate, params.filter) {
        stages_[kDelay] = &delay_;
        stages_[kReverb] = &reverb_;
        stages_[kFilter] = &filter_;
        setOrder(kDefaultOrder);
    }

    // Ignored unless order is a permutation of 0, 1, 2.
    bool setOrder(const int order[kEffectCount]) {
        if (!isPermutation(order)) {
            return false;
        }
        for (int i = 0; i < kEffectCount; ++i) {
            order_[i] = static_cast<std::uint8_t>(order[i]);
        }
        return true;
    }

    int order(int position) const { return order_[position]; }

    Sample Apply(Sample sample, float deltaTime) {
        for (int i = 0; i < kEffectCount; ++i) {
            sample = stages_[order_[i]]->Apply(sample, deltaTime);
        }
        return sample;
    }

    void Reset() {
        for (ChainStage* stage : stages_) {
            stage->Reset();
        }
    }

    bool idle(int effect) const { return stages_[effect]->idle(); }
    bool allIdle() const { return delay_.idle() && reverb_.idle() && filter_.idle(); }

private:
    DelayStage delay_;
    ReverbStage reverb_;
    FilterStage filter_;
    ChainStage* stages_[kEffectCount] = {};
    std::uint8_t order_[kEffectCount] = {};
};

} // namespace bb
