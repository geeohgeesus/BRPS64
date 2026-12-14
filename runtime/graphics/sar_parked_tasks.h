#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <unordered_map>

namespace sar_tasks {
using Frame = std::array<uint64_t, 20>;
enum class Match { missing, resumed, recovered, ambiguous };

template<typename T>
class Parked {
    struct Task {
        uint64_t slot, stack;
        Frame frame;
        bool displaced = false;
    };
    // A host continuation owns its suspended call stack. A guest slot may be
    // copied or reused before that continuation is resumed.
    std::unordered_map<T*, Task> tasks;
    std::unordered_map<uint64_t, T*> latest;

    void forget_publisher(uint64_t slot, T* context) {
        auto writer = latest.find(slot);
        if (writer != latest.end() && writer->second == context) latest.erase(writer);
    }

    // Prefer the whole saved frame. A guest may also edit callee-saved
    // registers in place; that fallback needs a unique slot, SP and return PC.
    static unsigned rank(const Task& task, uint64_t slot, uint64_t stack, const Frame& frame) {
        const bool same_slot = task.slot == slot;
        const bool same_stack = task.stack == stack;
        if (task.frame == frame) {
            if (same_slot && same_stack) return 5;
            if (same_slot) return 4;
            if (same_stack) return 3;
            return 2;
        }
        return same_slot && same_stack && task.frame[1] == frame[1] ? 1 : 0;
    }

public:
    struct Result { T* task; Match match; };

    void save(uint64_t slot, uint64_t stack, const Frame& frame, T* context) {
        auto [record, inserted] = tasks.try_emplace(context, Task{slot, stack, frame});
        if (!inserted) {
            forget_publisher(record->second.slot, context);
            record->second = {slot, stack, frame};
        }
        auto [writer, first] = latest.try_emplace(slot, context);
        if (!first) {
            tasks.find(writer->second)->second.displaced = true;
            writer->second = context;
        }
    }

    Result take(uint64_t slot, uint64_t stack, const Frame& frame) {
        auto writer = latest.find(slot);
        auto direct = writer == latest.end() ? tasks.end() : tasks.find(writer->second);
        if (direct != tasks.end() && direct->second.stack == stack && direct->second.frame == frame) {
            T* context = direct->first;
            latest.erase(writer);
            tasks.erase(direct);
            return {context, Match::resumed};
        }

        auto best = tasks.end();
        unsigned best_rank = 0;
        bool tied = false;
        for (auto it = tasks.begin(); it != tasks.end(); ++it) {
            unsigned score = rank(it->second, slot, stack, frame);
            if (score > best_rank) {
                best = it;
                best_rank = score;
                tied = false;
            } else if (score && score == best_rank) {
                tied = true;
            }
        }
        if (tied) return {nullptr, Match::ambiguous};
        if (best == tasks.end()) return {nullptr, Match::missing};

        // Track cases in which the slot-only lookup would lose this task or
        // resume a different one with the same SP and return PC.
        const bool recovered = best->second.displaced ||
            (direct != tasks.end() && direct != best && direct->second.stack == stack &&
             direct->second.frame[1] == frame[1]);
        T* context = best->first;
        forget_publisher(best->second.slot, context);
        tasks.erase(best);
        return {context, recovered ? Match::recovered : Match::resumed};
    }
    std::size_t size() const { return tasks.size(); }
};

// Match the guest scheduler's store-before-load order, including aliased slots.
inline uint64_t publish_stack(uint64_t* from, const uint64_t* to, uint64_t stack) {
    *from = stack;
    return *to;
}
}
