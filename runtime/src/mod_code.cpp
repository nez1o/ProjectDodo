// Code mods in the player (mod_code.h).
#include "mod_code.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <thread>
#include <tuple>

#include <nx/guest.h>

#include "platform.h"

#if defined(__linux__)
#include <sys/mman.h>
#include <unistd.h>
#elif defined(_WIN32)
#include <windows.h>
#endif

namespace nx::mod_code {

namespace {

// ---- shared memory: module memory that can be viewed a second time elsewhere --------------------------------------
// Linux: a memfd per module, views mmap'ed over the reservations. Windows: a pagefile-backed section per module, views
// mapped into placeholders (VirtualAlloc2 / MapViewOfFile3 / UnmapViewOfFile2, Windows 10 1803 and newer, looked up at
// run time): the module range and the window are placeholders while plugins are loaded.
#if defined(__linux__)
using Shared = int;
constexpr Shared kNoShared = -1;
bool shared_supported() { return true; }
bool shared_placeholder(uint64_t addr, uint64_t size, bool replace) {
    (void)replace;  // mmap MAP_FIXED takes over whatever reservation is there
    return plat::reserve(addr, size) || replace;
}
Shared shared_create(const char* name, uint64_t size) {
    int fd = memfd_create(name, MFD_CLOEXEC);
    if (fd >= 0 && ftruncate(fd, off_t(size)) != 0) close(fd), fd = -1;
    return fd;
}
bool shared_map(Shared h, uint64_t off, uint64_t addr, uint64_t size) {
    return mmap(reinterpret_cast<void*>(addr), size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, h, off_t(off)) !=
           MAP_FAILED;
}
void shared_unmap(uint64_t addr, uint64_t size) {
    mmap(reinterpret_cast<void*>(addr), size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0);
}
#elif defined(_WIN32)
#ifndef MEM_RESERVE_PLACEHOLDER
#define MEM_RESERVE_PLACEHOLDER 0x00040000
#endif
#ifndef MEM_REPLACE_PLACEHOLDER
#define MEM_REPLACE_PLACEHOLDER 0x00004000
#endif
#ifndef MEM_PRESERVE_PLACEHOLDER
#define MEM_PRESERVE_PLACEHOLDER 0x00000002
#endif
using Shared = HANDLE;
const Shared kNoShared = nullptr;
using VirtualAlloc2Fn = PVOID(WINAPI*)(HANDLE, PVOID, SIZE_T, ULONG, ULONG, void*, ULONG);
using MapViewOfFile3Fn = PVOID(WINAPI*)(HANDLE, HANDLE, PVOID, ULONG64, SIZE_T, ULONG, ULONG, void*, ULONG);
using UnmapViewOfFile2Fn = BOOL(WINAPI*)(HANDLE, PVOID, ULONG);
struct WinApi {
    VirtualAlloc2Fn alloc2 = nullptr;
    MapViewOfFile3Fn map3 = nullptr;
    UnmapViewOfFile2Fn unmap2 = nullptr;
    WinApi() {
        if (HMODULE k = GetModuleHandleW(L"kernelbase.dll")) {
            alloc2 = reinterpret_cast<VirtualAlloc2Fn>(reinterpret_cast<void*>(GetProcAddress(k, "VirtualAlloc2")));
            map3 = reinterpret_cast<MapViewOfFile3Fn>(reinterpret_cast<void*>(GetProcAddress(k, "MapViewOfFile3")));
            unmap2 = reinterpret_cast<UnmapViewOfFile2Fn>(reinterpret_cast<void*>(GetProcAddress(k, "UnmapViewOfFile2")));
        }
    }
};
const WinApi& win() {
    static WinApi w;
    return w;
}
bool shared_supported() { return win().alloc2 && win().map3 && win().unmap2; }
// [addr, addr + size) as one placeholder; replace: a reservation made there before (memory_init's) goes first
bool shared_placeholder(uint64_t addr, uint64_t size, bool replace) {
    if (!shared_supported()) return false;
    if (replace) VirtualFree(reinterpret_cast<void*>(addr), 0, MEM_RELEASE);
    return win().alloc2(GetCurrentProcess(), reinterpret_cast<void*>(addr), size, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER,
                        PAGE_NOACCESS, nullptr, 0) == reinterpret_cast<void*>(addr);
}
Shared shared_create(const char*, uint64_t size) {
    return CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE | SEC_COMMIT, DWORD(size >> 32), DWORD(size),
                              nullptr);
}
bool shared_map(Shared h, uint64_t off, uint64_t addr, uint64_t size) {
    // the placeholder split so that the view's range is one (fails, harmlessly, when it is one already)
    VirtualFree(reinterpret_cast<void*>(addr), size, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER);
    return win().map3(h, GetCurrentProcess(), reinterpret_cast<void*>(addr), off, size, MEM_REPLACE_PLACEHOLDER,
                      PAGE_READWRITE, nullptr, 0) == reinterpret_cast<void*>(addr);
}
void shared_unmap(uint64_t addr, uint64_t) {
    win().unmap2(GetCurrentProcess(), reinterpret_cast<void*>(addr), MEM_PRESERVE_PLACEHOLDER);  // a placeholder again
}
#else
using Shared = int;
constexpr Shared kNoShared = -1;
bool shared_supported() { return false; }
bool shared_placeholder(uint64_t, uint64_t, bool) { return false; }
Shared shared_create(const char*, uint64_t) { return kNoShared; }
bool shared_map(Shared, uint64_t, uint64_t, uint64_t) { return false; }
void shared_unmap(uint64_t, uint64_t) {}
#endif

struct Region {
    std::string name;
    uint64_t base = 0, size = 0;
    Shared h = kNoShared;
};

struct View {
    uint64_t dst = 0, size = 0;
};

std::mutex g_lock;
std::vector<Region> g_regions;
std::vector<View> g_views;
bool g_plugins = false;
bool g_shared_modules = false;  // the module range can hold shared views (prepare_for_plugins)
size_t g_maps = 0;

// The rtld stand-in, just below main: a header ("b +8", MOD0's offset), MOD0, an empty .dynamic. Three pages: code,
// read-only, data, as exlaunch's scan wants a module to look.
constexpr uint64_t kRtldBase = kModuleBase - 0x10000;
// A window of free address space between the heap and the alias region (runtime.h): libnx's virtmemFindAslr picks
// random addresses in the address space that are free, and Dodo reports little else as free.
constexpr uint64_t kWindowBase = kGuestShift + 0x5200000000ull;
constexpr uint64_t kWindowSize = 0x500000000ull;

// what the journal already has, and what the recompiled code has (.import/mod_code_compiled.tsv)
using Key = std::tuple<std::string, uint64_t, uint32_t>;  // module, offset, word
std::set<Key> g_journal, g_compiled;
bool g_journal_read = false;

std::string journal_path() { return plat::data_root() + "/.import/mod_code.tsv"; }
std::string compiled_path() { return plat::data_root() + "/.import/mod_code_compiled.tsv"; }

void read_set(const std::string& path, std::set<Key>& out) {
    std::ifstream in(path);
    std::string line;
    while (std::getline(in, line)) {
        if (line.empty() || line[0] == '#') continue;
        std::istringstream ls(line);
        std::string module, off, word;
        if (!(ls >> module >> off >> word) || module == "entry") continue;
        out.insert({module, std::stoull(off, nullptr, 16), uint32_t(std::stoul(word, nullptr, 16))});
    }
}

}  // namespace

