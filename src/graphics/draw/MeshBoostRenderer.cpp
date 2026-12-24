#include "configuration.h"
#if HAS_SCREEN
#include "meshboost/MeshBoost.h"
#if !MESHTASTIC_EXCLUDE_MESHBOOST
#include "MeshBoostRenderer.h"
#include "NodeDB.h"
#include "PowerStatus.h"
#include "graphics/ScreenFonts.h"
#include "graphics/SharedUIDisplay.h"
#include "meshboost/ApiFanoutGlue.h"
#include <stdio.h>

namespace graphics
{
namespace MeshBoostRenderer
{

namespace
{
constexpr uint32_t NEIGHBOR_MAX_AGE_SECS = 2UL * 60UL * 60UL;
constexpr int MAX_NEIGHBORS = 3;

struct Neighbor {
    const char *name;
    float marginDb;
};

int collectNeighbors(Neighbor out[MAX_NEIGHBORS], uint8_t sf)
{
    int count = 0;
    const NodeNum self = nodeDB->getNodeNum();
    for (size_t i = 0; i < nodeDB->getNumMeshNodes(); i++) {
        const meshtastic_NodeInfoLite *n = nodeDB->getMeshNodeByIndex(i);
        if (!n || n->num == self || !n->has_hops_away || n->hops_away != 0 || !nodeInfoLiteHasSnr(n) || nodeInfoLiteViaMqtt(n) ||
            sinceLastSeen(n) > NEIGHBOR_MAX_AGE_SECS)
            continue;
        Neighbor cand{n->short_name[0] ? n->short_name : "?", meshboost::linkMarginDb(n->snr, sf)};
        int pos = count < MAX_NEIGHBORS ? count : MAX_NEIGHBORS;
        while (pos > 0 && out[pos - 1].marginDb < cand.marginDb) {
            if (pos < MAX_NEIGHBORS)
                out[pos] = out[pos - 1];
            pos--;
        }
        if (pos < MAX_NEIGHBORS) {
            out[pos] = cand;
            if (count < MAX_NEIGHBORS)
                count++;
        }
    }
    return count;
}

void formatDuration(char *buf, size_t len, uint32_t minutes)
{
    if (minutes >= 48 * 60)
        snprintf(buf, len, "%lud %luh", (unsigned long)(minutes / 1440), (unsigned long)((minutes % 1440) / 60));
    else
        snprintf(buf, len, "%luh %02lum", (unsigned long)(minutes / 60), (unsigned long)(minutes % 60));
}

// "Outbox: 2 for ABCD", or how many are waiting when they are for different nodes.
void formatOutboxLine(char *buf, size_t len)
{
    meshboost::ApiOutboxItem items[meshboost::OutboxCore::CAPACITY];
    const uint8_t count = meshBoost->listOutbox(items);
    uint32_t dest = 0;
    bool mixed = false;
    for (uint8_t i = 0; i < count; i++) {
        if (items[i].state == 2)
            continue;
        mixed |= dest && dest != items[i].dest;
        dest = items[i].dest;
    }
    const meshtastic_NodeInfoLite *n = mixed ? nullptr : nodeDB->getMeshNode(dest);
    if (n && n->short_name[0])
        snprintf(buf, len, "Outbox: %u for %s", meshBoost->outboxWaiting(), n->short_name);
    else
        snprintf(buf, len, "Outbox: %u waiting", meshBoost->outboxWaiting());
}

void drawLine(OLEDDisplay *display, int16_t x, int16_t y, int line, const char *text)
{
    display->drawString(x + BASEUI_BODY_LR_MARGIN, getTextPositions(display)[line] + y, text);
}
} // namespace

void drawLinkFrame(OLEDDisplay *display, OLEDDisplayUiState *state, int16_t x, int16_t y)
{
    (void)state;
    display->clear();
    display->setTextAlignment(TEXT_ALIGN_LEFT);
    display->setFont(FONT_SMALL);
    graphics::drawCommonHeader(display, x, y, "Link");
    y += BASEUI_BELOW_HEADER_MARGIN;

    char buf[40];
    const meshboost::LinkSnapshot s = meshBoost ? meshBoost->linkSnapshot() : meshboost::LinkSnapshot();

    if (!s.any) {
        snprintf(buf, sizeof(buf), "Listening (SF%u)", s.sf);
        drawLine(display, x, y, 1, buf);
        snprintf(buf, sizeof(buf), "Decode floor %.1fdB", s.floorDb);
        drawLine(display, x, y, 2, buf);
    } else {
        snprintf(buf, sizeof(buf), "%lddBm  SNR %.1f", (long)s.lastRssi, s.lastSnr);
        drawLine(display, x, y, 1, buf);

        snprintf(buf, sizeof(buf), "Mgn %+.1f", s.lastMarginDb);
        drawLine(display, x, y, 2, buf);
        const int barX = x + BASEUI_BODY_LR_MARGIN + display->getStringWidth("Mgn +00.0") + 4;
        const int barW = SCREEN_WIDTH - barX - BASEUI_BODY_LR_MARGIN - 2;
        if (barW > 10) {
            const int barY = getTextPositions(display)[2] + y + 3;
            const int barH = FONT_HEIGHT_SMALL > 16 ? 10 : 7;
            display->drawRect(barX, barY, barW, barH);
            const uint8_t fill = meshboost::marginBarFill(s.lastMarginDb, barW - 2);
            if (fill)
                display->fillRect(barX + 1, barY + 1, fill, barH - 2);
        }

        snprintf(buf, sizeof(buf), "Avg %+.1f Min %+.1f", s.avgMarginDb, s.minMarginDb);
        drawLine(display, x, y, 3, buf);

        const char *grade = meshboost::gradeName(meshboost::gradeForMargin(s.lastMarginDb));
        if (s.lastHops == 0) {
            const meshtastic_NodeInfoLite *n = nodeDB->getMeshNode(s.lastFrom);
            snprintf(buf, sizeof(buf), "%s %s %lus", grade, (n && n->short_name[0]) ? n->short_name : "direct",
                     (unsigned long)s.ageSecs);
        } else {
            snprintf(buf, sizeof(buf), "%s relay %02x %lus", grade, s.lastRelay, (unsigned long)s.ageSecs);
        }
        drawLine(display, x, y, 4, buf);
    }

    Neighbor nb[MAX_NEIGHBORS];
    const int count = collectNeighbors(nb, s.sf);
    if (count) {
        int len = 0;
        buf[0] = '\0';
        for (int i = 0; i < count && len < (int)sizeof(buf) - 1; i++)
            len += snprintf(buf + len, sizeof(buf) - len, "%s%.4s%+.0f", i ? " " : "", nb[i].name, nb[i].marginDb);
        drawLine(display, x, y, 5, buf);
    } else if (s.any) {
        drawLine(display, x, y, 5, "No direct neighbors");
    }

    graphics::drawCommonFooter(display, x, y);
}

void drawBatteryFrame(OLEDDisplay *display, OLEDDisplayUiState *state, int16_t x, int16_t y)
{
    (void)state;
    display->clear();
    display->setTextAlignment(TEXT_ALIGN_LEFT);
    display->setFont(FONT_SMALL);
    graphics::drawCommonHeader(display, x, y, "Battery");
    y += BASEUI_BELOW_HEADER_MARGIN;

    char buf[40];
    char dur[16];
    const bool hasBattery = powerStatus && powerStatus->getHasBattery();
    const bool external = powerStatus && (powerStatus->getHasUSB() || powerStatus->getIsCharging());

    if (hasBattery) {
        const int mv = powerStatus->getBatteryVoltageMv();
        snprintf(buf, sizeof(buf), "%u%%  %d.%02dV  %s", powerStatus->getBatteryChargePercent(), mv / 1000, (mv % 1000) / 10,
                 powerStatus->getIsCharging() ? "Chg" : (external ? "USB" : "Batt"));
        drawLine(display, x, y, 1, buf);

        if (external) {
            drawLine(display, x, y, 2, "Left: on ext. power");
        } else if (meshBoost && meshBoost->hasRuntimeEstimate()) {
            formatDuration(dur, sizeof(dur), meshBoost->minutesRemaining());
            snprintf(buf, sizeof(buf), "Left: ~%s", dur);
            drawLine(display, x, y, 2, buf);
        } else {
            drawLine(display, x, y, 2, "Left: learning...");
        }
    } else {
        drawLine(display, x, y, 1, external ? "External power" : "No battery found");
    }

    if (meshBoost) {
        const auto &st = meshBoost->getSettings();
        if (!st.saverEnabled) {
            drawLine(display, x, y, 3, "Saver: disabled");
        } else {
            switch (meshBoost->saverLevel()) {
            case meshboost::BatterySaverPolicy::Level::Off:
                snprintf(buf, sizeof(buf), "Saver: ready <%u%%", meshboost::BatterySaverPolicy::SAVE_BELOW_PCT);
                break;
            case meshboost::BatterySaverPolicy::Level::Save:
                snprintf(buf, sizeof(buf), "Saver: ON x%u", meshBoost->intervalMultiplier());
                break;
            case meshboost::BatterySaverPolicy::Level::Deep:
                snprintf(buf, sizeof(buf), "Saver: DEEP x%u", meshBoost->intervalMultiplier());
                break;
            }
            drawLine(display, x, y, 3, buf);
        }

        if (!st.outboxEnabled)
            snprintf(buf, sizeof(buf), "Outbox: off");
        else if (meshBoost->outboxWaiting())
            formatOutboxLine(buf, sizeof(buf));
        else
            snprintf(buf, sizeof(buf), "Outbox: empty");
        drawLine(display, x, y, 4, buf);
    }

    meshboost::formatClientLine(buf, sizeof(buf), meshboost::fanoutCountClients());
    drawLine(display, x, y, 5, buf);

    graphics::drawCommonFooter(display, x, y);
}

} // namespace MeshBoostRenderer
} // namespace graphics

#endif
#endif
