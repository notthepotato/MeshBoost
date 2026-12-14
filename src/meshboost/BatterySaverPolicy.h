#pragma once
#include <stdint.h>

namespace meshboost
{

// Decides how hard to stretch periodic broadcasts and GPS wake-ups while running on a draining battery.
class BatterySaverPolicy
{
  public:
    enum class Level : uint8_t { Off, Save, Deep };

    static constexpr uint8_t SAVE_BELOW_PCT = 30;
    static constexpr uint8_t DEEP_BELOW_PCT = 15;
    static constexpr uint8_t HYSTERESIS_PCT = 5;

    // percent > 100 means "unknown". Returns true when the level changed.
    bool update(bool enabled, bool hasBattery, bool externalPower, uint8_t percent)
    {
        Level target = level;
        if (!enabled || !hasBattery || externalPower || percent > 100) {
            target = Level::Off;
        } else {
            switch (level) {
            case Level::Off:
                target = percent < DEEP_BELOW_PCT ? Level::Deep : (percent < SAVE_BELOW_PCT ? Level::Save : Level::Off);
                break;
            case Level::Save:
                if (percent < DEEP_BELOW_PCT)
                    target = Level::Deep;
                else if (percent >= SAVE_BELOW_PCT + HYSTERESIS_PCT)
                    target = Level::Off;
                break;
            case Level::Deep:
                if (percent >= SAVE_BELOW_PCT + HYSTERESIS_PCT)
                    target = Level::Off;
                else if (percent >= DEEP_BELOW_PCT + HYSTERESIS_PCT)
                    target = Level::Save;
                break;
            }
        }
        const bool changed = target != level;
        level = target;
        return changed;
    }

    Level getLevel() const { return level; }

    uint8_t multiplier() const { return level == Level::Deep ? 4 : (level == Level::Save ? 2 : 1); }

    static uint32_t scaleMs(uint32_t ms, uint8_t mult)
    {
        constexpr uint32_t MAX_MS = 0x7FFFFFFFu;
        const uint64_t scaled = static_cast<uint64_t>(ms) * mult;
        return scaled >= MAX_MS ? MAX_MS : static_cast<uint32_t>(scaled);
    }

  private:
    Level level = Level::Off;
};

// Learns how fast the battery percentage falls and projects the time left. Needs no capacity figure.
class RuntimeEstimator
{
  public:
    static constexpr uint8_t MIN_DROP_PCT = 2;
    static constexpr uint32_t MIN_SPAN_MS = 10UL * 60UL * 1000UL;
    static constexpr uint32_t MAX_MINUTES = 99UL * 24UL * 60UL;

    void addSample(uint32_t nowMs, uint8_t percent, bool discharging)
    {
        if (!discharging || percent > 100) {
            anchored = false;
            return;
        }
        if (!anchored || percent > anchorPct) {
            anchored = true;
            anchorMs = nowMs;
            anchorPct = percent;
            return;
        }
        const uint8_t drop = anchorPct - percent;
        const uint32_t elapsed = nowMs - anchorMs;
        if (drop >= MIN_DROP_PCT && elapsed >= MIN_SPAN_MS) {
            const float rate = static_cast<float>(elapsed) / drop;
            msPerPct = msPerPct <= 0.0f ? rate : msPerPct * 0.7f + rate * 0.3f;
            anchorMs = nowMs;
            anchorPct = percent;
        }
    }

    bool hasEstimate() const { return msPerPct > 0.0f; }

    // 0 when no estimate has been learned yet.
    uint32_t minutesRemaining(uint8_t percent) const
    {
        if (!hasEstimate() || percent > 100)
            return 0;
        const float minutes = percent * msPerPct / 60000.0f;
        return minutes >= MAX_MINUTES ? MAX_MINUTES : static_cast<uint32_t>(minutes);
    }

  private:
    bool anchored = false;
    uint32_t anchorMs = 0;
    uint8_t anchorPct = 0;
    float msPerPct = 0.0f;
};

} // namespace meshboost