bool commit_module(const char* name, uint64_t base, uint64_t size) {
    if (g_plugins && g_shared_modules) {
        Shared h = shared_create(name, size);
        if (h != kNoShared && shared_map(h, 0, base, size)) {
            std::lock_guard lk(g_lock);
            g_regions.push_back({name, base, size, h});
            return true;
        }
        log("mod code: %s cannot be a shared mapping: code mods cannot change it", name);
    }
    return commit(base, size);
}

bool plugins_loaded() { return g_plugins; }

// A plugin picks addresses for its views: only the window is offered to it. Everything else (nn::os mapping shared
// memory, transfer memory and stacks at random free addresses) is never offered the window: on Windows it is a
// placeholder, which only views can replace, so commit() fails there and the first write faults (nn::time's shared
// memory, mapped at 548bf56000 during nn::init, crashed every start with plugins loaded).
VmInfo query_for(uint64_t pc, uint64_t addr, VmInfo v) {
    if (!g_plugins || v.state != kMemFree) return v;
    const bool in_window = addr >= kWindowBase && addr < kWindowBase + kWindowSize;
    const LoadedModule* m = module_at(pc);
    const bool plugin =
        m && std::strncmp(m->info->name, "subsdk", 6) == 0 && std::strcmp(m->info->name, "subsdk0") != 0;
    if (plugin != in_window) v.state = kMemInaccessible;
    return v;
}

