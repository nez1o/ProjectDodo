// Guest address space on the host: fixed reserved ranges, commit on demand, and a Horizon-style memory map
// for svcQueryMemory.
#include <map>
#include <mutex>
#if NX_IOS
#include <sys/mman.h>
#endif

#include <nx/runtime.h>

#include "platform.h"

namespace nx {

namespace {

std::mutex g_vm_lock;
std::map<uint64_t, VmInfo> g_vm;  // start -> block (non-overlapping; gaps are free)
uint64_t g_kernel_next = 0;  // kKernelBase, set by memory_init (on iOS the region is placed at run time)

void reserve(uint64_t addr, uint64_t size, const char* what) {
    if (!plat::reserve(addr, size))
        fatal("cannot reserve %s at %llx (+%llx): the range is in use", what, (unsigned long long)addr,
              (unsigned long long)size);
}

}  // namespace

#if NX_IOS
}  // namespace nx

extern "C" __attribute__((visibility("default"))) uint64_t nx_guest_base = 0;

namespace nx {

uint64_t kAddressSpaceBase, kModuleBase, kHeapBase, kHeapMax, kAliasBase, kAliasSize, kStackBase, kStackSize, kKernelBase,
    kKernelSize, kThunkBase;

namespace {
std::string g_reserve_error;
}

bool guest_reserve() {
    if (nx_guest_base) return true;
    // Largest first. Heap: ACNH 3.0.3 asks svcSetHeapSize(0xC940_0000). Alias: shared and transfer memory the guest
    // maps (nn::os picks free addresses there). Stack: the threads' stacks (svcMapMemory). Kernel: TLS pages, the main
    // thread's stack, shared memory the runtime hands out, fonts.
    struct Layout {
        uint64_t heap, alias, stack, kernel;
    };
    static const Layout tries[] = {
        {0xD0000000ull, 0x40000000ull, 0x10000000ull, 0x20000000ull},  // 5.5 GiB
        {0xD0000000ull, 0x30000000ull, 0x10000000ull, 0x10000000ull},  // 5.0 GiB
        {0xCA000000ull, 0x20000000ull, 0x08000000ull, 0x08000000ull},  // 4.6 GiB
    };
    constexpr uint64_t kAlign = 0x200000;  // 2 MiB
    for (const Layout& l : tries) {
        const uint64_t size = kModuleSize + l.heap + l.alias + l.stack + l.kernel + kThunkSize;
        void* p = mmap(nullptr, size + kAlign, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
        if (p == MAP_FAILED) {
            g_reserve_error += " " + std::to_string((size + kAlign) >> 20) + " MiB: no";
            continue;
        }
        const uint64_t raw = uint64_t(p), base = (raw + kAlign - 1) & ~(kAlign - 1);
        if (base > raw) munmap(p, base - raw);  // the unused head and tail go back
        if (raw + kAlign > base) munmap(reinterpret_cast<void*>(base + size), raw + kAlign - base);
        kModuleBase = kAddressSpaceBase = base;
        kHeapBase = base + kModuleSize, kHeapMax = l.heap;
        kAliasBase = kHeapBase + l.heap, kAliasSize = l.alias;
        kStackBase = kAliasBase + l.alias, kStackSize = l.stack;
        kKernelBase = kStackBase + l.stack, kKernelSize = l.kernel;
        kThunkBase = kKernelBase + l.kernel;
        nx_guest_base = base;
        log("memory: guest block %llx (+%llx): heap %llx, alias %llx, stack %llx, kernel %llx", (unsigned long long)base,
            (unsigned long long)size, (unsigned long long)l.heap, (unsigned long long)l.alias,
            (unsigned long long)l.stack, (unsigned long long)l.kernel);
        return true;
    }
    return false;
}
#endif

void memory_init() {
#if NX_IOS
    // One block, already placed if the game library was loaded (game_folder.cpp); the thunk range is its last part.
    if (!guest_reserve())
        fatal("cannot reserve the game's memory: this iPhone gave no room for it (tried%s). Is the Increased Memory "
              "Limit on for this app?", g_reserve_error.c_str());
    g_kernel_next = kKernelBase;
    // Below the block is the app's own memory (iOS places the block where it likes): never free for the guest.
    vm_set(0, kAddressSpaceBase, kMemInaccessible, 0);
#else
    g_kernel_next = kKernelBase;
    reserve(kModuleBase, 0x20000000, "modules");
    reserve(kHeapBase, kHeapMax, "heap");
    reserve(kAliasBase, kAliasSize, "alias");
    reserve(kStackBase, kStackSize, "stack");
    reserve(kKernelBase, kKernelSize, "kernel");
    // The thunk range only names HLE functions: calls to it are dispatched by address (loader.cpp) and nothing is ever
    // mapped, read or run there, so a host mapping already in it is harmless. On a POCO F6 (Android 15, Adreno 735,
    // Xiaomi 24069PC21G) something sat at 0x6F00000000 and this was fatal: the app closed as soon as the game started.
    if (!plat::reserve(kThunkBase, kThunkSize))
        log("memory: thunk range %llx (+%llx) already in use on this device: not reserved (only an address range for "
            "HLE calls, never mapped)", (unsigned long long)kThunkBase, (unsigned long long)kThunkSize);
#endif
    // Only the alias and stack regions are free for the guest to pick addresses in (nn::os maps shared memory,
    // transfer memory and thread stacks at random free addresses); everything else is reported inaccessible.
    uint64_t end = kAddressSpaceBase + kAddressSpaceSize;
    vm_set(kAddressSpaceBase, kAliasBase - kAddressSpaceBase, kMemInaccessible, 0);
    if (kAliasBase + kAliasSize < kStackBase)  // Android: the alias sits below the modules (runtime.h)
        vm_set(kAliasBase + kAliasSize, kStackBase - (kAliasBase + kAliasSize), kMemInaccessible, 0);
    vm_set(kStackBase + kStackSize, end - (kStackBase + kStackSize), kMemInaccessible, 0);
}

bool commit(uint64_t addr, uint64_t size) {
    return plat::commit(addr, size);
}

void decommit(uint64_t addr, uint64_t size) {
    plat::decommit(addr, size);
}

uint64_t kernel_alloc(uint64_t size, uint64_t align) {
    std::lock_guard lk(g_vm_lock);
    uint64_t a = (g_kernel_next + align - 1) & ~(align - 1);
    size = (size + 0xFFF) & ~0xFFFull;
    if (a + size > kKernelBase + kKernelSize) fatal("kernel region exhausted");
    g_kernel_next = a + size;
    if (!commit(a, size)) fatal("kernel_alloc commit failed");
    return a;
}

void vm_set(uint64_t addr, uint64_t size, uint32_t state, uint32_t perm) {
    std::lock_guard lk(g_vm_lock);
    uint64_t end = addr + size;
    // Cut overlapping blocks.
    auto it = g_vm.lower_bound(addr);
    if (it != g_vm.begin()) {
        auto p = std::prev(it);
        if (p->second.addr + p->second.size > addr) it = p;
    }
    while (it != g_vm.end() && it->second.addr < end) {
        VmInfo b = it->second;
        it = g_vm.erase(it);
        if (b.addr < addr) g_vm[b.addr] = {b.addr, addr - b.addr, b.state, b.perm};
        if (b.addr + b.size > end) g_vm[end] = {end, b.addr + b.size - end, b.state, b.perm};
    }
    if (state != kMemFree) g_vm[addr] = {addr, size, state, perm};
}

VmInfo vm_query(uint64_t addr) {
    std::lock_guard lk(g_vm_lock);
    auto it = g_vm.upper_bound(addr);
    uint64_t gap_end = it == g_vm.end() ? kAddressSpaceBase + kAddressSpaceSize : it->first;
    if (it != g_vm.begin()) {
        auto p = std::prev(it);
        if (addr < p->second.addr + p->second.size) return p->second;
        uint64_t gap_start = p->second.addr + p->second.size;
        return {gap_start, gap_end - gap_start, kMemFree, 0};
    }
    uint64_t gap_start = addr < kAddressSpaceBase ? 0 : kAddressSpaceBase;
    if (addr < kAddressSpaceBase) gap_end = kAddressSpaceBase;
    return {gap_start, gap_end - gap_start, kMemFree, 0};
}

// Not free is not readable: kMemInaccessible covers host memory reserved but not committed (the gaps memory_init marks,
// the heap past its size, the kernel region past kernel_alloc), where a read faults. Only read permission says mapped.
// shortcut: an unmap in another thread between this check and the read can still fault (unmaps decommit before they
// update the map); hold g_vm_lock across both if it shows up.
bool vm_readable(uint64_t addr, uint64_t size) {
    const VmInfo v = vm_query(addr);
    return (v.perm & 1) && size <= v.addr + v.size - addr;
}

}  // namespace nx
