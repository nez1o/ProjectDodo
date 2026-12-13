// The touch controls drawn over the Metal backend's picture (iOS, [video] backend = metal). Vulkan draws them in its
// present pass (nvn_present.cpp); nxnative presents on its own, so here a Core Animation layer above the CAMetalLayer
// draws the same shapes (platform_ios_touch.cpp touch_overlay) about 30 times a second on the main thread.
#import <QuartzCore/QuartzCore.h>
#import <UIKit/UIKit.h>

#include <atomic>
#include <cstring>

#include "../config.h"
#include "../platform.h"
#include "../save_log.h"

// nxn_host.c: frames nxnative has presented (counted at present_enqueue)
extern "C" uint64_t nx_nxn_present_count(void);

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
@end

@implementation NxOverlayDrawer
- (void)tick:(CADisplayLink*)link {
    (void)link;
    nx::plat::OverlayShape s[kMax];
    const size_t n = nx::plat::touch_overlay(s, kMax);
    CALayer* host = self.layer.superlayer;
    if (host && !CGRectEqualToRect(self.layer.frame, host.bounds)) {
        [CATransaction begin];
        [CATransaction setDisableActions:YES];
        self.layer.frame = host.bounds;
        [CATransaction commit];
    }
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
        l.frame = host.bounds;
        l.zPosition = 1000;
        drawer.layer = l;
        [host addSublayer:l];
        CADisplayLink* link = [CADisplayLink displayLinkWithTarget:drawer selector:@selector(tick:)];
        link.preferredFrameRateRange = CAFrameRateRangeMake(30, 30, 30);
        [link addToRunLoop:NSRunLoop.mainRunLoop forMode:NSRunLoopCommonModes];
        nx::log("metal: touch controls drawn over the picture");
    });
}
