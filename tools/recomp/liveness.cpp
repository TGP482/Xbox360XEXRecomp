#include "codegen.h"

// Registers nobody reads again are not stored before a call or a return. Direct calls are followed exactly, so code
// that passes values in odd registers keeps working. A call through a pointer can only rely on the calling convention.

namespace {

RegSet Registers(std::initializer_list<std::pair<uint32_t, uint32_t>> gpr,
                 std::initializer_list<std::pair<uint32_t, uint32_t>> fpr,
                 std::initializer_list<std::pair<uint32_t, uint32_t>> vr) {
    RegSet s;
    for (auto [first, last] : gpr)
        for (uint32_t n = first; n <= last; n++) s.gpr.set(n);
    for (auto [first, last] : fpr)
        for (uint32_t n = first; n <= last; n++) s.fpr.set(n);
    for (auto [first, last] : vr)
        for (uint32_t n = first; n <= last; n++) s.vr.set(n);
    return s;
}

// callers get these back as they were
RegSet Preserved() {
    RegSet s = Registers({{1, 2}, {13, 31}}, {{14, 31}}, {{14, 31}, {64, 127}});
    for (uint32_t n = 2; n <= 4; n++) s.cr.set(n);
    return s;
}

RegSet Everything() {
    RegSet s;
    s.gpr.set();
    s.fpr.set();
    s.vr.set();
    s.cr.set();
    s.ctr = s.lr = s.ca = s.ov = s.so = true;
    return s;
}

// of those, the ones a call is not followed by loads of. Not r13, as a fiber can go on in another thread, nor v14 to
// v31, which XDK code uses without saving them
RegSet NotReloaded() {
    return Registers({{1, 2}, {14, 31}}, {{14, 31}}, {{64, 127}});
}

const RegSet kPreserved = Preserved();
const RegSet kNotReloaded = NotReloaded();
const RegSet kEverything = Everything();
const RegSet kArguments = Registers({{3, 10}}, {{1, 13}}, {{1, 13}});
const RegSet kResults = Registers({{3, 4}}, {{1, 1}}, {{1, 1}});

void Add(Needed& into, const Needed& from) {
    ::Add(into.sure, from.sure);
    ::Add(into.guess, from.guess);
    ::Add(into.through, from.through);
}

}  // namespace

bool CodeGen::Replaced(uint32_t target) const {
    return an_.cfg.trace.count(target) || an_.cfg.overridden.count(target);
}

// the instruction just emitted joins the step before it, unless that one ends in a call or a jump
void CodeGen::EndStep() {
    Step step = std::move(step_);
    step_ = {};
    if (!summarizing_) return;
    std::vector<Step>& steps = flows_[entry_].steps;
    auto open = [](const Step& s) {
        return s.call == Step::Call::None && !s.returns && !s.leaves && s.runs_on && s.jumps.empty() && s.tails.empty();
    };
    if (steps.empty() || !open(steps.back())) {
        steps.push_back(std::move(step));
        return;
    }
    Step& last = steps.back();
    Add(step.spoils, Without(last.spoils, step.wrote));
    Add(step.read = Without(step.read, last.wrote), last.read);
    Add(step.homed = Without(step.homed, last.wrote), last.homed);
    Add(step.wrote, last.wrote);
    last = std::move(step);
}

Needed CodeGen::AfterStep(Flow& flow, size_t k) {
    const Step& step = flow.steps[k];
    Needed after;
    if (step.leaves) after = {{}, kEverything, kEverything};
    if (step.runs_on && k + 1 < flow.steps.size()) Add(after, flow.steps[k + 1].in);
    for (uint32_t label : step.jumps) Add(after, flow.steps[flow.labels.at(label)].in);
    if (step.returns) after.through = kEverything;
    for (uint32_t t : step.tails) {
        auto to = flows_.find(t);
        bool known = to != flows_.end() && !Replaced(t);
        if (to != flows_.end()) Add(after, to->second.in);
        if (!known) {
            Add(after, Needed{{}, kArguments, kPreserved});
            after.sure.lr = true;  // it saves the return address, which exceptions unwind by
        }
        // it returns to this function's caller
        RegSet& results = known ? to->second.results : any_results_;
        RegSet before = results;
        Add(results, flow.results);
        needed_grew_ = needed_grew_ || !(before == results);
    }
    return after;
}

