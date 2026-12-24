#pragma once
#include <stdint.h>

namespace meshboost
{

// Bookkeeping for direct messages the destination has not confirmed. The firmware glue owns the packet copies
// (one per slot); this class only decides when each one goes out again and how its result is reported.
class OutboxCore
{
  public:
    static constexpr uint8_t CAPACITY = 8;
    static constexpr uint8_t MAX_ROUNDS = 6;
    // Times a message may reach a relay without the destination confirming it (the first send included). Kept low
    // because each further copy may be a duplicate for a destination whose ACKs don't make it back.
    static constexpr uint8_t MAX_HANDOFFS = 3;
    static constexpr uint32_t HOLD_MS = 60UL * 1000UL;
    static constexpr uint32_t SPACING_MS = 30UL * 1000UL;
    // Between messages to a destination that has just confirmed one: the link works now, so catch up while it does.
    static constexpr uint32_t CATCH_UP_SPACING_MS = 5UL * 1000UL;
    // When the destination confirms one message, one it was sent this long before and hasn't confirmed is taken as lost.
    static constexpr uint32_t OVERTAKEN_MS = 30UL * 1000UL;
    static constexpr uint32_t TTL_MS = 24UL * 60UL * 60UL * 1000UL;
    // How long the destination's own ACK may take after a relay was overheard.
    static constexpr uint32_t CONFIRM_WAIT_MS = 3UL * 60UL * 1000UL;
    // A destination heard longer ago than this may have left again: wait for a newer sign of life.
    static constexpr uint32_t HEARD_FRESH_MS = 30UL * 60UL * 1000UL;
    // A redelivery always ends in an ACK or a failure; one that has reported neither was dropped by the router.
    static constexpr uint32_t IN_FLIGHT_MAX_MS = 10UL * 60UL * 1000UL;

    enum class State : uint8_t { Free, Waiting, InFlight, HandedOff };
    enum class PhoneAck : uint8_t { None, Relayed, Delivered };
    enum class FailResult : uint8_t { NotOurs, WillRetry, GaveUp };
    enum class AckResult : uint8_t { NotOurs, Noted, Report, Done };

    struct Entry {
        State state = State::Free;
        PhoneAck phoneAck = PhoneAck::None;
        uint8_t rounds = 0;
        uint8_t handoffs = 0;
        bool heard = false;     // the destination was heard since the last attempt ended
        bool heardNear = false; // ... directly, without a relay
        bool talking = false;   // ... with a packet addressed to us, so both directions work now
        bool catchUp = false;   // the destination has just confirmed another held message
        bool refused = false;   // the destination answered this id with an error, and would again
        uint32_t dest = 0;
        uint32_t origId = 0;
        uint32_t liveId = 0;
        uint32_t order = 0;
        uint32_t storedMs = 0;
        uint32_t changedMs = 0;
        uint32_t heardMs = 0;
    };

    // Wait after a failed attempt. Grows with each round, so a fringe link can't use up every round in minutes.
    static uint32_t holdMs(uint8_t rounds)
    {
        static constexpr uint8_t MINUTES[] = {1, 2, 5, 15, 30, 60};
        constexpr uint8_t LAST = sizeof(MINUTES) - 1;
        return MINUTES[rounds < LAST ? rounds : LAST] * 60UL * 1000UL;
    }

    // Our own send of `packetId` ran out of retries. Returns the slot to store the packet in; *evicted is set when
    // another entry had to make room.
    int stash(uint32_t dest, uint32_t packetId, uint32_t nowMs, bool *evicted)
    {
        return add(dest, packetId, nowMs, State::Waiting, evicted);
    }

    // A relay was overheard passing `packetId` on, which ends the router's retries whether or not it arrives.
    int stashRelayed(uint32_t dest, uint32_t packetId, uint32_t nowMs, bool *evicted)
    {
        const int slot = add(dest, packetId, nowMs, State::HandedOff, evicted);
        entries[slot].handoffs = 1;
        return slot;
    }

    // The destination answered `packetId` with an error that a later copy, under a fresh id, can get past.
    int stashRefused(uint32_t dest, uint32_t packetId, uint32_t nowMs, bool *evicted)
    {
        const int slot = add(dest, packetId, nowMs, State::Waiting, evicted);
        entries[slot].refused = true;
        answered(entries[slot], nowMs);
        return slot;
    }