uint64_t rtld_symbol(const char* name) {
    const uint64_t data = kRtldBase + 0x2000;
    if (std::strcmp(name, "_ZN2nn2ro6detail15g_pAutoLoadListE") == 0) return data + 0x400;  // {front, back}: itself
    if (std::strcmp(name, "_ZN2nn2ro6detail35g_LookupGlobalManualFunctionPointerE") == 0) return data + 0x420;  // null
    return 0;
}

void prepare_for_plugins() {
    g_plugins = true;
    // the module range (reserved by memory_init) where shared module memory goes, and the free window for views
    g_shared_modules = shared_supported() && shared_placeholder(kModuleBase, 0x20000000, true);
    if (!g_shared_modules) log("mod code: module memory cannot be shared here: code mods that write code will not work");
    if (shared_placeholder(kWindowBase, kWindowSize, false)) vm_set(kWindowBase, kWindowSize, kMemFree, 0);
    else log("mod code: the window for code views at %llx is in use", (unsigned long long)kWindowBase);
    // the rtld stand-in
    if (!plat::reserve(kRtldBase, 0x10000) || !commit(kRtldBase, 0x3000)) {
        log("mod code: no room for the rtld stand-in at %llx", (unsigned long long)kRtldBase);
        return;
    }
    const uint64_t text = kRtldBase, ro = kRtldBase + 0x1000, data = kRtldBase + 0x2000;
    st<uint32_t>(text, 0x14000002);                // b +8
    st<uint32_t>(text + 4, uint32_t(ro - text));   // MOD0's offset from the module's start
    st<uint32_t>(text + 8, 0xD65F03C0);            // ret
    st<uint32_t>(ro, 0x30444F4D);                  // "MOD0"
    st<int32_t>(ro + 4, int32_t(data - ro));       // .dynamic: DT_NULL alone (zeros)
    st<int32_t>(ro + 8, int32_t(data + 0x100 - ro));   // bss start
    st<int32_t>(ro + 12, int32_t(data + 0x100 - ro));  // bss end
    st<int32_t>(ro + 16, 0);                       // eh_frame_hdr
    st<int32_t>(ro + 20, 0);
    st<int32_t>(ro + 24, int32_t(data + 0x200 - ro));  // the module object rtld would keep
    st<uint64_t>(data + 0x400, data + 0x400);     // rtld_symbol: an empty module list
    st<uint64_t>(data + 0x408, data + 0x400);
    vm_set(text, 0x1000, kMemCode, 5);
    vm_set(ro, 0x1000, kMemCode, 1);
    vm_set(data, 0x1000, kMemCodeData, 3);
    log("mod code: rtld stand-in at %llx, free window %llx-%llx", (unsigned long long)kRtldBase,
        (unsigned long long)kWindowBase, (unsigned long long)(kWindowBase + kWindowSize));
}

void align_module_vm() {
    auto up = [](uint64_t v) { return (v + 0xFFF) & ~0xFFFull; };
    for (const LoadedModule& lm : loaded_modules()) {
        const ModuleInfo* mi = lm.info;
        const uint64_t text = lm.base + mi->text, ro = lm.base + mi->ro, data = lm.base + mi->data;
        if (ro > text) vm_set(text, ro - text, kMemCode, 5);
        if (data > ro) vm_set(ro, data - ro, kMemCode, 1);
        const uint64_t end = up(lm.base + mi->bss + mi->bss_size);
        if (end > data) vm_set(data, end - data, kMemCodeData, 3);
    }
}

uint32_t map_process_memory(uint64_t dst, uint64_t src, uint64_t size) {
    {
    std::lock_guard lk(g_lock);
    for (const Region& r : g_regions) {
        if (src < r.base || src + size > r.base + r.size) continue;
        if (dst < kWindowBase || dst + size > kWindowBase + kWindowSize) {  // only the window holds views (query_for)
            log("mod code: a view at %llx is outside the window for views", (unsigned long long)dst);
            return 0xD401;
        }
        if (!shared_map(r.h, src - r.base, dst, size)) {
            log("mod code: cannot map %llx (+%llx) of %s at %llx", (unsigned long long)src, (unsigned long long)size,
                r.name.c_str(), (unsigned long long)dst);
            return 0xD401;
        }
        vm_set(dst, size, kMemAlias, 3);
        g_views.push_back({dst, size});
        if (++g_maps <= 4 || g_maps % 100 == 0)
            log("mod code: view %zu of %s+%llx (+%llx) at %llx", g_maps, r.name.c_str(),
                (unsigned long long)(src - r.base), (unsigned long long)size, (unsigned long long)dst);
        return 0;
    }
    }
    log("mod code: svcMapProcessMemory of %llx (+%llx): not module memory", (unsigned long long)src,
        (unsigned long long)size);
    return 0xD401;
}

