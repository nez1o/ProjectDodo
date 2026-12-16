// The Metal backend on iOS (docs/NATIVE_METAL.md, iPhone step 2): the game's NVN calls go to nxnative's NVN -> Metal
// layer (third_party/nxnative, MIT; seedds/nxnative, the commit in its UPSTREAM_COMMIT) instead of Dodo's NVN -> Vulkan
// one. Chosen at start by [video] backend = metal (NX_GPU_BACKEND=metal).
//
// nxnative's NVN functions are native C functions; the recompiled game calls procs with its registers in a CPU. Each
// proc the game asks for (nvnBootstrapLoader, nvnDeviceGetProcAddress) is a thunk to a generated bridge
// (nxn_bridge_gen.inc, tools/ios/gen_nxn_bridge.py) that passes the argument registers on and puts the result back.
//
// Its data, beside the game in the app's Documents (metal/): the iOS shader library of its translation chain
// (b-<chain>.img, 25,014 metallibs for ACNH 3.0.3) and the game's tables (dm/shader_map.tsv, cb_extent.tsv, ...).
#include <mach-o/getsect.h>
#include <mach-o/loader.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string>
#include <unordered_map>

#include <nx/runtime.h>

#include "../../../third_party/nxnative/dm/gfx/nvn/dmsh_chain.h"
#include "../nvn/nvn.h"
#include "../platform.h"
#include "nxn_bridge.h"

extern "C" {
extern uint64_t g_t0_ns;
uint64_t now_ns(void);
void dm_guest_write_prepare(void* addr, size_t len);
int nx_nxn_fault(void* addr, int is_write, void* uc);
extern const struct mach_header_64 __dso_handle;

void nx_nxn_log_line(const char* line) { nx::log("%s", line); }
void nx_ios_overlay_start(void* metal_layer);  // ios_overlay.mm: the touch controls and FPS over the picture
void* nx_nxn_metal_layer(void) {
    void* layer = nx::plat::create_window();
    nx_ios_overlay_start(layer);
    return layer;
}

// hle_nvn.c's command memory callback (nvnCommandBufferSetMemoryCallback): the game's function, at a guest address.
void nx_nxn_guest_call4(uint64_t fn, uint64_t a, uint64_t b, uint64_t c, uint64_t d) {
    nx::nvn::guest_call(nx::current_cpu(), fn, {a, b, c, d});
}
}

