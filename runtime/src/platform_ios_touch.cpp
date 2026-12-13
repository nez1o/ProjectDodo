// iOS touch controls: the drawn layout of touch_layout.cpp (as on Android, platform_android_input.cpp), from SDL's
// finger events. Its buttons and right stick first; then the left half is the virtual stick (relative to where the
// finger went down), and the rest the game's own touch screen (ACNH), which a tap on the stick's half reaches too. The
// controls hide while a controller is in use and come back at the next touch. The settings screen, while open, takes
// the first finger as its mouse. SDL's mouse events made from touches are off (main): a finger on a drawn button must
// not also touch the game's screen.
//
// ios_touch_event and ios_touch_pad run on the main thread (the event loop, sample_input); touch_overlay on the
// presenter's.
#include <SDL3/SDL.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <mutex>
#include <vector>

#include <nx/game.h>
#include <nx/runtime.h>

#include "config.h"
#include "platform.h"
#include "touch_layout.h"
#include "ui/ui.h"

namespace nx::plat {

namespace {
std::mutex g_in;
struct Touch {
    SDL_FingerID id;
    float x0, y0, x, y;    // pixels
    bool left = false;     // the stick
    uint64_t button = 0;   // a drawn button, kTouchRightStick: the right stick
    bool run = false;      // the stick: holding the run button
    uint64_t past_ns = 0;  // the stick: when it went past the run distance, 0 while inside it
    float reach = 1;       // the right stick: a full push (pixels)
    bool screen = false;   // the game's touch screen
    uint64_t down_ns = 0;
    float moved = 0;       // the farthest it has been from where it went down (pixels)
};
std::vector<Touch> g_touches;
float g_w = 1, g_h = 1;
bool g_gamepad = false;     // the last input came from a controller: the drawn controls hide
bool g_ui_finger = false;   // the settings screen has the first finger
SDL_FingerID g_ui_id = 0;

uint64_t run_button() {
    static const uint64_t run = std::strcmp(nx::game::kInfo.id, "acnh") == 0 ? kB : kY;
    return run;
}

void update_size() {
    uint32_t w = 0, h = 0;
    window_size(w, h);
    if (w && h) g_w = float(w), g_h = float(h);
}

bool screen_held() {
    return std::any_of(g_touches.begin(), g_touches.end(), [](const Touch& t) { return t.screen; });
}

bool is_drag(const Touch& t) { return t.moved > 0.05f * g_h; }

void touch_screen_move(const Touch& t) { finger_move(t.x / g_w, t.y / g_h, is_drag(t)); }

void drop_touches() {
    g_touches.clear();
    fingers_clear();
}

// A finger lifted from the stick that was a quick, still tap: it taps the game's screen where it went down (menus and
// the keyboard in the stick's half).
void stick_tap(const Touch& t) {
    constexpr uint64_t kTapNs = 300'000'000;
    if (!t.left || t.moved > 0.02f * g_h || monotonic_ns() - t.down_ns > kTapNs) return;
    const float x = t.x0 / g_w, y = t.y0 / g_h;
    if (touch_screen_at(x, y, g_w / g_h)) finger_tap(x, y);
}
}  // namespace

void ios_touch_event(const SDL_Event& e) {
    std::lock_guard lk(g_in);
    switch (e.type) {
    case SDL_EVENT_GAMEPAD_ADDED:
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
        if (!g_gamepad) nx::log("input: a controller is in use: touch controls hidden");
        g_gamepad = true;
        return;
    case SDL_EVENT_WILL_ENTER_BACKGROUND:
        drop_touches();
        g_ui_finger = false;
        return;
    case SDL_EVENT_FINGER_DOWN:
    case SDL_EVENT_FINGER_MOTION:
    case SDL_EVENT_FINGER_UP:
    case SDL_EVENT_FINGER_CANCELED:
        break;
    default:
        return;
    }
    update_size();
    const SDL_TouchFingerEvent& f = e.tfinger;
    const float x = f.x * g_w, y = f.y * g_h;
    const bool down = e.type == SDL_EVENT_FINGER_DOWN, up = e.type == SDL_EVENT_FINGER_UP,
               cancelled = e.type == SDL_EVENT_FINGER_CANCELED;

    // The settings screen: the first finger is its mouse while it is open.
    if (g_ui_finger && f.fingerID == g_ui_id) {
        nx::ui::ui_touch(x, y, !(up || cancelled));
        if (up || cancelled) g_ui_finger = false;
        return;
    }
    if (down && g_touches.empty() && nx::ui::ui_touch(x, y, true)) {
        drop_touches();
        g_ui_finger = true, g_ui_id = f.fingerID;
        return;
    }
    if (!touch_enabled()) {
        drop_touches();
        return;
    }

    if (down) {
        if (g_gamepad) nx::log("input: touch: touch controls shown");
        g_gamepad = false;
        size_t drawn = 0;
        const TouchButton* layout = touch_buttons(drawn, g_w / g_h);
        if (!drawn) return;
        Touch t{f.fingerID, x, y, x, y};
        t.button = touch_hit(x / g_w, y / g_h, g_w / g_h);
        t.down_ns = monotonic_ns();
        const TouchZone zone = t.button ? TouchZone::None : touch_zone(x / g_w, y / g_h, g_w / g_h);
        t.left = zone == TouchZone::Stick;
        t.screen = zone == TouchZone::Screen && !screen_held() && finger_down(x / g_w, y / g_h);
        if (t.button == kTouchRightStick) t.reach = std::max(1.0f, layout[drawn - 1].r * g_h);  // the last one
        if (t.button || t.left || t.screen) g_touches.push_back(t);
        return;
    }
    auto it = std::find_if(g_touches.begin(), g_touches.end(), [&](const Touch& t) { return t.id == f.fingerID; });
    if (it == g_touches.end()) return;
    it->x = x, it->y = y;
    it->moved = std::max(it->moved, std::hypot(x - it->x0, y - it->y0));
    if (e.type == SDL_EVENT_FINGER_MOTION) {
        if (it->screen) touch_screen_move(*it);
        return;
    }
    const Touch t = *it;
    g_touches.erase(it);
    if (t.screen && cancelled) finger_cancel();
    else if (t.screen) touch_screen_move(t), finger_up();
    else if (!cancelled) stick_tap(t);
}

// The touches' part of player 1's pad, before the settings screen sees it (sample_input).
void ios_touch_pad(PadState& p) {
    std::lock_guard lk(g_in);
    if (g_touches.empty()) return;
    size_t drawn = 0;
    touch_buttons(drawn, g_w / g_h);
    const float radius = std::max(1.f, g_h * 0.12f);
    // The stick pushed past its ring for a moment also holds the run button (as on Android: not while typing).
    constexpr float kRunOn = 1.3f, kRunOff = 1.1f;
    constexpr uint64_t kRunDelayNs = 250'000'000;
    const bool can_run = drawn && config_get_bool("input.touch_run", true) &&
                         !(keyboard_state_known() && keyboard_typing());
    const uint64_t now = monotonic_ns();
    for (auto& t : g_touches) {
        if (t.left) {
            const float dx = (t.x - t.x0) / radius, dy = (t.y - t.y0) / radius;
            p.lx = int32_t(std::clamp(dx, -1.f, 1.f) * kStickMax);
            p.ly = int32_t(std::clamp(-dy, -1.f, 1.f) * kStickMax);
            const float d = std::hypot(dx, dy);
            if (!can_run || (t.run ? d < kRunOff : d <= kRunOn)) {
                t.run = false;
                t.past_ns = 0;
            } else if (!t.run) {
                if (!t.past_ns) t.past_ns = now;
                t.run = now - t.past_ns >= kRunDelayNs;
            }
            if (t.run) p.buttons |= run_button();
        } else if (t.button == kTouchRightStick) {
            p.rx = int32_t(std::clamp((t.x - t.x0) / t.reach, -1.f, 1.f) * kStickMax);
            p.ry = int32_t(std::clamp((t.y0 - t.y) / t.reach, -1.f, 1.f) * kStickMax);
        } else {
            p.buttons |= t.button;
        }
    }
    // The gear opens and closes the settings screen; it is not a pad button.
    static bool gear_held = false;
    const bool gear = p.buttons & kSettingsButton;
    if (gear && !gear_held) {
        nx::ui::ui_toggle();
        drop_touches();
    }
    gear_held = gear;
    p.buttons &= ~kSettingsButton;
}

// The drawn layout's buttons (brighter while pressed) and the stick under the thumb; nothing while a controller is in
// use (as platform_android_input.cpp's).
size_t touch_overlay(OverlayShape* out, size_t max) {
    size_t n = 0, k = 0;
    std::lock_guard lk(g_in);
    update_size();
    const TouchButton* b = touch_buttons(n, g_w / g_h);
    if (!n || g_gamepad || !touch_enabled() || nx::ui::ui_visible()) return 0;
    const float shade = touch_opacity_scale();
    const Touch* stick = nullptr;
    const Touch* rstick = nullptr;
    uint64_t held = 0;
    for (const auto& t : g_touches) {
        if (t.left) stick = &t;
        if (t.button == kTouchRightStick) rstick = &t;
        held |= t.button | (t.run ? run_button() : 0);
    }
    auto label_code = [](const char* t) {
        static const char kGlyphs[] = "ABXYRLZ+-";
        uint32_t code = 0;
        for (int c = 0; c < 2 && t[c]; c++) {
            const char* at = std::strchr(kGlyphs, t[c]);
            if (!at) return 0u;
            code |= uint32_t(at - kGlyphs + 1) << (8 * c);
        }
        return code;
    };
    auto held_stick = [&](const Touch& t, float r, float knob, float ring_alpha) {
        const float dx = (t.x - t.x0) / g_h, dy = (t.y - t.y0) / g_h;
        const float len = std::hypot(dx, dy), s = len > r ? r / len : 1.f;
        out[k++] = {t.x0 / g_w, t.y0 / g_h, r, std::min(1.0f, ring_alpha * shade)};
        out[k++] = {(t.x0 / g_h + dx * s) * g_h / g_w, t.y0 / g_h + dy * s, knob, std::min(1.0f, 0.45f * shade)};
    };
    for (size_t i = 0; i < n && k < max; i++) {
        if (b[i].button == kTouchRightStick) {
            if (k + 2 > max) continue;
            if (rstick) {
                held_stick(*rstick, b[i].r, b[i].r * 0.45f, 0.14f);
            } else {
                out[k++] = {b[i].x, b[i].y, b[i].r, std::min(1.0f, 0.1f * shade)};
                out[k++] = {b[i].x, b[i].y, b[i].r * 0.45f, std::min(1.0f, 0.2f * shade)};
            }
            continue;
        }
        out[k++] = {b[i].x, b[i].y, b[i].r, std::min(1.0f, (held & b[i].button ? 0.5f : 0.2f) * shade),
                    label_code(touch_label(i))};
    }
    if (stick && k + 2 <= max) {
        held_stick(*stick, 0.12f, 0.055f, stick->run ? 0.3f : 0.14f);
    } else if (!stick && k < max && !touch_stick_hidden()) {
        float sx, sy, sr;
        touch_stick_rest(g_w / g_h, touch_mirrored(), sx, sy, sr);
        out[k++] = {sx, sy, sr, std::min(1.0f, 0.08f * shade)};
    }
    return k;
}

}  // namespace nx::plat