    // Whether `packetId` is a held message that we have sent again at least once.
    bool wasRedelivered(uint32_t packetId) const
    {
        for (const auto &e : entries)
            if (e.state != State::Free && (e.origId == packetId || e.liveId == packetId))
                return e.rounds > 0;
        return false;
    }

    // A message held before a restart. Returns its slot, or -1 when there is no room or its time is up.
    int restore(uint32_t dest, uint32_t packetId, uint8_t rounds, uint8_t handoffs, bool refused, uint32_t ageMs, uint32_t nowMs)
    {
        if (ageMs >= TTL_MS || rounds >= MAX_ROUNDS || handoffs >= MAX_HANDOFFS || isFull())
            return -1;
        bool evicted;
        const int slot = add(dest, packetId, nowMs, State::Waiting, &evicted);
        Entry &e = entries[slot];
        e.rounds = rounds;
        e.handoffs = handoffs;
        e.refused = refused;
        e.storedMs = nowMs - ageMs;
        return slot;
    }

    // Counts time the message was held while we were switched off. expire() then drops it if that was too long.
    void addAge(int slot, uint32_t ms, uint32_t nowMs)
    {
        Entry &e = entries[slot];
        const uint32_t age = nowMs - e.storedMs;
        e.storedMs = nowMs - (age >= TTL_MS || ms >= TTL_MS - age ? TTL_MS : age + ms);
    }

    // Occupied slots, oldest message first. Returns how many.
    int listByAge(int out[CAPACITY]) const
    {
        int n = 0;
        for (int i = 0; i < CAPACITY; i++) {
            if (entries[i].state == State::Free)
                continue;
            int pos = n++;
            for (; pos > 0 && isOlder(entries[i], entries[out[pos - 1]]); pos--)
                out[pos] = out[pos - 1];
            out[pos] = i;
        }
        return n;
    }

    // Whether `packetId` is a message we hold, under its original or its latest id.
    bool owns(uint32_t packetId) const
    {
        for (const auto &e : entries)
            if (e.state != State::Free && (e.origId == packetId || e.liveId == packetId))
                return true;
        return false;
    }

    // A reliable send ran out of retries (or was refused). Only redeliveries we sent are ours.
    FailResult onLiveFailed(uint32_t packetId, uint32_t nowMs, int *slotOut)
    {
        *slotOut = -1;
        for (int i = 0; i < CAPACITY; i++) {
            if (entries[i].state != State::InFlight || entries[i].liveId != packetId)
                continue;
            *slotOut = i;
            return attemptFailed(i, nowMs) ? FailResult::WillRetry : FailResult::GaveUp;
        }
        return FailResult::NotOurs;
    }

    // The destination itself answered with an error. `retryable` when a later copy can succeed.
    FailResult onRefused(uint32_t packetId, uint32_t from, bool retryable, uint32_t nowMs, int *slotOut)
    {
        *slotOut = -1;
        for (int i = 0; i < CAPACITY; i++) {
            Entry &e = entries[i];
            if (e.state == State::Free || e.dest != from || (e.liveId != packetId && e.origId != packetId))
                continue;
            *slotOut = i;
            if (!retryable) {
                e = Entry();
                return FailResult::GaveUp;
            }
            e.refused = true;
            if (!attemptFailed(i, nowMs))
                return FailResult::GaveUp;
            answered(e, nowMs);
            return FailResult::WillRetry;
        }
        return FailResult::NotOurs;
    }

    // Any packet originated by `node` proves it is back on the air. `near`: received straight from it.
    // `talking`: addressed to us. Returns true if that is news for a waiting message.
    bool onHeard(uint32_t node, bool near, bool talking, uint32_t nowMs)
    {
        bool news = false;
        for (auto &e : entries) {
            if ((e.state != State::Waiting && e.state != State::HandedOff) || e.dest != node)
                continue;
            news |= e.state == State::Waiting && !e.heard;
            e.heard = true;
            e.heardNear = near;
            e.talking |= talking;
            e.heardMs = nowMs;
        }
        return news;
    }