// a kept register saved before anything wrote it and loaded back later is as it was, any other write spoils it
void CodeGen::NoteKept(const ppc::Insn& i) {
    using ppc::Op;
    step_.spoils = Both(step_.wrote, kNotReloaded);
    // making a frame moves r1, every other write puts it back
    if (!to_context_ && i.op != Op::stwu && i.op != Op::stwux) step_.spoils.gpr.reset(1);
    bool stack = i.Ra() == 1 || i.Ra() == 12;  // the save helpers count from r12
    switch (i.op) {
        case Op::std:
            if (stack && !written_.gpr[i.Rt()]) saved_.gpr.set(i.Rt());
            break;
        case Op::stfd:
            if (stack && !written_.fpr[i.Rt()]) saved_.fpr.set(i.Rt());
            break;
        case Op::stvx:
            if (!written_.vr[i.Rt()]) saved_.vr.set(i.Rt());
            break;
        case Op::stvx128:
            if (!written_.vr[i.Vd128()]) saved_.vr.set(i.Vd128());
            break;
        case Op::ld:
        case Op::lfd:
            if (stack) step_.spoils = Without(step_.spoils, saved_);
            break;
        case Op::lvx:
        case Op::lvx128:
            step_.spoils = Without(step_.spoils, saved_);
            break;
        default:
            break;
    }
}

// flow is the caller's
Needed CodeGen::BeforeCall(const Flow& flow, const Step& step, const Needed& after) {
    if (step.call == Step::Call::Hook) return {kEverything, {}, after.through};
    RegSet used = after.sure;
    Add(used, Both(after.guess, kResults));
    Add(used, Both(after.through, flow.results));
    auto callee = flows_.find(step.callee);
    bool known = callee != flows_.end() && !Replaced(step.callee);
    // host functions keep to the calling convention
    if (known || !step.callee) {
        RegSet& results = known ? callee->second.results : any_results_;
        RegSet before = results;
        Add(results, used);
        needed_grew_ = needed_grew_ || !(before == results);
    }
    Needed need;
    if (callee != flows_.end()) need = callee->second.in;
    if (!known) {
        Add(need.guess, kArguments);
        Add(need.through, kPreserved);
    }
    // what the callee leaves alone on some way through it is still needed before the call
    Add(need.sure, Both(after.sure, need.through));
    Add(need.guess, Both(after.guess, need.through));
    need.through = Both(after.through, need.through);
    return need;
}

void CodeGen::FollowBack(Flow& flow) {
    for (bool changed = true; changed;) {
        changed = false;
        for (size_t k = flow.steps.size(); k-- > 0;) {
            Step& step = flow.steps[k];
            Needed after = AfterStep(flow, k);
            Needed in = after;
            if (step.call != Step::Call::None) {
                in = BeforeCall(flow, step, after);
                if (step.skips) Add(in, after);
            }
            in = {Without(in.sure, step.wrote), Without(in.guess, step.wrote), Without(in.through, step.wrote)};
            Add(in.sure, step.read);
            Add(in.guess, step.homed);
            if (in == step.in) continue;
            step.in = in;
            changed = true;
        }
    }
    if (flow.steps.empty() || flow.in == flow.steps[0].in) return;
    flow.in = flow.steps[0].in;
    needed_grew_ = true;
}

// a function's needs reach its callers and theirs reach it, until nothing grows
void CodeGen::FindNeeded(const std::vector<uint32_t>& funcs) {
    do {
        needed_grew_ = false;
        for (auto f = funcs.rbegin(); f != funcs.rend(); ++f)
            if (auto flow = flows_.find(*f); flow != flows_.end()) FollowBack(flow->second);
    } while (needed_grew_);
    for (auto& [entry, flow] : flows_) {
        RegSet results = Results(entry);
        for (size_t k = 0; k < flow.steps.size(); k++) {
            if (flow.steps[k].call == Step::Call::None) continue;
            Needed after = AfterStep(flow, k);
            RegSet& used = after_call_[flow.steps[k].at];
            used = after.sure;
            // an argument can be set before a call that leaves its register alone
            if (flows_.count(flow.steps[k].callee)) Add(used, after.guess);
            Add(used, Both(after.through, results));
        }
    }
    FindSpoiled();
    for (auto& [entry, flow] : flows_) flow.steps = {};
}

