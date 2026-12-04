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
#endif

namespace nx::mod_code {

namespace {

struct Region {
    std::string name;
    uint64_t base = 0, size = 0;
    int fd = -1;
};

struct View {
    uint64_t dst = 0, size = 0;
};

std::mutex g_lock;
std::vector<Region> g_regions;
std::vector<View> g_views;
bool g_plugins = false;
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
#if defined(__linux__)
    if (g_plugins) {
        int fd = memfd_create(name, MFD_CLOEXEC);
        if (fd >= 0 && ftruncate(fd, off_t(size)) == 0) {
            void* p = mmap(reinterpret_cast<void*>(base), size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, 0);
            if (p != MAP_FAILED) {
                std::lock_guard lk(g_lock);
                g_regions.push_back({name, base, size, fd});
                return true;
            }
        }
        if (fd >= 0) close(fd);
        log("mod code: %s cannot be a shared mapping: code mods cannot change it", name);
    }
#else
    (void)name;
#endif
    return commit(base, size);
}

bool plugins_loaded() { return g_plugins; }

uint64_t rtld_symbol(const char* name) {
    const uint64_t data = kRtldBase + 0x2000;
    if (std::strcmp(name, "_ZN2nn2ro6detail15g_pAutoLoadListE") == 0) return data + 0x400;  // {front, back}: itself
    if (std::strcmp(name, "_ZN2nn2ro6detail35g_LookupGlobalManualFunctionPointerE") == 0) return data + 0x420;  // null
    return 0;
}

void prepare_for_plugins() {
    g_plugins = true;
    // the free window
    if (plat::reserve(kWindowBase, kWindowSize)) vm_set(kWindowBase, kWindowSize, kMemFree, 0);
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
#if defined(__linux__)
    std::lock_guard lk(g_lock);
    for (const Region& r : g_regions) {
        if (src < r.base || src + size > r.base + r.size) continue;
        void* p = mmap(reinterpret_cast<void*>(dst), size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, r.fd,
                       off_t(src - r.base));
        if (p == MAP_FAILED) {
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
#endif
    log("mod code: svcMapProcessMemory of %llx (+%llx): not module memory", (unsigned long long)src,
        (unsigned long long)size);
    return 0xD401;
}

uint32_t unmap_process_memory(uint64_t dst, uint64_t src, uint64_t size) {
    (void)src;
#if defined(__linux__)
    std::lock_guard lk(g_lock);
    for (size_t k = 0; k < g_views.size(); k++) {
        if (g_views[k].dst != dst) continue;
        mmap(reinterpret_cast<void*>(dst), size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0);
        vm_set(dst, size, kMemFree, 0);
        g_views.erase(g_views.begin() + std::ptrdiff_t(k));
        return 0;
    }
#endif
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
