#pragma once

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <pthread.h>
#include <string>
#include <vector>

namespace barrel_setup {

inline unsigned compiler_workers(unsigned cpus, uint64_t direct_headroom) {
    constexpr uint64_t reserve = 1536ull << 20;
    constexpr uint64_t per_job = 512ull << 20;
    const uint64_t by_memory = direct_headroom > reserve ? (direct_headroom - reserve) / per_job : 0;
    const unsigned by_cpu = cpus > 1 ? cpus - 1 : 1;
    return std::max(1u, std::min({12u, by_cpu, static_cast<unsigned>(std::min<uint64_t>(12, by_memory))}));
}

struct CompiledUnit {
    std::string path;
    size_t bytes = 0;
};

class CompileStream {
public:
    using Compiler = int (*)(size_t, const std::string &, const char *, size_t, size_t &, void *);
    using Tick = bool (*)(size_t, size_t, void *);
    CompileStream() = default;
    CompileStream(const CompileStream &) = delete;
    CompileStream &operator=(const CompileStream &) = delete;
    ~CompileStream() { stop(); }

    unsigned start(unsigned requested, Compiler compiler, void *ctx) {
        compile_ = compiler;
        context_ = ctx;
        requested = std::max(1u, std::min(12u, requested));
        pthread_attr_t attributes;
        if (pthread_attr_init(&attributes) != 0) return 0;
        if (pthread_attr_setstacksize(&attributes, 16u << 20) == 0) {
            for (unsigned i = 0; i < requested; ++i) {
                pthread_t thread;
                if (pthread_create(&thread, &attributes, thread_entry, this) != 0) break;
                threads_.push_back(thread);
            }
        }
        pthread_attr_destroy(&attributes);
        {
            std::lock_guard<std::mutex> guard(lock_);
            slots_ = std::max(1u, static_cast<unsigned>(threads_.size()));
        }
        return static_cast<unsigned>(threads_.size());
    }

    // The producer alone adds results. Workers only complete existing slots.
    size_t done() {
        std::lock_guard<std::mutex> guard(lock_);
        return threads_.empty() ? results_.size() : finished_;
    }
    size_t next_slot() {
        std::lock_guard<std::mutex> guard(lock_);
        return results_.size();
    }

    int reuse(const std::string &path, size_t bytes) {
        std::lock_guard<std::mutex> guard(lock_);
        if (failure_) return failure_;
        results_.push_back({path+".o", bytes});
        ++finished_;
        return 0;
    }

    int submit(const std::string &path, const char *data, size_t size, Tick tick) {
        if (!size || size > (192u << 20)) return -2;
        if (threads_.empty()) {
            size_t bytes = 0;
            if (!tick(results_.size(), results_.size()+1, context_)) return -1;
            int rc = compile_(results_.size(), path, data, size, bytes, context_);
            if (!rc) results_.push_back({path+".o", bytes});
            return rc;
        }
        std::unique_lock<std::mutex> guard(lock_);
        while (!failure_ && (pending_.size() >= 2 * slots_ ||
               (!pending_.empty() && pending_bytes_ + size > (16u << 20)))) {
            if (!poll(guard, tick, size)) return failure_;
        }
        if (failure_) return failure_;
        const size_t index = results_.size();
        results_.push_back({path+".o", 0});
        pending_.push_back({index, path, std::string(data, size), weight(size)});
        pending_bytes_ += size;
        changed_.notify_all();
        return 0;
    }

    int finish(Tick tick) {
        if (threads_.empty()) return tick(results_.size(), results_.size(), context_) ? 0 : -1;
        std::unique_lock<std::mutex> guard(lock_);
        closing_ = true;
        changed_.notify_all();
        while (!failure_ && finished_ != results_.size())
            if (!poll(guard, tick)) break;
        guard.unlock();
        join();
        return failure_ ? failure_ : (tick(finished_, results_.size(), context_) ? 0 : -1);
    }
    const std::vector<CompiledUnit> &results() const { return results_; }

    void stop() {
        {
            std::lock_guard<std::mutex> guard(lock_);
            closing_ = true;
            if (!threads_.empty() && !failure_) failure_ = -1;
            pending_.clear();
            changed_.notify_all();
        }
        join();
    }

private:
    struct Work { size_t index; std::string path, source; unsigned weight; };
    unsigned weight(size_t length) const {
        // Slots reserve 512 MiB each. Scale the reservation without turning a
        // single medium-large unit into a barrier on a 12-worker console.
        if (length > (16u << 20)) return slots_;
        if (length > (8u << 20)) return std::min(slots_, 8u);
        if (length > (4u << 20)) return std::min(slots_, 4u);
        return std::min(slots_, length > (1u << 20) ? 2u : 1u);
    }
    bool poll(std::unique_lock<std::mutex> &guard, Tick tick, size_t incoming = 0) {
        const size_t finished = finished_, total = results_.size();
        guard.unlock();
        const bool keep = tick(finished,total,context_);
        guard.lock();
        if (!keep) {
            if (!failure_) failure_ = -1;
            changed_.notify_all();
            return false;
        }
        // Workers can finish while the producer is drawing the loading UI.
        // Recheck the condition here so a missed wakeup cannot stall the queue.
        changed_.wait_for(guard, std::chrono::milliseconds(75), [&] {
            if (failure_) return true;
            if (!incoming) return finished_ != finished;
            return pending_.size() < 2 * slots_ &&
                   (pending_.empty() || pending_bytes_ + incoming <= (16u << 20));
        });
        return !failure_;
    }
    static void *thread_entry(void *self) {
        static_cast<CompileStream *>(self)->run();
        return nullptr;
    }
    void run() {
        std::unique_lock<std::mutex> guard(lock_);
        for (;;) {
            size_t take = 0;
            changed_.wait(guard, [&] {
                if (failure_ || (closing_ && pending_.empty())) return true;
                // Bound overtaking so the next heavy job cannot starve.
                size_t scan = bypass_ < slots_ ? pending_.size() : std::min<size_t>(1, pending_.size());
                for (take = 0; take < scan; ++take)
                    if (active_weight_ + pending_[take].weight <= slots_) return true;
                return false;
            });
            if (failure_ || pending_.empty()) return;
            Work job = std::move(pending_[take]);
            pending_.erase(pending_.begin() + take);
            bypass_ = take ? bypass_ + 1 : 0;
            pending_bytes_ -= job.source.size();
            active_weight_ += job.weight;
            changed_.notify_all();
            guard.unlock();
            size_t bytes = 0;
            int status = compile_(job.index,job.path,job.source.data(),job.source.size(),bytes,context_);
            guard.lock();
            active_weight_ -= job.weight;
            if (status) {
                if (!failure_) failure_ = status;
            } else {
                results_[job.index].bytes = bytes;
                ++finished_;
            }
            changed_.notify_all();
        }
    }
    void join() {
        for (pthread_t thread : threads_) pthread_join(thread, nullptr);
        threads_.clear();
    }
    Compiler compile_ = nullptr;
    void *context_ = nullptr;
    std::vector<pthread_t> threads_;
    std::vector<CompiledUnit> results_;
    std::deque<Work> pending_;
    std::mutex lock_;
    std::condition_variable changed_;
    size_t pending_bytes_ = 0, finished_ = 0;
    unsigned slots_ = 1, active_weight_ = 0, bypass_ = 0;
    int failure_ = 0;
    bool closing_ = false;
};
}
