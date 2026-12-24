#pragma once
#include <stddef.h>
#include <stdint.h>

namespace meshboost
{

// Fixed-size FIFO of owned pointers. Pushing onto a full ring evicts the oldest item and hands it back.
template <typename T, uint8_t N> class FanoutRing
{
  public:
    // Returns the evicted item (for the caller to release), or nullptr.
    T *push(T *item)
    {
        T *evicted = nullptr;
        if (count == N) {
            evicted = items[head];
            items[head] = nullptr;
            head = static_cast<uint8_t>((head + 1) % N);
            count--;
        }
        items[(head + count) % N] = item;
        count++;
        return evicted;
    }

    T *pop()
    {
        if (!count)
            return nullptr;
        T *item = items[head];
        items[head] = nullptr;
        head = static_cast<uint8_t>((head + 1) % N);
        count--;
        return item;
    }

    uint8_t size() const { return count; }

  private:
    T *items[N] = {};
    uint8_t head = 0;
    uint8_t count = 0;
};

// With one app connected, it takes every packet from the shared queue, so nothing is left there for an app that has
// only stepped away (a phone out of Bluetooth range). The backlog keeps copies for it, per way of connecting, until
// it is back. Only for ways an app has connected before: otherwise the copies would wait for nobody.
template <typename T, uint8_t KINDS, uint8_t DEPTH> class AwayBacklog
{
  public:
    // An app connected this way is reading packets.
    void noteReading(uint8_t kind) { seen[kind] = true; }

    bool wants(uint8_t kind, bool anyReadingNow) const { return seen[kind] && !anyReadingNow; }

    // Takes ownership of `item`. Returns the item it pushed out (for the caller to release), or nullptr.
    T *keep(uint8_t kind, T *item) { return rings[kind].push(item); }

    // The oldest item kept for this kind, or nullptr. The caller owns it.
    T *take(uint8_t kind) { return rings[kind].pop(); }

  private:
    FanoutRing<T, DEPTH> rings[KINDS];
    bool seen[KINDS] = {};
};

// The firmware has one shared queue of FromRadio packets for all API clients, so with the phone app on
// Bluetooth and a computer on USB connected at once, each packet reaches whichever client polls first.
// The hub keeps, per client, copies of what the other clients took, so every client sees all traffic.
// Clients are opaque pointers; the caller supplies how to copy and release items.
template <typename T, uint8_t MAX_CLIENTS, uint8_t DEPTH> class FanoutHub
{
  public:
    // `source` just took `item` from the shared queue. Queue a copy for each of the `numTargets` clients in
    // `targets` other than `source`. Returns how many copies were queued.
    template <typename CopyFn, typename ReleaseFn>
    int share(const void *source, const T &item, const void *const *targets, size_t numTargets, CopyFn copy, ReleaseFn release)
    {
        int queued = 0;
        for (size_t i = 0; i < numTargets; i++) {
            const void *client = targets[i];
            if (!client || client == source)
                continue;
            Slot *slot = findOrAlloc(client);
            if (!slot)
                continue;
            T *dup = copy(item);
            if (!dup)
                continue;
            if (T *evicted = slot->ring.push(dup))
                release(evicted);
            queued++;
        }
        return queued;
    }

    // The next copy queued for `client`, or nullptr. The caller owns it.
    T *take(const void *client)
    {
        Slot *slot = find(client);
        if (!slot)
            return nullptr;
        T *item = slot->ring.pop();
        if (!slot->ring.size())
            slot->who = nullptr; // free the slot for another client
        return item;
    }

    // Forget `client` (it disconnected), releasing everything still queued for it.
    template <typename ReleaseFn> void drop(const void *client, ReleaseFn release)
    {
        Slot *slot = find(client);
        if (!slot)
            return;
        while (T *item = slot->ring.pop())
            release(item);
        slot->who = nullptr;
    }

    size_t queued(const void *client) const
    {
        for (const Slot &s : slots)
            if (s.who == client)
                return s.ring.size();
        return 0;
    }

  private:
    struct Slot {
        const void *who = nullptr;
        FanoutRing<T, DEPTH> ring;
    };

    Slot *find(const void *client)
    {
        for (Slot &s : slots)
            if (s.who == client)
                return &s;
        return nullptr;
    }

    Slot *findOrAlloc(const void *client)
    {
        if (Slot *s = find(client))
            return s;
        for (Slot &s : slots) {
            if (!s.who) {
                s.who = client;
                return &s;
            }
        }
        return nullptr;
    }

    Slot slots[MAX_CLIENTS];
};

} // namespace meshboost
