// XAPI's fibers. SwitchToFiber returns on another guest stack, which recompiled code can't do by itself: each guest
// fiber runs on a host fiber with its own registers. The title's code makes and frees the guest side.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <mutex>
#include <utility>
#include <vector>

#include "xdk/hle.h"

#if HAS_SwitchToFiber
namespace {

using namespace kernel;

// the guest's fiber object, all zero when made but for its stack, r1, r31 and where it starts
constexpr uint32_t kFiberStackTop = 0x4;
constexpr uint32_t kFiberStackLimit = 0xC;
constexpr uint32_t kFiberStart = 0x1C;
constexpr uint32_t kFiberR1 = 0x30;
constexpr uint32_t kFiberHost = 0x98;  // its host fiber's place in g_hosts, where r14 was: the host keeps the registers
constexpr uint32_t kFiberR31 = 0x120;

constexpr uint32_t kKthreadFiber = 0x164;  // the thread's current fiber

// host frames take up to 8 times their guest frame, and the runtime needs room below them
constexpr size_t kHostPerGuest = 8;
constexpr size_t kHostCalls = 1u << 20;

uint32_t CurrentFiber() { return R32(Current()->kthread + kKthreadFiber); }

// the title never holds the pointers: one it could overwrite would run any code on the PC
std::mutex g_hosts_lock;
std::vector<void*> g_hosts{nullptr};

void* HostOf(uint32_t fiber) {
    std::lock_guard lock(g_hosts_lock);
    uint64_t at = R64(fiber + kFiberHost);
    return at < g_hosts.size() ? g_hosts[at] : nullptr;
}

void SetHost(uint32_t fiber, void* host) {
    std::lock_guard lock(g_hosts_lock);
    W64(fiber + kFiberHost, g_hosts.size());
    g_hosts.push_back(host);
}

// its host fiber, which nothing finds any more
void* TakeHost(uint32_t fiber) {
    std::lock_guard lock(g_hosts_lock);
    uint64_t at = R64(fiber + kFiberHost);
    return at < g_hosts.size() ? std::exchange(g_hosts[at], nullptr) : nullptr;
}

// the calling thread's host fiber, made from the thread on its first switch
void* ThisHostFiber() {
    if (IsThreadAFiber()) return GetCurrentFiber();
    return ConvertThreadToFiberEx(nullptr, FIBER_FLAG_FLOAT_SWITCH);
}

void WINAPI RunFiber(void* p) {
    uint32_t fiber = uint32_t(reinterpret_cast<uintptr_t>(p));
    PPCContext ctx;
    InitContext(*Current(), ctx, uint32_t(R64(fiber + kFiberR1)));
    ctx.r[31] = R64(fiber + kFiberR31);
    ppc_icall(ctx, g_base, R32(fiber + kFiberStart));  // never returns
}

// committed whole, as the game code has no stack probes
void* NewHostFiber(uint32_t fiber) {
    size_t guest = R32(fiber + kFiberStackTop) - R32(fiber + kFiberStackLimit);
    size_t stack = kHostCalls + guest * kHostPerGuest;
    return CreateFiberEx(stack, stack, FIBER_FLAG_FLOAT_SWITCH, RunFiber, reinterpret_cast<void*>(uintptr_t(fiber)));
}

}  // namespace

// (fiber)
PPC_FUNC(GUEST(SwitchToFiber)) {
    uint32_t from = CurrentFiber();
    uint32_t to = uint32_t(ctx.r[3]);
    if (to == from) return;
    if (HostOf(from) != ThisHostFiber()) SetHost(from, ThisHostFiber());
    if (!HostOf(to)) SetHost(to, NewHostFiber(to));
    if (!HostOf(from) || !HostOf(to)) ppc_trap(ctx, to, "no host fiber for a guest fiber");
    W32(Current()->kthread + kKthreadFiber, to);
    ::SwitchToFiber(HostOf(to));
    // switched back to, by this thread or another
    ctx.r[13] = Current()->pcr;
    Current()->ctx = &ctx;
    ppc_fpscr_changed(ctx);
}

#if HAS_DeleteFiber
PPC_EXTERN_FUNC(GUEST_ORIG(DeleteFiber));

// (fiber): the current one ends its thread, whose host fiber goes with it
PPC_FUNC(GUEST(DeleteFiber)) {
    uint32_t fiber = uint32_t(ctx.r[3]);
    void* host = TakeHost(fiber);
    if (host && fiber != CurrentFiber()) ::DeleteFiber(host);
    GUEST_ORIG(DeleteFiber)(ctx, base);
}
#endif
#endif
