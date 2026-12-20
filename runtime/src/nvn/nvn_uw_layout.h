// The UI layout rules of the wider aspects (nvn_ultrawide.cpp's Pane::Calculate hook, nvn_draw.cpp's scissors), as
// plain functions of layout units: no guest memory, so tests/uw_layout_test.cpp can run them.
//
// Layout units: the 16:9 screen layout, origin at its middle, y up; W and H are half its width and height (960, 540).
// Normalized spans: 0..1 across the 16:9 picture, x from the left, y from the top (a scissor's guest pixels over the
// guest's size).
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace nx::nvn::uwl {

struct Rect {
    float x0 = 0, y0 = 0, x1 = 0, y1 = 0;  // layout units, x0 <= x1, y0 <= y1
};

// A group's place on one axis (g, its global position) is in the outer eighth of the layout (half = W or H) and the
// group is not itself as wide as the screen: the edge rule moves it out by the width the target adds on that side.
inline bool at_edge(float g, float half, float size) { return std::fabs(g) >= half * 0.88f && size < half * 0.6f; }

// At the very edge of the 16:9 layout (the footer's button hints at +-960): no key or list item of a panel sits there.
inline bool at_outer_edge(float g, float half) { return std::fabs(g) >= half * 0.97f; }

// A picture or window that is a panel other panes sit on: large (a third of the layout wide, a tenth of it tall at
// least) and short of both sides of the 16:9 layout (a full-width band or background is no panel: it is widened to the
// target by the cover rule, and what sits on it at the edge goes with it).
inline bool is_panel(const Rect& r, float W, float H) {
    const float w = r.x1 - r.x0, h = r.y1 - r.y0;
    if (w < W * 0.6f || h < H * 0.2f) return false;
    const bool full_width = r.x0 <= -W * 0.97f && r.x1 >= W * 0.97f;
    return !full_width;
}

// A group at (gx, gy) sits on a panel (the game's keyboard: its Backspace and Enter keys at the panel's right end, past
// 88% of the half width, #121; the inventory and map screens' right-hand items and cursor; Island Designer's house
// menu, 94 to 1026, its tabs, scroll bar and right-hand column): the panel stays where it is, and moving the group to
// the window's edge would take it off the panel, so it stays too. Also when the panel reaches the 16:9 edge: it is not
// moved with it (full-width bands are no panels, and a background stretched to the edge is not kept as one).
inline bool on_inner_panel(float gx, float gy, const Rect& panel, float W, float H) {
    if (!is_panel(panel, W, H)) return false;
    const float mx = W * 0.02f, my = H * 0.02f;
    return gx >= panel.x0 - mx && gx <= panel.x1 + mx && gy >= panel.y0 - my && gy <= panel.y1 + my;
}

// A group placed in the middle of the layout, whose drawn parts span lo..hi (n of them, places without our move of it):
// the side (-1, 1) it is moved out to as one, or 0. `kx`: the target's width over the 16:9 layout's.
// - Side groups (`side_rule`, NX_UW_SIDE, on by default): all its parts on one half (or up to 10% of the layout's half
//   width past the middle: the button bar's group holds P_Custom_00 at -40 at times), reaching that side's outer eighth,
//   and no panel among them (`panel`: menus, the keyboard; what sits on one is left to the panel rules). Island
//   Designer's right-hand guides (N_InOutRight_00: the button bar, "Select Multiple", the corner icons, at 6% to 94%).
// - Clusters: three or more parts all in one side's outer quarter, one in the outer eighth (its D-pad hints, at 72% to
//   93%; a part already moved out alone may lie past it, up to the target's edge).
inline int side_of_group(float lo, float hi, int n, bool panel, float W, float kx, bool side_rule) {
    if (n < 1 || kx <= 1.0f) return 0;
    const float reach = W * (kx + 0.05f);  // the target's edge, and a little
    if (side_rule && !panel) {
        if (hi <= W * 0.1f && lo >= -reach && lo <= -W * 0.88f) return -1;
        if (lo >= -W * 0.1f && hi <= reach && hi >= W * 0.88f) return 1;
    }
    if (n < 3) return 0;
    if (hi <= -W * 0.72f && lo >= -reach && lo <= -W * 0.88f) return -1;
    if (lo >= W * 0.72f && hi <= reach && hi >= W * 0.88f) return 1;
    return 0;
}

// NX_UW_KEEP: pane names (comma or space separated) whose groups, and the groups under them, the edge rule never
// moves. For a pane the trace (NX_UW_LAYOUT_TRACE=1, "uwlayout edge <name>") shows moved that should not be.
inline std::vector<std::string> parse_names(const char* s) {
    std::vector<std::string> out;
    std::string cur;
    for (const char* c = s ? s : ""; ; c++) {
        if (*c == 0 || *c == ',' || *c == ' ' || *c == ';') {
            if (!cur.empty()) out.push_back(cur.substr(0, 24));
            cur.clear();
            if (*c == 0) break;
        } else {
            cur += *c;
        }
    }
    return out;
}
inline bool listed(const char* name, const std::vector<std::string>& names) {
    for (const std::string& n : names)
        if (std::strncmp(name, n.c_str(), 24) == 0) return true;
    return false;
}

// A moved group's span across the squeezed axis (normalized), on one side: a squeezed UI scissor that touches that side
// of the guest's picture and overlaps the span opens to the target's edge (the minimap's island, drawn past the 16:9
// picture once the HUD moved, #103). Other scissors keep their 16:9 place, as before the HUD moved.
struct Band {
    int axis = 0;   // 0: the picture is wider than 16:9 (x squeezed; lo..hi is a span of y); 1: taller (a span of x)
    int side = 0;   // -1 left (top), +1 right (bottom)
    float lo = 0, hi = 0;
};
inline bool overlaps(float lo0, float hi0, float lo1, float hi1) { return lo0 < hi1 && lo1 < hi0; }
inline bool band_opens(const std::vector<Band>& bands, int axis, int side, float lo, float hi) {
    for (const Band& b : bands)
        if (b.axis == axis && b.side == side && overlaps(b.lo, b.hi, lo, hi)) return true;
    return false;
}

// A layout span lo..hi (units, `half` = W or H) on the axis that runs along the band, normalized: x from the left, y
// from the top (layout y is up), padded a little.
inline void normalized(float lo, float hi, float half, bool y_axis, float& nlo, float& nhi) {
    float a = y_axis ? (half - hi) / (2.0f * half) : (lo + half) / (2.0f * half);
    float b = y_axis ? (half - lo) / (2.0f * half) : (hi + half) / (2.0f * half);
    nlo = std::clamp(std::min(a, b) - 0.02f, 0.0f, 1.0f), nhi = std::clamp(std::max(a, b) + 0.02f, 0.0f, 1.0f);
}

// A squeezed UI draw's scissor span (guest pixels p, n) on a target `extent` wide that is f times the guest's, the UI
// at the resolution part s: taken about the middle of the target. All of the guest's picture: all of the target. A side
// at the guest's edge (the game clamps its scissors to its 1920) goes to the target's edge only when `open_lo` /
// `open_hi` (a moved HUD pane is there); otherwise it stays at the 16:9 picture's edge.
inline void squeezed_span(int32_t& p, int32_t& n, uint32_t extent, float f, float s, bool open_lo, bool open_hi) {
    const double guest = double(extent) / f;
    const bool lo_edge = p <= 0, hi_edge = double(p) + n >= guest - 1.0;
    if (lo_edge && hi_edge) {
        p = 0, n = int32_t(extent);
        return;
    }
    double p0 = lo_edge && open_lo ? 0.0 : (double(p) - guest * 0.5) * s + extent * 0.5;
    double p1 = hi_edge && open_hi ? double(extent) : (double(p) + n - guest * 0.5) * s + extent * 0.5;
    p0 = std::clamp(p0, 0.0, double(extent)), p1 = std::clamp(p1, 0.0, double(extent));
    p = int32_t(std::lround(p0)), n = int32_t(std::lround(std::max(0.0, p1 - p0)));
}

}  // namespace nx::nvn::uwl
