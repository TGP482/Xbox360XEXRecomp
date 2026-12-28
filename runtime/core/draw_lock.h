#pragma once
// A recursive lock for what a title does thousands of times a frame. std::recursive_mutex unlocks with a locked
// instruction, which waits for every store the draw left in flight; here unlocking is a plain store.
#include <windows.h>

#include <atomic>
#include <cstdint>

class DrawLock {
public:
    void lock() {
        uint32_t self = GetCurrentThreadId();
        if (owner_.load(std::memory_order_relaxed) != self && !TryTake(self)) Wait(self);
        depth_++;
    }
    void unlock() {
        if (--depth_) return;
        owner_.store(0, std::memory_order_release);
        // no fence between the store and the load: a waiter's FlushProcessWriteBuffers does its work
        std::atomic_signal_fence(std::memory_order_seq_cst);
        if (waiters_.load(std::memory_order_relaxed)) owner_.notify_one();
    }

private:
    bool TryTake(uint32_t self) {
        uint32_t free = 0;
        return owner_.compare_exchange_strong(free, self, std::memory_order_acquire, std::memory_order_relaxed);
    }
    void Wait(uint32_t self) {
        for (uint32_t n = 0; n < 256; n++) {  // a few draws' time
            __builtin_ia32_pause();
            if (owner_.load(std::memory_order_relaxed) == 0 && TryTake(self)) return;
        }
        waiters_.fetch_add(1);
        FlushProcessWriteBuffers();
        while (!TryTake(self)) {
            if (uint32_t owner = owner_.load(std::memory_order_relaxed)) owner_.wait(owner, std::memory_order_relaxed);
        }
        waiters_.fetch_sub(1);
    }

    std::atomic<uint32_t> owner_{0};  // thread id, 0 free
    std::atomic<uint32_t> waiters_{0};
    uint32_t depth_ = 0;  // the owner's
};