namespace nx::nxn {

namespace {

struct Bridge {
    const char* name;
    HleFn fn;
};

// nxnative's implementations by name, from its linker section (hle_nvn.c's DM_REGISTER("swnvn", ...)).
void* impl(const char* name) {
    struct Impl {
        const char* name;
        void* fn;
    };
    static const std::unordered_map<std::string, void*> table = [] {
        std::unordered_map<std::string, void*> t;
        unsigned long size = 0;
        const auto* im = reinterpret_cast<const Impl*>(getsectiondata(&__dso_handle, "__DATA", "swnvn", &size));
        for (unsigned long k = 0; im && k < size / sizeof(Impl); k++) t[im[k].name] = im[k].fn;
        log("metal: nxnative's NVN layer: %zu functions", t.size());
        return t;
    }();
    auto it = table.find(name);
    if (it == table.end()) fatal("metal: no nxnative implementation of %s", name);
    return it->second;
}

#include "nxn_bridge_gen.inc"

std::string name_at(uint64_t p) { return p ? std::string(reinterpret_cast<const char*>(p)) : std::string(); }

void unimplemented(CPU& c) {
    log("metal: NVN %s called: not implemented by nxnative, returns 0", hle_current_name());
    c.x[0] = 0;
}

}  // namespace

std::string default_backend() {
    namespace fs = std::filesystem;
    const fs::path root = fs::u8path(plat::data_root() + "/metal");
    const std::string lib = std::string("b-") + DMSH_CHAIN;  // nvn_mtl.m shmap_read: <DM_MSL_DIR>/b-<chain>[.img]
    std::error_code ec;
    if (!fs::is_regular_file(root / "dm" / "shader_map.tsv", ec)) {
        log("metal: no metal/dm/shader_map.tsv in the app's folder: Vulkan on MoltenVK (tools/ios/README.md, section 5)");
        return "";
    }
    if (!fs::is_regular_file(root / (lib + ".img"), ec) && !fs::is_directory(root / lib, ec)) {
        log("metal: metal/ has no %s.img, the shader library of this player's nxnative (another nxnative commit made "
            "it?): Vulkan on MoltenVK (tools/ios/README.md, section 5)", lib.c_str());
        return "";
    }
    log("metal: metal/ fits this player (%s): the Metal backend", lib.c_str());
    return "metal";
}

bool active() {
    static const bool on = [] {
        const char* e = std::getenv("NX_GPU_BACKEND");
        if (!e || std::strcmp(e, "metal") != 0) return false;
        g_t0_ns = now_ns();
        // Where its data is (the app's Documents/metal), unless set already.
        const std::string root = plat::data_root() + "/metal";
        setenv("DM_MSL_DIR", root.c_str(), 0);
        setenv("DM_NVN_SHMAP", (root + "/dm/shader_map.tsv").c_str(), 0);
        setenv("DM_SAVE", (root + "/save").c_str(), 0);
        setenv("DM_ROOT", root.c_str(), 0);
        // frame_rate = 60 (SpeedFix): the game logic runs 60 updates a second but still sets present interval 2; Vulkan presents every vsync
        // (NX_PRESENT_INTERVAL=1), so nxnative presents one frame per 60 Hz tick too, or the game runs at half speed
        if (const char* pi = std::getenv("NX_PRESENT_INTERVAL"); pi && std::string(pi) == "1") setenv("DM_PRESENT_INTERVAL", "display", 0);
        // metal/env.txt: nxnative's own settings (KEY=VALUE a line, # comments), as NX2Apple's settings screen sets
        // them, e.g. DM_NVN_TEX_MIP_SKIP=1 (its "Texture quality: Recommended"). The environment wins.
        // Read from metal/env.txt and metal/dm/env.txt (where NX2Apple keeps its own).
        bool env_found = false;
        for (const char* at : {"/env.txt", "/dm/env.txt"}) {
        FILE* f = std::fopen((root + at).c_str(), "r");
        if (!f) continue;
        env_found = true;
        log("metal: settings from %s%s", root.c_str(), at);
        {
            char line[1024];
            while (std::fgets(line, sizeof line, f)) {
                std::string l(line);
                while (!l.empty() && (l.back() == '\n' || l.back() == '\r' || l.back() == ' ')) l.pop_back();
                const size_t eq = l.find('=');
                if (l.empty() || l[0] == '#' || eq == std::string::npos || eq == 0) continue;
                setenv(l.substr(0, eq).c_str(), l.substr(eq + 1).c_str(), 0);
                log("metal: env.txt: %s", l.c_str());
            }
            std::fclose(f);
        }
        }
        if (!env_found) log("metal: no env.txt in %s or %s/dm (nxnative settings: defaults)", root.c_str(), root.c_str());
        log("metal: graphics through nxnative's NVN -> Metal layer (data in %s)", root.c_str());
        return true;
    }();
    return on;
}

uint64_t proc_address(const std::string& name) {
    static const std::unordered_map<std::string, HleFn> bridges = [] {
        std::unordered_map<std::string, HleFn> m;
        for (const Bridge& b : kBridges) m[b.name] = b.fn;
        // A present counts a frame (g_frame), as the Vulkan path does in nvn_queue.cpp: mods' onFrame, touch sampling and
        // scripted input wait for it to move, so without this they run once and then never again.
        m["nvnQueuePresentTexture"] = [](CPU& c) {
            b_nvnQueuePresentTexture(c);
            g_frame++;
        };
        return m;
    }();
    // The two that hand out procs: ours, so that what they hand out is a bridge too (nxnative's give native pointers).
    if (name == "nvnBootstrapLoader" || name == "nvnDeviceGetProcAddress") {
        const HleFn bootstrap = [](CPU& c) { c.x[0] = proc_address(name_at(c.x[0])); };
        const HleFn device = [](CPU& c) { c.x[0] = proc_address(name_at(c.x[1])); };
        return hle_address_or(("nxn:" + name).c_str(), name == "nvnBootstrapLoader" ? bootstrap : device);
    }
    auto it = bridges.find(name);
    return hle_address_or(("nxn:" + name).c_str(), it != bridges.end() ? it->second : unimplemented);
}

void write_prepare(void* addr, size_t len) { dm_guest_write_prepare(addr, len); }
int fault(void* addr, int is_write, void* uc) { return nx_nxn_fault(addr, is_write, uc); }

}  // namespace nx::nxn