// the kept registers each function returns changed on some way through it, its callees' included
void CodeGen::FindSpoiled() {
    struct Use {
        uint32_t callee;
        RegSet open;  // not written again on some way from the call to the end
    };
    std::unordered_map<uint32_t, std::vector<Use>> uses;
    for (auto& [entry, flow] : flows_) {
        std::vector<RegSet> in(flow.steps.size());
        auto after = [&](size_t k) {
            const Step& step = flow.steps[k];
            RegSet open;
            if (step.returns || step.leaves || !step.tails.empty()) open = kNotReloaded;
            if (step.runs_on && k + 1 < in.size()) Add(open, in[k + 1]);
            for (uint32_t label : step.jumps) Add(open, in[flow.labels.at(label)]);
            return open;
        };
        for (bool changed = true; changed;) {
            changed = false;
            for (size_t k = in.size(); k-- > 0;) {
                RegSet open = Without(after(k), flow.steps[k].wrote);
                changed = changed || !(open == in[k]);
                in[k] = open;
            }
        }
        RegSet& spoiled = spoiled_[entry];
        for (size_t k = 0; k < in.size(); k++) {
            const Step& step = flow.steps[k];
            RegSet open = after(k);
            Add(spoiled, Both(open, step.spoils));
            if (step.call != Step::Call::None && step.callee) uses[entry].push_back({step.callee, open});
            for (uint32_t t : step.tails)
                if (t) uses[entry].push_back({t, kNotReloaded});
        }
    }
    for (bool changed = true; changed;) {
        changed = false;
        for (auto& [entry, calls] : uses) {
            RegSet& spoiled = spoiled_[entry];
            RegSet before = spoiled;
            for (const Use& u : calls)
                if (auto s = spoiled_.find(u.callee); s != spoiled_.end()) Add(spoiled, Both(u.open, s->second));
            changed = changed || !(before == spoiled);
        }
    }
}

// what a call hands back as it was; host functions and calls through a pointer keep to the calling convention
RegSet CodeGen::Kept(uint32_t callee) const {
    auto s = spoiled_.find(callee);
    if (s == spoiled_.end() || Replaced(callee)) return kNotReloaded;
    return Without(kNotReloaded, s->second);
}

bool CodeGen::KeepsAll(uint32_t callee) const { return Kept(callee) == kNotReloaded; }

// what a function leaves in the context when it returns
RegSet CodeGen::Results(uint32_t entry) const {
    auto flow = flows_.find(entry);
    if (summarizing_ || Replaced(entry) || flow == flows_.end()) return kEverything;
    RegSet s = kPreserved;
    Add(s, kResults);
    Add(s, any_results_);
    Add(s, flow->second.results);
    return s;
}

// what the context must hold for the call at this address, callee 0 for one not known
RegSet CodeGen::Arguments(uint32_t callee, uint32_t at) const {
    auto after = after_call_.find(at);
    if (summarizing_ || Replaced(callee) || after == after_call_.end()) return kEverything;
    RegSet s = kPreserved;
    Add(s, after->second);
    auto flow = flows_.find(callee);
    if (flow == flows_.end()) {
        Add(s, kArguments);
        s.lr = true;
        return s;
    }
    Add(s, flow->second.in.sure);
    Add(s, flow->second.in.guess);
    return s;
}

// the same for a jump to another function, which returns to this one's caller
RegSet CodeGen::TailArguments(uint32_t to) const {
    auto flow = flows_.find(to);
    if (Replaced(to) || flow == flows_.end()) return kEverything;
    RegSet s = Results(entry_);
    Add(s, flow->second.in.sure);
    Add(s, flow->second.in.guess);
    return s;
}
