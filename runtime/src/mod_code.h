// Code mods (ExeFS plugin modules: exlaunch, Skyline) in the player: what they find on a Switch that the game alone
// never needed.
//  - The module memory of every module is a shared mapping (Linux: a memfd), so svcMapProcessMemory can give a mod a
//    second, writable view of code, as Horizon does; what it writes there is what the code then reads.
//  - A stand-in for rtld below main, and the modules laid out as Horizon lays them out (prepare/exefs_mods.h), so
//    exlaunch's scan of the address space finds rtld, main, subsdk0, the plugins and sdk in that order.
//  - A window of free address space where a mod can pick addresses for those views (libnx's virtmemFindAslr).
//  - The code journal: the code the mods change while the game runs, written to .import/mod_code.tsv for the next
//    preparation, which recompiles those places so that the changes take effect (the recompiled code cannot change).
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include <nx/runtime.h>

namespace nx::mod_code {

// The loaded modules, in load order (loader.cpp).
std::vector<LoadedModule> loaded_modules();

// Commit a module's memory as a shared mapping that can be viewed again elsewhere (a plain commit where that is not
// possible).
bool commit_module(const char* name, uint64_t base, uint64_t size);

// Before the plugins are initialized: the rtld stand-in and the free window. Only with plugin modules loaded.
void prepare_for_plugins();
bool plugins_loaded();

// svcQueryMemory as a plugin sees it: free memory only in the window for views (a plugin picks the address of its views
// at random among free memory, and only the window can hold them on every platform). Anyone else: v as it is.
VmInfo query_for(uint64_t pc, uint64_t addr, VmInfo v);

// rtld's own data a plugin may import (nn::ro::detail::g_pAutoLoadList, g_LookupGlobalManualFunctionPointer): in the
// rtld stand-in, an empty list and no function. 0 for any other name.
uint64_t rtld_symbol(const char* name);

// After the modules are loaded: each segment reported in whole pages, as Horizon maps them (code, read-only, data
// back to back). The loader reports their exact sizes, and exlaunch's scan takes the gap left between the code and the
// read-only data of a module for the end of it.
void align_module_vm();

// svcMapProcessMemory / svcUnmapProcessMemory / svcMapProcessCodeMemory / svcUnmapProcessCodeMemory on this process:
// dst becomes another view of [src, src + size) (module memory only).
uint32_t map_process_memory(uint64_t dst, uint64_t src, uint64_t size);
uint32_t unmap_process_memory(uint64_t dst, uint64_t src, uint64_t size);

// Compare each module's code with its image on disk (analysis/<module>.bin) and add the words that differ to the
// journal. Logs what is new. Returns how many changed words the recompiled code does not know (0: all known).
size_t journal_checkpoint(const char* why);

// After the plugins are initialized: an SDK function the runtime implements itself (HLE) that a plugin hooked gets
// the game's calls routed to the hook, and the hook's call of the original to the HLE function (loader.cpp).
void route_hooked_hle();

// While one is alive on a thread, the runtime itself calls an SDK function it also implements (nvn's real_proc_slow
// asks the driver's own nvnBootstrapLoader): a plugin's hook on it calling its original then runs the SDK's code,
// not the runtime's HLE function, which may be what called the SDK function in the first place (and holds a lock).
struct RuntimeCallsSdk {
    RuntimeCallsSdk();
    ~RuntimeCallsSdk();
};

// A call reached code that has no function (code a mod made, or found only at run time): noted in the journal, for
// the next preparation to make a function of it.
void note_entry(uint64_t addr);

// Started once the plugins are initialized: a checkpoint every few seconds while the game runs, and one at exit.
void start_journal_thread();

}  // namespace nx::mod_code
