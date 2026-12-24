#pragma once
#include <cstdint>
#include <filesystem>
#include <vector>

#include "cpu/ppc_context.h"

// The recompiled code's tables: a function for each code word, the host side of each import, and guest addresses for
// host functions the guest calls through a pointer.
namespace dispatch {

bool Load(const std::filesystem::path& dll);  // the game code DLL
void Init();  // after the kernel and XAM exports registered
uint32_t EntryPoint();
bool InCode(uint32_t va);
PPCFunc* Find(uint32_t guest);
PPCFunc* Body(uint32_t index);  // a recompiled body by its place in the DLL's PPCBodies
const PPCResumePoint* ResumePoint(uint32_t at);  // null when no exception goes on there
uint32_t Symbol(uint32_t index);  // a config symbol's address by its place in the DLL's PPCSymbols
PPCFunc* const* Table();  // for PPCContext::table
PPCFunc* const* Imports();  // for PPCContext::imports
uint32_t HostThunk(PPCFunc* fn);

// a DLL of the title's own, recompiled into a host DLL that stays loaded from its first use on
struct Module {
    uint32_t entry = 0;
    uint32_t lo = 0;
    uint32_t hi = 0;
    std::vector<PPCFunc*> table;  // one slot per code word
    bool Has(uint32_t va) const { return va >= lo && va < hi; }
};
const Module* LoadModule(const std::filesystem::path& dll);  // null when it is missing or not one
bool Activate(const Module& module);  // its functions are found from now on
void Deactivate(const Module& module);

// [xex] releases: the loaded image's XDK layout values by key, which image_symbols.h's XDK_ names read
constexpr uint32_t kMaxLayoutKeys = 256;
extern uint32_t g_layout[kMaxLayoutKeys];
inline const uint32_t& Layout(uint32_t index) { return g_layout[index]; }

}  // namespace dispatch
