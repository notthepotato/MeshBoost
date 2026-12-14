#pragma once

#include <OLEDDisplay.h>
#include <OLEDDisplayUi.h>

namespace graphics
{
namespace MeshBoostRenderer
{
// Live link margin above the LoRa demodulation floor, plus the strongest direct neighbors.
void drawLinkFrame(OLEDDisplay *display, OLEDDisplayUiState *state, int16_t x, int16_t y);

// Battery level, learned runtime estimate, battery-saver level and DM outbox state.
void drawBatteryFrame(OLEDDisplay *display, OLEDDisplayUiState *state, int16_t x, int16_t y);
} // namespace MeshBoostRenderer
} // namespace graphics
