#pragma once
#include <cstdint>
namespace fog_ticket {
struct Proof {
    const void* list = nullptr;
    uint64_t frame = 0, gen = 0, heap = 0;
    uint32_t born = 0;
    bool complete = false;
    // Only call with an earlier list in this batch or one already forwarded to the queue.
    bool precedes(const void* reader, const void* queue, const void* previous, const void* previousQueue,
                  uint64_t previousFrame, uint64_t previousGen) const {
        return complete && reader && list && list != reader && previous == list && queue && previousQueue == queue &&
               frame && previousFrame == frame && gen && previousGen == gen;
    }
};
struct Slot {
    uint64_t frame = 0, heap = 0;
    uint32_t born = 0, index = 0;
    bool sealed = false;
    bool eligible(const Proof& p, uint64_t now, bool direct, bool ordered, bool reader, bool fresh) const {
        return frame && frame == now && frame == p.frame && p.complete && p.list && p.gen && heap && heap == p.heap &&
               born && born == p.born && direct && ordered && reader && fresh && (index == 393693 || index == 393695);
    }
    bool seal(bool valid) {
        if (sealed) return false;
        sealed = true;
        return valid;
    }
};
// Each lane owns three CBVs. A recording keeps its lane even after execution because a closed list can replay.
enum class Copy { Original, Enable, Replay, Unowned };
struct Lane {
    const void* list = nullptr;
    uint64_t generation = 0, until = 0;
    Slot ticket;
    bool reusable(uint64_t completed) const {
        return !list && completed != UINT64_MAX && until != UINT64_MAX && until <= completed;
    }
    bool matches(const void* l, uint64_t gen) const { return l && l == list && gen && gen == generation; }
    void reset(const void* l, uint64_t gen) {
        if (matches(l, gen)) list = nullptr;
    }
    // A replay must explicitly disable both the gate and the private index.
    Copy prepare(const void* l, uint64_t gen, bool qualified) {
        if (!matches(l, gen)) return Copy::Unowned;
        if (ticket.sealed) return Copy::Replay;
        return ticket.seal(qualified) ? Copy::Enable : Copy::Original;
    }
};
template <unsigned N>
unsigned acquire(Lane (&lanes)[N], uint64_t completed, const void* list, uint64_t generation, Slot ticket) {
    if (list && generation && !ticket.sealed && ticket.frame)
        for (unsigned i = 0; i < N; ++i)
            if (lanes[i].reusable(completed)) {
                lanes[i] = {list, generation, 0, ticket};
                return i;
            }
    return UINT32_MAX;
}
// A failed ahead-patch fence cannot undo commands already sent to ExecuteCommandLists.
inline uint32_t take_prefix(uint32_t& start, uint32_t upTo) {
    const uint32_t taken = upTo - start;
    start = upTo;
    return taken;
}
inline bool private_barrier(uint32_t i, uint32_t beforeWriter) {
    return beforeWriter != UINT32_MAX && (i == beforeWriter || i == beforeWriter + 2);
}
inline bool owner_allows(const void* owner, const void* queue, bool direct, bool first, bool unique, bool fresh) {
    return queue && (!owner || owner == queue) && direct && first && unique && fresh;
}
inline bool readable(uint64_t until, uint64_t completed, bool replay) {
    return !replay && until && completed != UINT64_MAX && completed >= until;
}
inline void private_sky(uint32_t (&rows)[16], uint32_t left) {
    // An unrelated native sky pair can be invalidated independently of the volume.
    for (unsigned i = 0; i < 16; ++i) rows[i] = (i & 4) ? UINT32_MAX : 0;
    rows[1] = left;
}
}  // namespace fog_ticket
