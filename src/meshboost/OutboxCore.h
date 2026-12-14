#pragma once
#include <stdint.h>

namespace meshboost
{

// Bookkeeping for direct messages that ran out of retries. The firmware glue owns the packet copies
// (one per slot); this class only decides when each one goes out again and how its result is reported.
class OutboxCore
{
  public:
    static constexpr uint8_t CAPACITY = 8;
    static constexpr uint8_t MAX_ROUNDS = 5;
    static constexpr uint32_t HOLD_MS = 60UL * 1000UL;
    static constexpr uint32_t SPACING_MS = 30UL * 1000UL;
    static constexpr uint32_t TTL_MS = 24UL * 60UL * 60UL * 1000UL;
    static constexpr uint32_t HANDOFF_WAIT_MS = 15UL * 60UL * 1000UL;

    enum class State : uint8_t { Free, Waiting, Due, InFlight, HandedOff };
    enum class PhoneAck : uint8_t { None, Relayed, Delivered };
    enum class FailResult : uint8_t { NotOurs, WillRetry, GaveUp };

    struct Entry {
        State state = State::Free;
        PhoneAck phoneAck = PhoneAck::None;
        uint8_t rounds = 0;
        uint32_t dest = 0;
        uint32_t origId = 0;
        uint32_t liveId = 0;
        uint32_t storedMs = 0;
        uint32_t changedMs = 0;
    };

    // Returns the slot to store the packet in; *evicted is set when the oldest entry had to make room.
    int stash(uint32_t dest, uint32_t packetId, uint32_t nowMs, bool *evicted)
    {
        *evicted = false;
        int slot = -1;
        for (int i = 0; i < CAPACITY; i++) {
            if (entries[i].state == State::Free) {
                slot = i;
                break;
            }
        }
        if (slot < 0) {
            // Evict the oldest entry, preferring one that has no redelivery on the air right now.
            for (int pass = 0; pass < 2 && slot < 0; pass++) {
                for (int i = 0; i < CAPACITY; i++) {
                    if (pass == 0 && entries[i].state == State::InFlight)
                        continue;
                    if (slot < 0 || nowMs - entries[i].storedMs > nowMs - entries[slot].storedMs)
                        slot = i;
                }
            }
            *evicted = true;
        }
        Entry &e = entries[slot];
        e = Entry();
        e.state = State::Waiting;
        e.dest = dest;
        e.origId = packetId;
        e.liveId = packetId;
        e.storedMs = nowMs;
        e.changedMs = nowMs;
        return slot;
    }

    // A reliable send ran out of retries (or was refused). Only redeliveries we sent are ours.
    FailResult onLiveFailed(uint32_t packetId, uint32_t nowMs, int *slotOut)
    {
        *slotOut = -1;
        for (int i = 0; i < CAPACITY; i++) {
            Entry &e = entries[i];
            if (e.state != State::InFlight || e.liveId != packetId)
                continue;
            *slotOut = i;
            if (e.rounds >= MAX_ROUNDS) {
                e = Entry();
                return FailResult::GaveUp;
            }
            e.state = State::Waiting;
            e.changedMs = nowMs;
            return FailResult::WillRetry;
        }
        return FailResult::NotOurs;
    }

    // Any packet originated by `node` proves it is back on the air.
    // Returns true if a waiting message became due.
    bool onHeard(uint32_t node)
    {
        bool any = false;
        for (auto &e : entries) {
            if (e.state == State::Waiting && e.dest == node) {
                e.state = State::Due;
                any = true;
            }
        }
        return any;
    }

    int nextDue(uint32_t nowMs) const
    {
        if (sentOnce && nowMs - lastSendMs < SPACING_MS)
            return -1;
        for (int i = 0; i < CAPACITY; i++) {
            const Entry &e = entries[i];
            if (e.state == State::Due && nowMs - e.changedMs >= HOLD_MS)
                return i;
        }
        return -1;
    }

    void markSent(int slot, uint32_t liveId, uint32_t nowMs)
    {
        Entry &e = entries[slot];
        e.state = State::InFlight;
        e.liveId = liveId;
        e.rounds++;
        e.changedMs = nowMs;
        lastSendMs = nowMs;
        sentOnce = true;
    }

    // An ACK for a redelivery. One that does not come from the destination is an implicit ACK (a relay was overheard).
    int onAck(uint32_t ackedId, uint32_t ackFrom, uint32_t nowMs)
    {
        for (int i = 0; i < CAPACITY; i++) {
            Entry &e = entries[i];
            if ((e.state != State::InFlight && e.state != State::HandedOff) || e.liveId != ackedId)
                continue;
            if (ackFrom == e.dest) {
                e.phoneAck = PhoneAck::Delivered;
            } else if (e.state == State::InFlight) {
                e.state = State::HandedOff;
                e.changedMs = nowMs;
                e.phoneAck = PhoneAck::Relayed;
            }
            return i;
        }
        return -1;
    }

    int nextPhoneAck() const
    {
        for (int i = 0; i < CAPACITY; i++)
            if (entries[i].state != State::Free && entries[i].phoneAck != PhoneAck::None)
                return i;
        return -1;
    }

    // Returns true when the slot is now free and its packet copy can be released.
    bool phoneAckSent(int slot)
    {
        Entry &e = entries[slot];
        if (e.phoneAck == PhoneAck::Delivered) {
            e = Entry();
            return true;
        }
        e.phoneAck = PhoneAck::None;
        return false;
    }

    // Frees at most one expired slot per call; returns it, or -1.
    int expire(uint32_t nowMs)
    {
        for (int i = 0; i < CAPACITY; i++) {
            Entry &e = entries[i];
            if (e.state == State::Free || e.phoneAck != PhoneAck::None)
                continue;
            const bool handoffDone = e.state == State::HandedOff && nowMs - e.changedMs >= HANDOFF_WAIT_MS;
            if (handoffDone || nowMs - e.storedMs >= TTL_MS) {
                e = Entry();
                return i;
            }
        }
        return -1;
    }

    // Messages still waiting on a delivery (not yet handed to the mesh).
    uint8_t waiting() const
    {
        uint8_t n = 0;
        for (const auto &e : entries)
            if (e.state == State::Waiting || e.state == State::Due || e.state == State::InFlight)
                n++;
        return n;
    }

    const Entry &at(int slot) const { return entries[slot]; }

    void release(int slot) { entries[slot] = Entry(); }

    void clear()
    {
        for (auto &e : entries)
            e = Entry();
    }

  private:
    Entry entries[CAPACITY];
    uint32_t lastSendMs = 0;
    bool sentOnce = false;
};

} // namespace meshboost