uint32_t unmap_process_memory(uint64_t dst, uint64_t src, uint64_t size) {
    (void)src;
    {
    std::lock_guard lk(g_lock);
    for (size_t k = 0; k < g_views.size(); k++) {
        if (g_views[k].dst != dst) continue;
        shared_unmap(dst, size);
        vm_set(dst, size, kMemFree, 0);
        g_views.erase(g_views.begin() + std::ptrdiff_t(k));
        return 0;
    }
    }
    log("mod code: svcUnmapProcessMemory of %llx: no such view", (unsigned long long)dst);
    return 0xD401;
}

size_t journal_checkpoint(const char* why) {
    static std::mutex once;
    std::lock_guard lk(once);
    if (!g_journal_read) {
        read_set(journal_path(), g_journal);
        read_set(compiled_path(), g_compiled);
        g_journal_read = true;
    }
    std::vector<std::string> fresh;
    size_t unknown = 0, changed = 0;
    for (const LoadedModule& lm : loaded_modules()) {
        const ModuleInfo* mi = lm.info;
        std::ifstream f(plat::data_root() + "/analysis/" + mi->name + ".bin", std::ios::binary);
        if (!f) continue;
        f.seekg(std::streamoff(mi->text));
        std::vector<uint32_t> disk(1 << 18);
        for (uint64_t off = mi->text, end = mi->text + mi->text_size; off < end;) {
            const uint64_t n = std::min<uint64_t>(disk.size(), (end - off) / 4);
            if (!n || !f.read(reinterpret_cast<char*>(disk.data()), std::streamsize(n * 4))) break;
            const uint32_t* mem = reinterpret_cast<const uint32_t*>(lm.base + off);
            if (std::memcmp(mem, disk.data(), n * 4) != 0)
                for (uint64_t k = 0; k < n; k++) {
                    const uint32_t w = mem[k];
                    if (w == disk[k]) continue;
                    changed++;
                    Key key{mi->name, off + 4 * k, w};
                    if (!g_compiled.count(key)) unknown++;  // a place, or a word there, its preparation did not know
                    if (g_journal.insert(key).second) {
                        char b[160];
                        std::snprintf(b, sizeof b, "%s\t%llx\t%08x\t%08x", mi->name, (unsigned long long)(off + 4 * k), w,
                                      disk[k]);
                        fresh.push_back(b);
                        // the image's own word is a variant too
                        g_journal.insert({mi->name, off + 4 * k, disk[k]});
                    }
                }
            off += n * 4;
        }
    }
    if (!fresh.empty()) {
        std::ofstream o(journal_path(), std::ios::app);
        for (const std::string& l : fresh) o << l << "\n";
        log("mod code (%s): %zu words of code changed, %zu new in the journal (%s), %zu the recompiled code does not "
            "have", why, changed, fresh.size(), journal_path().c_str(), unknown);
        for (size_t k = 0; k < fresh.size() && k < 40; k++) log("  %s", fresh[k].c_str());
    } else if (changed) {
        static size_t last = ~size_t(0);
        if (changed != last) log("mod code (%s): %zu words of code changed, all in the journal", why, changed);
        last = changed;
    }
    return unknown;
}

void note_entry(uint64_t addr) {
    for (const LoadedModule& lm : loaded_modules()) {
        if (addr < lm.base || addr >= lm.base + lm.info->text + lm.info->text_size) continue;
        std::ofstream o(journal_path(), std::ios::app);
        char b[96];
        std::snprintf(b, sizeof b, "entry\t%s\t%llx", lm.info->name, (unsigned long long)(addr - lm.base));
        o << b << "\n";
        log("mod code: %s noted in %s: prepare the game again", b, journal_path().c_str());
        return;
    }
}

void start_journal_thread() {
    std::thread([] {
        for (;;) {
            std::this_thread::sleep_for(std::chrono::seconds(15));
            journal_checkpoint("while playing");
        }
    }).detach();
}

}  // namespace nx::mod_code
