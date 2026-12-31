// One bounded offline installation pass. The caller must own the entire queue until apply returns.
#pragma once

namespace verification_batch {
enum class Result { Individual, Applied, Stop };
struct Entry {
    void* target;
    void* observer;
    void** original;
};

template <class Operations>
Result install(const Entry* entries, int count, Operations& ops) {
    if (count < 2) return Result::Individual;
    for (int i = 0; i < count; ++i) {
        const Entry& e = entries[i];
        if (!e.target || !e.observer || !e.original || *e.original) return Result::Individual;
        for (int j = 0; j < i; ++j)
            if (entries[j].target == e.target || entries[j].original == e.original) return Result::Individual;
    }
    int created = 0;
    const auto rollback = [&] {
        while (created > 0) {
            const auto& e = entries[--created];
            if (!ops.remove(e.target)) return Result::Stop;
            *e.original = nullptr;
        }
        return Result::Individual;
    };
    for (int i = 0; i < count; ++i) {
        if (!ops.create(entries[i])) return rollback();
        ++created;
    }
    for (int i = 0; i < count; ++i)
        if (!ops.queue(entries[i].target)) return rollback();
    // A failed apply may already have enabled some entries. Never retry those individually.
    return ops.apply() ? Result::Applied : Result::Stop;
}
}  // namespace verification_batch
