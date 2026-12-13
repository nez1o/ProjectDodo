// The touch controls drawn over the Metal backend's picture (iOS, [video] backend = metal). Vulkan draws them in its
// present pass (nvn_present.cpp); nxnative presents on its own, so here a Core Animation layer above the CAMetalLayer
// draws the same shapes (platform_ios_touch.cpp touch_overlay) at 60 Hz (redrawn only when they change) on the main thread.
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#import <UIKit/UIKit.h>

#include <atomic>
#include <cmath>
#include <cstring>

#include "../config.h"
#include "../platform.h"
#include "../save_log.h"

// nxn_host.c: frames nxnative has presented (counted at present_enqueue)
extern "C" uint64_t nx_nxn_present_count(void);
// ui/ui_metal.mm (only with Dear ImGui): the settings screen drawn into the layer above this one
extern "C" __attribute__((weak)) void nx_ui_metal_tick(void* layer);

namespace {
constexpr size_t kMax = 64;
nx::plat::OverlayShape g_shapes[kMax];
size_t g_count = 0;
int g_fps = -1;  // shown; -1: off
CFTimeInterval g_fps_t0 = 0;
uint64_t g_fps_n0 = 0;
}  // namespace

@interface NxOverlayDrawer : NSObject <CALayerDelegate>
@property(nonatomic, strong) CALayer* layer;
@property(nonatomic, strong) CAMetalLayer* ui;  // the settings screen, above the controls
@end

@implementation NxOverlayDrawer
- (void)tick:(CADisplayLink*)link {
    (void)link;
    nx::plat::OverlayShape s[kMax];
    const size_t n = nx::plat::touch_overlay(s, kMax);
    CALayer* parent = self.layer.superlayer;
    const CGRect want = parent ? parent.bounds : CGRectZero;
    if (parent && (!CGRectEqualToRect(self.layer.frame, want) || !CGRectEqualToRect(self.ui.frame, want))) {  // both sized
        [CATransaction begin];
        [CATransaction setDisableActions:YES];
        self.layer.frame = want;
        self.ui.frame = want;
        self.ui.drawableSize = CGSizeMake(want.size.width * self.ui.contentsScale, want.size.height * self.ui.contentsScale);
        [CATransaction commit];
    }
    if (parent && parent.sublayers.lastObject != self.ui) {  // something was added above them: back on top
        [CATransaction begin];
        [CATransaction setDisableActions:YES];
        [self.layer removeFromSuperlayer];
        [self.ui removeFromSuperlayer];
        [parent addSublayer:self.layer];
        [parent addSublayer:self.ui];
        [CATransaction commit];
    }
    if (nx_ui_metal_tick) nx_ui_metal_tick((__bridge void*)self.ui);
    int fps = -1;
    if (nx::config_show_fps()) {  // presents over the last half second
        const CFTimeInterval now = CACurrentMediaTime();
        const uint64_t c = nx_nxn_present_count();
        if (!g_fps_t0 || now - g_fps_t0 > 2) g_fps_t0 = now, g_fps_n0 = c;
        fps = g_fps < 0 ? 0 : g_fps;
        if (now - g_fps_t0 >= 0.5) {
            fps = int((c - g_fps_n0) / (now - g_fps_t0) + 0.5);
            g_fps_t0 = now, g_fps_n0 = c;
        }
    }
    static int last_state = -1;  // 0: no shapes, 1: shapes (logged when it changes, to see why the controls go)
    if (int(n > 0) != last_state) {
        last_state = int(n > 0);
        CALayer* l = self.layer;
        nx::log("metal: touch controls overlay %s (%zu shapes; layer %.0fx%.0f, hidden %d, opacity %.2f, in %s with %zu layers)",
                n ? "drawn" : "empty", n, l.bounds.size.width, l.bounds.size.height, int(l.hidden), l.opacity,
                l.superlayer ? NSStringFromClass([l.superlayer class]).UTF8String : "nothing",
                size_t(l.superlayer.sublayers.count));
    }
    if (fps == g_fps && n == g_count && !std::memcmp(s, g_shapes, n * sizeof s[0])) return;  // nothing changed
    g_fps = fps;
    std::memcpy(g_shapes, s, n * sizeof s[0]);
    g_count = n;
    [self.layer setNeedsDisplay];
}
- (id<CAAction>)actionForLayer:(CALayer*)layer forKey:(NSString*)event {
    (void)layer;
    (void)event;
    return (id<CAAction>)[NSNull null];  // no fades between frames
}
- (void)drawLayer:(CALayer*)layer inContext:(CGContextRef)ctx {
    const CGFloat w = layer.bounds.size.width, h = layer.bounds.size.height;
    static const char kGlyphs[] = "ABXYRLZ+-";
    UIGraphicsPushContext(ctx);
    for (size_t i = 0; i < g_count; i++) {
        const auto& o = g_shapes[i];
        const CGFloat cx = o.x * w, cy = o.y * h, r = o.r * h;
        const CGRect box = CGRectMake(cx - r, cy - r, 2 * r, 2 * r);
        CGContextSetRGBFillColor(ctx, 1, 1, 1, o.alpha);
        CGContextFillEllipseInRect(ctx, box);
        CGContextSetRGBStrokeColor(ctx, 1, 1, 1, MIN(1.0, o.alpha * 2.2));
        CGContextSetLineWidth(ctx, MAX(1.0, r * 0.06));
        CGContextStrokeEllipseInRect(ctx, CGRectInset(box, r * 0.03, r * 0.03));
        // The settings gear (touch_layout.cpp: top centre, between - and +) has no letters: a gear symbol on it
        if (!o.label && std::fabs(o.x - 0.5f) < 0.01f && o.y < 0.15f && o.r < 0.06f) {
            NSDictionary* gattr = @{
                NSFontAttributeName : [UIFont systemFontOfSize:r * 1.2 weight:UIFontWeightBold],
                NSForegroundColorAttributeName : [UIColor colorWithWhite:1 alpha:MIN(1.0, o.alpha * 3.5)],
            };
            NSString* gear = @"\u2699\uFE0E";
            const CGSize gs = [gear sizeWithAttributes:gattr];
            [gear drawAtPoint:CGPointMake(cx - gs.width / 2, cy - gs.height / 2) withAttributes:gattr];
            continue;
        }
        if (!o.label) continue;
        char text[3] = {};
        for (int c = 0; c < 2; c++) {
            const uint32_t g = (o.label >> (8 * c)) & 0xff;
            if (g >= 1 && g <= sizeof kGlyphs - 1) text[c] = kGlyphs[g - 1];
        }
        NSString* str = [NSString stringWithUTF8String:text];
        NSDictionary* attr = @{
            NSFontAttributeName : [UIFont systemFontOfSize:r * (text[1] ? 0.75 : 0.95) weight:UIFontWeightBold],
            NSForegroundColorAttributeName : [UIColor colorWithWhite:1 alpha:MIN(1.0, o.alpha * 3.5)],
        };
        const CGSize sz = [str sizeWithAttributes:attr];
        [str drawAtPoint:CGPointMake(cx - sz.width / 2, cy - sz.height / 2) withAttributes:attr];
    }
    if (g_fps >= 0) {  // top left, as the Vulkan counter
        NSString* str = [NSString stringWithFormat:@"%d FPS", g_fps];
        NSDictionary* attr = @{
            NSFontAttributeName : [UIFont monospacedDigitSystemFontOfSize:MAX(12.0, h * 0.035) weight:UIFontWeightBold],
            NSForegroundColorAttributeName : g_fps >= 55 ? UIColor.greenColor : g_fps >= 28 ? UIColor.yellowColor : UIColor.redColor,
        };
        const CGSize sz = [str sizeWithAttributes:attr];
        const CGRect bg = CGRectMake(w * 0.05, 8, sz.width + 12, sz.height + 4);
        CGContextSetRGBFillColor(ctx, 0, 0, 0, 0.5);
        CGContextFillRect(ctx, bg);
        [str drawAtPoint:CGPointMake(bg.origin.x + 6, bg.origin.y + 2) withAttributes:attr];
    }
    UIGraphicsPopContext();
}
@end

