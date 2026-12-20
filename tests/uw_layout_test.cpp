// The wide-aspect UI rules (runtime/src/nvn/nvn_uw_layout.h) on made-up layouts: what moves to the window's edge, what
// stays on its panel (#121: the keyboard's Backspace and Enter), and which scissors open to the target's edge (#103).
#include <cstdio>
#include <cstdlib>

#include "nvn_uw_layout.h"

using namespace nx::nvn::uwl;

static int failures = 0;
#define CHECK(c)                                                    \
    do {                                                            \
        if (!(c)) {                                                 \
            std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c); \
            failures++;                                             \
        }                                                           \
    } while (0)

int main() {
    const float W = 960.0f, H = 540.0f;

    // The edge rule: the outer eighth, and not as wide as the screen.
    CHECK(!at_edge(0.86f * W, W, 80.0f));  // the keyboard's outer key columns
    CHECK(at_edge(0.90f * W, W, 80.0f));   // Backspace / Enter
    CHECK(at_edge(-W, W, 200.0f));         // the footer's button hints at -960
    CHECK(!at_edge(0.95f * W, W, 0.7f * W));  // a wide bar
    CHECK(at_outer_edge(W, W) && at_outer_edge(-0.98f * W, W) && !at_outer_edge(0.93f * W, W));

    // Panels: large, and not a full-width band.
    const Rect keyboard{-860.0f, -520.0f, 900.0f, -60.0f};  // the keyboard's panel, short of the right edge (931)
    const Rect footer{-960.0f, -540.0f, 960.0f, -440.0f};   // a full-width footer band
    const Rect icon{700.0f, 300.0f, 900.0f, 400.0f};        // an icon's backing
    const Rect to_edge{100.0f, -400.0f, 955.0f, 300.0f};    // a panel that reaches the right edge
    CHECK(is_panel(keyboard, W, H));
    CHECK(!is_panel(footer, W, H));
    CHECK(!is_panel(icon, W, H));
    CHECK(is_panel(to_edge, W, H));

    // #121: Backspace (90% right, on the keyboard's panel) stays; a button hint at the edge, below or beside it, moves.
    CHECK(on_inner_panel(870.0f, -200.0f, keyboard, W, H));
    CHECK(on_inner_panel(-850.0f, -400.0f, keyboard, W, H));  // a left-hand key, at the panel's left end
    CHECK(!on_inner_panel(960.0f, -500.0f, keyboard, W, H));  // past the panel's right end
    CHECK(!on_inner_panel(870.0f, 200.0f, keyboard, W, H));   // above it
    CHECK(!on_inner_panel(960.0f, -500.0f, footer, W, H));    // on a full-width band: goes with it
    CHECK(on_inner_panel(900.0f, 0.0f, to_edge, W, H));       // its panel reaches the edge, and stays: so does it
    const Rect house{94.0f, -538.0f, 1026.0f, 462.0f};       // Island Designer's house menu (W_Base_00)
    CHECK(on_inner_panel(940.0f, 0.0f, house, W, H));         // its scroll bar
    CHECK(on_inner_panel(856.0f, 60.0f, house, W, H));        // the pointer hand on its right-hand column
    CHECK(!on_inner_panel(-900.0f, 0.0f, house, W, H));       // the other side
    CHECK(!on_inner_panel(800.0f, 350.0f, icon, W, H));       // a small backing is no panel
    // Left of the middle on a panel that reaches the left edge, but the group is on the right: its right edge counts.
    const Rect left_wide{-960.0f, -300.0f, 880.0f, 300.0f};
    CHECK(on_inner_panel(860.0f, 0.0f, left_wide, W, H));
    CHECK(on_inner_panel(-900.0f, 0.0f, left_wide, W, H));   // on it at its left end too

    // NX_UW_KEEP's names.
    const auto names = parse_names("N_KeyBS_00, N_Enter_00;L_Foo  ");
    CHECK(names.size() == 3 && names[0] == "N_KeyBS_00" && names[2] == "L_Foo");
    CHECK(listed("N_Enter_00", names) && !listed("N_Enter_01", names));
    CHECK(parse_names(nullptr).empty() && parse_names(" , ").empty());

    // Bands: the minimap, moved right, spans layout y -480..-240: rows 0.72..0.94 from the top (padded).
    float lo = 0, hi = 0;
    normalized(-480.0f, -240.0f, H, true, lo, hi);
    CHECK(lo > 0.69f && lo < 0.71f && hi > 0.96f && hi < 0.97f);
    normalized(-900.0f, -700.0f, W, false, lo, hi);  // x: from the left
    CHECK(lo > 0.0f && lo < 0.04f && hi > 0.15f && hi < 0.18f);
    std::vector<Band> bands;
    Band minimap;
    minimap.axis = 0, minimap.side = +1;
    normalized(-480.0f, -240.0f, H, true, minimap.lo, minimap.hi);
    bands.push_back(minimap);
    CHECK(band_opens(bands, 0, +1, 780.0f / 1080.0f, 1020.0f / 1080.0f));   // the minimap's island scissor
    CHECK(!band_opens(bands, 0, +1, 200.0f / 1080.0f, 600.0f / 1080.0f));   // a list clipped at the right, higher up
    CHECK(!band_opens(bands, 0, -1, 780.0f / 1080.0f, 1020.0f / 1080.0f));  // the left side
    CHECK(!band_opens(bands, 1, +1, 0.8f, 0.9f));                           // a taller picture's axis

    // Scissors at 21:9 (2520 wide, the guest's 1920; resolution part 1).
    const uint32_t extent = 2520;
    const float f = 2520.0f / 1920.0f, s = 1.0f;
    int32_t p = 0, n = 1920;
    squeezed_span(p, n, extent, f, s, false, false);
    CHECK(p == 0 && n == 2520);  // all of the guest's picture: all of the target
    p = 1500, n = 420;
    squeezed_span(p, n, extent, f, s, false, false);
    CHECK(p == 1800 && n == 420);  // at the right edge, nothing moved there: the 16:9 picture's edge
    p = 1500, n = 420;
    squeezed_span(p, n, extent, f, s, false, true);
    CHECK(p == 1800 && n == 720);  // a moved pane there: to the target's edge
    p = 0, n = 300;
    squeezed_span(p, n, extent, f, s, true, false);
    CHECK(p == 0 && n == 600);  // the left side opened
    p = 0, n = 300;
    squeezed_span(p, n, extent, f, s, false, false);
    CHECK(p == 300 && n == 300);
    p = 100, n = 300;
    squeezed_span(p, n, extent, f, s, true, true);
    CHECK(p == 400 && n == 300);  // touches no edge: opening does nothing
    // At 32:9 (3840 at 1080p) and twice the resolution (s = 2: a 7680 target).
    p = 1500, n = 420;
    squeezed_span(p, n, 7680, 4.0f, 2.0f, false, true);
    CHECK(p == 4920 && n == 2760);
    p = 1500, n = 420;
    squeezed_span(p, n, 7680, 4.0f, 2.0f, false, false);
    CHECK(p == 4920 && n == 840);

    // Groups in the middle moved out to one side as one (side_of_group), at 21:9 (kx = 1.3125).
    const float kx = 2520.0f / 1920.0f;
    // Island Designer's right-hand guides: the button bar from 110, the corner icons to 902 (6% to 94%).
    CHECK(side_of_group(110.0f, 902.0f, 9, false, W, kx, true) == 1);
    CHECK(side_of_group(-902.0f, -110.0f, 9, false, W, kx, true) == -1);  // the same on the left
    CHECK(side_of_group(-40.0f, 923.0f, 7, false, W, kx, true) == 1);   // the button bar with P_Custom_00 shown
    CHECK(side_of_group(-200.0f, 923.0f, 7, false, W, kx, true) == 0);  // across the middle: not a side group
    CHECK(side_of_group(110.0f, 902.0f, 9, false, W, kx, false) == 0);    // NX_UW_SIDE=0: not moved
    CHECK(side_of_group(110.0f, 902.0f, 9, true, W, kx, true) == 0);      // a panel among them (a menu): not moved
    CHECK(side_of_group(-200.0f, 902.0f, 9, false, W, kx, true) == 0);    // on both halves: not moved
    CHECK(side_of_group(110.0f, 800.0f, 9, false, W, kx, true) == 0);     // short of the outer eighth: not moved
    CHECK(side_of_group(110.0f, 902.0f, 9, false, W, 1.0f, true) == 0);   // 16:9: nothing moves
    CHECK(side_of_group(110.0f, 902.0f, 0, false, W, kx, true) == 0);     // nothing drawn
    // Already moved out alone past the 16:9 edge, up to the target's (1260 at 21:9): still the same side.
    CHECK(side_of_group(400.0f, 1250.0f, 4, false, W, kx, true) == 1);
    CHECK(side_of_group(400.0f, 1400.0f, 4, false, W, kx, true) == 0);    // past the target's edge: not ours
    // The D-pad hints (clusters, 72% to 93%): moved with or without the side rule; with a panel too.
    CHECK(side_of_group(700.0f, 893.0f, 5, false, W, kx, false) == 1);
    CHECK(side_of_group(-893.0f, -700.0f, 5, true, W, kx, true) == -1);
    CHECK(side_of_group(700.0f, 893.0f, 2, false, W, kx, false) == 0);    // fewer than three parts

    if (failures) std::fprintf(stderr, "%d failed\n", failures);
    else std::printf("uw_layout: ok\n");
    return failures ? 1 : 0;
}
