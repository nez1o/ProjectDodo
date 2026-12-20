#include "nvn_ultrawide.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

#include "config.h"
#include "nvn.h"
#include "nvn_pipeline.h"
#include "nvn_uw_layout.h"
#include "nvn_vk.h"
#include <nx/module.h>
#include <nx/runtime.h>

#include "acnh_types.h"
#include "kernel.h"
#include "platform.h"

namespace nx::nvn {

namespace {

constexpr double k169 = 16.0 / 9.0;

struct Scale {
    float s = 1, k = 1;
    float r = 1;  // the 3D scene's share of it when temporal AA upscales (temporal_wanted_ratio)
    bool operator==(const Scale& o) const { return s == o.s && k == o.k && r == o.r; }
    bool operator!=(const Scale& o) const { return !(*this == o); }
};
std::mutex g_scale_lock;
Scale g_wanted, g_current;                // under g_scale_lock; g_current written by uw_apply (GPU lock)
uint32_t g_wanted_gen = 0;                // under g_scale_lock
std::map<uint32_t, Scale> g_history;      // wanted generation -> its scale, until applied (under g_scale_lock)
std::atomic<uint32_t> g_allowed{1};       // the newest wanted generation the submit being replayed may apply
std::atomic<uint32_t> g_gen{0};           // the generation of g_current
std::atomic<float> g_k{1.0f}, g_s{1.0f};  // g_current, read without the lock (draws)
std::atomic<float> g_r{1.0f};             // g_current.r (temporal_render_ratio)
// video.ui_edges / NX_UW_EDGE: how far the UI at the sides goes towards the window's edges, 0 (where 16:9 has it) to
// 1 (at the edges); read live, every 50 ms (uw_update).
std::atomic<float> g_ui_edge{1.0f};
std::atomic<float> g_wanted_k{1.0f};      // g_wanted.k (cameras: the frames the game records from now on)

// The environment (scripts, presets) wins over config.ini, which the settings screen changes while the game runs.
std::string setting(const char* env, const char* key, const char* fallback) {
    if (const char* e = config_env_override(env)) return e;  // set before the game; NX_AA from config.ini is not
    return config_get(key, fallback);
}

// NX_WINDOW_SCRIPT=<present>:<w>x<h>,...: from that present on, the window is taken to be that size (headless runs,
// where nothing resizes the hidden window: live resizing checked with dumped frames). Or, while the game runs, a file
// named window_size in the data folder holding "<w>x<h>" (checked once a second; kept, not deleted; an empty or
// missing file: the real window).
void window_px(uint64_t present, uint32_t& w, uint32_t& h) {
    plat::window_size(w, h);
    static uint32_t live_w = 0, live_h = 0;
    static uint64_t next_live = 0;
    if (uint64_t now = plat::monotonic_ns(); now >= next_live && plat::live_files()) {
        next_live = now + 1'000'000'000;
        unsigned lw = 0, lh = 0;
        if (FILE* f = plat::fopen_utf8(plat::data_root() + "/window_size", "rb")) {
            if (std::fscanf(f, "%ux%u", &lw, &lh) != 2) lw = lh = 0;
            std::fclose(f);
        }
        if (lw != live_w || lh != live_h) log("nvn: window size file: %ux%u", lw, lh);
        live_w = lw, live_h = lh;
    }
    if (live_w && live_h) w = live_w, h = live_h;
    static const char* e = std::getenv("NX_WINDOW_SCRIPT");
    for (const char* p = e; p && *p;) {
        unsigned long long at = 0;
        unsigned sw = 0, sh = 0;
        int used = 0;
        if (std::sscanf(p, "%llu:%ux%u%n", &at, &sw, &sh, &used) < 3) break;
        if (present >= at) w = sw, h = sh;
        p += used;
        if (*p == ',') p++;
    }
    if (!w || !h) {  // no window yet (the first targets are made before it shows): its configured size
        unsigned rw = 1280, rh = 720;
        std::string r = setting("NX_RESOLUTION", "video.window", "");
        std::sscanf(r.c_str(), "%ux%u", &rw, &rh);
        w = rw, h = rh;
    }
}

// video.aspect / NX_ULTRAWIDE: "16:9" (or empty, "0": the game's own), "auto" ("window", "1": the window's shape),
// "21:9", "2560x1080", ... k = that aspect over 16:9. video.resolution / NX_RENDER_HEIGHT: "native" (the game's own
// 1080 rows, 720 in handheld mode), a row count for the 16:9 part of the picture (360 .. 2160), or "window" (the
// rows the picture takes in the window).
std::atomic<uint32_t> g_display_rows{0};  // the window's rows when the scale was taken (uw_resize's cap)

Scale wanted(uint64_t present) {
    uint32_t ww = 0, wh = 0;
    plat::screen_size(ww, wh);  // the display's own rows (Android's window size is the render-scaled one); 0: no cap
    g_display_rows.store(ww && wh ? std::min(ww, wh) : 0, std::memory_order_relaxed);
    window_px(present, ww, wh);
    const double window = double(ww) / double(wh);
    std::string a = setting("NX_ULTRAWIDE", "video.aspect", plat::kDefaultAspect);
    double aspect = k169, n = 0, d = 0;
    if (a == "auto" || a == "window" || a == "1")
        aspect = window;
    else if ((std::sscanf(a.c_str(), "%lf:%lf", &n, &d) == 2 || std::sscanf(a.c_str(), "%lfx%lf", &n, &d) == 2) && n > 0 && d > 0)
        aspect = n / d;
    double k = std::clamp(aspect / k169, 0.5, 3.0);
    if (std::fabs(k - 1.0) < 0.02) k = 1.0;
    k = std::round(k * 256.0) / 256.0;  // a few distinct values: each makes its own UI pipelines
    const double native = config_is_handheld() ? 720.0 : 1080.0;
    std::string r = setting("NX_RENDER_HEIGHT", "video.resolution", plat::kDefaultResolution);
    double s = 1.0;
    if (r == "auto") {  // the rows this GPU keeps at 30 frames a second (plat::default_render_scale of 1080)
        s = std::round(1080.0 * plat::default_render_scale()) / native;
    } else if (r == "window") {
        double rows = std::min(double(wh), double(ww) / (k169 * k));  // the picture's rows, fit in the window
        s = rows / (native * std::max(1.0, 1.0 / k));
    } else if (int rows = std::atoi(r.c_str()); rows > 0) {
        s = rows / native;
    }
    s *= plat::dynamic_render_scale();  // thermal.cpp: fewer rows while the GPU cannot keep up (output unchanged)
    s = std::clamp(s, 0.25, 2.0);  // 2: 2160 rows (4K)
    // Never more rows than the screen has (NX_UW_CAP=0: no cap). Taken here, in the scale every target and every
    // shader patch uses: capping the targets alone (as uw_resize did) left the shaders that read a target by pixel
    // position at the uncapped scale, and in a window of fewer rows than asked (1080 rows in a 720-row window, or
    // Windows at 125-150% scaling) the 3D picture zoomed into its top left corner.
    static const bool cap = !(std::getenv("NX_UW_CAP") && std::getenv("NX_UW_CAP")[0] == '0');
    if (const uint32_t rows = g_display_rows.load(std::memory_order_relaxed); cap && rows >= 240)
        s = std::min(s, double(rows) / (native * std::max(1.0, 1.0 / k)));
    // video.antialiasing / NX_AA supersampling: that many times the rows, scaled down again when presented. After the
    // screen's cap, which is what it goes past (before it, 1.5x of a 1440-row window was capped back to 1440 rows: no
    // supersampling at all). 3: 1.5x of a 2160-row (4K) screen.
    std::string aa = setting("NX_AA", "video.antialiasing", "off");
    if (aa == "ssaa15") s *= 1.5;
    else if (aa == "ssaa2") s *= 2.0;
    s = std::min(s, 3.0);
    s = std::round(s * native) / native;
    return {float(s), float(k), temporal_wanted_ratio()};
}

}  // namespace

float uw_factor() { return g_k.load(std::memory_order_relaxed); }
float uw_render_ratio() { return g_r.load(std::memory_order_relaxed); }
float uw_resolution() { return g_s.load(std::memory_order_relaxed); }
uint32_t uw_generation() { return g_gen.load(std::memory_order_acquire); }
bool uw_scaling() {
    return g_k.load(std::memory_order_relaxed) != 1.0f || g_s.load(std::memory_order_relaxed) != 1.0f ||
           g_r.load(std::memory_order_relaxed) != 1.0f;
}

namespace {
// The scale the first targets are made with (they are made before the first present).
void init_scale() {
    static std::once_flag once;
    std::call_once(once, [] {
        Scale w = wanted(0);
        std::lock_guard lk(g_scale_lock);
        g_wanted = g_current = w;
        g_wanted_gen = 1;
        g_k = g_wanted_k = w.k, g_s = w.s, g_r = w.r;
        g_gen = 1;
        log("nvn: screen scale: resolution x%.3f, aspect x%.4f, 3D scene x%.3f", double(w.s), double(w.k), double(w.r));
    });
}
}  // namespace

void uw_update(uint64_t present) {
    init_scale();
    // A new size is taken once it has held for a quarter of a second: dragging a window's edge makes one change,
    // not one per frame (the present step keeps the old picture's shape meanwhile, with bars).
    static Scale last;
    static uint64_t since = 0;
    static uint64_t next_check = 0;
    uint64_t now = plat::monotonic_ns();
    if (now < next_check) return;
    next_check = now + 50'000'000;
    const int edge = std::atoi(setting("NX_UW_EDGE", "video.ui_edges", "100").c_str());
    g_ui_edge.store(float(std::clamp(edge, 0, 100)) / 100.0f, std::memory_order_relaxed);
    Scale w = wanted(present);
    if (w != last) {
        last = w, since = now;
        return;
    }
    if (now - since < 250'000'000) return;
    std::lock_guard lk(g_scale_lock);
    if (w == g_wanted) return;
    g_wanted = w;
    g_history[++g_wanted_gen] = w;
    g_wanted_k = w.k;  // the cameras of the next frame the game records (uw_cameras, right after this)
}

uint32_t uw_wanted_generation() {
    init_scale();
    std::lock_guard lk(g_scale_lock);
    return g_wanted_gen;
}
void uw_allow(uint32_t wanted_gen) { g_allowed.store(wanted_gen, std::memory_order_release); }

void uw_apply() {
    init_scale();
    static uint32_t applied = 1;
    const uint32_t allowed = g_allowed.load(std::memory_order_acquire);
    std::lock_guard lk(g_scale_lock);
    if (allowed <= applied) return;
    auto it = g_history.find(allowed);
    if (it == g_history.end()) return;
    const Scale next = it->second;
    g_history.erase(g_history.begin(), std::next(it));
    applied = allowed;
    if (next == g_current) return;
    log("nvn: screen scale: resolution x%.3f -> x%.3f, aspect x%.4f -> x%.4f, 3D scene x%.3f -> x%.3f (screen targets "
        "made again)", double(g_current.s), double(next.s), double(g_current.k), double(next.k), double(g_current.r),
        double(next.r));
    g_current = next;
    g_k = g_current.k, g_s = g_current.s, g_r = g_current.r;
    g_gen.fetch_add(1, std::memory_order_acq_rel);
}

bool uw_widen_texture(Texture& t) {
    // Render targets (flags 8), the window textures (display, 1) and the scene colour (flags 0); not packaged assets (4).
    // 2D arrays too (target 4): the island's 960x540x2 target (fmt 0x11) left at 16:9 smeared the right of a wider
    // screen outdoors.
    static const bool off = std::getenv("NX_SCREEN_SCALE") && std::getenv("NX_SCREEN_SCALE")[0] == '0';
    if (off || (t.target != 1 && t.target != 4) || (t.flags & 4) || t.width < 16 || t.height < 9) return false;
    // Pitch-linear (a stride) and smaller than the screen: a picture the CPU reads or writes at the game's size.
    // Happy Home Paradise decodes each photo's JPEG into a 960x540 one, and draws a new photo into another it copies
    // out to encode; widened, the first was cleared and the second read back from the wrong region (blank photos).
    // The screen-sized one (the camera's 1280x720 photo) keeps the screen scale for the album.
    if (t.stride && t.width != 1920 && t.width != 1280) return false;
    double r = double(t.width) / double(t.height);
    if (std::fabs(r - k169) / k169 > 0.03) return false;
    // The 1920x1080 and 1280x720 chains (halved down to the bloom's 30x17, heights padded: 480x272), not a UI layer
    // that happens to be about 16:9 (318x177).
    bool chain = false;
    for (uint32_t w : {1920u, 1280u})
        for (uint32_t n = 0; n < 8; n++) chain |= t.width == w >> n;
    if (!chain) return false;
    init_scale();
    static std::map<std::string, int> seen;  // each distinct shape once, for the study log
    static std::mutex seen_lock;
    char key[64];
    std::snprintf(key, sizeof key, "%ux%u f%x fmt%x", t.width, t.height, t.flags, t.format);
    if (std::lock_guard lk(seen_lock); seen[key]++ == 0) log("nvn: screen target %s", key);
    // NX_UW_EXCLUDE="<w>x<h> f<flags> fmt<format>,...": these shapes stay at the game's size (bisecting).
    if (const char* ex = std::getenv("NX_UW_EXCLUDE"); ex && std::strstr(ex, key)) return false;
    t.uw = true;
    t.base_w = t.width, t.base_h = t.height;
    uw_resize(t);
    return true;
}

// A target at the picture's size when the scene is upscaled. NX_UPSCALE_PICTURE="<w>x<h> f<flags> fmt<format>,...":
// these shapes too (bisecting).
bool uw_picture_target(const Texture& t) {
    if (t.flags & 1) return true;  // the window textures
    if (t.format == 0x3d && (t.flags & 8) && (t.base_w == 1920 || t.base_w == 1280)) return true;
    if (const char* ex = std::getenv("NX_UPSCALE_PICTURE")) {
        char key[64];
        std::snprintf(key, sizeof key, "%ux%u f%x fmt%x", t.base_w, t.base_h, t.flags, t.format);
        return std::strstr(ex, key) != nullptr;
    }
    return false;
}

Shadows shadows_quality() {
    // The config generation and the quality in one word: a refresh racing another never keeps a stale pair.
    static std::atomic<uint64_t> cached{~0ull};
    const uint64_t now = config_generation() & (~0ull >> 2);
    uint64_t c = cached.load(std::memory_order_relaxed);
    if (c == ~0ull || c >> 2 != now) {
        const char* e = config_env_override("NX_SHADOWS");
        std::string v = e ? e : config_get("video.shadows", "on");
        for (char& ch : v) ch = char(std::tolower(static_cast<unsigned char>(ch)));
        const Shadows q = v == "low" ? Shadows::Low
                          : v == "0" || v == "off" || v == "false" || v == "no" ? Shadows::Off
                                                                               : Shadows::On;
        c = now << 2 | uint64_t(q);
        cached.store(c, std::memory_order_relaxed);
    }
    return Shadows(c & 3);
}

namespace {
std::mutex g_shadow_lock;
// Shapes of square depth targets a draw tested or wrote with colour targets: not shadow maps, so neither skipped nor
// halved from then on (under the lock). Learned in every mode. By the game's size and the format only: the structs
// over the same storage differ in their flags.
std::set<std::string> g_not_shadow;
std::string shadow_shape(const Texture& t) {
    char key[48];
    std::snprintf(key, sizeof key, "%ux%u fmt%x", t.uw ? t.base_w : t.width, t.uw ? t.base_h : t.height, t.format);
    return key;
}
// The shape of the game's shadow maps: a square depth render target of 1024 texels or more (ACNH's: 2048x2048, 2D,
// format 0x32, made anew in its transient pool every frame). Not a screen target.
bool square_depth(const Texture& t) {
    const uint32_t w = t.uw ? t.base_w : t.width, h = t.uw ? t.base_h : t.height;
    return (!t.uw || t.shadow) && (t.target == 1 || t.target == 4) && (format_aspect(t.format) & 1) && w == h &&
           w >= 1024 && !t.stride && t.samples <= 1;
}
bool not_shadow(const Texture& t) {
    std::lock_guard lk(g_shadow_lock);
    return g_not_shadow.count(shadow_shape(t)) != 0;
}
}  // namespace

bool uw_shadow_map(const Texture& t) { return t.shadow || (square_depth(t) && !not_shadow(t)); }

void uw_shadow_not_a_map(const Texture& t) {
    if (!square_depth(t)) return;
    const std::string key = shadow_shape(t);
    if (std::lock_guard lk(g_shadow_lock); g_not_shadow.insert(key).second)
        log("nvn: depth target %s is drawn with colour targets: not a shadow map (never skipped nor halved)", key.c_str());
}

void uw_shadow_full_size(Texture& t) {
    t.shadow = false;
    keep_game_size(t);
}

bool uw_shadow_texture(Texture& t) {
    if (t.uw || shadows_quality() != Shadows::Low || !square_depth(t) || not_shadow(t)) return false;
    static std::set<std::string> seen;  // each shape once in the log
    if (std::lock_guard lk(g_shadow_lock); seen.insert(shadow_shape(t)).second)
        log("nvn: shadow map %s t%u f%x drawn at half size", shadow_shape(t).c_str(), t.target, t.flags);
    init_scale();
    t.uw = t.shadow = true;
    t.base_w = t.width, t.base_h = t.height;
    uw_resize(t);
    return true;
}

void uw_resize(Texture& t) {
    if (!t.uw) return;
    if (t.shadow) {  // half the game's size whatever the screen scale (uw_shadow_texture)
        t.width = std::max(1u, t.base_w / 2), t.height = std::max(1u, t.base_h / 2);
        t.uw_gen = g_gen.load();
        return;
    }
    Scale c;
    uint32_t gen;
    {
        std::lock_guard lk(g_scale_lock);
        c = g_current, gen = g_gen.load();
    }
    double sx = double(c.s) * std::max(1.0, double(c.k)), sy = double(c.s) * std::max(1.0, 1.0 / double(c.k));
    // Never more rows than the screen has: in handheld mode the scale that takes the 720-row targets to the asked
    // rows (x1.25 for 900) also took the game's 1080-row output to 1350 rows on a 1080-row phone, and the composite,
    // the frame generation and the present ran at 3000x1350 to be scaled down again. NX_UW_CAP=0: as before.
    static const bool cap = !(std::getenv("NX_UW_CAP") && std::getenv("NX_UW_CAP")[0] == '0');
    // The scene's targets are capped by the scale itself (wanted()): the shaders that read targets by pixel position
    // scale with it. Only targets taller than the scene (handheld mode's 1080-row window textures over a 720-row scene)
    // are capped here, on their own: the present crops them by their own scale.
    const double scene = config_is_handheld() ? 720.0 : 1080.0;
    if (const uint32_t rows = g_display_rows.load(std::memory_order_relaxed);
        cap && rows >= 240 && t.base_h > scene && t.base_h * sy > rows) {
        const double f = double(rows) / (double(t.base_h) * sy);
        sx *= f, sy *= f;
    }
    // Upscaling (temporal_render_ratio): the 3D scene's targets smaller, the picture's own full size: the screen target
    // the tonemap draws into and the UI goes on (RGB10A2 render target at the chain's top) and the window textures.
    if (c.r < 1.0f && !uw_picture_target(t)) sx *= c.r, sy *= c.r;
    t.width = std::max(1u, uint32_t(std::lround(t.base_w * sx)));
    t.height = std::max(1u, uint32_t(std::lround(t.base_h * sy)));
    t.uw_gen = gen;
}

void uw_crop(const GpuImage& img, const int32_t in[4], int32_t out[4]) {
    std::memcpy(out, in, 4 * sizeof(int32_t));
    if (!img.uw || in[2] <= 0 || in[3] <= 0) return;
    int32_t x = in[0], w = in[2], y = in[1], h = in[3];
    uw_span(x, w, img.width, img.sx);
    uw_span(y, h, img.height, img.sy);
    out[0] = x, out[1] = y, out[2] = w, out[3] = h;
}

// NX_UW_SCAN=<present>: once, at that present, lists where guest memory (heap, main's data and bss) holds the numbers
// of the 16:9 picture (aspect 16/9 and 9/16 floats, 1920x1080 and 1280x720 as int and float pairs), with context.
void uw_scan(uint64_t present) {
    static const char* e = std::getenv("NX_UW_SCAN");
    static const uint64_t at = e ? std::strtoull(e, nullptr, 10) : 0;
    static bool done = false;
    if (!e || done || present < at) return;
    done = true;
    auto f32 = [](float f) { uint32_t u; std::memcpy(&u, &f, 4); return u; };
    struct Pat { const char* name; uint32_t a, b; bool pair; };
    const Pat pats[] = {{"f32 16/9", f32(16.f / 9.f), 0, false}, {"f32 9/16", f32(9.f / 16.f), 0, false},
                        {"u32 1920,1080", 1920, 1080, true}, {"f32 1920,1080", f32(1920.f), f32(1080.f), true},
                        {"u32 1280,720", 1280, 720, true}, {"f32 1280,720", f32(1280.f), f32(720.f), true},
                        {"u32 1080,1920", 1080, 1920, true}, {"f32 960,540", f32(960.f), f32(540.f), true}};
    struct Range { uint64_t lo, hi; const char* name; };
    std::vector<Range> ranges{{kHeapBase, kHeapBase + heap_size(), "heap"}};
    if (const LoadedModule* m = module_at(kModuleBase)) {
        const ModuleInfo* mi = m->info;
        ranges.push_back({mi->base + mi->data, mi->base + mi->bss + mi->bss_size, "main data/bss"});
    }
    for (const Range& r : ranges)
        for (const Pat& p : pats) {
            int hits = 0;
            for (uint64_t a = r.lo; a + 8 <= r.hi; a += 4) {
                const uint32_t* w = reinterpret_cast<const uint32_t*>(a);
                if (w[0] != p.a || (p.pair && w[1] != p.b)) continue;
                if (hits++ >= 40) break;
                std::string ctx;
                for (int k = -4; k < 8; k++) {
                    uint64_t q = a + 4 * k;
                    if (q < r.lo || q + 4 > r.hi) continue;
                    uint32_t u = *reinterpret_cast<const uint32_t*>(q);
                    float f;
                    std::memcpy(&f, &u, 4);
                    char b[40];
                    std::snprintf(b, sizeof b, " %s%g/%x", k == 0 ? "[" : "", double(f), u);
                    ctx += b;
                }
                log("uwscan %s %s at %llx (main+%llx):%s", r.name, p.name, (unsigned long long)a,
                    (unsigned long long)(a - kModuleBase), ctx.c_str());
            }
            log("uwscan %s %s: %d hits%s", r.name, p.name, hits, hits > 40 ? "+" : "");
        }
}

// ---- camera aspect -----------------------------------------------------------------------------------------------
// The game draws its views through sead::PerspectiveProjection objects (acnh_types.h). Its vtable is
// main+0x4a65608 (with NX_UW_SCAN every {fovy, sin, cos, tan, 16/9} on the heap sits 0xB0 into an object with that
// vptr); its slot 11, doUpdateMatrix (main+37e5968), makes the projection matrix from near, tan(fovy / 2), aspect and
// offset whenever the object is dirty. An instruction hook on its first instruction (games/acnh/hooks.txt, x0 = this)
// sets the aspect to k * 16/9 before the matrix is made: the Hor+ view (same vertical field of view, wider horizontal);
// a narrower picture (k < 1) also gets a taller field of view, tan(fovy' / 2) = tan(fovy / 2) / k (Vert+). The fields
// are rewritten, not only the matrix, so the game's own getters (culling) agree with it. The objects the hook has seen
// are kept; at each present they are rewritten again and marked dirty when the wanted k changed (a window resize), so a
// view the game does not touch every frame follows too. A projection whose aspect the game set to something else
// (shadow and cube-map views) is left alone; a field of view the game changes is followed. (Before the hook, the
// objects were found by a heap scan every 2 s: 0.7-1.8 s of a core each time.)
namespace {
constexpr uint64_t kProjectionVtable = 0x4a65608;  // sead::PerspectiveProjection's vptr (main+)
constexpr uint64_t kLayerRenderer = 0x59e9268;     // agl::lyr::Renderer::sInstance (main+)
struct Camera {
    bool skip = false;                     // not widened (see projection_update)
    uint32_t aspect_set = 0, fov_set = 0;  // what was written last
    uint32_t fov_base = 0;                 // the game's own field of view
    uint32_t offset_set[2] = {};           // the offset written last (temporal AA's jitter)
    float offset_base[2] = {};             // the game's own
};
std::mutex g_cam_lock;
std::unordered_map<uint64_t, Camera> g_cams;  // the sead::PerspectiveProjection objects the hook has seen

float f32_of(uint32_t u) {
    float f;
    std::memcpy(&f, &u, 4);
    return f;
}
uint32_t bits_of(float f) {
    uint32_t u;
    std::memcpy(&u, &f, 4);
    return u;
}

// A remembered object's memory can be unmapped since (the game shrinks its heap, unmaps physical memory): reading it
// then crashed the game at the next aspect change. Read only what the memory map says is still readable.
bool readable(uint64_t object, uint64_t size) {
    return vm_readable(object, size);
}

bool is_projection(uint64_t object) {
    return readable(object, sizeof(sead::PerspectiveProjection)) &&
           uint64_t(as<sead::Projection>(object)->vtable) == kModuleBase + kProjectionVtable;
}

// Whether a projection is the 3D UI layer's (c3D_UI: the design editor's easel) or a copy the game made of it, whose
// near, far and field of view are the same.
bool is_ui_projection(const sead::PerspectiveProjection* p) {
    const auto* renderer = *as<agl::lyr::Renderer*>(kModuleBase + kLayerRenderer);
    if (!readable(uint64_t(renderer), sizeof *renderer) || renderer->layer_capacity < 3) return false;

    if (!readable(uint64_t(renderer->layers), 3 * sizeof renderer->layers[0])) return false;

    const agl::lyr::Layer* layer = renderer->layers[2];
    if (!readable(uint64_t(layer), sizeof *layer) || !is_projection(uint64_t(layer->projection))) return false;

    const sead::PerspectiveProjection& ui = *layer->projection;
    return p->near_z == ui.near_z && p->far_z == ui.far_z && p->fovy == ui.fovy;
}

// One projection for the wanted k (under g_cam_lock). `dirty`: mark it for sead to make the matrix again.
void rewrite(uint64_t object, Camera& c, float k, bool dirty) {
    if (c.skip) return;
    const uint32_t wide_bits = bits_of(float(16.0 / 9.0) * k);
    auto* p = as<sead::PerspectiveProjection>(object);
    uint32_t a = bits_of(p->aspect), f = bits_of(p->fovy);
    float cur_aspect = f32_of(a);
    bool is_169 = std::fabs(cur_aspect - float(16.0 / 9.0)) < 0.01f;
    if (is_169) c.fov_base = f;            // the game's 16:9 view (new, or set again)
    else if (!c.aspect_set || a != c.aspect_set) return;  // an aspect of the game's own: not ours to change
    else if (f != c.fov_set) c.fov_base = f;      // the game changed the field of view
    uint32_t fov = c.fov_base;
    // A taller screen (4:3, 16:10) keeps the game's vertical field of view and sees less at the sides (Hor-): with
    // the field made taller (Vert+) the corners showed ground the game had culled, blue blocks at the edges.
    // NX_UW_VERT_PLUS=1: the taller field as before.
    // Only the world's cameras: the game's are narrow (a 22 degree vertical field, 0.384 rad). The 3D screens of the UI
    // (the map app, the NookPhone: 40 degrees, far plane 10000) keep Vert+, or their sides were cut off.
    // NX_UW_VERT_PLUS=1: Vert+ for all.
    static const bool vert_plus = std::getenv("NX_UW_VERT_PLUS") && std::getenv("NX_UW_VERT_PLUS")[0] == '1';
    const bool world = f32_of(c.fov_base) < 0.5f;
    if (k < 1.0f && (vert_plus || !world)) fov = bits_of(2.0f * std::atan(std::tan(f32_of(c.fov_base) * 0.5f) / k));
    if (a != wide_bits || f != fov) {  // with the half-angle terms the matrix is made from
        float half = f32_of(fov) * 0.5f;
        p->fovy = f32_of(fov);
        p->aspect = f32_of(wide_bits);
        p->sin_half_fovy = std::sin(half);
        p->cos_half_fovy = std::cos(half);
        p->tan_half_fovy = std::tan(half);
        if (dirty) p->base.dirty = p->base.device_dirty = true;
    }
    c.aspect_set = wide_bits, c.fov_set = fov;
    // Temporal AA (nvn_temporal.cpp): the world's cameras get this frame's jitter in their offset (a fraction of the
    // frustum) on top of the game's own, which is followed when the game sets it again. The game copies
    // projections it has seen jittered (field and room copies of the main one): an offset under a pixel's width is
    // ours, not the game's, so its own is 0 then (taken as is, the copies were jittered twice).
    // Not the 3D UI layer's, which DLSS / FSR never see: jittered, the design editor's easel shook.
    if (world && temporal_on() && !is_ui_projection(p)) {
        const uint32_t ox = bits_of(p->offset[0]), oy = bits_of(p->offset[1]);
        auto own = [](uint32_t b) { return std::fabs(f32_of(b)) < 0.002f ? 0.0f : f32_of(b); };
        if (ox != c.offset_set[0] || oy != c.offset_set[1]) c.offset_base[0] = own(ox), c.offset_base[1] = own(oy);
        float out[2];
        temporal_projection(object, c.offset_base[0], c.offset_base[1], out);
        c.offset_set[0] = bits_of(out[0]), c.offset_set[1] = bits_of(out[1]);
        if (ox != c.offset_set[0] || oy != c.offset_set[1]) {
            p->offset[0] = f32_of(c.offset_set[0]);
            p->offset[1] = f32_of(c.offset_set[1]);
            if (dirty) p->base.dirty = p->base.device_dirty = true;
        }
    }
}

bool camera_off() {
    static const bool off = std::getenv("NX_UW_CAMERA") && std::getenv("NX_UW_CAMERA")[0] == '0';
    return off;
}

// main+37e5968, sead::PerspectiveProjection::doUpdateMatrix(this = x0, Matrix44f* dst = x1), before its first load.
void projection_update(CPU& c) {
    const uint64_t object = c.x[0];
    if (camera_off() || !is_projection(object)) return;
    const float k = g_wanted_k.load(std::memory_order_relaxed);
    std::lock_guard lk(g_cam_lock);
    auto it = g_cams.find(object);
    if (it == g_cams.end()) {
        it = g_cams.emplace(object, Camera{}).first;
        // The HUD's minimap renders the island through a camera of its own (updated from main+376d224): widened, the
        // map came out squeezed into the right of its frame. NX_UW_SKIP_LR=<offset>: another call site's cameras left
        // alone too (bisecting).
        static const uint64_t skip_lr = std::getenv("NX_UW_SKIP_LR") ? std::strtoull(std::getenv("NX_UW_SKIP_LR"), nullptr, 16) : 0;
        const uint64_t lr = c.x[30] - kModuleBase;
        if (lr == 0x376d214 || lr == 0x376d224 || (skip_lr && lr == skip_lr)) it->second.skip = true;
        static const bool trace = std::getenv("NX_UW_ORTHO_TRACE") != nullptr;
        if (trace) {
            auto* p = as<sead::PerspectiveProjection>(object);
            log("uwpersp %llx: near %g far %g fovy %g aspect %g offset %g,%g (from main+%llx)", (unsigned long long)object,
                double(p->near_z), double(p->far_z), double(p->fovy), double(p->aspect), double(p->offset[0]),
                double(p->offset[1]),
                (unsigned long long)(c.x[30] - kModuleBase));
        }
        static size_t most = 0;  // the game makes some cameras anew each frame
        if (g_cams.size() > most && (g_cams.size() & (g_cams.size() - 1)) == 0) {
            most = g_cams.size();
            log("nvn: screen scale: %zu camera projections seen", g_cams.size());
        }
    }
    rewrite(object, it->second, k, false);  // made right after this: no need to mark it
}

// main+37e573c, sead::Projection::project(this, Vector3f* dst, const Vector3f& view_pos) once dst
// holds the point on screen (-1..1), before its epilogue (this = x20, dst = x19). The game places 2D things over the
// world with it (the tool ring around the player); with temporal AA's jitter in the matrix they shook a pixel each
// frame. The jitter is taken back out: an offset o makes the matrix's [0][2] / [1][2] 2 * o, which moves a point by
// -2 * o on screen (w = -z).
void projection_project(CPU& c) {
    const uint64_t object = c.x[20];
    std::lock_guard lk(g_cam_lock);
    const auto it = g_cams.find(object);
    if (it == g_cams.end() || !is_projection(object)) return;
    const Camera& cam = it->second;
    const auto* p = as<sead::PerspectiveProjection>(object);
    if (bits_of(p->offset[0]) != cam.offset_set[0] || bits_of(p->offset[1]) != cam.offset_set[1]) return;  // not ours
    float* dst = as<float>(c.x[19]);
    dst[0] += 2.0f * (p->offset[0] - cam.offset_base[0]);
    dst[1] += 2.0f * (p->offset[1] - cam.offset_base[1]);
}
}  // namespace
NX_HOOK(0x37e5968, projection_update);
NX_HOOK(0x37e573c, projection_project);

// ---- depth of field: the detect pass's texel grid -----------------------------------------------------------------
// agl's DepthOfField draw (main+3834ac0) gives dof_mipmap_detect (fragment shader cca9d76236e34e13) the scene
// colour's size as c3[7] = (1/w, 1/h, w, h), from its TextureData. The shader snaps its UV to that texel grid,
// gathers the 2x2 depth there and weights the colour texels at the same grid points with it. On a screen target of
// another size the grid misses the texel centres, the weights land on other texels than the colours, and the sharp
// foreground leaks into the background blur as blocky specks along its edges. Hooked where the four are stored
// (stp s0, s1 at main+38365a8: s0 w, s1 h, s2 1/w, s3 1/h; x27 the draw's input): the target's own size.
namespace {
void dof_detect_texel_size(CPU& c) {
    if (!readable(c.x[27], sizeof(agl::DepthOfFieldInput))) return;
    const agl::TextureData* td = as<agl::DepthOfFieldInput>(c.x[27])->color;
    if (!readable(uint64_t(td), sizeof(agl::TextureData))) return;
    auto* pool = get<DescriptorPool>(recorded_texture_pool());
    if (!pool) return;
    uint64_t guest = 0;
    {
        std::shared_lock lk(objects_lock());
        if (auto it = pool->textures.find(td->texture_id); it != pool->textures.end()) guest = it->second;
    }
    const Texture* t = guest ? get<Texture>(guest) : nullptr;
    if (!t || !t->uw || c.v[0].f32[0] != float(t->base_w) || c.v[1].f32[0] != float(t->base_h)) return;
    const float w = float(t->width), h = float(t->height);
    c.v[0].f32[0] = w, c.v[1].f32[0] = h, c.v[2].f32[0] = 1.0f / w, c.v[3].f32[0] = 1.0f / h;
}
}  // namespace
NX_HOOK(0x38365a8, dof_detect_texel_size);

// ---- UI projection -------------------------------------------------------------------------------------------------
// sead::OrthoProjection (vtable main+0x4a65688): its doUpdateMatrix (main+37e5b6c, slot 11) makes the matrix from those
// whenever the object is dirty. The game's 2D layers (nn::ui2d layouts) are drawn through such projections of the 16:9
// screen in layout units (-960..960 by 540..-540). An instruction hook on its first instruction (x0 = this) widens a
// 16:9 one by k (or makes it taller by 1 / k), about its middle: the layouts then span the whole target, unstretched,
// the 16:9 part in the middle. As with the cameras, the objects seen are kept, rewritten and marked dirty at each
// change of k, and values the game sets again are followed. Projections of other shapes (shadow maps, square targets)
// are left alone. NX_UW_ORTHO=0: off (the UI is then squeezed by its draws, nvn_draw.cpp).
namespace {
constexpr uint64_t kOrthoVtable = 0x4a65688;  // sead::OrthoProjection's vptr (main+)
struct Ortho {
    uint32_t set[4] = {};  // top, bottom, left, right written last
    float base[4] = {};    // the game's own
    bool screen = false;   // 16:9: ours to widen
};
std::unordered_map<uint64_t, Ortho> g_orthos;  // under g_cam_lock

bool is_ortho(uint64_t object) {
    return readable(object, sizeof(sead::OrthoProjection)) &&
           uint64_t(as<sead::Projection>(object)->vtable) == kModuleBase + kOrthoVtable;
}

// One ortho projection for the wanted k (under g_cam_lock).
void rewrite_ortho(uint64_t object, Ortho& o, float k, bool dirty) {
    auto* p = as<sead::OrthoProjection>(object);
    float* w = p->bounds;
    uint32_t cur[4] = {bits_of(w[0]), bits_of(w[1]), bits_of(w[2]), bits_of(w[3])};
    if (std::memcmp(cur, o.set, sizeof cur) != 0) {  // new, or set again by the game
        for (int i = 0; i < 4; i++) o.base[i] = f32_of(cur[i]);
        const float wd = std::fabs(o.base[3] - o.base[2]), ht = std::fabs(o.base[0] - o.base[1]);
        o.screen = ht > 1e-6f && std::fabs(wd / ht - 16.0f / 9.0f) < 0.02f;
    }
    if (!o.screen) {
        std::memcpy(o.set, cur, sizeof cur);
        return;
    }
    const float kx = std::max(1.0f, k), ky = std::max(1.0f, 1.0f / k);
    const float cy = (o.base[0] + o.base[1]) * 0.5f, cx = (o.base[2] + o.base[3]) * 0.5f;
    const float v[4] = {cy + (o.base[0] - cy) * ky, cy + (o.base[1] - cy) * ky, cx + (o.base[2] - cx) * kx,
                        cx + (o.base[3] - cx) * kx};
    bool changed = false;
    for (int i = 0; i < 4; i++) {
        const uint32_t b = bits_of(v[i]);
        changed |= b != cur[i];
        w[i] = f32_of(b), o.set[i] = b;
    }
    if (changed && dirty) p->base.dirty = p->base.device_dirty = true;
}

// Off unless NX_UW_ORTHO=1: widening the 2D projections left ghosts of the 3D scene in the Nook Inc. scenes at 21:9;
// the UI squeeze (nvn_draw.cpp) lays them out right.
bool ortho_off() {
    static const bool off = !(std::getenv("NX_UW_ORTHO") && std::getenv("NX_UW_ORTHO")[0] == '1');
    return off;
}

// main+37e5b6c, sead::OrthoProjection::doUpdateMatrix(this = x0, Matrix44f* dst = x1), before its first load.
void ortho_update(CPU& c) {
    const uint64_t object = c.x[0];
    if (ortho_off() || !is_ortho(object)) return;
    const float k = g_wanted_k.load(std::memory_order_relaxed);
    std::lock_guard lk(g_cam_lock);
    auto it = g_orthos.find(object);
    if (it == g_orthos.end()) {
        it = g_orthos.emplace(object, Ortho{}).first;
        static const bool trace = std::getenv("NX_UW_ORTHO_TRACE") != nullptr;
        if (trace) {
            auto* p = as<sead::OrthoProjection>(object);
            log("uwortho %llx: near %g far %g top %g bottom %g left %g right %g (from main+%llx)",
                (unsigned long long)object, double(p->near_z), double(p->far_z), double(p->bounds[0]),
                double(p->bounds[1]), double(p->bounds[2]), double(p->bounds[3]), (unsigned long long)(c.x[30] - kModuleBase));
        }
    }
    rewrite_ortho(object, it->second, k, false);  // made right after this
}
}  // namespace
NX_HOOK(0x37e5b6c, ortho_update);

bool uw_ortho_on() { return !ortho_off(); }

void uw_cameras(uint64_t present) {
    uw_update(present);
    {  // DEBUG: a file uw_cams: every sead::PerspectiveProjection / OrthoProjection on the heap, once
        static uint64_t next = 0;
        if (uint64_t now = plat::monotonic_ns(); now >= next && plat::debug_files()) {
            next = now + 1'000'000'000;
            std::string path = plat::data_root() + "/uw_cams";
            if (FILE* fp = plat::fopen_utf8(path, "rb")) {
                std::fclose(fp);
                std::remove(path.c_str());
                const uint64_t pv = kModuleBase + kProjectionVtable, ov = kModuleBase + kOrthoVtable;
                const uint64_t end = kHeapBase + heap_size() - sizeof(sead::PerspectiveProjection);
                for (uint64_t a = kHeapBase; a <= end; a += 8) {
                    const uint64_t v = *reinterpret_cast<const uint64_t*>(a);
                    if (v != pv && v != ov) continue;
                    // An ortho's bounds print where a perspective's fovy, sin, cos and tan do.
                    const auto* p = as<const sead::PerspectiveProjection>(a);
                    const auto &m = p->base.matrix, &d = p->base.device_matrix;
                    std::lock_guard lk(g_cam_lock);
                    log("uwcams %llx %s dirty %d/%d known %d m00 %g m11 %g dev00 %g dev11 %g | %g %g %g %g %g %g %g",
                        (unsigned long long)a, v == pv ? "persp" : "ortho", p->base.dirty, p->base.device_dirty,
                        int(g_cams.count(a) + g_orthos.count(a)), double(m[0][0]), double(m[1][1]), double(d[0][0]),
                        double(d[1][1]), double(p->near_z), double(p->far_z), double(p->fovy),
                        double(p->sin_half_fovy), double(p->cos_half_fovy), double(p->tan_half_fovy),
                        double(p->aspect));
                }
            }
        }
    }
    static float last_k = 1.0f;
    const float k = g_wanted_k.load(std::memory_order_relaxed);  // the frames the game records from now on
    if (temporal_present(present) && k == last_k && !camera_off()) {  // a new jitter: the world's cameras made again
        std::lock_guard lk(g_cam_lock);
        for (auto it = g_cams.begin(); it != g_cams.end();) {
            if (!is_projection(it->first)) {
                it = g_cams.erase(it);
                continue;
            }
            rewrite(it->first, it->second, k, true);
            ++it;
        }
        return;
    }
    if (k == last_k) return;  // the hooks keep every projection the game updates in step
    last_k = k;
    std::lock_guard lk(g_cam_lock);
    if (!ortho_off())
        for (auto it = g_orthos.begin(); it != g_orthos.end();) {
            if (!is_ortho(it->first)) {
                it = g_orthos.erase(it);
                continue;
            }
            rewrite_ortho(it->first, it->second, k, true);
            ++it;
        }
    if (camera_off()) return;
    for (auto it = g_cams.begin(); it != g_cams.end();) {
        if (!is_projection(it->first)) {  // freed or reused memory: no longer a projection
            it = g_cams.erase(it);
            continue;
        }
        rewrite(it->first, it->second, k, true);
        ++it;
    }
}

// ---- UI layouts ----------------------------------------------------------------------------------------------------
// The UI is nn::ui2d. Its panes (nn::ui2d::Pane, acnh_types.h, vtable main+474d1f8; Picture
// main+474d418, Window main+474de58): Pane::Calculate (main+27d4c0, slot
// 0x98; Picture, Window and TextBox call it first) makes the global matrix from them (main+27d74c): a pane whose
// basePosition bits 4-5 / 6-7 name its parent's left/right or top/bottom edge is placed from the parent's size.
// The draws already show the 16:9 layout in proportion in the middle of a wider or taller target (the UI squeeze,
// nvn_draw.cpp: layout units then span the whole target, 1920 * k wide). An instruction hook at Pane::Calculate's
// entry (x0 = the pane) also, at another aspect:
// - gives a screen layout's root pane (no parent, 16:9, 1280 wide or more) the size of the whole target, so the panes
//   anchored to its edges (clock, button hints) go to the edges of the screen;
// - scales the pictures and windows that cover the whole 16:9 layout (backgrounds) up to cover the target (the
//   outermost such pane only), instead of leaving bars beside them.
// Sizes and scales the game (or an animation) sets again are followed, as the cameras' fields are. NX_UW_LAYOUT=0: off.
namespace {
constexpr uint64_t kPictureVtable = 0x474d418, kWindowVtable = 0x474de58, kPartsVtable = 0x474d310;
constexpr uint64_t kNullVtable = 0x474d1f8, kGameNullVtable = 0x4a85590;  // nn::ui2d::Pane, the game's null pane
constexpr uint64_t kGamePictureVtable = 0x4a87220;  // the game's own Picture class (P_BlackBG_00, P_Up_00)
constexpr uint64_t kGameWindowVtable = 0x4a88798;   // the game's own Window class (W_Base_00, W_Frame_00)
struct PaneFix {
    uint32_t set[2] = {};   // the size (root) or scale (background) written last
    float base[2] = {};     // the game's own
    uint32_t tset[2] = {};  // a background's translate written last, and the game's own
    float tbase[2] = {};
    float applied[2] = {1.0f, 1.0f};  // the scale written last (in the global matrix of the next Calculate)
};
std::mutex g_pane_lock;
std::unordered_map<uint64_t, PaneFix> g_panes;

using nn::ui2d::Pane;

// A pair of floats of the pane: values the game set again (not what we wrote last, `set`) become the `base`; with
// `want`, written as base * want[0..1] (`add`: base + want).
void follow(Pane* p, float* w, uint32_t set[2], float base[2], const float* want, bool add = false) {
    uint32_t cur[2] = {bits_of(w[0]), bits_of(w[1])};
    if (cur[0] != set[0] || cur[1] != set[1]) base[0] = f32_of(cur[0]), base[1] = f32_of(cur[1]);
    if (!want) return;
    bool changed = false;
    for (int i = 0; i < 2; i++) {
        uint32_t v = bits_of(add ? base[i] + want[i] : base[i] * want[i]);
        changed |= v != cur[i];
        w[i] = f32_of(v), set[i] = v;
    }
    // Pane::Calculate makes the global matrix again only when flag 0x10 is set or the parent's was made again
    // (main+27d548): what SetTranslate / SetScale / SetSize do, done here too.
    if (changed) p->flags |= 0x10;
}

bool is_screen_root(const Pane* p, float w, float h) {
    return !p->parent && w >= 1279.0f && std::fabs(w / h - 16.0f / 9.0f) < 0.02f;
}

// NX_UW_LAYOUT_TRACE: a layout's panes (6 levels), with their global position and size in layout units.
void trace_tree(const Pane* p, int depth) {
    char name[25] = {};
    std::memcpy(name, p->name, 24);
    const float m00 = p->global_matrix[0][0], m11 = p->global_matrix[1][1];
    log("uwtree %*s%-24s vt +%llx base %02x flags %02x pos %.0f,%.0f size %.0fx%.0f scale %.2f,%.2f global %.0f,%.0f x%.2f,%.2f",
        depth * 2, "", name, (unsigned long long)(uint64_t(p->vtable) - kModuleBase),
        p->base_position, p->flags,
        double(p->translate[0]), double(p->translate[1]), double(p->size[0]), double(p->size[1]),
        double(p->scale[0]), double(p->scale[1]), double(p->global_matrix[0][3]), double(p->global_matrix[1][3]),
        double(m00), double(m11));
    if (depth >= 6) return;
    const nn::util::IntrusiveListNode* head = &p->children;
    int n = 0;
    for (const auto* node = head->next; node && node != head && n < 64; node = node->next, n++)
        trace_tree(reinterpret_cast<const Pane*>(uintptr_t(node) - offsetof(Pane, link)), depth + 1);
}

// ---- What the edge rule leaves in place (#121), and where the moved panes are (#103's scissors) ----
// A panel (nvn_uw_layout.h is_panel) of a screen layout, as its last Calculate saw it: a group on it stays.
struct PanelSeen {
    uint64_t top = 0;  // its screen layout's root
    uwl::Rect rect;    // layout units
    uint64_t at = 0;   // plat::monotonic_ns of that Calculate
    uint64_t above[8] = {};  // its parents, nearest first (a group's own pictures are not a panel it sits on)
    char name[25] = {};
};
std::unordered_map<uint64_t, PanelSeen> g_panels;  // under g_pane_lock
constexpr uint64_t kPanelAge = 250'000'000;        // ns: a panel not calculated since (hidden, gone) no longer counts

// The game's keyboard is up: KeyboardMgr's instance (main+5255a60, its pointer; 3.0.3's data sits where 3.0.2's
// does, games/acnh/hooks-3.0.3.txt) and its isShown at +0x498 (modkit/games/acnh/keyboard.luau). Read only when the
// memory map says it can be, at most once a millisecond; anything unexpected reads as not up.
bool keyboard_up() {
    static std::atomic<uint64_t> next{0};
    static std::atomic<bool> up{false};
    const uint64_t now = plat::monotonic_ns();
    if (now < next.load(std::memory_order_relaxed)) return up.load(std::memory_order_relaxed);
    next.store(now + 1'000'000, std::memory_order_relaxed);
    constexpr uint64_t kKeyboardMgr = 0x5255a60, kIsShown = 0x498;
    bool v = false;
    if (readable(kModuleBase + kKeyboardMgr, 8))
        if (const uint64_t mgr = *as<uint64_t>(kModuleBase + kKeyboardMgr); mgr && readable(mgr + kIsShown, 1))
            v = *as<uint8_t>(mgr + kIsShown) == 1;
    static std::atomic<int> was{-1};
    static const bool trace = std::getenv("NX_UW_LAYOUT_TRACE") != nullptr;
    if (trace && was.exchange(v ? 1 : 0) != (v ? 1 : 0)) log("uwlayout keyboard %s", v ? "up" : "down");
    up.store(v, std::memory_order_relaxed);
    return v;
}

// The bands of the moved panes (nvn_uw_layout.h Band), by pane, with when they were last moved.
std::mutex g_band_lock;
struct BandSeen {
    uwl::Band band;
    uint64_t at = 0;
};
std::unordered_map<uint64_t, BandSeen> g_bands;
constexpr uint64_t kBandAge = 500'000'000;  // ns

// A pane's span on one axis, with its children's (4 levels, 128 panes), from their global matrices (layout units).
// Any base point: each pane counts as its size on both sides of its place.
void subtree_span(const Pane* p, bool y_axis, float& lo, float& hi, int depth, int& budget) {
    const int a = y_axis ? 1 : 0;
    const float m = std::fabs(p->global_matrix[a][a]), at = p->global_matrix[a][3], half = std::fabs(p->size[a]) * m;
    if (std::isfinite(at) && std::isfinite(half) && half < 4096.0f) lo = std::min(lo, at - half), hi = std::max(hi, at + half);
    if (depth >= 4) return;
    const nn::util::IntrusiveListNode* head = &p->children;
    for (const auto* node = head->next; node && node != head && budget > 0; node = node->next, budget--)
        subtree_span(reinterpret_cast<const Pane*>(uintptr_t(node) - offsetof(Pane, link)), y_axis, lo, hi, depth + 1, budget);
}

// main+27d4c0, nn::ui2d::Pane::Calculate(this = x0, DrawInfo&, CalculateContext&, bool), before its first instruction.
// A group in the middle moved out to one side as one (nvn_uw_layout.h side_of_group): Island Designer's D-pad hints
// (keys and icons in a few groups, the left key at 93% and the others short of the edge: moving only the parts at the
// edge split it) and its right-hand guides (the button bar, "Select Multiple" and the corner icons under one group,
// from 6% to 94%). Its drawn parts (6 levels, 256 panes), their places this frame without our move of it (`moved`,
// layout units). Only what draws counts: not bounding panes (B_), capture panes (N_Capture*: a region a shadow is taken
// from), parts (L_) or alignment panes (N_Align*), whose sizes are boxes around what they hold (the button bar's
// L_ShareGuide_00 is 2060 wide); what they hold does. Nor parts drawn fully transparent (global alpha 0: faded out by
// an animation, still marked visible), nor what they hold. A large picture or window among them is a panel
// (nvn_uw_layout.h is_panel: a menu, the keyboard), and the group then is no side group. Side groups are not taken
// right under a layout's root (`side_ok`): there a group is often the whole screen (the curtain's N_All_00, with only
// its corner icon shown while the curtain is open). A side found is kept while the group is calculated (2 s): a part
// hidden for a moment (an animation) does not send the group back and forth. Returns the side (-1 or 1), or 0. Called
// with g_pane_lock held.
constexpr uint64_t kBoundingVtable = 0x4a88a70;  // the game's bounding pane (B_Btn_00, B_RU_00)
constexpr uint64_t kCaptureVtable = 0x4a85b38;   // the game's capture pane (N_CaptureShadow_00, N_CapDown_00)
constexpr uint64_t kGamePartsVtable = 0x4a8f128;  // the game's parts pane (L_ShareGuide_00, L_Road_00)
constexpr uint64_t kAlignVtable = 0x4a860d8;      // the game's alignment pane (N_Align_00: a row it lines up)
struct SpanEnds {
    const Pane* lo = nullptr;  // the part at each end (NX_UW_LAYOUT_TRACE)
    const Pane* hi = nullptr;
};
void cluster_span(const Pane* p, float& lo, float& hi, int& n, bool& panel, float W, float H, int depth, int& budget,
                  SpanEnds& ends) {
    const nn::util::IntrusiveListNode* head = &p->children;
    for (const auto* node = head->next; node && node != head && budget > 0; node = node->next, budget--) {
        const auto* c = reinterpret_cast<const Pane*>(uintptr_t(node) - offsetof(Pane, link));
        const uint64_t vt = uint64_t(c->vtable) - kModuleBase;
        const bool shown = (c->flags & 1) != 0 && c->global_alpha != 0;
        if (shown && vt != kNullVtable && vt != kGameNullVtable && vt != kBoundingVtable && vt != kCaptureVtable &&
            vt != kGamePartsVtable && vt != kPartsVtable && vt != kAlignVtable) {
            const float m = std::fabs(c->global_matrix[0][0]), at = c->global_matrix[0][3], half = std::fabs(c->size[0]) * m * 0.5f;
            if (std::isfinite(at) && half < 2048.0f) {
                if (at - half < lo) lo = at - half, ends.lo = c;
                if (at + half > hi) hi = at + half, ends.hi = c;
                n++;
            }
            const bool flat =
                vt == kPictureVtable || vt == kWindowVtable || vt == kGamePictureVtable || vt == kGameWindowVtable;
            if (flat && std::isfinite(at) && half < 2048.0f) {
                const float hh = std::fabs(c->size[1] * c->global_matrix[1][1]) * 0.5f, at_y = c->global_matrix[1][3];
                panel |= uwl::is_panel({at - half, at_y - hh, at + half, at_y + hh}, W, H);
            }
        }
        if (shown && depth < 6) cluster_span(c, lo, hi, n, panel, W, H, depth + 1, budget, ends);
    }
}
struct SideSeen {
    int side = 0;
    uint64_t at = 0;  // plat::monotonic_ns of the last Calculate that kept it
};
std::unordered_map<uint64_t, SideSeen> g_sides;  // under g_pane_lock
int cluster_side(const Pane* p, uint64_t pane, float moved, float W, float H, float kx, bool side_ok) {
    static const bool side_rule = !(std::getenv("NX_UW_SIDE") && std::getenv("NX_UW_SIDE")[0] == '0');
    if (kx <= 1.0f) {
        g_sides.erase(pane);
        return 0;
    }
    float lo = 1e9f, hi = -1e9f;
    int n = 0, budget = 256;
    bool panel = false;
    SpanEnds ends;
    cluster_span(p, lo, hi, n, panel, W, H, 0, budget, ends);
    int side = budget > 0 ? uwl::side_of_group(lo - moved, hi - moved, n, panel, W, kx, side_rule && side_ok) : 0;
    // NX_UW_LAYOUT_TRACE: a group reaching an edge that is not a side group, and why (once each).
    static const bool trace = std::getenv("NX_UW_LAYOUT_TRACE") != nullptr;
    static std::set<uint64_t> traced;
    if (trace && side == 0 && side_ok && n > 0 && std::fabs(hi - moved) >= W * 0.88f && traced.insert(pane).second) {
        char name[25] = {}, lo_name[25] = {}, hi_name[25] = {};
        std::memcpy(name, p->name, 24);
        if (ends.lo) std::memcpy(lo_name, ends.lo->name, 24);
        if (ends.hi) std::memcpy(hi_name, ends.hi->name, 24);
        log("uwlayout no side %llx: %s spans %.0f (%s) to %.0f (%s), %d parts%s%s", (unsigned long long)pane, name,
            double(lo - moved), lo_name, double(hi - moved), hi_name, n, panel ? ", a panel" : "",
            budget > 0 ? "" : ", too many panes");
    }
    const uint64_t now = plat::monotonic_ns();
    if (const auto it = g_sides.find(pane); side == 0 && it != g_sides.end() && now - it->second.at < 2'000'000'000)
        side = it->second.side;
    if (side != 0) g_sides[pane] = {side, now};
    return side;
}
std::unordered_map<uint64_t, uint64_t> g_clusters;  // groups moved as one, and when (plat::monotonic_ns)
bool in_moved_cluster(const Pane* p) {
    int up = 0;
    for (const Pane* a = p->parent; a && up < 8; a = a->parent, up++) {
        const auto it = g_clusters.find(uint64_t(a));
        if (it != g_clusters.end() && plat::monotonic_ns() - it->second < 500'000'000) return true;
    }
    return false;
}

// NX_UW_LAYOUT_TRACE: the siblings of a group the edge rule moved (what else is in its cluster), once.
void trace_siblings(const Pane* p) {
    const Pane* parent = p->parent;
    const nn::util::IntrusiveListNode* head = &parent->children;
    int n = 0;
    for (const auto* node = head->next; node && node != head && n < 64; node = node->next, n++) {
        const auto* s = reinterpret_cast<const Pane*>(uintptr_t(node) - offsetof(Pane, link));
        char name[25] = {};
        std::memcpy(name, s->name, 24);
        log("uwlayout   sibling %s vt +%llx pos %.0f,%.0f size %.0fx%.0f global %.0f,%.0f", name,
            (unsigned long long)(uint64_t(s->vtable) - kModuleBase), double(s->translate[0]), double(s->translate[1]),
            double(s->size[0]), double(s->size[1]), double(s->global_matrix[0][3]), double(s->global_matrix[1][3]));
    }
}

void pane_calculate(CPU& c) {
    static const bool off = std::getenv("NX_UW_LAYOUT") && std::getenv("NX_UW_LAYOUT")[0] == '0';
    const uint64_t pane = c.x[0];
    const float k = g_wanted_k.load(std::memory_order_relaxed);
    if (off || !pane) return;
    auto* p = as<Pane>(pane);
    const uint64_t vptr = uint64_t(p->vtable) - kModuleBase;
    if (plat::debug_files()) {  // DEBUG uw_probe file: a pane name; its state at each 30th Calculate
        static char probe[32] = {};
        static uint64_t next = 0, calls = 0;
        static std::mutex m;
        std::lock_guard lk(m);
        if (uint64_t now = plat::monotonic_ns(); now >= next) {
            next = now + 1'000'000'000;
            std::memset(probe, 0, sizeof probe);
            if (FILE* fp = plat::fopen_utf8(plat::data_root() + "/uw_probe", "rb")) {
                if (std::fscanf(fp, "%31s", probe) != 1) probe[0] = 0;
                std::fclose(fp);
            }
        }
        if (probe[0] && std::strncmp(p->name, probe, 24) == 0 && calls++ % 30 == 0)
            log("uwprobe %llx %s vt +%llx parent %llx k %.4f flags %02x base %02x pos %.1f,%.1f scale %.3f,%.3f size %.0fx%.0f "
                "global %.3f %.3f %.1f / %.3f %.3f %.1f lr main+%llx", (unsigned long long)pane, probe,
                (unsigned long long)vptr, (unsigned long long)p->parent, double(k),
                p->flags, p->base_position,
                double(p->translate[0]), double(p->translate[1]), double(p->scale[0]), double(p->scale[1]),
                double(p->size[0]), double(p->size[1]), double(p->global_matrix[0][0]), double(p->global_matrix[0][1]),
                double(p->global_matrix[0][3]), double(p->global_matrix[1][0]), double(p->global_matrix[1][1]), double(p->global_matrix[1][3]),
                (unsigned long long)(c.x[30] - kModuleBase));
    }
    const bool root = !p->parent;  // a layout's root pane (any class)
    // Pictures and windows (the game's too: Island Designer's house menu is a W_Base_00, 932 wide); and a screen mask
    // (a parts pane named L_Mask: what is drawn beside it is cut away).
    const bool picture = vptr == kPictureVtable || vptr == kWindowVtable || vptr == kGamePictureVtable ||
                         vptr == kGameWindowVtable ||
                         (vptr == kPartsVtable && std::memcmp(p->name, "L_Mask", 6) == 0);
    // Placed short of the outer eighth the edge test below looks at, and moved to their side's edge by name: the field
    // HUD's clock (N_Pos_00 in MainScreen's full-screen part L_Clock_00, at 83% of the half width: the pictures that
    // draw the captured time and date), its minimap (MapMini's N_InOut_00: the part L_MapMini_00 with its frame and
    // backing, at 78%) and the loading screen's corner icon (Load's N_Icon_00: its parts right of the middle, the
    // island, plane, ship and the rest, at 79% to 84%, some wider than the screen; L_Mol_00 and L_Tips_00 are not).
    auto named = [](const Pane* q, const char* n) { return q && std::strncmp(q->name, n, 24) == 0; };
    auto has_child = [&](const Pane* q, const char* n) {
        const nn::util::IntrusiveListNode* head = &q->children;
        int count = 0;
        for (const auto* node = head->next; node && node != head && count < 64; node = node->next, count++)
            if (named(reinterpret_cast<const Pane*>(uintptr_t(node) - offsetof(Pane, link)), n)) return true;
        return false;
    };
    const Pane* up = p->parent;
    const bool hud = !root && ((named(p, "N_Pos_00") && named(up, "L_Clock_00")) ||
                               (named(p, "N_InOut_00") && has_child(p, "L_MapMini_00")) ||
                               (named(up, "N_Icon_00") && has_child(up, "L_Tips_00") && p->translate[0] > 0.0f));
    // Plain panes (nn::ui2d::Pane, and the game's own null pane class): groups that may sit at a screen edge. Alignment
    // panes (a row of button hints lined up at its right end: Island Designer's N_Align_00) only as side groups.
    const bool align = vptr == kAlignVtable;
    const bool group = !root && (vptr == kNullVtable || vptr == kGameNullVtable || hud || align);
    static std::atomic<bool> touched{false};  // 16:9 since the start: nothing to look at
    if ((!root && !picture && !group) || (k == 1.0f && !touched.load(std::memory_order_relaxed))) return;
    touched = true;
    std::lock_guard lk(g_pane_lock);
    auto it = g_panes.find(pane);
    if (k == 1.0f && it == g_panes.end()) return;  // nothing changed yet
    PaneFix& fix = it != g_panes.end() ? it->second : g_panes[pane];
    // Taller than 16:9 (16:10, 4:3): layouts keep the 16:9 height, in the middle. A root made taller sent what is
    // anchored to its bottom edge out of place (the dialogue's "next" arrow under its box at 16:10), while the box,
    // placed from the middle, stayed. Backgrounds still cover the whole target (below). NX_UW_TALL_EDGES=1: taller.
    static const bool tall_edges = std::getenv("NX_UW_TALL_EDGES") && std::getenv("NX_UW_TALL_EDGES")[0] == '1';
    const float kx = std::max(1.0f, k), ky = tall_edges ? std::max(1.0f, 1.0f / k) : 1.0f;
    if (root) {
        // The size the game gave it (followed), widened to the target when it is a screen layout.
        follow(p, p->size, fix.set, fix.base, nullptr);
        static const bool trace_roots = std::getenv("NX_UW_LAYOUT_TRACE") != nullptr;
        static std::set<uint64_t> seen_roots;
        if (trace_roots && seen_roots.insert(pane).second) {
            char name[25] = {};
            std::memcpy(name, p->name, 24);
            log("uwlayout root %llx: %s vt +%llx %.0fx%.0f", (unsigned long long)pane, name, (unsigned long long)vptr,
                double(fix.base[0]), double(fix.base[1]));
        }
        if (!is_screen_root(p, fix.base[0], fix.base[1])) return void(g_panes.erase(pane));
        const float want[2] = {kx, ky};
        follow(p, p->size, fix.set, fix.base, want);
        static const bool trace = std::getenv("NX_UW_LAYOUT_TRACE") != nullptr;  // each screen layout's tree, once
        static std::map<uint64_t, int> traced;
        if (trace && ++traced[pane] == 60) trace_tree(p, 0);
        return;
    }
    // The screen layout this pane is in (its top root, widened above), and whether a pane above it was moved or
    // scaled here already.
    uint64_t top = 0;
    bool nested = false;
    int depth = 0;
    for (const Pane* a = p->parent; a && depth < 32; a = a->parent, depth++) {
        if (!a->parent) top = uint64_t(a);
        else if (auto q = g_panes.find(uint64_t(a)); q != g_panes.end() && (q->second.tset[0] | q->second.tset[1] | q->second.set[0]))
            nested = true;
    }
    const auto r = top ? g_panes.find(top) : g_panes.end();
    if (group) {
        // A group placed at an edge of the 16:9 screen (the footer's button hints at x = +-960, a clock in a corner):
        // its place in the outer eighth of the layout (the keyboard's outer key columns, at 86%, are not), and not itself
        // as wide as the screen. Moved outward by the
        // width (or height) the target adds on that side, so it stays at the edge of the window.
        follow(p, p->translate, fix.tset, fix.tbase, nullptr);
        const Pane* parent = p->parent;
        const float pm00 = parent->global_matrix[0][0], pm11 = parent->global_matrix[1][1];
        const float gx = parent->global_matrix[0][3] + pm00 * fix.tbase[0], gy = parent->global_matrix[1][3] + pm11 * fix.tbase[1];
        float shift[2] = {0.0f, 0.0f};
        float W = 0.0f, H = 0.0f;
        if (r != g_panes.end() && !nested && std::fabs(pm00) > 1e-3f && std::fabs(pm11) > 1e-3f) {
            W = r->second.base[0] * 0.5f, H = r->second.base[1] * 0.5f;
            const float w = std::fabs(p->size[0] * pm00), h = std::fabs(p->size[1] * pm11);
            // A row of tall stripes that together are as wide as the 16:9 layout (Island Designer's red curtain: eight
            // 241-wide stripes, 1301 tall): the group is widened with the root, so the row covers the whole target.
            {
                const nn::util::IntrusiveListNode* head = &p->children;
                int n = 0, stripes = 0;
                float sum = 0.0f;
                for (const auto* node = head->next; node && node != head && n < 64; node = node->next, n++) {
                    const auto* s = reinterpret_cast<const Pane*>(uintptr_t(node) - offsetof(Pane, link));
                    const float sw = std::fabs(s->size[0] * s->scale[0] * pm00), sh = std::fabs(s->size[1] * s->scale[1] * pm11);
                    if (sh >= H * 2.0f && sw <= W * 0.6f) stripes++, sum += sw;
                }
                if (kx > 1.0f && stripes >= 4 && stripes * 4 >= n * 3 && sum >= W * 2.0f * 0.95f && std::fabs(gx) < W * 0.05f) {
                    const float want[2] = {kx, 1.0f};
                    follow(p, p->scale, fix.set, fix.base, want);
                    static const bool trace = std::getenv("NX_UW_LAYOUT_TRACE") != nullptr;
                    static std::set<uint64_t> traced;
                    if (trace && traced.insert(pane).second) {
                        char name[25] = {};
                        std::memcpy(name, p->name, 24);
                        log("uwlayout stripes %llx: %s %d stripes, %.0f wide: x%.2f", (unsigned long long)pane, name,
                            stripes, double(sum), double(kx));
                    }
                    return;
                }
                if (fix.set[0] | fix.set[1]) {  // widened before: the game's scale back
                    const float one[2] = {1.0f, 1.0f};
                    follow(p, p->scale, fix.set, fix.base, one);
                    fix.set[0] = fix.set[1] = 0;
                }
            }
            // Inside a cluster moved as one: left where it is in it.
            if (!hud && in_moved_cluster(p)) {
                if (fix.tset[0] | fix.tset[1]) {
                    const float zero[2] = {0.0f, 0.0f};
                    follow(p, p->translate, fix.tset, fix.tbase, zero, true);
                }
                g_panes.erase(pane);
                return;
            }
            const float moved = (fix.tset[0] | fix.tset[1]) ? (p->translate[0] - fix.tbase[0]) * pm00 : 0.0f;
            const bool side_ok = parent->parent != nullptr;  // not right under the layout's root
            const int side =
                !hud && kx > 1.0f && std::fabs(gx) < W * 0.5f ? cluster_side(p, pane, moved, W, H, kx, side_ok) : 0;
            if (side != 0) g_clusters[pane] = plat::monotonic_ns();
            else g_clusters.erase(pane);
            // The width the target adds on that side, times video.ui_edges (100%: at the window's edge).
            const float out = W * (kx - 1.0f) * g_ui_edge.load(std::memory_order_relaxed);
            if (side != 0) shift[0] = float(side) * out / pm00;
            else if (!align && (hud || uwl::at_edge(gx, W, w))) shift[0] = std::copysign(out, gx) / pm00;
            if (!align && uwl::at_edge(gy, H, h)) shift[1] = std::copysign(H * (ky - 1.0f), gy) / pm11;
            static const bool trace_moves = std::getenv("NX_UW_LAYOUT_TRACE") != nullptr;  // each moved group, once
            static std::set<uint64_t> moved_traced;
            if (trace_moves && (shift[0] != 0.0f || shift[1] != 0.0f) && moved_traced.insert(pane).second) {
                char n0[25] = {}, n1[25] = {}, n2[25] = {};
                std::memcpy(n0, p->name, 24);
                std::memcpy(n1, parent->name, 24);
                if (parent->parent) std::memcpy(n2, parent->parent->name, 24);
                log("uwlayout move %llx%s: %s at %.0f,%.0f size %.0fx%.0f base %02x hud %d | parent %s at %.0f,%.0f size "
                    "%.0fx%.0f base %02x | grandparent %s at %.0f,%.0f", (unsigned long long)pane, g_clusters.count(pane) ? " (cluster)" : "", n0, double(gx),
                    double(gy), double(w), double(h), p->base_position, int(hud), n1,
                    double(parent->global_matrix[0][3]), double(parent->global_matrix[1][3]), double(parent->size[0]),
                    double(parent->size[1]), parent->base_position, n2,
                    parent->parent ? double(parent->parent->global_matrix[0][3]) : 0.0,
                    parent->parent ? double(parent->parent->global_matrix[1][3]) : 0.0);
                trace_siblings(p);
            }
        }
        // Left in place (#121), all but the HUD panes found by name above: a group under a pane named in NX_UW_KEEP;
        // while the game's keyboard is up, one short of the very edge (its keys: Backspace and Enter sit past 88%);
        // one on a panel that does not reach that edge (nvn_uw_layout.h on_inner_panel: the keyboard's, the
        // inventory's and the map's right-hand items).
        if (!hud && (shift[0] != 0.0f || shift[1] != 0.0f)) {
            static const std::vector<std::string> keep = uwl::parse_names(std::getenv("NX_UW_KEEP"));
            const char* why = nullptr;
            char panel_name[25] = {};
            int up = 0;
            for (const Pane* a = p; a && !why && !keep.empty() && up < 32; a = a->parent, up++)
                if (uwl::listed(a->name, keep)) why = "NX_UW_KEEP";
            if (!why && keyboard_up()) {
                if (!uwl::at_outer_edge(gx, W)) shift[0] = 0.0f;
                if (!uwl::at_outer_edge(gy, H)) shift[1] = 0.0f;
                if (shift[0] == 0.0f && shift[1] == 0.0f) why = "the keyboard is up";
            }
            const uint64_t now = plat::monotonic_ns();
            // The menus' pointer hand is a layout of its own over them (N_Select_00 > W_Resize_00 > N_Normal_00 >
            // N_Cursor_00): a group that is it, holds it or is in it stays on any layout's panel. Other groups only
            // on their own layout's: a menu fading in over Island Designer held its guides at the 16:9 place while
            // it opened and closed (they jumped in and back out at each change of tool).
            bool pointer = false;
            for (const Pane* a = p; a && !pointer; a = a->parent) pointer = std::memcmp(a->name, "N_Cursor", 8) == 0;
            const nn::util::IntrusiveListNode* kids = &p->children;
            int looked = 0;
            for (const auto* node = kids->next; !pointer && node && node != kids && looked < 16;
                 node = node->next, looked++)
                pointer = std::memcmp(reinterpret_cast<const Pane*>(uintptr_t(node) - offsetof(Pane, link))->name,
                                      "N_Cursor", 8) == 0;
            for (auto it2 = g_panels.begin(); !why && it2 != g_panels.end();) {
                const PanelSeen& ps = it2->second;
                if (now - ps.at > kPanelAge * 8) {  // long gone (its layout closed): forgotten
                    it2 = g_panels.erase(it2);
                    continue;
                }
                const bool mine = std::find(std::begin(ps.above), std::end(ps.above), pane) != std::end(ps.above);
                if ((pointer || ps.top == top) && now - ps.at <= kPanelAge && !mine &&
                    uwl::on_inner_panel(gx, gy, ps.rect, W, H)) {
                    why = "on a panel";
                    std::memcpy(panel_name, ps.name, 24);
                }
                ++it2;
            }
            if (why) {
                shift[0] = shift[1] = 0.0f;
                static const bool trace = std::getenv("NX_UW_LAYOUT_TRACE") != nullptr;
                static std::set<uint64_t> traced;
                if (trace && traced.insert(pane).second) {
                    char name[25] = {};
                    std::memcpy(name, p->name, 24);
                    log("uwlayout keep %llx: %s at %.0f,%.0f: %s %s", (unsigned long long)pane, name, double(gx), double(gy),
                        why, panel_name);
                }
            }
        }
        if (shift[0] == 0.0f && shift[1] == 0.0f) {
            if (fix.tset[0] | fix.tset[1]) {  // moved before: the game's place back
                const float zero[2] = {0.0f, 0.0f};
                follow(p, p->translate, fix.tset, fix.tbase, zero, true);
                std::lock_guard bl(g_band_lock);
                g_bands.erase(pane);
            }
            g_panes.erase(pane);
            return;
        }
        follow(p, p->translate, fix.tset, fix.tbase, shift, true);
        // Where it now draws, across the squeezed axis: the scissors that may open to the target's edge (#103).
        uwl::Band band;
        band.axis = shift[0] != 0.0f ? 0 : 1;
        const bool y_span = band.axis == 0;  // moved sideways: its rows
        band.side = y_span ? (gx < 0.0f ? -1 : 1) : (gy > 0.0f ? -1 : 1);  // normalized y runs down
        float lo = y_span ? gy : gx, hi = lo;
        int budget = 128;
        subtree_span(p, y_span, lo, hi, 0, budget);
        uwl::normalized(lo, hi, y_span ? H : W, y_span, band.lo, band.hi);
        {
            std::lock_guard bl(g_band_lock);
            g_bands[pane] = {band, plat::monotonic_ns()};
        }
        static const bool trace = std::getenv("NX_UW_LAYOUT_TRACE") != nullptr;
        static std::set<uint64_t> traced;
        if (trace && traced.insert(pane).second) {
            char name[25] = {};
            std::memcpy(name, p->name, 24);
            log("uwlayout edge %llx: %s%s at %.0f,%.0f moved %.0f,%.0f, band %c%+d %.2f-%.2f", (unsigned long long)pane, name,
                hud ? " (HUD)" : "", double(gx), double(gy), double(shift[0]), double(shift[1]), y_span ? 'y' : 'x',
                band.side, double(band.lo), double(band.hi));
        }
        return;
    }
    const float ty = std::max(1.0f, 1.0f / k);  // backgrounds cover the whole target, however tall
    // A picture or window that covered the whole 16:9 layout last frame (its global matrix, layout units), under
    // no other such pane: scaled up about its middle to cover the target.
    follow(p, p->scale, fix.set, fix.base, nullptr);
    follow(p, p->translate, fix.tset, fix.tbase, nullptr);
    const float w = p->size[0], h = p->size[1];
    const uint8_t basepos = p->base_position;
    const float cx = (basepos & 3) == 1 ? w * 0.5f : (basepos & 3) == 2 ? -w * 0.5f : 0.0f;  // the middle, from the
    const float cy = (basepos >> 2 & 3) == 1 ? -h * 0.5f : (basepos >> 2 & 3) == 2 ? h * 0.5f : 0.0f;  // base point
    bool full = r != g_panes.end() && !nested, wide = false, tall = false, side = false;
    float side_f = 1.0f;  // a side band's horizontal scale
    if (full) {
        const float m00 = p->global_matrix[0][0], m03 = p->global_matrix[0][3], m11 = p->global_matrix[1][1], m13 = p->global_matrix[1][3];
        const float hw = std::fabs(m00) * w * 0.5f, hh = std::fabs(m11) * h * 0.5f;
        const float mx = m03 + m00 * cx, my = m13 + m11 * cy;  // its middle in the layout
        // (90%: a background under a pane an animation scales to 0.94 counts as one)
        const float W = r->second.base[0] * 0.45f, H = r->second.base[1] * 0.45f;
        auto tall_cover = [](float my, float hh, float H) { return my - hh <= -H && my + hh >= H && hh < H * 4; };
        wide = mx - hw <= -W && mx + hw >= W && hw < W * 4;
        tall = tall_cover(my, hh, H);
        // A band only when it is thin and at an edge (the cutscene bars, 342 rows), not a 600-row panel.
        if (wide && !tall && hh > H * 0.7f) wide = false;
        if (tall && !wide && hw > W * 0.7f) tall = false;
        full = (wide && kx > 1.0f) || (tall && ty > 1.0f) || (wide && tall);
        // Already as large as the whole target on the axes that grew (the NookPhone's 2940x2272 frame around its
        // screen, a glow scaled up by its animation): scaling it moved its cut-out off the phone, a dark band beside it.
        // Its own size, without the scale written here last frame: with it, a 1920-wide background covered exactly
        // as much as the target, was taken for one already that large and given its own scale back, every other frame
        // (the sides of loading screens and menus flickered at 21:9).
        const float TW = r->second.base[0] * 0.5f * kx, TH = r->second.base[1] * 0.5f * ty;
        const float hw1 = hw / fix.applied[0], hh1 = hh / fix.applied[1];
        if (full && (kx <= 1.0f || (mx - hw1 <= -TW && mx + hw1 >= TW)) &&
            (ty <= 1.0f || (my - hh1 <= -TH && my + hh1 >= TH)))
            full = false;
        // A band as tall as the layout on one side (to the middle at most), past its edge (the circle wipe's P_L_00 /
        // P_R_00, 1019 wide, to 1125 of 960; they meet in the middle when it closes): stretched outward about its inner edge, so its outer edge passes the target's by as much. The
        // squeeze left the scene showing beside it.
        const float cur = fix.base[0] != 0.0f ? p->scale[0] / fix.base[0] : 1.0f;
        const float hw0 = cur > 0.0f ? hw / cur : hw, half = r != g_panes.end() ? r->second.base[0] * 0.5f : 0.0f;
        if (!full && r != g_panes.end() && !nested && kx > 1.0f && !wide && tall_cover(my, hh, H) && m00 > 0.0f &&
            hw0 > 1.0f && (mx < 0.0f ? -(mx - hw) : mx + hw) >= half && (mx < 0.0f ? mx + hw : hw - mx) <= half * 0.05f) {
            side = full = true;
            side_f = 1.0f + half * (kx - 1.0f) / (2.0f * hw0);
        }
        static const bool trace = std::getenv("NX_UW_LAYOUT_TRACE") != nullptr;
        static std::set<uint64_t> traced;
        if (trace && !full && w >= 1000.0f && traced.insert(pane).second) {
            char name[25] = {};
            std::memcpy(name, p->name, 24);
            log("uwlayout large %llx: %s vt +%llx %.0fx%.0f mid %.0f,%.0f half %.0fx%.0f", (unsigned long long)pane, name,
                (unsigned long long)vptr, double(w), double(h), double(mx), double(my), double(hw), double(hh));
        }
        // Left at its size and shown: a panel the groups on it stay with (#121), when it is one.
        const uwl::Rect rect{mx - hw, my - hh, mx + hw, my + hh};
        if (!full && (p->flags & 1) && p->global_alpha && std::memcmp(p->name, "L_Mask", 6) != 0 &&
            uwl::is_panel(rect, r->second.base[0] * 0.5f, r->second.base[1] * 0.5f)) {
            PanelSeen& ps = g_panels[pane];
            const bool fresh = ps.at == 0;
            ps.top = top, ps.rect = rect, ps.at = plat::monotonic_ns();
            int n = 0;
            for (const Pane* a = p->parent; a && n < 8; a = a->parent) ps.above[n++] = uint64_t(a);
            std::fill(std::begin(ps.above) + n, std::end(ps.above), uint64_t(0));
            std::memcpy(ps.name, p->name, 24);
            static const bool trace_panels = std::getenv("NX_UW_LAYOUT_TRACE") != nullptr;
            if (trace_panels && fresh)
                log("uwlayout panel %llx: %s %.0f..%.0f x %.0f..%.0f", (unsigned long long)pane, ps.name, double(rect.x0),
                    double(rect.x1), double(rect.y0), double(rect.y1));
        } else if (!g_panels.empty()) {
            g_panels.erase(pane);
        }
    }
    if (!full) {
        if (fix.set[0]) {  // scaled before (another aspect, or no longer full-screen): the game's values back
            const float one[2] = {1.0f, 1.0f}, zero[2] = {0.0f, 0.0f};
            follow(p, p->scale, fix.set, fix.base, one);
            follow(p, p->translate, fix.tset, fix.tbase, zero, true);
        }
        g_panes.erase(pane);
        return;
    }
    // As large as the layout: scaled evenly to cover the target. As wide (or as tall) only, a band at an edge (the
    // cutscene bars): stretched along it.
    // DEBUG uw_cover file: a factor on the cover scale (A/B while the game runs)
    static float dbg = 1.0f;
    static uint64_t dbg_next = 0;
    if (plat::debug_files() && plat::monotonic_ns() >= dbg_next) {
        dbg_next = plat::monotonic_ns() + 1'000'000'000;
        float f = 1.0f;
        if (FILE* fp = plat::fopen_utf8(plat::data_root() + "/uw_cover", "rb")) {
            if (std::fscanf(fp, "%f", &f) != 1) f = 1.0f;
            std::fclose(fp);
        }
        dbg = f;
    }
    const float cover = std::max(kx, ty) * dbg;
    float want[2] = {wide && tall ? cover : wide ? kx : 1.0f, wide && tall ? cover : tall ? ty : 1.0f};
    float shift[2] = {-(want[0] - 1.0f) * fix.base[0] * cx, -(want[1] - 1.0f) * fix.base[1] * cy};  // middle kept
    if (side) {  // the inner edge kept (local x: cx + w / 2 on the left side, cx - w / 2 on the right)
        const float inner = cx + (p->global_matrix[0][3] + p->global_matrix[0][0] * cx < 0.0f ? w : -w) * 0.5f;
        want[0] = side_f, want[1] = 1.0f;
        shift[0] = (1.0f - side_f) * fix.base[0] * inner, shift[1] = 0.0f;
    }
    follow(p, p->scale, fix.set, fix.base, want);
    follow(p, p->translate, fix.tset, fix.tbase, shift, true);
    fix.applied[0] = side ? 1.0f : want[0], fix.applied[1] = side ? 1.0f : want[1];  // side bands: `cur` above
    static const bool trace = std::getenv("NX_UW_LAYOUT_TRACE") != nullptr;
    static std::set<uint64_t> traced;
    if (trace && traced.insert(pane).second) {
        char name[25] = {};
        std::memcpy(name, p->name, 24);
        log("uwlayout cover %llx: %s %.0fx%.0f base %02x x%.2f", (unsigned long long)pane, name, double(w), double(h), basepos, double(cover));
    }
}
}  // namespace
NX_HOOK(0x27d4c0, pane_calculate);

PerThread<UwTarget> g_uw;

void uw_span(int32_t& x, int32_t& w, uint32_t extent, float f) {
    int64_t x0 = std::llround(double(x) * f);
    int64_t ww = std::llround(double(std::max(0, w)) * f);
    if (std::llabs(int64_t(extent) - ww) <= 2 && x == 0) ww = extent;  // the whole target
    if (x0 + ww > int64_t(extent)) ww = std::max<int64_t>(0, int64_t(extent) - x0);
    x = int32_t(x0), w = int32_t(ww);
}

void uw_scissor_squeezed(int32_t& p, int32_t& n, uint32_t extent, float f, float s, int axis, float cross_lo, float cross_hi) {
    // NX_UW_SCISSOR=all: every side at the guest's edge opens (as 0.13.0's test build did); =none: none does.
    static const std::string mode = std::getenv("NX_UW_SCISSOR") ? std::getenv("NX_UW_SCISSOR") : "";
    const double guest = double(extent) / f;
    const bool lo_edge = p <= 0, hi_edge = double(p) + n >= guest - 1.0;
    bool open_lo = false, open_hi = false;
    if (lo_edge != hi_edge && mode != "none") {
        if (mode == "all") {
            open_lo = lo_edge, open_hi = hi_edge;
        } else {
            std::vector<uwl::Band> bands;
            {
                const uint64_t now = plat::monotonic_ns();
                std::lock_guard lk(g_band_lock);
                for (auto it = g_bands.begin(); it != g_bands.end();) {
                    if (now - it->second.at > kBandAge) {
                        it = g_bands.erase(it);
                        continue;
                    }
                    bands.push_back(it->second.band);
                    ++it;
                }
            }
            open_lo = lo_edge && uwl::band_opens(bands, axis, -1, cross_lo, cross_hi);
            open_hi = hi_edge && uwl::band_opens(bands, axis, +1, cross_lo, cross_hi);
        }
        static const bool trace = std::getenv("NX_UW_LAYOUT_TRACE") != nullptr;
        static std::atomic<int> traced{0};
        if (trace && traced.fetch_add(1, std::memory_order_relaxed) < 40)
            log("uwscissor axis %d %s side, across %.2f-%.2f: %s", axis, lo_edge ? "low" : "high", double(cross_lo),
                double(cross_hi), open_lo || open_hi ? "opened to the target's edge" : "kept at the 16:9 edge");
    }
    uwl::squeezed_span(p, n, extent, f, s, open_lo, open_hi);
}

namespace {
std::mutex g_ui_lock;
std::set<const ShaderInfo*> g_ui_vs;
}  // namespace
void uw_ui_vertex_shader(const ShaderInfo* vs) {
    std::lock_guard lk(g_ui_lock);
    if (g_ui_vs.insert(vs).second) log("nvn: screen scale: UI vertex shader %s", vs->hash.c_str());
}
bool uw_is_ui_vertex_shader(const ShaderInfo* vs) {
    std::lock_guard lk(g_ui_lock);
    return g_ui_vs.count(vs) != 0;
}

bool uw_vs_scaled(const ShaderInfo* vs) {
    static std::map<const ShaderInfo*, bool> cache;
    static const std::string off = std::getenv("NX_UW_NOSCALE") ? std::getenv("NX_UW_NOSCALE") : "";
    static const std::string only = std::getenv("NX_UW_SCALE") ? std::getenv("NX_UW_SCALE") : "";
    static PerThread<std::unordered_map<const ShaderInfo*, bool>*> front_pt;  // the thread's own answers, no lock
    auto*& front = *front_pt;
    if (!front) front = new std::unordered_map<const ShaderInfo*, bool>();
    if (auto f = front->find(vs); f != front->end()) return f->second;
    std::lock_guard lk(cache_mutex());  // the parallel replay's workers too (docs/PARALLEL_REPLAY.md)
    auto it = cache.find(vs);
    if (it != cache.end()) return (*front)[vs] = it->second;
    bool scaled = false;
    for (const DescriptorBinding& b : vs->refl.bindings)
        if (b.type == DescriptorType::UniformBuffer && b.name != "support_buffer") scaled = true;
    if (!off.empty() && off.find(vs->hash) != std::string::npos) scaled = false;
    if (!only.empty()) scaled = only.find(vs->hash) != std::string::npos;
    return cache[vs] = scaled;
}


// ---- gl_Position.xy * spec constants (modelled on patch_clip_z, nvn_spirv_clip.cpp) ----------------------------------

namespace {
enum : uint32_t {
    OpEntryPoint = 15, OpTypeInt = 21, OpTypeFloat = 22, OpTypeVector = 23, OpTypePointer = 32, OpSpecConstant = 50,
    OpFunction = 54, OpFunctionEnd = 56, OpVariable = 59, OpLoad = 61, OpStore = 62, OpAccessChain = 65,
    OpDecorate = 71, OpMemberDecorate = 72, OpCompositeExtract = 81, OpCompositeInsert = 82, OpConstant = 43,
    OpFMul = 133, OpReturn = 253, OpStructType = 30,
    DecorationBuiltIn = 11, DecorationSpecId = 1, BuiltInPosition = 0, StorageOutput = 3, ModelVertex = 0,
};
bool is_header_op(uint32_t op) {  // before the types: capabilities .. annotations
    switch (op) {
        case 17: case 10: case 11: case 14: case 15: case 16: case 330: case 3: case 4: case 5: case 6: case 7: case 8:
        case 71: case 72: case 73: case 74: case 75: return true;
        default: return false;
    }
}
struct Inst { size_t at; uint32_t op, len; };
bool split(const std::vector<uint32_t>& in, std::vector<Inst>& insts) {
    if (in.size() < 5) return false;
    for (size_t i = 5; i < in.size();) {
        uint32_t len = in[i] >> 16;
        if (!len || i + len > in.size()) return false;
        insts.push_back({i, in[i] & 0xffff, len});
        i += len;
    }
    return true;
}
}  // namespace

bool patch_x_scale(const std::vector<uint32_t>& in, std::vector<uint32_t>& out) {
    std::vector<Inst> insts;
    if (!split(in, insts)) return false;
    uint32_t bound = in[3], entry = 0, f32 = 0, u32 = 0, v4f = 0, ptr_v4f = 0, zero = 0;
    uint32_t block = 0, member = 0, position_var = 0;
    std::map<uint32_t, uint32_t> struct_ptr;
    size_t first_function = in.size(), first_type = in.size();
    for (const Inst& n : insts) {
        const uint32_t* w = &in[n.at];
        if (first_type == in.size() && !is_header_op(n.op)) first_type = n.at;
        if (n.op == OpEntryPoint && n.len >= 3 && w[1] == ModelVertex && !entry) entry = w[2];
        else if (n.op == OpMemberDecorate && n.len >= 5 && w[3] == DecorationBuiltIn && w[4] == BuiltInPosition)
            block = w[1], member = w[2];
        else if (n.op == OpDecorate && n.len >= 4 && w[2] == DecorationBuiltIn && w[3] == BuiltInPosition)
            position_var = w[1];
        else if (n.op == OpTypeFloat && n.len == 3 && w[2] == 32) f32 = w[1];
        else if (n.op == OpTypeInt && n.len == 4 && w[2] == 32 && w[3] == 0) u32 = w[1];
        else if (n.op == OpTypeVector && n.len == 4 && w[2] == f32 && w[3] == 4) v4f = w[1];
        else if (n.op == OpTypePointer && n.len == 4 && w[2] == StorageOutput) {
            if (w[3] == v4f && v4f) ptr_v4f = w[1];
            struct_ptr[w[1]] = w[3];
        } else if (n.op == OpConstant && n.len == 4 && u32 && w[1] == u32 && w[3] == member) {
            zero = w[2];
        } else if (n.op == OpFunction && first_function == in.size()) {
            first_function = n.at;
        }
    }
    if (!entry || !f32 || !v4f || first_type == in.size()) return false;
    uint32_t var = 0;
    for (const Inst& n : insts) {
        const uint32_t* w = &in[n.at];
        if (n.op != OpVariable || n.len < 4 || w[3] != StorageOutput) continue;
        auto p = struct_ptr.find(w[1]);
        if (p == struct_ptr.end()) continue;
        if (block && p->second == block) var = w[2];
        if (!block && w[2] == position_var && p->second == v4f) var = w[2];
    }
    if (!var) return false;
    uint32_t spec_x = bound++, spec_y = bound++;
    std::vector<uint32_t> globals;
    if (!ptr_v4f) ptr_v4f = bound++, globals.insert(globals.end(), {(4u << 16) | OpTypePointer, ptr_v4f, StorageOutput, v4f});
    if (block) {
        if (!u32) u32 = bound++, globals.insert(globals.end(), {(4u << 16) | OpTypeInt, u32, 32, 0});
        if (!zero) zero = bound++, globals.insert(globals.end(), {(4u << 16) | OpConstant, u32, zero, member});
    }
    globals.insert(globals.end(), {(4u << 16) | OpSpecConstant, f32, spec_x, 0x3f800000u});
    globals.insert(globals.end(), {(4u << 16) | OpSpecConstant, f32, spec_y, 0x3f800000u});

    out.assign(in.begin(), in.begin() + 5);
    uint32_t function = 0;
    int returns = 0;
    for (const Inst& n : insts) {
        const uint32_t* w = &in[n.at];
        if (n.at == first_type) {
            out.insert(out.end(), {(4u << 16) | OpDecorate, spec_x, DecorationSpecId, 0u});
            out.insert(out.end(), {(4u << 16) | OpDecorate, spec_y, DecorationSpecId, 1u});
        }
        if (n.at == first_function) out.insert(out.end(), globals.begin(), globals.end());
        if (n.op == OpFunction) function = w[2];
        if (n.op == OpReturn && function == entry) {
            uint32_t p = var;
            if (block) {
                p = bound++;
                out.insert(out.end(), {(5u << 16) | OpAccessChain, ptr_v4f, p, var, zero});
            }
            uint32_t v = bound++, x = bound++, mx = bound++, y = bound++, my = bound++, r1 = bound++, r = bound++;
            out.insert(out.end(), {(4u << 16) | OpLoad, v4f, v, p});
            out.insert(out.end(), {(5u << 16) | OpCompositeExtract, f32, x, v, 0});
            out.insert(out.end(), {(5u << 16) | OpFMul, f32, mx, x, spec_x});
            out.insert(out.end(), {(5u << 16) | OpCompositeExtract, f32, y, v, 1});
            out.insert(out.end(), {(5u << 16) | OpFMul, f32, my, y, spec_y});
            out.insert(out.end(), {(6u << 16) | OpCompositeInsert, v4f, r1, mx, v, 0});
            out.insert(out.end(), {(6u << 16) | OpCompositeInsert, v4f, r, my, r1, 1});
            out.insert(out.end(), {(3u << 16) | OpStore, p, r});
            returns++;
        }
        if (n.op == OpFunctionEnd) function = 0;
        out.insert(out.end(), w, w + n.len);
    }
    if (!returns) return false;
    out[3] = bound;
    return true;
}

}  // namespace nx::nvn