    // The oldest message that may go out now, or -1. A destination gets its messages in order, one at a time, so
    // a dead link costs one round of one message rather than a round of each.
    int nextDue(uint32_t nowMs) const
    {
        int best = -1;
        for (int i = 0; i < CAPACITY; i++) {
            const Entry &e = entries[i];
            if (e.state != State::Waiting || !e.heard || nowMs - e.heardMs > HEARD_FRESH_MS || isBehindAnother(i))
                continue;
            if (sentOnce && nowMs - lastSendMs < (e.catchUp ? CATCH_UP_SPACING_MS : SPACING_MS))
                continue;
            if (!e.catchUp && nowMs - e.changedMs < (e.talking ? HOLD_MS : holdMs(e.rounds)))
                continue;
            if (best < 0 || isOlder(e, entries[best]))
                best = i;
        }
        return best;
    }

    // Whether the next attempt should repeat the original packet id. A destination that already has the message
    // then only repeats its ACK, instead of showing the message twice. That works for a copy it receives straight
    // from us; relays further out drop a repeated id, so any other attempt needs a fresh one.
    bool reuseOriginalId(int slot) const
    {
        const Entry &e = entries[slot];
        return e.rounds == 0 && e.heardNear && !e.refused;
    }

    void markSent(int slot, uint32_t liveId, uint32_t nowMs)
    {
        Entry &e = entries[slot];
        e.state = State::InFlight;
        e.liveId = liveId;
        e.rounds++;
        forgetHeard(e);
        e.changedMs = nowMs;
        lastSendMs = nowMs;
        sentOnce = true;
    }

