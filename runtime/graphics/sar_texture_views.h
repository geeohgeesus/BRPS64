#pragma once

#include <cstdint>
#include <cstring>
#include <cstdlib>
#include <limits>
#include <map>
#include <mutex>
#include <type_traits>
#include <vector>

// Guest texture views are copied by value and have no finalizer. Only eight
// bytes are available in every guest ABI. Store an index to immutable state
// there, so resetting a view or modifying a copy cannot strand an allocation.
template <class State>
class SarTextureViews {
    static_assert(std::is_trivially_copyable<State>::value &&
                  std::has_unique_object_representations<State>::value,
                  "Texture view keys must have no padding or alternate value representations.");

    static constexpr std::uint64_t tag = UINT64_C(0x5456573100000000);

    struct Less {
        bool operator()(const State& a, const State& b) const {
            return std::memcmp(&a, &b, sizeof(State)) < 0;
        }
    };

    std::mutex mutex_;
    std::map<State, std::uint32_t, Less> states_;
    // Map keys keep their addresses across insertions. Index zero is the default.
    std::vector<const State*> by_index_;
    State defaults_{};
    std::uint64_t resets_ = 0;

    const State* lookup(const void* guest) const {
        std::uint64_t token;
        std::memcpy(&token, guest, sizeof(token));
        if ((token >> 32) != (tag >> 32)) return nullptr;
        const auto index = static_cast<std::uint32_t>(token);
        if (index == 0) return &defaults_;
        return index <= by_index_.size() ? by_index_[index - 1] : nullptr;
    }

    std::uint64_t token_for(const State& state) {
        if (std::memcmp(&state, &defaults_, sizeof(State)) == 0) return tag;
        auto where = states_.lower_bound(state);
        if (where != states_.end() && !Less{}(state, where->first)) return tag | where->second;

        // Reserve before changing either index. A failed allocation leaves all
        // previously issued tokens valid.
        if (by_index_.size() == by_index_.capacity()) {
            const auto limit = std::numeric_limits<std::uint32_t>::max();
            if (by_index_.size() == limit) std::abort();
            const auto next = by_index_.empty() ? 8 : by_index_.size() * 2;
            by_index_.reserve(next > limit ? limit : next);
        }
        const auto index = static_cast<std::uint32_t>(by_index_.size() + 1);
        auto inserted = states_.emplace_hint(where, state, index);
        by_index_.push_back(&inserted->first);
        return tag | index;
    }

public:
    std::uint64_t reset(void* guest) {
        std::lock_guard<std::mutex> lock(mutex_);
        std::memcpy(guest, &tag, sizeof(tag));
        return ++resets_;
    }

    template <class Edit>
    void update(void* guest, Edit edit) {
        std::lock_guard<std::mutex> lock(mutex_);
        const State* previous = lookup(guest);
        State next = previous ? *previous : defaults_;
        edit(next);
        const auto token = token_for(next);
        std::memcpy(guest, &token, sizeof(token));
    }

    bool read(const void* guest, State& out) {
        if (!guest) return false;
        std::lock_guard<std::mutex> lock(mutex_);
        const State* state = lookup(guest);
        if (!state) return false;
        out = *state;
        return true;
    }

    std::size_t size() {
        std::lock_guard<std::mutex> lock(mutex_);
        return 1 + by_index_.size();
    }
};
