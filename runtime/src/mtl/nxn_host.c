// What nxnative's NVN -> Metal layer (third_party/nxnative, MIT) asks of its host, in Dodo terms (docs/NATIVE_METAL.md,
// iPhone step 2). nxnative's own host runs the game's machine code itself; here the game is recompiled, so most of
// these are reports or hooks with nothing to do. The rest: the clock, the log (nx.log), the CAMetalLayer, and the
// write-protection hooks of its dirty-page tracking (nvn_dirty.c), which platform_mac.cpp's crash handler and the
// host's writes into guest memory call (nxn_bridge.cpp).
#include <stdarg.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#define DM_LOG_IMPL
#include "../../../third_party/nxnative/dm/host/dm.h"

// nxn_bridge.cpp
void nx_nxn_log_line(const char* line);
void* nx_nxn_metal_layer(void);

uint64_t g_t0_ns;
_Atomic uint64_t dm_present_ns;
module_t* g_mod;  // no modules of nxnative's kind: module_of finds none, and its callers name the caller "?"
int g_nmod;

uint64_t now_ns(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }

void dm_log(const char* fmt, ...) {
    char buf[2048];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    nx_nxn_log_line(buf);
}

module_t* module_of(const void* p) {
    (void)p;
    return NULL;
}

void* front_metal_layer(void) { return nx_nxn_metal_layer(); }

// ---- write protection (nvn_dirty.c) ----
static int (*g_fault_hook)(void* addr, int is_write, void* uc);
static void (*g_write_prep)(void* addr, size_t len);
void dm_fault_hook_register(int (*fn)(void* addr, int is_write, void* uc)) { g_fault_hook = fn; }
void dm_guest_write_prep_register(void (*fn)(void* addr, size_t len)) { g_write_prep = fn; }
void dm_guest_write_prepare(void* addr, size_t len) {
    if (g_write_prep && len) g_write_prep(addr, len);
}
// The crash handler's first question on SIGSEGV / SIGBUS: 1 if the fault was a store into a page the layer protects
// (now writable again: the store retries).
int nx_nxn_fault(void* addr, int is_write, void* uc) { return g_fault_hook ? g_fault_hook(addr, is_write, uc) : 0; }

// ---- reports and hooks with nothing to do here ----
static void (*g_res_report)(uint32_t tick, const char* why);
void dm_res_report_register(void (*fn)(uint32_t tick, const char* why)) { g_res_report = fn; }
void crash_set_wait_dump(void (*fn)(void)) { (void)fn; }
void dm_backtrace(uint64_t fp) { (void)fp; }
void dm_device_share(const void* p, uint64_t size, int share) { (void)p, (void)size, (void)share; }
int dm_guest_file_active(void) { return 0; }
int dm_native_window_offscreen(const void* native) {
    (void)native;
    return 0;
}
void dm_vi_frame_queued(uint64_t frame, uint64_t at, uint64_t target, uint64_t period) {
    (void)frame, (void)at, (void)target, (void)period;
}
void dm_vi_frame_ticket(uint64_t frame, uint64_t presented) { (void)frame, (void)presented; }
void dm_vi_layer_crop(int c[4]) { c[0] = c[1] = c[2] = c[3] = 0; }

// The FPS counter over the Metal picture (ios_overlay.mm): frames presented
static _Atomic uint64_t g_presents;
void nx_nxn_presented(void) { atomic_fetch_add_explicit(&g_presents, 1, memory_order_relaxed); }
uint64_t nx_nxn_present_count(void) { return atomic_load_explicit(&g_presents, memory_order_relaxed); }