// The Metal layer nxnative draws into (plat::create_window's CAMetalLayer). Main thread or not: the work goes there.
extern "C" void nx_ios_overlay_start(void* metal_layer) {
    if (!metal_layer) return;
    CALayer* host = (__bridge CALayer*)metal_layer;
    dispatch_async(dispatch_get_main_queue(), ^{
        static NxOverlayDrawer* drawer = nil;
        if (drawer) return;
        drawer = [NxOverlayDrawer new];
        CALayer* l = [CALayer layer];
        l.delegate = drawer;
        l.contentsScale = UIScreen.mainScreen.scale;
        l.opaque = NO;
        l.zPosition = 1000;
        // A sibling above the Metal layer in its parent, so what Metal does with its own layer (drawables, direct-to-display)
        // cannot cover it; inside the Metal layer when it has no parent.
        CALayer* parent = host.superlayer ? host.superlayer : host;
        drawer.layer = l;
        [parent addSublayer:l];
        l.frame = host.frame;
        CAMetalLayer* ui = [CAMetalLayer layer];
        ui.pixelFormat = MTLPixelFormatBGRA8Unorm;
        ui.opaque = NO;
        ui.hidden = YES;
        ui.contentsScale = l.contentsScale;
        ui.zPosition = 1001;
        ui.delegate = drawer;  // no implicit animations
        drawer.ui = ui;
        [parent addSublayer:ui];
        CADisplayLink* link = [CADisplayLink displayLinkWithTarget:drawer selector:@selector(tick:)];
        link.preferredFrameRateRange = CAFrameRateRangeMake(60, 60, 60);
        [link addToRunLoop:NSRunLoop.mainRunLoop forMode:NSRunLoopCommonModes];
        nx::log("metal: touch controls drawn over the picture");
    });
}
