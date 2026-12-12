// The Metal backend's first step on the device (docs/NATIVE_METAL.md, step 1 on iOS): every shader of the game's
// spirv.pak through SPIR-V -> MSL (mtl_shaders.cpp) -> this device's Metal compiler, on a thread of its own while the
// game runs on Vulkan as usual. The totals, the time and the errors by kind go to nx.log ("metal check:" lines).
// config.ini: [debug] metal_check = on (NX_METAL_CHECK=1).
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <thread>

#include <pthread.h>
#include <vector>

#include <nx/runtime.h>

#include "mtl/mtl_shaders.h"
#include "platform.h"

namespace nx::mtl {
namespace {

Stage stage_of(const std::vector<uint32_t>& w) {
    for (size_t i = 5; i < w.size();) {
        const uint32_t len = w[i] >> 16, op = w[i] & 0xffff;
        if (!len) break;
        if (op == 15 && len > 1) {  // OpEntryPoint: its execution model
            switch (w[i + 1]) {
                case 0: return Stage::Vertex;
                case 4: return Stage::Fragment;
                case 5: return Stage::Compute;
                default: return Stage::Geometry;  // geometry and tessellation: no Metal stage
            }
        }
        i += len;
    }
    return Stage::Vertex;
}

// The first line of an error, without the shader's own names (so the same problem counts once).
std::string kind_of(const std::string& error) {
    std::string k = error.substr(0, error.find('\n'));
    if (const size_t at = k.find("error:"); at != std::string::npos) k = k.substr(at);
    for (char& c : k)
        if (c >= '0' && c <= '9') c = '#';
    return k.size() > 160 ? k.substr(0, 160) : k;
}

void run() {
    @autoreleasepool {
        const std::string path = plat::data_root() + "/spirv.pak";
        FILE* f = std::fopen(path.c_str(), "rb");
        if (!f) {
            log("metal check: no %s", path.c_str());
            return;
        }
        uint32_t head[2] = {};
        if (std::fread(head, 4, 2, f) != 2 || head[0] != 0x314b5053 /* SPK1 */ || head[1] > 1u << 20) {
            std::fclose(f);
            log("metal check: %s is not a SPIR-V pack", path.c_str());
            return;
        }
        std::vector<uint8_t> index(size_t(head[1]) * 32);
        if (std::fread(index.data(), 1, index.size(), f) != index.size()) {
            std::fclose(f);
            log("metal check: %s: short index", path.c_str());
            return;
        }
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev) {
            std::fclose(f);
            log("metal check: no Metal device");
            return;
        }
        MTLCompileOptions* opts = [MTLCompileOptions new];
        opts.languageVersion = MTLLanguageVersion3_0;
        log("metal check: %u entries in spirv.pak, device %s", head[1], dev.name.UTF8String);
        size_t total = 0, converted = 0, compiled = 0, geometry = 0;
        std::map<std::string, int> convert_errors, compile_errors;
        std::string first_convert, first_compile;
        double convert_ms = 0, compile_ms = 0;
        const auto t0 = std::chrono::steady_clock::now();
        for (uint32_t k = 0; k < head[1]; k++) {
            const uint8_t* e = index.data() + size_t(k) * 32;
            const std::string name(reinterpret_cast<const char*>(e), strnlen(reinterpret_cast<const char*>(e), 16));
            uint64_t off, size;
            std::memcpy(&off, e + 16, 8), std::memcpy(&size, e + 24, 8);
            if (name == "results.tsv" || size < 20 || size % 4) continue;
            std::vector<uint32_t> words(size / 4);
            if (std::fseek(f, long(off), SEEK_SET) != 0 || std::fread(words.data(), 1, size, f) != size) continue;
            if (words[0] != 0x07230203) continue;  // not SPIR-V
            total++;
            const Stage st = stage_of(words);
            if (st == Stage::Geometry) {
                geometry++;
                continue;
            }
            const auto a = std::chrono::steady_clock::now();
            MslShader m = msl_from_spirv(words, st);
            const auto b = std::chrono::steady_clock::now();
            convert_ms += std::chrono::duration<double, std::milli>(b - a).count();
            if (!m.error.empty()) {
                convert_errors[kind_of(m.error)]++;
                if (first_convert.empty()) {
                    first_convert = name + ": " + m.error.substr(0, 300);
                    log("metal check: first conversion error: %s", first_convert.c_str());
                }
                continue;
            }
            converted++;
            @autoreleasepool {
                NSError* err = nil;
                NSString* src = [[NSString alloc] initWithBytes:m.source.data()
                                                         length:m.source.size()
                                                       encoding:NSUTF8StringEncoding];
                id<MTLLibrary> lib = [dev newLibraryWithSource:src options:opts error:&err];
                const auto c = std::chrono::steady_clock::now();
                compile_ms += std::chrono::duration<double, std::milli>(c - b).count();
                if (lib && [lib newFunctionWithName:[NSString stringWithUTF8String:m.entry.c_str()]]) {
                    compiled++;
                } else {
                    const std::string msg = err ? err.localizedDescription.UTF8String : "entry point not found";
                    compile_errors[kind_of(msg)]++;
                    if (first_compile.empty()) first_compile = name + ": " + msg.substr(0, 300);
                }
            }
            if (total % 500 == 0)
                log("metal check: %zu so far: %zu converted, %zu compiled, %zu geometry skipped (%.0f s)", total,
                    converted, compiled, geometry,
                    std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count());
        }
        std::fclose(f);
        const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        log("metal check: done in %.0f s: %zu shaders, %zu converted (%.2f ms each), %zu compiled (%.1f ms each), "
            "%zu geometry/tessellation (no Metal stage)",
            secs, total, converted, converted ? convert_ms / double(converted) : 0.0, compiled,
            converted ? compile_ms / double(converted) : 0.0, geometry);
        for (const auto& [k, n] : convert_errors) log("metal check: convert error x%d: %s", n, k.c_str());
        for (const auto& [k, n] : compile_errors) log("metal check: compile error x%d: %s", n, k.c_str());
        if (!first_convert.empty()) log("metal check: first convert error: %s", first_convert.c_str());
        if (!first_compile.empty()) log("metal check: first compile error: %s", first_compile.c_str());
    }
}

}  // namespace

void shader_check_start() {
    const char* e = std::getenv("NX_METAL_CHECK");
    if (!e || e[0] != '1') return;
    std::thread([] {
        // Background QoS: ios8's check (and the system's Metal compiler it drives) at default priority took CPU time
        // and heat from the game (60 -> ~30 fps over its 10 minutes on the iPhone 16 Pro).
        pthread_set_qos_class_self_np(QOS_CLASS_BACKGROUND, 0);
        std::this_thread::sleep_for(std::chrono::seconds(20));  // after the log file is open and the game started
        run();
    }).detach();
}

}  // namespace nx::mtl
