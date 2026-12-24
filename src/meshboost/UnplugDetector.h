#pragma once
#include <stdint.h>

namespace meshboost
{

// Decides that a USB client is gone. The link check misses while USB is fine, so only an unbroken run of misses with
// nothing received from the client counts.
class UnplugDetector
{
  public:
    static constexpr uint32_t GONE_AFTER_MS = 30UL * 1000UL;
    static constexpr uint32_t MAX_SAMPLE_GAP_MS = 5UL * 1000UL; // not sampled for longer (asleep): start over

    // `linked`: the link check right now. `lastContactMs`: when the client last sent something.
    bool update(bool linked, uint32_t lastContactMs, uint32_t now)
    {
        const bool gap = missing && now - lastSampleMs > MAX_SAMPLE_GAP_MS;
        lastSampleMs = now;
        if (linked) {
            missing = false;
            return false;
        }
        if (!missing || gap) {
            missing = true;
            missingSinceMs = now;
        }
        return now - missingSinceMs >= GONE_AFTER_MS && now - lastContactMs >= GONE_AFTER_MS;
    }

  private:
    bool missing = false;
    uint32_t missingSinceMs = 0;
    uint32_t lastSampleMs = 0;
};

} // namespace meshboost
