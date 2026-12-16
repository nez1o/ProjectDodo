// The Metal backend on iOS through nxnative's NVN layer (nxn_bridge.cpp).
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace nx::nxn {
// [video] backend = metal (NX_GPU_BACKEND=metal): the game's NVN procs are nxnative's. Read once.
bool active();
// iOS's backend when [video] backend is unset or auto (config_apply): "metal" when the app's metal/ folder holds the
// shader map and the shader library of this player's translation chain, else "" (Vulkan on MoltenVK). Logs which.
std::string default_backend();
// The guest address of NVN proc `name` (for nvnBootstrapLoader / nvnDeviceGetProcAddress).
uint64_t proc_address(const std::string& name);
// Before the host writes guest memory by a system call (a file read): pages the layer write-protects made writable.
void write_prepare(void* addr, size_t len);
// The crash handler, first: 1 when the fault was a store into a page the layer protects (the store retries).
int fault(void* addr, int is_write, void* uc);
}  // namespace nx::nxn