    // An ACK for a message we hold. One that does not come from the destination is an implicit ACK (a relay was
    // overheard). Report: nextPhoneAck() has something for the phone. Done: confirmed under the id the phone knows,
    // so it already has this ACK; the slot is free.
    AckResult onAck(uint32_t ackedId, uint32_t ackFrom, uint32_t nowMs, int *slotOut)
    {
        *slotOut = -1;
        for (int i = 0; i < CAPACITY; i++) {
            Entry &e = entries[i];
            if (e.state == State::Free || (e.liveId != ackedId && e.origId != ackedId))
                continue;
            *slotOut = i;
            // Late ACKs count in any state: the message has arrived, so it must not go out again.
            if (ackFrom == e.dest) {
                if (e.phoneAck != PhoneAck::Delivered)
                    startCatchUp(i, nowMs);
                if (ackedId == e.origId) {
                    e = Entry();
                    return AckResult::Done;
                }
                e.phoneAck = PhoneAck::Delivered;
                return AckResult::Report;
            }
            if (e.state != State::InFlight || e.liveId != ackedId)
                return AckResult::Noted;
            e.state = State::HandedOff;
            e.handoffs++;
            e.changedMs = nowMs;
            if (e.liveId == e.origId)
                return AckResult::Noted;
            e.phoneAck = PhoneAck::Relayed;
            return AckResult::Report;
        }
        return AckResult::NotOurs;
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

    // Moves entries whose wait is over. Frees at most one slot per call; returns it, or -1.
    int expire(uint32_t nowMs)
    {
        for (int i = 0; i < CAPACITY; i++) {
            Entry &e = entries[i];
            if (e.state == State::Free || e.phoneAck != PhoneAck::None)
                continue;
            if (nowMs - e.storedMs >= TTL_MS) {
                e = Entry();
                return i;
            }
            if (e.state == State::InFlight && nowMs - e.changedMs >= IN_FLIGHT_MAX_MS && !attemptFailed(i, nowMs))
                return i;
            if (e.state == State::HandedOff && nowMs - e.changedMs >= CONFIRM_WAIT_MS) {
                if (e.rounds >= MAX_ROUNDS || e.handoffs >= MAX_HANDOFFS) {
                    e = Entry();
                    return i;
                }
                e.state = State::Waiting; // changedMs and heard stand: hearing the destination meanwhile counts
            }
        }
        return -1;
    }

    // Slot holding a message to `dest` that `packetId` is not itself a redelivery of, starting the search at
    // `from`; -1 when there are no more. For spotting a message the user sent again by hand.
    int findOther(uint32_t dest, uint32_t packetId, int from) const
    {
        for (int i = from; i < CAPACITY; i++) {
            const Entry &e = entries[i];
            if (e.state != State::Free && e.dest == dest && e.phoneAck != PhoneAck::Delivered &&
                !(e.state == State::InFlight && e.liveId == packetId))
                return i;
        }
        return -1;
    }

    // The message was replaced. An attempt that is under way still reports its result, but is the last one.
    // Returns true when the slot is now free and its packet copy can be released.
    bool retire(int slot)
    {
        Entry &e = entries[slot];
        if (e.state == State::InFlight || e.state == State::HandedOff) {
            e.rounds = MAX_ROUNDS;
            return false;
        }
        e = Entry();
        return true;
    }

    // Messages still waiting on a delivery (not counting ones a relay has just taken on).
    uint8_t waiting() const
    {
        uint8_t n = 0;
        for (const auto &e : entries)
            if (e.state == State::Waiting || e.state == State::InFlight)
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
    bool isFull() const
    {
        for (const auto &e : entries)
            if (e.state == State::Free)
                return false;
        return true;
    }

    static void forgetHeard(Entry &e) { e.heard = e.heardNear = e.talking = e.catchUp = false; }

    // An error from the destination is a sign of life in itself.
    static void answered(Entry &e, uint32_t nowMs)
    {
        e.heard = true;
        e.heardMs = nowMs;
    }

    // The destination confirmed the message in `slot`, so what else we hold for it can follow right away.
    void startCatchUp(int slot, uint32_t nowMs)
    {
        for (int i = 0; i < CAPACITY; i++) {
            Entry &e = entries[i];
            if (i == slot || e.dest != entries[slot].dest || e.phoneAck == PhoneAck::Delivered)
                continue;
            if (e.state == State::HandedOff && nowMs - e.changedMs >= OVERTAKEN_MS && e.rounds < MAX_ROUNDS &&
                e.handoffs < MAX_HANDOFFS)
                e.state = State::Waiting;
            if (e.state != State::Waiting)
                continue;
            e.catchUp = e.heard = true;
            e.heardMs = nowMs;
        }
    }

    static bool isOlder(const Entry &a, const Entry &b) { return static_cast<int32_t>(a.order - b.order) < 0; }

    bool isBehindAnother(int slot) const
    {
        const Entry &e = entries[slot];
        for (const auto &o : entries)
            if ((o.state == State::Waiting || o.state == State::InFlight) && o.dest == e.dest && isOlder(o, e))
                return true;
        return false;
    }

    // Returns false when the message has no rounds left; its slot is then free.
    bool attemptFailed(int slot, uint32_t nowMs)
    {
        Entry &e = entries[slot];
        if (e.rounds < MAX_ROUNDS) {
            e.state = State::Waiting;
            e.changedMs = nowMs;
            for (auto &o : entries)
                if (o.dest == e.dest)
                    o.catchUp = false; // the link is gone again
            return true;
        }
        // The messages queued behind it start over: they need a new sign of life too.
        const uint32_t dest = e.dest;
        e = Entry();
        for (auto &o : entries) {
            if (o.state == State::Waiting && o.dest == dest) {
                forgetHeard(o);
                o.changedMs = nowMs;
            }
        }
        return false;
    }

    // Lower goes first when the outbox is full: a relay already has it, it is waiting, it is on the air.
    static int evictRank(const Entry &e)
    {
        if (e.phoneAck == PhoneAck::Delivered)
            return 3;
        return e.state == State::HandedOff ? 0 : (e.state == State::Waiting ? 1 : 2);
    }

    int add(uint32_t dest, uint32_t packetId, uint32_t nowMs, State state, bool *evicted)
    {
        *evicted = false;
        int slot = -1;
        for (int i = 0; i < CAPACITY && slot < 0; i++)
            if (entries[i].state != State::Free && entries[i].origId == packetId)
                slot = i; // the same message again: replace it
        for (int i = 0; i < CAPACITY && slot < 0; i++)
            if (entries[i].state == State::Free)
                slot = i;
        if (slot < 0) {
            slot = 0;
            for (int i = 1; i < CAPACITY; i++) {
                const int a = evictRank(entries[i]), b = evictRank(entries[slot]);
                if (a < b || (a == b && isOlder(entries[i], entries[slot])))
                    slot = i;
            }
            *evicted = true;
        }
        Entry &e = entries[slot];
        e = Entry();
        e.state = state;
        e.dest = dest;
        e.origId = packetId;
        e.liveId = packetId;
        e.order = nextOrder++;
        e.storedMs = nowMs;
        e.changedMs = nowMs;
        return slot;
    }

    Entry entries[CAPACITY];
    uint32_t nextOrder = 0;
    uint32_t lastSendMs = 0;
    bool sentOnce = false;
};

} // namespace meshboost
