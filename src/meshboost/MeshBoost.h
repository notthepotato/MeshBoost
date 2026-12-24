#pragma once
#include "configuration.h"

#include <stdint.h>

#if defined(ARCH_STM32WL) && !defined(MESHTASTIC_EXCLUDE_MESHBOOST)
#define MESHTASTIC_EXCLUDE_MESHBOOST 1
#endif

#define MESHBOOST_VERSION "1.6.0"

namespace meshboost
{
// Stretch a periodic broadcast interval while the battery saver is engaged. Passthrough before init.
uint32_t scaleBroadcastMs(uint32_t ms);
// Stretch the GPS wake interval while the battery saver is engaged. Always-on GPS (<= 10 s) is left alone.
uint32_t scaleGpsIntervalMs(uint32_t ms);
} // namespace meshboost

#if !MESHTASTIC_EXCLUDE_MESHBOOST

#include "MeshTypes.h"
#include "concurrency/OSThread.h"
#include "meshboost/ApiProtocol.h"
#include "meshboost/BatterySaverPolicy.h"
#include "meshboost/LinkMargin.h"
#include "meshboost/OutboxCore.h"

namespace meshboost
{

struct Settings {
    bool saverEnabled = true;
    bool outboxEnabled = true;
    bool hopStretchEnabled = true;
};

struct LinkSnapshot {
    bool any = false;
    float lastSnr = 0;
    int32_t lastRssi = 0;
    float lastMarginDb = 0;
    uint32_t lastFrom = 0;
    uint8_t lastRelay = 0;
    uint8_t lastHops = 0;
    uint32_t ageSecs = 0;
    float avgMarginDb = 0;
    float minMarginDb = 0;
    uint8_t samples = 0;
    uint8_t sf = 0;
    float floorDb = 0;
};

class MeshBoost : private concurrency::OSThread
{
  public:
    MeshBoost();

    // Router hooks (all run on the main cooperative thread)
    void prepareOutgoing(meshtastic_MeshPacket *p);
    void onPacketHeard(const meshtastic_MeshPacket *p);
    void onReliableSendFailed(const meshtastic_MeshPacket *p);
    // `p` is still pending when these run: a relay was overheard passing it on / its destination answered with an error.
    void onSendRelayed(const meshtastic_MeshPacket *p);
    void onSendRefused(const meshtastic_MeshPacket *p, meshtastic_Routing_Error reason);
    void onAckOrNak(const meshtastic_MeshPacket *p, PacketId ackId, PacketId nakId, meshtastic_Routing_Error reason);

    uint8_t intervalMultiplier() const { return saver.multiplier(); }
    BatterySaverPolicy::Level saverLevel() const { return saver.getLevel(); }
    bool hasRuntimeEstimate() const { return runtime.hasEstimate(); }
    uint32_t minutesRemaining() const;

    LinkSnapshot linkSnapshot() const;
    static uint8_t currentSpreadFactor();

    uint8_t outboxWaiting() const { return outbox.waiting(); }
    // Every held DM, oldest first. Returns how many.
    uint8_t listOutbox(ApiOutboxItem out[OutboxCore::CAPACITY]) const;
    void clearOutbox();

    const Settings &getSettings() const { return settings; }
    void setSaverEnabled(bool on);
    void setOutboxEnabled(bool on);
    void setHopStretchEnabled(bool on);

    void loadSettings();
    void loadOutbox();

  protected:
    int32_t runOnce() override;

  private:
    void saveSettings();
    void updatePower(uint32_t now);
    void sendPhoneAck(int slot);
    void announceDelivered(uint32_t dest);
    void sendRedelivery(int slot, uint32_t now);
    void freePacket(int slot);
    void keepPacket(int slot, const meshtastic_MeshPacket *p, bool evicted);
    void dropResent(const meshtastic_MeshPacket *p);
    bool isWorthSaving(int slot) const;
    uint32_t outboxSignature() const;
    void saveOutbox(uint32_t now);
    void ageRestored(uint32_t now);

    Settings settings;
    BatterySaverPolicy saver;
    RuntimeEstimator runtime;
    uint32_t lastPowerUpdateMs = 0;
    bool powerUpdatedOnce = false;
    bool markedStable = false;

    OutboxCore outbox;
    meshtastic_MeshPacket *packets[OutboxCore::CAPACITY] = {};
    uint32_t savedSignature = 0; // of the outbox as it is in flash
    uint32_t lastSaveMs = 0;
    uint32_t restoredIds[OutboxCore::CAPACITY] = {}; // read from flash, off time not counted yet
    uint32_t restoredTimes[OutboxCore::CAPACITY] = {};
    bool restoredPending = false;

    bool heardAny = false;
    float lastSnr = 0;
    int32_t lastRssi = 0;
    uint32_t lastFrom = 0;
    uint8_t lastRelay = 0;
    uint8_t lastHops = 0;
    uint32_t lastHeardMs = 0;
    MarginWindow margins;
};

extern MeshBoost *meshBoost;

void meshBoostInit();

} // namespace meshboost

using meshboost::meshBoost;

#endif
