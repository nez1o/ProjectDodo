// The mods' hooks on the game's functions (mods.h). A mod may be loaded while the game runs: a new map takes the place of
// one that threads may read, which is kept.
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <unordered_map>

#include <nx/runtime.h>

#include "mods.h"
#include "platform.h"

namespace nx {

namespace {
struct Detour {
    DetourFn fn;
    Fn original;
    int slot;
    DetourFn under = nullptr;  // this program's own, which a mod's hook runs as its original (call_under_detour)
    int under_slot = 0;
};
using Detours = std::unordered_map<uint64_t, Detour>;
std::atomic<const Detours*> g_detours{new Detours};
thread_local uint64_t t_past_detour = 0;  // the function call_past_detour is calling
}  // namespace

bool set_detour(uint64_t address, DetourFn fn, int slot) {
    const LoadedModule* lm = module_at(address);
    if (!lm) return false;

    const ModuleInfo* mi = lm->info;
    const uint64_t off = address - lm->base;
    const FuncEntry* end = mi->funcs + mi->func_count;
    const FuncEntry* f = std::lower_bound(mi->funcs, end, off, [](const FuncEntry& e, uint64_t o) { return e.offset < o; });
    if (f == end || f->offset != off) return false;

    auto* all = new Detours(*g_detours.load());
    Detour d{fn, f->fn, slot};
    if (const auto was = all->find(address); was != all->end()) {
        // The same one again (a mod loaded again) keeps what was under it; another goes over the one there
        const bool same = was->second.fn == fn;
        d.under = same ? was->second.under : was->second.fn;
        d.under_slot = same ? was->second.under_slot : was->second.slot;
    }
    (*all)[address] = d;
    g_detours.store(all, std::memory_order_release);
    mi->hooked[f - mi->funcs] = 1;
    return true;
}

void call_past_detour(CPU& c, uint64_t address, Fn fn) {
    t_past_detour = address;
    fn(c);
}

void call_under_detour(CPU& c, uint64_t address, Fn fn) {
    const Detours& all = *g_detours.load(std::memory_order_acquire);
    const auto d = all.find(address);
    if (d != all.end() && d->second.under) d->second.under(c, address, fn, d->second.under_slot);
    else call_past_detour(c, address, fn);
}

}  // namespace nx

// Called by the generated code at the start of a function with its hooked flag on: true when the detour ran instead.
NX_GAME_API bool nx_detour(nx::CPU& c, uint64_t pc) {
    if (nx::t_past_detour == pc) {
        nx::t_past_detour = 0;
        return false;
    }
    const nx::Detours& all = *nx::g_detours.load(std::memory_order_acquire);
    const auto d = all.find(pc);
    if (d == all.end()) return false;  // its flag was seen before it was
    d->second.fn(c, pc, d->second.original, d->second.slot);
    return true;
}
