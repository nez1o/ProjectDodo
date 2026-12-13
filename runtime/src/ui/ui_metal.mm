// The settings screen (F1 / the gear) and the mods' screens with the Metal backend (iOS, [video] backend = metal):
// ImGui's Metal backend draws ui.cpp's frame into a transparent CAMetalLayer above the game's picture
// (mtl/ios_overlay.mm calls nx_ui_metal_tick on the main thread at each display refresh). Vulkan's ui_record does
// the same inside its present when Vulkan draws the game.
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>

#include "imgui.h"
#include "backends/imgui_impl_metal.h"

namespace nx::ui {
bool ui_metal_wanted();
ImDrawData* ui_metal_frame(float w, float h, bool (*init)(), void (*new_frame)(), void (*fonts)());
}  // namespace nx::ui

namespace {
id<MTLDevice> g_dev = nil;
id<MTLCommandQueue> g_queue = nil;
MTLRenderPassDescriptor* g_pass = nil;  // this frame's, for ImGui_ImplMetal_NewFrame

bool init_backend() { return ImGui_ImplMetal_Init(g_dev); }
void new_frame() { ImGui_ImplMetal_NewFrame(g_pass); }
void upload_fonts() {
    ImGui_ImplMetal_DestroyFontsTexture();
    ImGui_ImplMetal_CreateFontsTexture(g_dev);
}

void set_hidden(CALayer* l, bool hidden) {
    if (l.hidden == hidden) return;
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    l.hidden = hidden;
    [CATransaction commit];
}
}  // namespace

extern "C" void nx_ui_metal_tick(void* layer_ptr) {
    CAMetalLayer* layer = (__bridge CAMetalLayer*)layer_ptr;
    if (!nx::ui::ui_metal_wanted()) {
        set_hidden(layer, true);
        return;
    }
    if (!g_dev) {
        g_dev = MTLCreateSystemDefaultDevice();
        g_queue = [g_dev newCommandQueue];
        layer.device = g_dev;
    }
    const CGSize size = layer.drawableSize;
    if (size.width < 1 || size.height < 1) return;
    @autoreleasepool {
        id<CAMetalDrawable> drawable = [layer nextDrawable];
        if (!drawable) return;
        MTLRenderPassDescriptor* pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = drawable.texture;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 0);
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        g_pass = pass;
        ImDrawData* dd = nx::ui::ui_metal_frame(float(size.width), float(size.height), init_backend, new_frame, upload_fonts);
        id<MTLCommandBuffer> cb = [g_queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:pass];
        if (dd) ImGui_ImplMetal_RenderDrawData(dd, cb, enc);
        [enc endEncoding];
        [cb presentDrawable:drawable];
        [cb commit];
        g_pass = nil;
        set_hidden(layer, false);
    }
}
