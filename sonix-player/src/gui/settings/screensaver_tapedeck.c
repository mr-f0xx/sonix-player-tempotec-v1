// SPDX-License-Identifier: GPL-3.0-only
// A small, fixed-point cassette transport. All geometry is in panel pixels.
#include "screensaver_tapedeck.h"
#include "src/system/audio/visualizer.h"
#include "src/gui/shell/theme.h"
#include "src/system/playback/device_state.h"
#include <stdint.h>

static lv_obj_t *deck, *pack[2], *hub[2], *spoke[2][6];
static lv_obj_t *eq[8], *winding[2][4];
static int width, height, unit, cx[2], cy, radius, window_x, window_y;
static uint32_t last_tick, phase[2], flutter_phase;
// One turn, Q8. Quarter-turn offset supplies cosine; no floating point trig.
static const int16_t sine[32] = {0,50,98,142,181,213,237,251,256,251,237,213,181,142,98,50,0,-50,-98,-142,-181,-213,-237,-251,-256,-251,-237,-213,-181,-142,-98,-50};
static int sin32(unsigned a) { return sine[a & 31]; }
// Interpolate the 32-entry LUT with the fractional Q16 phase. This keeps
// the small V1-friendly table without snapping the hubs to its 32 positions.
static int sin_phase(uint32_t angle) {
    unsigned slot = (angle >> 16) & 31;
    int fraction = angle & 0xffff;
    return sine[slot] + (sine[(slot + 1) & 31] - sine[slot]) * fraction / 65536;
}
static unsigned isqrt(unsigned n) {
    unsigned x = 0, bit = 1u << 30;
    while (bit > n) bit >>= 2;
    while (bit) { if (n >= x + bit) { n -= x + bit; x = (x >> 1) + bit; } else x >>= 1; bit >>= 2; }
    return x;
}
static lv_obj_t *box(lv_obj_t *parent, int x, int y, int w, int h, uint32_t color, int round) {
    lv_obj_t *o = lv_obj_create(parent);
    lv_obj_set_pos(o, x, y); lv_obj_set_size(o, w, h);
    lv_obj_set_style_bg_color(o, lv_color_hex(color), 0);
    lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(o, 0, 0); lv_obj_set_style_pad_all(o, 0, 0);
    lv_obj_set_style_radius(o, round, 0); lv_obj_set_scrollable(o, false); lv_obj_set_clickable(o, false);
    return o;
}
// Use the shared style, not a copied color, so an accent change repaints
// an already-visible deck too. Keep the objects opaque in glass themes.
static void use_accent(lv_obj_t *o) {
    lv_obj_remove_local_style_prop(o, LV_STYLE_BG_COLOR, 0);
    lv_obj_add_style(o, &theme_style_accent_bg, 0);
}
static void circle(lv_obj_t *o, int x, int y, int r) {
    lv_obj_set_pos(o, x-r, y-r); lv_obj_set_size(o, 2*r, 2*r);
}
// Draw a shallow trapezoidal pressure-pad plate, under its holes and screw.
// Drawing in the object's own coordinates keeps it correct while the saver
// slides on and off screen, without allocating a bitmap or animation timer.
static void plate_draw(lv_event_t *event) {
    lv_obj_t *obj=lv_event_get_target_obj(event);
    lv_layer_t *layer=lv_event_get_layer(event);
    lv_area_t a; lv_obj_get_coords(obj, &a);
    int inset=lv_area_get_width(&a)/10;
    lv_point_precise_t p[4]={{a.x1+inset,a.y1},{a.x2-inset,a.y1},
                             {a.x2,a.y2},{a.x1,a.y2}};
    lv_draw_triangle_dsc_t triangle; lv_draw_triangle_dsc_init(&triangle);
    triangle.color=lv_color_hex(0x222e2b); triangle.opa=LV_OPA_COVER;
    triangle.p[0]=p[0]; triangle.p[1]=p[1]; triangle.p[2]=p[2];
    lv_draw_triangle(layer,&triangle);
    triangle.p[1]=p[2]; triangle.p[2]=p[3];
    lv_draw_triangle(layer,&triangle);
    lv_draw_line_dsc_t line; lv_draw_line_dsc_init(&line);
    line.color=lv_color_hex(0x65736b); line.width=1; line.opa=LV_OPA_COVER;
    for (int i=0;i<4;i++) { line.p1=p[i]; line.p2=p[(i+1)%4]; lv_draw_line(layer,&line); }
}
static void build(lv_obj_t *parent, int w, int h) {
    width = w; height = h; unit = w < h * 100 / 94 ? w : h * 100 / 94;
    int left = (w-unit)/2, top = (h-unit*94/100)/2;
    if (top < 0) top = 0;
    deck = box(parent, 0, 0, w, h, 0x000000, 0);
    // A neutral cassette shell; only the MicroEQ follows the theme accent.
    box(deck, left+unit/30, top+unit/12, unit*14/15, unit*7/12, 0x555b59, 9);
    lv_obj_t *face = box(deck, left+unit/18, top+unit/9, unit*8/9, unit/2, 0x292f2e, 6);
    // Recessed transparent window and a highlight along its upper edge.
    lv_obj_t *window = box(face, unit*7/100, unit*12/100, unit*75/100, unit*29/100, 0x171d1d, 5);
    lv_obj_set_style_border_color(window, lv_color_hex(0x5c6560), 0);
    lv_obj_set_style_border_width(window, 1, 0);
    box(window, unit/35, unit/45, unit*69/100, 1, 0x4a5450, 0);
    lv_obj_t *label_field = box(deck, left+unit/10, top+unit/8, unit*4/5, unit/10, 0xd9c6a3, 2);
    lv_obj_t *side_label = lv_label_create(deck); lv_label_set_text(side_label, "SIDE A");
    lv_obj_set_style_text_color(side_label, lv_color_hex(0x302d29), 0);
    lv_obj_t *name = lv_label_create(deck); lv_label_set_text(name, "SONIX TAPE");
    lv_obj_set_style_text_color(name, lv_color_hex(0x302d29), 0);
    // Center both pieces as one title, horizontally and vertically in the
    // label. Measure the actual font so alignment also holds on larger panels.
    lv_obj_update_layout(deck);
    int gap = unit/18;
    lv_obj_align_to(side_label, label_field, LV_ALIGN_CENTER, -(lv_obj_get_width(name)+gap)/2, 0);
    lv_obj_align_to(name, side_label, LV_ALIGN_OUT_RIGHT_MID, gap, 0);
    cx[0]=left+unit*3/10; cx[1]=left+unit*7/10; cy=top+unit*37/100;
    radius=unit*16/100;
    // Tape is visible only through the central aperture, never around the
    // outside of the hubs. The parent clips each progress-driven pack.
    window_x=left+unit*39/100; window_y=top+unit*27/100;
    lv_obj_t *aperture=box(deck, window_x, window_y, unit*22/100, unit*20/100, 0x101717, 2);
    lv_obj_set_style_border_width(aperture, 1, 0);
    lv_obj_set_style_border_color(aperture, lv_color_hex(0x75807a), 0);
    for (int i=0;i<2;i++) {
        pack[i]=box(aperture,0,0,2,2,0x533a30,LV_RADIUS_CIRCLE);
        lv_obj_set_style_border_width(pack[i], 1, 0);
        lv_obj_set_style_border_color(pack[i], lv_color_hex(0x826052), 0);
        for (int j=0; j<4; j++) {
            winding[i][j]=box(pack[i],0,0,2,2,0,LV_RADIUS_CIRCLE);
            lv_obj_set_style_bg_opa(winding[i][j], LV_OPA_TRANSP, 0);
            lv_obj_set_style_border_color(winding[i][j], lv_color_hex(0x745144), 0);
            lv_obj_set_style_border_width(winding[i][j], 1, 0);
        }
    }
    // Cream rings with a dark center and six rotating teeth, like the
    // reference. The fixed hub size is independent of tape-pack radius.
    for (int i=0;i<2;i++) {
        int hub_radius=unit*9/100;
        hub[i]=box(deck,0,0,2,2,0xe3d8bd,LV_RADIUS_CIRCLE);
        lv_obj_set_style_border_color(hub[i], lv_color_hex(0xaaa18e), 0);
        lv_obj_set_style_border_width(hub[i], 1, 0);
        lv_obj_set_style_outline_width(hub[i], 2, 0);
        lv_obj_set_style_outline_color(hub[i], lv_color_hex(0x111b1b), 0);
        circle(hub[i],cx[i],cy,hub_radius);
        lv_obj_t *well=box(hub[i],0,0,2,2,0x1b252d,LV_RADIUS_CIRCLE);
        // Child coordinates start inside the hub's one-pixel border. Offset
        // that inset so the dark well and the rotating teeth share its center.
        circle(well,hub_radius-1,hub_radius-1,hub_radius*80/100);
        for(int j=0;j<6;j++) {
            spoke[i][j]=box(deck,0,0,unit*18/1000+1,unit*3/100,0xe3d8bd,0);
            lv_obj_set_style_transform_pivot_x(spoke[i][j],lv_pct(50),0);
            lv_obj_set_style_transform_pivot_y(spoke[i][j],lv_pct(50),0);
        }
    }
    // The moulded pad plate replaces the four decorative roller dots.
    int plate_w=unit*60/100, plate_h=unit*13/100;
    lv_obj_t *plate=box(deck, left+unit*20/100, top+unit*53/100,
                        plate_w, plate_h, 0, 0);
    lv_obj_set_style_bg_opa(plate, LV_OPA_TRANSP, 0);
    lv_obj_add_event_cb(plate, plate_draw, LV_EVENT_DRAW_MAIN, NULL);
    int hole_r=unit/100+1;
    for (int i=0;i<2;i++) {
        int x=plate_w*(i ? 82 : 18)/100, y=plate_h*70/100;
        box(plate, x-hole_r, y-hole_r, 2*hole_r, 2*hole_r, 0x080e0e, LV_RADIUS_CIRCLE);
    }
    int screw_r=unit/120+1;
    lv_obj_t *center_screw=box(plate, plate_w/2-screw_r, plate_h/4-screw_r,
                                2*screw_r, 2*screw_r, 0xaaa99b, LV_RADIUS_CIRCLE);
    box(center_screw, screw_r/2, screw_r, screw_r, 1, 0x3b4440, 0);
    box(center_screw, screw_r, screw_r/2, 1, screw_r, 0x3b4440, 0);
    // Give the eight bands their own recessed strip below the cassette.
    box(deck, left+unit/10, top+unit*70/100, unit*4/5, unit*23/100, 0x222b2a, 4);
    for (int i=0; i<8; i++) {
        eq[i]=box(deck, left+unit*14/100+i*unit*9/100, top+unit*90/100,
                  unit*6/100, 2, 0, 1);
        use_accent(eq[i]);
    }
    // Moulded screws and the openings along the cassette's lower edge.
    for (int i=0; i<4; i++) {
        int x=left+(i & 1 ? unit*92/100 : unit*5/100);
        int y=top+(i & 2 ? unit*64/100 : unit*10/100);
        int r=unit/100+1;
        lv_obj_t *screw=box(deck, x-r, y-r, 2*r, 2*r, 0xb9b5a7, LV_RADIUS_CIRCLE);
        box(screw, r/2, r, r, 1, 0x515653, 0);
    }
    last_tick=lv_tick_get();
}
void tapedeck_draw(lv_obj_t *parent, int w, int h) {
    if (deck && (w!=width || h!=height)) tapedeck_release();
    if (!deck) build(parent,w,h);
    device_state_t s; device_state_get(&s);
    unsigned progress = 500;
    if (s.progress_total_secs > 0) {
        double p = s.progress_current_secs / s.progress_total_secs;
        if (p < 0) p=0;
        if (p > 1) p=1;
        progress=(unsigned)(p*1000);
    }
    // A larger hub leaves a subtler tape band even when the pack is full.
    int core=radius*65/100;
    // Tape area, not radius, is proportional to the length on each reel.
    int r[2]; r[0]=isqrt(core*core+(radius*radius-core*core)*(1000-progress)/1000);
    r[1]=isqrt(core*core+(radius*radius-core*core)*progress/1000);
    uint32_t now=lv_tick_get(), dt=now-last_tick; last_tick=now; if(dt>200) dt=200;
    uint8_t bands[8]; visualizer_levels(bands);
    int flutter=(int)sin32(flutter_phase>>16)*bands[0]/(256*100);
    for(int i=0;i<2;i++) {
        // Phase is Q16 in LUT steps. Both hubs follow the same slow
        // linear tape speed, so the smaller pack still turns faster.
        phase[i] += (uint32_t)((uint64_t)dt * radius * 450 / (r[i] ? r[i] : 1));
        circle(pack[i],cx[i]-window_x,cy-window_y+flutter,r[i]);
        for (int j=0; j<4; j++) {
            int ring_r = r[i] * (90 - j*8) / 100;
            circle(winding[i][j], r[i], r[i], ring_r);
        }
        for(int j=0;j<6;j++) {
            uint32_t a=(phase[i]+j*(32u << 16)/6) & ((32u << 16)-1);
            int orbit=unit*68/1000;
            int tooth_w=unit*18/1000+1, tooth_h=unit*3/100;
            lv_obj_set_pos(spoke[i][j],cx[i]+sin_phase(a+(8u << 16))*orbit/256-tooth_w/2,
                           cy+sin_phase(a)*orbit/256-tooth_h/2);
            // The long axis follows the fractional phase, not just a LUT step.
            lv_obj_set_style_transform_rotation(spoke[i][j], (int)((uint64_t)a*3600/(32u << 16))+900, 0);
        }
    }
    flutter_phase += dt*3000;
    int base=(height-unit*94/100)/2+unit*90/100;
    for(int i=0;i<8;i++) { int eh=2+bands[i]*unit*17/(255*100); lv_obj_set_height(eq[i],eh); lv_obj_set_y(eq[i],base-eh); }
}
void tapedeck_release(void) { if (deck) lv_obj_delete(deck); deck=NULL; }
