// Animal Crossing: New Horizons (01006F8002326000): what the shared runtime needs to know about the game.
// Made for update 3.0.3; the addresses below are its main's. The hooks run in main recompiled with games/acnh/hooks.txt,
// and what runs without a hook is applied only when main is 3.0.3's.
// The game draws through NVN; what we know about it is in docs/ACNH.md.
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <string>

#include <nx/game.h>
#include <nx/guest.h>
#include <nx/runtime.h>

#include "acnh_types.h"
#include "budget.h"
#include "modkit_libs.h"
#include "mods.h"

namespace nx {

void resource_sizes_install(const LoadedModule& main);  // resource_sizes.cpp
void play_report_wait_install(uint64_t main);  // play_report_wait.cpp
void font_swap_install(uint64_t main);         // font_swap.cpp
void audio_mute_install(uint64_t main);        // audio_mute.cpp
void smaa_install(uint64_t main);              // smaa.cpp
void online_install(uint64_t main);            // online.cpp
std::string config_get(const std::string& key, const std::string& fallback);  // runtime/src/config.h

const game::Info game::kInfo = {"acnh", "Animal Crossing: New Horizons", 0x01006F8002326000ull,
                                "io.github.acnhrecomp", "private/acnh",
                                0 /* main.npdm: no system resource */,
                                // guiTouchManager::update (main+31c3b60) moves every touch 15 up: the UI then hits
                                // what the mouse points at.
                                15};

namespace {

uint64_t main_base() {
    const LoadedModule* m = module_at(find_symbol("nnMain"));
    return m ? m->base : 0;
}

// 3.0.3's budget table when it is in place (read before widen_budgets changes it), else null.
const BudgetTable* budget_build() {
    static const BudgetTable* found = [] {
        const LoadedModule* m = module_at(find_symbol("nnMain"));
        if (!m) return static_cast<const BudgetTable*>(nullptr);
        const BudgetTable& b = kBudget303;
        if (b.offset + sizeof b.values > m->size) return static_cast<const BudgetTable*>(nullptr);
        bool same = std::memcmp(as<void>(m->base + b.offset), b.values, sizeof b.values) == 0 &&
                    ld<uint32_t>(m->base + b.code_at) == b.code_word;
        return same ? &b : static_cast<const BudgetTable*>(nullptr);
    }();
    return found;
}

void widen_budgets(const BudgetTable& b) {
    auto* table = as<uint64_t>(main_base() + b.offset);
    const BudgetValues v = budget_values(b);
    table[0] = v.sys;
    if (b.scene_extra) {
        table[4] = v.scene;
        log("acnh %s: cScene budget %#llx -> %#llx (from cOthers)", b.version,
            (unsigned long long)b.values[4], (unsigned long long)v.scene);
    }
    table[5] = v.others;
    log("acnh %s: cSys budget %#llx -> %#llx (from cOthers)", b.version, (unsigned long long)b.values[0],
        (unsigned long long)v.sys);
}

// The game's own resolution table (3.0.3: main+0x4076728): {width, height} floats, 960x540, 1280x720, 1600x900,
// 1920x1080, 2560x1440, 3840x2160. It renders handheld at entry 1 and docked at entry 3 (main+1527ebc), and its
// render targets, the frame's crop and the window follow them. With the Metal backend ([video] backend = metal)
// Dodo's own scaling (nvn_ultrawide.cpp, Vulkan) is not there, so video.resolution's rows ("540") go in these two
// entries instead: the game draws fewer pixels itself and nxnative scales its picture up to the screen.
void metal_render_rows() {
    const char* be = std::getenv("NX_GPU_BACKEND");
    if (!be || std::strcmp(be, "metal") != 0) return;
    const std::string r = config_get("video.resolution", "");
    const int rows = std::atoi(r.c_str());
    if (rows < 360 || rows > 2160) return;  // "native" / "auto": the game's own sizes
    const LoadedModule* m = module_at(find_symbol("nnMain"));
    if (!m) return;
    static const float kTable[12] = {960, 540, 1280, 720, 1600, 900, 1920, 1080, 2560, 1440, 3840, 2160};
    const uint8_t* base = as<uint8_t>(m->base);
    for (uint64_t off = 0; off + sizeof kTable <= m->size; off += 8) {
        if (std::memcmp(base + off, kTable, sizeof kTable) != 0) continue;
        float* t = as<float>(m->base + off);
        const float h = float(rows), w = std::round(h * 16.0f / 9.0f / 2.0f) * 2.0f;
        if (h < 720) t[2] = w, t[3] = h;    // handheld
        if (h < 1080) t[6] = w, t[7] = h;   // docked
        log("acnh: Metal backend: the game renders at %.0fx%.0f (video.resolution, its table at main+%#llx)", w, h,
            (unsigned long long)off);
        return;
    }
    log("acnh: Metal backend: the game's resolution table was not found: video.resolution left out");
}

}  // namespace

// The job workers (sead threads made by the factory at main+6c5b20, vtable main+4816770) register with Havok on a
// message (calc_, main+6d6514): if the Phive singleton exists (main+5a05378), they call its system's thread setup
// ([[[g]+8]+8]->vtable[0x20]) and keep the answer at this+0x18c (-1 until then, so the next message retries). The
// main thread publishes the singleton (main+3dfc120, in main+3dfc044) and only then builds the system (g->init,
// main+3dfc2a8: the 32 MB PhiveSystemHeap and Havok's memory router, ~3 ms here) and stores it at g+8. A worker
// that wakes in between loaded g+8 = null and faulted on address 8 (1 run in ~12, while the Nook Inc. scene loads).
// The wakeups come from the job queue (TrySendMessageQueue at main+3e42c08: the main thread and the workers wake
// idle workers); on the console the workers own cores 1 and 2 and a stale wakeup is handled within microseconds, here
// a host thread under load is woken milliseconds late and lands in that window. Hooked on the null check
// (cbz x8 at main+6d659c, x8 = g): a half-built singleton counts as no singleton, as the game's own physics step
// already does (main+3e01a98 tests g+8).
static void phive_half_built(CPU& c) {
    if (c.x[8] && !as<acnh::Phive>(c.x[8])->system) {
        c.x[8] = 0;
        static std::atomic<int> seen{0};
        if (seen++ < 4) log("acnh: a job worker woke while the Phive singleton is half built: its Havok setup waits");
    }
}
NX_HOOK(0x6d659c, phive_half_built);

void game::after_init() {
    const BudgetTable* b = budget_build();
    if (b) widen_budgets(*b);
    else log("acnh: main is not 3.0.3's: its memory budget table is left alone");
    if (b) play_report_wait_install(main_base());
    else log("acnh: main is not 3.0.3's: the play report wait keeps its half-second sleeps");
    if (b) font_swap_install(main_base());
    else log("acnh: main is not 3.0.3's: the button icons stay the boot ones");
    if (b) audio_mute_install(main_base());
    else log("acnh: main is not 3.0.3's: the music, effects and dialog volumes are the game's own");
    if (b) smaa_install(main_base());
    metal_render_rows();
    resource_sizes_install(*module_at(main_base()));
    if (b) online_install(main_base());
    else log("acnh: main is not 3.0.3's: joining and opening the gate from Discord are off");
    // Script mods know 3.0.3's main only (modkit/games/acnh: its classes' vtables, fields and functions)
    if (b)
        mods_load(b->version, main_base(), kModkitLibs, sizeof kModkitLibs / sizeof *kModkitLibs);
    else
        log("acnh: main is not 3.0.3's: script mods are not loaded");
}
void game::renderer_start() {}
void game::first_frame() {}

}  // namespace nx
