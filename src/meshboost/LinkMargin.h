#pragma once
#include <stdint.h>

namespace meshboost
{

// Lowest SNR the LoRa modem can still demodulate at each spreading factor (Semtech SX126x/SX127x datasheets).
inline float demodFloorDb(uint8_t sf)
{
    switch (sf) {
    case 5:
        return -2.5f;
    case 6:
        return -5.0f;
    case 7:
        return -7.5f;
    case 8:
        return -10.0f;
    case 9:
        return -12.5f;
    case 10:
        return -15.0f;
    case 11:
        return -17.5f;
    default:
        return sf < 5 ? -2.5f : -20.0f;
    }
}

// Headroom above the demodulation floor: how many dB of fade the link can take before packets stop decoding.
inline float linkMarginDb(float snr, uint8_t sf)
{
    return snr - demodFloorDb(sf);
}

enum class LinkGrade : uint8_t { Edge, Weak, Fair, Good, Strong };

inline LinkGrade gradeForMargin(float marginDb)
{
    if (marginDb < 0.0f)
        return LinkGrade::Edge;
    if (marginDb < 4.0f)
        return LinkGrade::Weak;
    if (marginDb < 8.0f)
        return LinkGrade::Fair;
    if (marginDb < 14.0f)
        return LinkGrade::Good;
    return LinkGrade::Strong;
}

inline const char *gradeName(LinkGrade g)
{
    switch (g) {
    case LinkGrade::Edge:
        return "Edge";
    case LinkGrade::Weak:
        return "Weak";
    case LinkGrade::Fair:
        return "Fair";
    case LinkGrade::Good:
        return "Good";
    default:
        return "Strong";
    }
}

// 0..20 dB of margin mapped onto a bar; anything past 20 dB is a full bar.
inline uint8_t marginBarFill(float marginDb, uint8_t barWidth)
{
    if (marginDb <= 0.0f)
        return 0;
    if (marginDb >= 20.0f)
        return barWidth;
    return static_cast<uint8_t>((marginDb / 20.0f) * barWidth);
}

// Rolling window of recent packet margins, for the average and the worst link the node is relying on.
class MarginWindow
{
  public:
    static constexpr uint8_t SIZE = 16;

    void add(float marginDb)
    {
        samples[next] = marginDb;
        next = (next + 1) % SIZE;
        if (count < SIZE)
            count++;
    }
    uint8_t size() const { return count; }
    float average() const
    {
        if (!count)
            return 0.0f;
        float sum = 0.0f;
        for (uint8_t i = 0; i < count; i++)
            sum += samples[i];
        return sum / count;
    }
    float minimum() const
    {
        if (!count)
            return 0.0f;
        float m = samples[0];
        for (uint8_t i = 1; i < count; i++)
            if (samples[i] < m)
                m = samples[i];
        return m;
    }
    void clear() { count = next = 0; }

  private:
    float samples[SIZE] = {};
    uint8_t count = 0;
    uint8_t next = 0;
};

} // namespace meshboost
