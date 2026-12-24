#pragma once
#include "cpu/ppc_context.h"

// Ends the host frames of every call made since and enters the function again at point, with the registers regs and
// its host caller as before. nth picks its frame when it runs more than once, 1 the outermost.
[[noreturn]] void ppc_enter_again(PPCContext& ctx, const PPCContext& regs, const PPCResumePoint& point, int nth);
