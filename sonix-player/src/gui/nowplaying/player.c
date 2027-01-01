#include "player.h"

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "src/gui/library/browser.h"
#include "src/gui/library/audiobookextras.h"
#include "src/gui/library/explicitmark.h"
#include "src/gui/nowplaying/chapters.h"
#include "src/gui/nowplaying/aamlayout.h"
#include "src/gui/nowplaying/lcdlayout.h"
#include "src/gui/nowplaying/cover.h"
#include "src/gui/nowplaying/hiresbadge.h"
#include "src/gui/nowplaying/hiresbadgeview.h"
#include "src/gui/nowplaying/statusbarlayout.h"
#include "src/gui/nowplaying/coverloader.h"
#include "src/gui/nowplaying/lyricsearch.h"
#include "src/gui/nowplaying/playbutton.h"
#include "src/gui/nowplaying/playerdeck.h"
#include "src/gui/nowplaying/stickerlayout.h"
#include "src/gui/nowplaying/vinylayout.h"
#include "src/gui/nowplaying/waveformoverlay.h"
#include "src/system/addons/addons.h"
#include "src/gui/library/medialist.h"
#include "src/gui/fonts/fonts.h"
#include "src/gui/board_profile.h"
#include "src/gui/shell/confirm.h"
#include "src/gui/shell/glassbg.h"
#include "src/gui/shell/gui.h"
#include "src/gui/shell/icons.h"
#include "src/gui/shell/popover.h"
#include "src/gui/nowplaying/coverflow.h"
#include "src/gui/shell/gestures.h"
#include "src/gui/shell/quickpanel.h"
#include "src/gui/shell/scrolltext.h"
#include "src/gui/nowplaying/trackmenu.h"
#include "src/gui/shell/switcher.h"
#include "src/gui/shell/theme.h"
#include "src/gui/shell/toast.h"
#include "src/gui/shell/topbar.h"
#include "src/system/device/power.h"
#include "src/system/playback/sleeptimer.h"
#include "src/system/gearboy/gearboy.h"
#include "src/system/streaming/radio.h"
#include "src/system/audio/audio.h"
#include "src/system/playback/audiobook.h"
#include "src/system/playback/device_state.h"
#include "src/system/remote/airplay.h"
#include "src/system/remote/dlna.h"
#include "src/system/bluetooth/btreceiver.h"
#include "src/system/core/config.h"
#include "src/system/core/lang.h"
#include "src/system/library/library.h"
#include "src/system/library/listeningstats.h"
#include "src/system/library/lrclib.h"
#include "src/system/library/lyrics.h"
#include "src/system/playback/playlist.h"
#include "src/system/streaming/podcast.h"
#include "src/system/streaming/podcastbookmark.h"
#include "src/system/streaming/podcastcache.h"
#include "src/system/streaming/podcastsubs.h"
#include "src/system/streaming/podcastplayed.h"
#include "src/gui/streaming/podcastpage.h"
#include "src/gui/streaming/podcastsaved.h"
#include "src/system/streaming/qobuzcache.h"
#include "src/system/streaming/audiobookshelfstream.h"
#include "src/system/streaming/subsonicstream.h"
#include "src/system/streaming/qobuzsync.h"
#include "src/gui/streaming/jellyfin_icon.h"
#include "src/gui/streaming/jellyfinpage.h"
#include "src/system/streaming/jellyfin.h"
#include "src/system/streaming/jellyfincache.h"
#include "src/gui/streaming/soundcloud_icon.h"
#include "src/gui/streaming/soundcloudpage.h"
#include "src/system/streaming/soundcloud.h"
#include "src/system/streaming/soundcloudcache.h"
#include "src/system/streaming/tidalcache.h"
#include "src/system/streaming/tidalsync.h"
#include "src/system/core/utils.h"
#include "src/system/audio/waveform.h"
#include "src/system/net/wifi.h"

#include "lvgl/src/core/lv_obj_event_private.h"
#include "lvgl/lvgl.h"

lv_obj_t *player_screen;

static lv_obj_t *player_menu;
static lv_obj_t *play_btn;
static lv_obj_t *play_btn_icon;
static lv_obj_t *song_title_label;
static lv_obj_t *song_artist_label;
static hiresbadge_view_t hires_badge;
static hiresbadge_style_t hires_style = HIRESBADGE_TWO_LINE;
static player_hires_position_t hires_header_pos; // Off unless enabled and qualified; lyrics can temporarily hide it
static lv_obj_t *format_label; // "16/44.1 FLAC", right of the artist line
static lv_obj_t *fav_btn_obj;  // the button it sits on, hidden on a book
static lv_obj_t *controls_row; // transport row: where the ellipsis lives, and the favourite button in Studio
static lv_obj_t *fav_btn_icon; // the star, or the heart in Immersive and Poster

static void update_fav_button(void);
static void update_speed_button(void);
static void update_format_label(const device_state_t *state);
static void update_repeat_button(void);

// The colour the chrome on this page is drawn in: the theme's accent normally,
// and the sleeve's own while the alternative layout is up, or in any
// arrangement while the cover tint is switched on. Everything else on
// that layout takes its colour from the record -- the pills, the star's disc,
// the shape of the track -- and a blue play button in the middle of it was the
// one thing that still belonged to some other page.
static lv_color_t chrome_accent(void);
// The colour of the played stretch of the bar: the accent, or the sleeve's with
// the cover tint on. Declared here for set_over_cover, which runs long before
// it.
static lv_color_t progress_tint(void);
// Album Art Max's own ink. Declared with the two above because set_over_cover()
// reaches for it long before the arrangement's section is reached.
static lv_color_t aam_accent(void);
// The strip's two names share their row by what they say: called from the track
// change and from the queue position, both of which sit above its definition.
static void aam_strip_fit(void);
static void vinyl_paint(void);
static void vinyl_put(void);
static void vinyl_hires_fit(void);
static bool vinyl_take_back(void);
static void sticker_paint(void);
static void sticker_put(void);
static bool sticker_take_back(void);
static void sticker_pills_sync(void);
static void sticker_seek_fit(void);
static void sticker_album_sync(const device_state_t *state);
static void lcd_put(void);
static bool lcd_take_back(void);
static void lcd_refit(void);
static void lcd_next_sync(void);
static void lcd_foot_fit(void);
// Reached from the poll, the drag and the theme's repaint, all of which run
// long before the arrangement's own section is reached.
static bool lcd_up;
static int lcd_colors; // player_lcd_colors_t: the theme's own, paper, or night
static lv_color_t lcd_ink(void);
static lv_color_t lcd_ground(void);
static lv_color_t lcd_accent(void);
static void lcd_paint(void);
static void lcd_clock_update(void);
static void lcd_progress_apply(int value);
static void lcd_album_sync(const device_state_t *state);
// How far past the dot band a thumb may land and still be a drag on the bar:
// the way to an object is through its parent (see aam_place), so the band's
// host stands this much taller than the band itself.
#define LCD_DOTS_REACH 12
static lv_obj_t *progress_slider;
// The A-B loop points as ticks on the progress bar: a thin line at each
// point, the point's letter above it. Drawing over the bar, not part of it,
// so the bar still scrubs underneath (see update_ab_markers).
static lv_obj_t *ab_marker_a_line;
static lv_obj_t *ab_marker_a_label;
static lv_obj_t *ab_marker_b_line;
static lv_obj_t *ab_marker_b_label;
// The compact slider leaves room for its oversized endpoint knob and shadow.
// Zero means use the original percentage width on the HiBy panels.
static int compact_progress_width;
static lv_obj_t *elapsed_label; // start of the track, under the left end of the bar
static lv_obj_t *remaining_label; // end of the track, under the right end
// Where this track sits in the queue, between the two clocks: the row under the
// bar had an empty middle and the question -- how much of this is left -- is the
// same one the clocks answer.
static lv_obj_t *queue_position_label;
static lv_obj_t *repeat_btn_icon;
static lv_obj_t *prev_icon; // static so the over-cover recolor can reach them
static lv_obj_t *next_icon;
static lv_timer_t *progress_slider_timer;

// Runs only while a sleep timer is counting, which is the only time there is
// anything to ask. Paused otherwise, so an option nobody switched on does not
// wake the main loop once a second all night.
static lv_timer_t *sleep_timer;

// Where playback was when the poll last asked, and when that was. The tick is
// lv_tick_get()'s, which is the same clock the timer is driven by.
static lv_timer_t *smooth_timer;
static bool sheet_open; // the player panel is the page on show
static double progress_anchor_secs;
static uint32_t progress_anchor_tick;
static bool progress_running;

// How often the UI reconciles itself against the playback thread. It polls
// slowly rather than not at all while stopped: the audio thread can report
// STOPPED for a moment in the middle of a track change, and a UI that stopped
// polling on that reading would stay frozen until the next touch.
#define POLL_PERIOD_PLAYING_MS 500
#define POLL_PERIOD_IDLE_MS 2000

// How far the end controls' hit areas grow past their visible buttons. On the
// compact row the visible gap is much smaller, so its extension is short: the
// centred transport's skip buttons are drawn over the corner buttons and keep
// every tap inside their own boxes, whatever the corner buttons' reach.
#define CORNER_BTN_EXT_CLICK 20
#define COMPACT_CORNER_BTN_EXT_CLICK 6

// How often the progress display is carried forward between polls.
//
// The poll asks the playback thread where it is, and half a second is as often
// as that is worth asking. But half a second is also how long the bar and the
// shape of the track stood still before jumping, and a bar that moves twice a
// second reads as a bar that is broken.
//
// So the position between polls is worked out from the clock instead of being
// asked for -- playback runs in real time, so the arithmetic is exact -- and
// the drawing happens only when it would actually differ by a pixel. On a
// four-minute track that is about twice a second for each of the two, out of
// sixteen chances; the rest of the ticks cost a subtraction and a comparison.
#define SMOOTH_PERIOD_MS 60

// How many fast polls to keep running after playback stops, so the queue gets
// its chance to start the next track before the timer relaxes.
#define POLLS_FAST_AFTER_STOP 4

static int polls_since_stop = POLLS_FAST_AFTER_STOP;

// Height the controls block needs for its two lines of text, the bar, the
// clocks and the buttons. Only used as a floor on screens too short to fit a
// full-width square cover on top of it.
#define PLAYER_MENU_MIN_HEIGHT 210

// The V1's deck is not a fixed number: it is added up at start-up from the
// line heights of the fonts in force (compact_deck_height()), so the four rows
// -- names, bar, clocks, transport -- always fit one under the other with
// these gaps between them and nothing lifted into the row above. The rest of
// the 320 px goes to the sleeve. The standard sleeve shares the chevron's
// top edge and keeps a generous gap off the names; the alternative sleeve
// stays below the chevron row. Both keep the side margins when width-limited.

// What every row of the V1's deck keeps to the panel's side edges: the names and
// the format over them, the bar under them, the two clocks below it and the
// transport at the bottom, all flush at one measure. The panel's own padding is
// six, and a line of words at six sits wider than the bar under it, which reads
// as text spilled over the controls rather than as rows of them; twelve is where
// the layout this page is measured against puts the lot. It is also what the
// corner buttons of the transport row need: they are pinned to the row's ends,
// wider than the glyphs inside them, and no extra inset is asked for on top.
#define COMPACT_DECK_SIDE 12
#define COMPACT_FAV_BTN_H 26
// How large update_fav_button() draws the favourite mark, in pixels: the
// star at 26 px on the V1's deck and at its native size on the wide panels,
// and the heart Poster draws in its place a step under that.
// How much of the sleeve's foot melts into the deck in Poster: a gradient from
// nothing to the deck's own colour over this many pixels of the picture's
// bottom, so the two grounds meet without a line between them (poster_fade).
#define POSTER_FADE_HEIGHT 36
#define COMPACT_SKIP_BTN 42
// The repeat/speed and ellipsis buttons at the ends of that row. The centred
// transport is 42+8+44+8+42 = 144 wide, leaving 36 px of the 216 px row on
// either side -- so a corner button the skip buttons' 42 px wide would sit
// 6 px inside the transport's own box and its glyph would touch the skip
// glyph beside it. 36 keeps each corner at its edge, clear of the group.
#define COMPACT_CORNER_BTN 36
#define COMPACT_SLEEVE_MARGIN 8
#define COMPACT_STANDARD_SLEEVE_MARGIN 14
// The visible stroke begins 8 px below the top of its 36 px touch slot.
#define COMPACT_CHEVRON_INSET_TOP 8
#define COMPACT_SLEEVE_SIDE_MARGIN 10
// The Waveform sleeve starts near the chevron and leaves space for its deck.
#define COMPACT_SLEEVE_TOP 28

// Raise the track-info row as a unit so the title and artist keep a little
// extra room from the progress bar without shifting the controls below it.
#define PLAYER_TRACK_INFO_LIFT 4

// The controls block as the R3 Pro II has it, 720 - 480. A taller panel (the
// R1's 800) spreads what it has over the rows rather than leaving it empty
// above and below them: a fifth to each end and a fifth to each of the three
// gaps between the four rows.
#define PLAYER_MENU_REF_HEIGHT 240
#define PLAYER_MENU_PAD_VER 10
#define PLAYER_MENU_GAP 12

// Studio keeps only the bar, the clocks and the transport in the controls
// block, pushed to the bottom, with the gaps between them the standard
// arrangement has; the panel with the sleeve takes the rest of the screen
// above them. This is their height at PLAYER_MENU_GAP; a taller panel adds
// what its wider gaps take.
#define STUDIO_CONTROLS_H 172

// Album art: a rounded, clipped sleeve centred in the cover panel, with the
// source marks and alternative-layout pills travelling with it. The panel is
// always there, so the layout doesn't jump between a track that has a cover
// and one that doesn't -- only the image is hidden in the latter case.
static lv_obj_t *cover_panel;
static lv_obj_t *cover_art_group;
static lv_obj_t *cover_img;
static lv_obj_t *cover_placeholder_icon;

// Live mode (internet radio). A stream is not a track: it cannot be paused,
// skipped or seeked, and it has no position and no length. Rather than leave
// controls on screen that would do nothing, the ones that make no sense are
// hidden and the play button becomes a stop button. These are kept so
// apply_live_mode() can reach them.
static lv_obj_t *prev_btn_obj;
static lv_obj_t *next_btn_obj;
static lv_obj_t *more_btn_obj;
static lv_obj_t *more_btn_icon; // ellipsis on a track, chapters on a book
static lv_obj_t *repeat_btn_obj;
static lv_obj_t *speed_btn_obj;	 // stands in the repeat button's place on a book
static lv_obj_t *speed_btn_label;
static lv_obj_t *below_slider_obj; // the two clocks under the bar
// How far the four source marks keep from the corner of the artwork they
// share. One number, because they replace each other in that corner and a
// difference between them would read as the mark jumping.
#define BADGE_INSET 14

static lv_obj_t *live_badge;	   // live indicator, top right over the artwork
static lv_obj_t *qobuz_badge;	   // the Qobuz mark, in the same corner
static lv_obj_t *tidal_badge;	   // and the Tidal one, over it: only one ever shows
static lv_obj_t *podcast_badge;	   // and the podcast one, third in the same place
static lv_obj_t *soundcloud_badge; // and the SoundCloud one, fourth in the same place
static lv_obj_t *jellyfin_badge;   // and the Jellyfin one, fifth in the same place
static bool live_mode;
static bool live_transport_hidden; // prev/next taken away on a stream
static bool live_custom_nav;	   // on a station from a list, where they change station

// Audiobook mode. A book is one long file, not a queue of songs: previous and
// next have nothing to move to, and what a listener wants from those two
// buttons is to go back ten seconds because they missed a sentence. So the
// transport becomes a pair of ten-second jumps, the overflow menu becomes the
// chapter list, and the star and the repeat mode -- both of which belong to
// the music library and its queue -- go away rather than sit there doing
// something invisible to a book.
static bool audiobook_mode;
// A podcast is not an audiobook, but the two skip buttons are the same. See
// apply_audiobook_mode(): the rest of the book dressing -- chapters, speed,
// book icon -- stays with books only.
static bool podcast_mode;
static bool audiobook_has_chapters;		 // whether the loaded book is marked up
static int audiobook_skip_shown_back;	 // the two jump sizes the buttons are drawn
static int audiobook_skip_shown_forward; // for, so changing the setting repaints
static bool audiobook_mode_valid;   // false until the first apply, so it paints once

static cover_image_t current_cover;	   // pixels currently referenced by cover_img
static cover_image_t current_backdrop; // upside-down blurred copy behind the controls
static int cover_box_w, cover_box_h;   // the full panel that owns lyrics and gestures
static int cover_art_w, cover_art_h;   // the visible sleeve, inset on compact panels
// How round the sleeve's corners are. One number for the frame and for the
// picture inside it, so the two can never disagree -- and the one thing about
// the sleeve's shape the geometry itself does not carry, which is why
// Immersive, whose picture reaches the bezel, sets it aside and puts it back.
static int sleeve_radius;
static player_art_shape_t art_shape;

// ---------------------------------------------------------------------------
// The arrangements
//
// Standard is sleeve on top, and under it a block with the title, the star, the
// format, a bar and the transport.
//
// Alternative moves the track's own things onto the sleeve -- the title and
// artist in a pill in one bottom corner, the star in a disc in the other -- and
// turns the progress bar into the shape of the track. Everything it draws takes
// its colour from the sleeve rather than from the theme, which is why it only
// looks like anything at all over artwork.
//
// Studio, Immersive and Poster each have a section of their own below, beside
// the one set of widgets every arrangement shares, and each is put up and taken
// down by a pair of functions named after it (studio_put/take_back, the same
// for Immersive and for Poster) from apply_layout().
//
// One set of widgets, moved between parents, and not four pages: the title, the
// star and the transport all have behaviour behind them, and a second copy of
// each would be a second place for that behaviour to be wrong.
// ---------------------------------------------------------------------------

// The progress bar: a thin track, and a knob that is a white ring around a
// smaller circle of the accent colour. The ring is a wide white border over an
// accent-coloured body rather than a second object, so it costs nothing and
// follows the knob on its own.
#define PROGRESS_KNOB_GROW 9	 // how far the knob grows past the track
#define PROGRESS_KNOB_RING 5

// How the shape of the track is drawn, and how much room it gets. The bars are
// wide and well apart with rounded ends rather than a comb of hairlines: at
// this size a hairline is one pixel of a colour that is half background, and
// the whole thing reads as noise.
#define WAVE_HEIGHT 64
#define WAVE_BAR_GAP 3
#define WAVE_MIN_BAR 3	  // a silent column is still a mark, not a hole
#define WAVE_PAST_OPA 255 // the part already played
#define WAVE_TODO_OPA 80  // and the part still to come

// How far the pills and the disc sit in from the corner of the sleeve, and how
// big the disc is.
#define ALT_PAD 16
#define ALT_FAV_SIZE 64
#define ALT_PILL_PAD_H 18 // what a pill keeps to the left and right of its text
#define ALT_PILL_PAD_V 8
static int alt_pad = ALT_PAD;
static int alt_fav_size = ALT_FAV_SIZE;
static int alt_pill_pad_h = ALT_PILL_PAD_H;
static int alt_pill_pad_v = ALT_PILL_PAD_V;

// Album Art Max's own numbers, gathered up here rather than at the top of its
// section: the words' page and the glyph tinting both ask for one of them, and
// both are written long before that section is.
#define AAM_HEADER_H 40	  // the row under the status bar: format, mode, menu, star
#define AAM_BAR_H 8		  // the minimal band along the foot of the sleeve
#define AAM_BAR_GAP 0	  // it is the picture's last line, not something above it
#define AAM_BAR_REACH 8	  // how far past the band a thumb may land and still be a drag
#define AAM_BAR_LIGHTEN 70 // how much lighter the played band is where it starts
#define AAM_BAR_TAB 9	  // the marker's width, across the band
#define AAM_STRIP_PAD_H 8 // what the strip keeps at either end
#define AAM_STRIP_PAD_V 2
#define AAM_STRIP_GAP 5	  // between the two names and the queue position
#define AAM_STRIP_GAPS 3  // artist | title | spacer | queue, so three of them
#define AAM_QUEUE_MIN 30   // the least the queue position is given ("3/13")
#define AAM_TIME_INSET_X 12 // breathing room from the picture's right edge
#define AAM_TIME_INSET_Y 18 // below the small album-art lettering at the top edge
// The header's marks are drawn at the row's own size (AAM_HEAD_GLYPH),
// whatever canvas the source arrives on, so that neither reads as the bigger
// button.
// The menu's three lines: as wide as the marks are tall, so the glyph reads as
// the third of a set rather than as a different kind of button.
#define AAM_MENU_W 18
#define AAM_MENU_BAR 3
#define AAM_MENU_PITCH 6
#define AAM_MENU_H (AAM_MENU_PITCH * 2 + AAM_MENU_BAR)

// How far the picture drops while it is being scrubbed, and what the two clocks
// are written in over it.
#define AAM_SCRIM_OPA LV_OPA_50

// What the sleeve's colour becomes once it has to be painted rather than
// thrown.
//
// cover_dominant_tone() answers with a colour stretched to full strength,
// because in Cover Flow it is a light behind the record and a light that is not
// strong is not seen. Poured into a solid pill the same number is a poster
// colour -- which is the complaint. So the hue is kept and everything else is
// pinned: the surface keeps a third of its distance from grey and sits at a
// fixed low brightness, the ink on it is always the same white, and the mark
// the waveform draws keeps rather more colour and a fixed high brightness so it
// still reads over a dark blurred sleeve. Two roles, one hue -- every album
// then looks like the same player rather than like a different skin.
#define ALT_SURFACE_SAT 34	// per cent of the distance from grey kept
#define ALT_SURFACE_LUMA 58 // and where it sits on 0..255
#define ALT_MARK_SAT 72
#define ALT_MARK_LUMA 196

// The setting, and whether it is in force right now.
//
// They are two different things because the alternative arrangement is built
// around a file on the card: the shape of the track comes from decoding it, the
// colour from its sleeve, and the pill in the corner from tags. A radio station
// has no length to draw, a stream from a phone has no file to read ahead of,
// and a Qobuz track is a cache entry that will be gone tomorrow. So the setting
// says what the user wants for their music, and `layout_alt_now` says whether
// what is playing is music of that kind. Everything that draws asks the second.
static player_layout_t layout_choice; // the setting, saved in the config
static bool layout_alt_now;		  // and whether the current source can use it
static bool layout_studio_now;	  // likewise for the third arrangement
static bool layout_immersive_now; // and for the fourth: the sleeve from edge to edge
static bool layout_poster_now;	  // and for the fifth: the sleeve at the width of the screen, the deck on its own ground
static int player_screen_height, player_status_height;
static bool player_status_bar;
static bool player_status_color;
static bool player_aam_blur;
static bool layout_aam_now;	  // and for the sixth: the sleeve over the page, the media controls traded for it
static bool layout_sticker_now;
static bool layout_lcd_now;	  // and for the eighth: the mono/LCD readout, the shell's bar over it
// The LCD page keeps the shell's bar above it, as Album Art Max does: the
// bar's play/pause mark says which way the hardware key will go on a page
// that carries no transport of its own, and the mock's own band is the bar's
// own 24 px.
static int player_content_top(void) {
	if (layout_aam_now) {
		return 0;
	}
	if (layout_lcd_now) {
		return player_status_height;
	}
	return player_status_bar ? player_status_height : 0;
}
// Re-evaluate the shared bar whenever its player background changes.
static void player_status_background_apply(void);
static void sticker_pills_sync(void);
static bool layout_vinyl_now;
static vinyl_record_t vinyl_record;
static sticker_view_t sticker_view;
static bool sticker_up;
static int sticker_slider_index;
// The shape of the track and the sleeve's colour: up with the alternative
// layout, and kept when the words are shown over it.
static bool layout_wave_now;

// AAM keeps the shell's status bar, which the player otherwise hides so the
// artwork can reach the bezel; this is its height, kept from the board profile
// at start-up because the row above the page is measured from it. Zero outside
// the V1, where AAM is not offered at all.
static int aam_status_h;

// And where its scrub bar stands: along the foot of the picture (false) or up
// its left edge (true). The second is the concept's "Leftie".
static bool aam_leftie;
static bool show_recording_year; // replace the format line only in non-standard layouts

// The pieces Album Art Max owns. Declared here with the rest of the arrangement
// state rather than beside the functions that build them, because the theme's
// repaint (set_over_cover) reaches the two corners of the sleeve and runs long
// before that section does.
static lv_obj_t *aam_top;		 // the header row: format, mode, menu, star
static lv_obj_t *aam_bar_host;	 // where the scrub bar stands, over the sleeve
static lv_obj_t *aam_scrim;		 // the veil that drops while scrubbing
static lv_obj_t *aam_time;		 // "1:16/2:46", at the artwork's top-right while scrubbing
// The strip at the foot: the title, the artist beside it in the record's
// colour, and the place in the queue against the right edge. A row of its own
// rather than the deck's column, so that the artist sits *after* a title of any
// length instead of at a position worked out from the last one.
static lv_obj_t *aam_strip;
static lv_obj_t *aam_strip_space; // pushes the queue position to the right
static lv_obj_t *aam_menu_glyph;  // three lines, in place of the ellipsis
static lv_obj_t *aam_menu_bar[3];

static uint32_t album_tone; // the sleeve's colour, 0 when there is no sleeve

// Only the status icons take this colour. A missing cover must not keep
// the colour belonging to the last track.
static void player_status_color_apply(void) {
	bool show = sheet_open && !layout_sticker_now && !layout_lcd_now &&
		(player_status_bar || layout_aam_now) && player_status_color && current_cover.pixels && album_tone;
	topbar_set_player_color(show, lv_color_hex(album_tone));
}

// Whether the playback controls and the track's secondary details take that
// colour in every arrangement, and not only in the alternative one. A setting
// of its own (Music > Display options), off unless it was switched on: the page
// then follows the record instead of the theme, which is a matter of taste and
// not a thing to visit on everybody. The two skip glyphs are no part of it --
// they are drawn in set_over_cover() and keep the colour they have always had.
static bool cover_tint;

// Whether the play/pause button sits on a filled disc, as the original player
// drew it, rather than being a bare glyph like previous and next. Its own
// setting (Music > Display options, "Legacy play button"), off unless it was
// switched on. What the disc is made of is playbutton.c's business; this only
// says which look is up and repaints when anything it depends on moves.
static bool play_legacy;

static lv_obj_t *song_info_obj; // the entire info row, removed from flex for Waveform
static lv_obj_t *song_text_obj; // the title and artist, wherever they live now
static lv_obj_t *song_side_obj; // the star and the format, likewise
static void align_title_with_star(void);
// Two pieces of the Immersive arrangement that other code asks for by name:
// the block of controls made clear, and the frosted band at the foot of the
// screen, which follows the deck's rectangle, the artwork's arrival and the
// words' page (immersive_blur_apply).
static void immersive_deck_clear(void);
static void immersive_blur_apply(void);
static lv_obj_t *alt_text_col;	// the two pills, stacked at the foot of the sleeve
static lv_obj_t *alt_title_pill;
static lv_obj_t *alt_artist_pill;
static lv_obj_t *alt_fav_circle;
static lv_obj_t *wave_box;
static lv_obj_t *wave_canvas;
static uint8_t *wave_buf;
static int wave_w; // the buffer's width, which is what the painting must use
static int wave_h = WAVE_HEIGHT; // and its height: WAVE_HEIGHT, or the V1's shorter one
static uint8_t wave_bars[WAVEFORM_BARS];
static bool wave_have;		// the shape of this track is known
static int wave_drawn = -1; // where the playhead was, in pixels, when it was drawn
static uint32_t wave_drawn_tone = 1;
static int backdrop_w, backdrop_h;	   // size of the controls block it sits behind
// Studio shows the same blurred copy behind the whole screen, so there it is
// asked for at that shape instead: a picture made for the block behind the
// controls is a third of the height and stretching it up is both distorted and
// coarse. `backdrop_is_studio` is the shape the picture on hand was made at.
static int backdrop_studio_h;
static bool backdrop_is_studio;

// The V1 shows the blurred copy behind the whole screen in every arrangement,
// not only in Studio: a 240 px panel has no room for a full-width sleeve, and
// a smaller sleeve on a flat panel over a blurred deck put a hard edge right
// under the artwork. With the blur running top to bottom the sleeve floats on
// it and the deck has no border to meet. `backdrop_full` is the choice for this
// board; `backdrop_is_full` is the shape the picture on hand was made at, the
// screen's or the deck's.
static bool backdrop_full;
static bool backdrop_is_full;
static lv_style_t compact_clear_style; // the two surfaces the full blur shows through

// Immersive draws the sleeve at the shape above the deck rather than at
// the square the other arrangements keep, so the picture on hand is the wrong
// shape the moment the setting changes -- the same problem the blurred copy
// has between the deck's shape and the screen's. `cover_shape_immersive` says
// which of the two the picture on hand was asked for at.
static bool cover_shape_immersive;

// Poster draws the sleeve at the width of the screen rather than at the
// smaller square the compact panel floats, so the picture on hand is the wrong
// size the moment the setting changes, the same way it is the wrong shape
// going in or out of Immersive. `cover_shape_poster` says whether the picture
// on hand was asked for at that width.
static bool cover_shape_poster;

// Album Art Max asks for the picture at the box the page draws it in -- the
// width of the panel and whatever height the two rows around it leave, which
// is not a square in either of its two shapes. `cover_shape_aam` says whether
// the picture on hand was made for it.
static bool cover_shape_aam;
static bool cover_shape_vinyl;
static bool cover_shape_sticker;
static bool cover_shape_lcd;

// Immersive asks for the blurred copy as the FOOT of the photograph, at the
// size of the deck, rather than as the whole screen: it reflects the visible
// crop into the space below the sleeve. `backdrop_is_band` is the
// shape the picture on hand was made at, as the two above are.
static bool backdrop_is_band;

// Poster keeps the deck on its own opaque ground rather than showing the
// blurred sleeve through it, so on this board the screen-sized blur is not
// wanted while Poster is in force: the sleeve itself covers everything above
// the deck, and the deck covers the rest. LCD stands on the theme's own flat
// ground for the same reason, and Vinyl and Sticker on grounds of their own.
static bool backdrop_fills_screen(void) { return layout_studio_now || (backdrop_full && !layout_poster_now && !layout_vinyl_now && !layout_sticker_now && !layout_lcd_now); }

static double current_total_length = 0; // cached from the last device_state snapshot, so slider math works between polls
static char progress_label_text[32];

// The stretch of the file the progress bar and its two clocks stand for. The
// whole file, except on a book with chapters when Audiobooks -> Show duration
// is set to the chapter: then only the chapter being listened to, so the bar
// starts empty at every chapter and the right clock is the chapter's length.
// `view_length` is 0 while the length of the file is not known.
static double view_start;
static double view_length;

// True while the controls sit on a loaded cover's dark backdrop. Text and
// prev/next glyphs turn light there to stay legible against the artwork.
static bool chrome_over_cover;

// While a station connects, stop, previous and next are greyed out and do
// nothing: the connection is on its way, and pulling it down or starting the
// next one in the middle of it is a tap that only makes the wait longer. The
// side keys and the control centre ask radio_is_connecting() themselves.
static bool connecting_shown;

static void apply_connecting(void) {
	bool connecting = radio_is_connecting();
	if (connecting == connecting_shown) {
		return;
	}
	connecting_shown = connecting;
	lv_obj_t *const buttons[] = {play_btn, prev_btn_obj, next_btn_obj};
	for (size_t i = 0; i < sizeof(buttons) / sizeof(buttons[0]); i++) {
		if (!buttons[i]) {
			continue;
		}
		if (connecting) {
			lv_obj_add_state(buttons[i], LV_STATE_DISABLED);
		} else {
			lv_obj_remove_state(buttons[i], LV_STATE_DISABLED);
		}
	}
}

// The sleeve's placeholder mark shrinks with the cover; forward declarations
// so the live-mode mark swap can re-derive the size on every swap.
static void placeholder_rescale(void);
static void studio_empty_rescale(void);

// Switches the transport between a track and a live stream. Cheap and
// idempotent: called from every now-playing refresh, and does nothing at all
// unless the mode actually changed.
static void apply_live_mode(bool live) {
	// Previous and next go away on a stream, playing or stopped: they would
	// start a local track in place of the station. On a station started from a
	// list -- radio.txt, a country, a search, the starred -- they stay and move
	// along that list, and the bearing under the bar says where in it the
	// station is (see update_queue_position()).
	bool custom_nav = live && radio_can_step();
	bool transport_hidden = live && !custom_nav;

	if (live == live_mode && transport_hidden == live_transport_hidden && custom_nav == live_custom_nav &&
		cover_placeholder_icon) {
		return;
	}
	live_mode = live;
	live_transport_hidden = transport_hidden;
	live_custom_nav = custom_nav;

	// A stream has no queue to look at, no length to scrub and no repeat mode
	// that means anything.
	//
	// Repeat/shuffle goes for a reason worth stating: it is not merely useless
	// on a stream, it is misleading. The mode it cycles belongs to the track
	// queue, so a tap there would silently change what happens to the music
	// the radio interrupted.
	lv_obj_t *const hidden_when_live[] = {more_btn_obj, repeat_btn_obj, progress_slider, elapsed_label,
										  remaining_label};
	for (size_t i = 0; i < sizeof(hidden_when_live) / sizeof(hidden_when_live[0]); i++) {
		if (!hidden_when_live[i]) {
			continue;
		}
		if (live) {
			lv_obj_set_hidden(hidden_when_live[i], true);
		} else {
			lv_obj_set_hidden(hidden_when_live[i], false);
		}
	}
	// The row under the bar stays for a station from a list, for its place in
	// the list and nothing else.
	if (below_slider_obj) {
		if (layout_vinyl_now || layout_sticker_now || (live && !custom_nav)) {
			lv_obj_set_hidden(below_slider_obj, true);
		} else {
			lv_obj_set_hidden(below_slider_obj, false);
		}
	}
	if (layout_sticker_now && sticker_view.seek_row) {
		lv_obj_set_hidden(sticker_view.seek_row, live);
	}

	// Album Art Max keeps none of that deck: its row under the bar is outside
	// the page here, and the strip at the foot carries the title and the
	// queue position alone. Coming off a stream puts those rows back, so they
	// go again -- before anything is drawn below.
	if (layout_aam_now) {
		if (below_slider_obj) {
			lv_obj_set_hidden(below_slider_obj, true);
		}
		if (progress_slider) {
			lv_obj_set_hidden(progress_slider, live);
		}
	}

	// The shape of the track goes with the bar, and comes back only if the
	// alternative layout is the one up -- it is not in the list above because
	// that list has no idea which arrangement is on screen, and unhiding it in
	// the standard one would leave an empty strip under the title.
	if (wave_box) {
		if (live || !layout_wave_now) {
			lv_obj_set_hidden(wave_box, true);
		} else {
			lv_obj_set_hidden(wave_box, false);
		}
	}

	lv_obj_t *const transport[] = {prev_btn_obj, next_btn_obj};
	for (size_t i = 0; i < sizeof(transport) / sizeof(transport[0]); i++) {
		if (!transport[i]) {
			continue;
		}
		if (transport_hidden) {
			lv_obj_set_hidden(transport[i], true);
		} else {
			lv_obj_set_hidden(transport[i], false);
		}
	}

	if (live_badge) {
		if (live) {
			lv_obj_set_hidden(live_badge, false);
			lv_obj_move_foreground(live_badge);
		} else {
			lv_obj_set_hidden(live_badge, true);
		}
	}
	// The marks share one corner and can never go there together: a live
	// stream does not come from Qobuz.
	if (tidal_badge && live) {
		lv_obj_set_hidden(tidal_badge, true);
	}
	if (podcast_badge && live) {
		lv_obj_set_hidden(podcast_badge, true);
	}
	if (soundcloud_badge && live) {
		lv_obj_set_hidden(soundcloud_badge, true);
	}
	if (jellyfin_badge && live) {
		lv_obj_set_hidden(jellyfin_badge, true);
	}
	if (qobuz_badge && live) {
		lv_obj_set_hidden(qobuz_badge, true);
	}

	// A note means "track", a book means a book, and a station with no artwork
	// gets the radio. Coming back off a stream has to restore whichever of the
	// first two is right, not assume the note.
	if (cover_placeholder_icon) {
		lv_image_set_src(cover_placeholder_icon, live ? &icon_radio_player
									: (audiobook_mode ? &icon_book_headphones : &icon_music_note));
		// The aerial can arrive as full-resolution art from an icon set;
		// re-derive the size cap for whichever mark is now on the sleeve.
		placeholder_rescale();
		studio_empty_rescale();
	}
	sticker_pills_sync();
}

// Dresses the player for a book or for a track. Cheap and idempotent, like
// apply_live_mode(): called from every now-playing refresh and from the poll,
// and does nothing at all unless the answer changed.
static void apply_audiobook_mode(bool book, bool podcast) {
	// Whether this book is marked up decides what the chapter button does, not
	// whether it is there. A folder book's files are its chapters.
	bool chapters = book && (audiobook_chapter_count() > 0 || audiobook_part_count() > 1);

	// Books and podcasts both get the second-jump buttons, but not the same
	// pair of sizes: a book's forward jump steps over a pause, a podcast's
	// over a half-minute sponsor read. They are two separate settings on two
	// separate pages (podcast settings, and Audiobooks -> change controls).
	//
	// Speed carries over too, as a setting of its own. Nothing else does: a
	// podcast has no chapters, is not a single file, and sits in a real queue
	// of episodes. Chapters and the book icon stay with books.
	bool skips = book || podcast;
	int back = podcast && !book ? podcast_skip_back() : audiobook_skip_back();
	int forward = podcast && !book ? podcast_skip_forward() : audiobook_skip_forward();

	if (audiobook_mode_valid && book == audiobook_mode && podcast == podcast_mode &&
		chapters == audiobook_has_chapters && back == audiobook_skip_shown_back &&
		forward == audiobook_skip_shown_forward) {
		return;
	}
	audiobook_mode = book;
	podcast_mode = podcast;
	audiobook_has_chapters = chapters;
	audiobook_skip_shown_back = back;
	audiobook_skip_shown_forward = forward;
	audiobook_mode_valid = true;

	// The audiobook glyphs include a 50 px artwork canvas, wider than the
	// compact player's 42 px skip buttons. Draw only those alternate glyphs
	// smaller on the V1; the regular 34 px track-skip icons keep their
	// original size. Drawn from the source, so an SD set at its own
	// resolution lands at the same visible size.
	int skip_icon_drawn = !skips ? 34 : (bp_is_tempotec_v1() ? 38 : 50);
	if (prev_icon) {
		lv_image_set_src(prev_icon, !skips                            ? &icon_skip_back
									: back == AUDIOBOOK_SKIP_HUGE ? &icon_prev_60
									: back == AUDIOBOOK_SKIP_LONG ? &icon_prev_30
																  : &icon_prev_10);
		theme_icon_fit_scale(prev_icon, lv_image_get_src(prev_icon), skip_icon_drawn);
	}
	if (next_icon) {
		lv_image_set_src(next_icon, !skips                               ? &icon_skip_forward
									: forward == AUDIOBOOK_SKIP_HUGE ? &icon_next_60
									: forward == AUDIOBOOK_SKIP_LONG ? &icon_next_30
																	 : &icon_next_10);
		theme_icon_fit_scale(next_icon, lv_image_get_src(next_icon), skip_icon_drawn);
	}
	// A book has a menu of its own behind the usual glyph: chapters,
	// bookmarks, summary. On a podcast the same button goes straight to the
	// episodes, the only thing wanted from it, rather than to a menu whose one
	// useful entry would always be picked.
	if (more_btn_icon) {
		lv_image_set_src(more_btn_icon, podcast && !book ? &icon_podcast_episodes : &icon_ellipsis_vertical);
		theme_icon_fit_scale(more_btn_icon, lv_image_get_src(more_btn_icon), 22);
	}

	// The star and the repeat mode are about the music library and its queue.
	// On a book they are not merely useless: starring would write a row into
	// the music favourites for a file the music library does not index, and
	// the repeat mode would silently change what happens to the queue the book
	// interrupted.
	//
	// On a podcast the star stays but means something else: it follows the
	// podcast, putting it under the subscribed feeds -- the same promise the
	// star makes everywhere, "find this again without searching". Repeat still
	// goes: a queue of episodes is not an album, and looping the last twenty
	// instalments is nothing anybody asks for.
	if (fav_btn_obj) {
		if (book) {
			lv_obj_set_hidden(fav_btn_obj, true);
		} else {
			lv_obj_set_hidden(fav_btn_obj, false);
		}
	}
	if (repeat_btn_obj) {
		if (book || podcast) {
			lv_obj_set_hidden(repeat_btn_obj, true);
		} else {
			lv_obj_set_hidden(repeat_btn_obj, false);
		}
	}

	if (speed_btn_obj) {
		if (book || podcast) {
			lv_obj_set_hidden(speed_btn_obj, false);
			update_speed_button();
		} else {
			lv_obj_set_hidden(speed_btn_obj, true);
		}
	}

	// A book with no artwork gets the book and an episode the microphone, not
	// a musical note -- each the glyph its own page uses, drawn at the size
	// this one is, which is why the podcast row's 40 px copy is not the one
	// named here. Only touched when a station is not up: live mode owns this
	// icon while it is on.
	if (cover_placeholder_icon && !live_mode) {
		const lv_image_dsc_t *mark = book ? &icon_book_headphones : podcast ? &icon_podcast_cover : &icon_music_note;
		lv_image_set_src(cover_placeholder_icon, mark);
		placeholder_rescale();
		studio_empty_rescale();
	}
	sticker_pills_sync();
}

// ---------------------------------------------------------------------------
// Stopping on its own: at the end of a chapter, or after a while
//
// Both live here, in the poll that already runs twice a second, because both
// are questions about where playback has got to -- and neither wants a timer
// of its own that could fire while the book is paused, or after it has been
// swapped for a song.
// ---------------------------------------------------------------------------

// Where the chapter being listened to ends, or 0 when the book has no chapters
// or is on its last one. Worked out per poll rather than remembered, so a jump
// to another chapter is picked up without anything having to be told.
static double current_chapter_end(double position) {
	int index = audiobook_chapter_at(position);
	if (index < 0) {
		return 0;
	}
	double start = 0;
	if (!audiobook_chapter(index + 1, NULL, 0, &start)) {
		return 0; // the last chapter ends where the file does
	}
	return start;
}

static void pause_book_at(double seconds) {
	device_state_seek(seconds);
	if (audio_get_status() == AUDIO_STATUS_PLAYING) {
		audiobook_suppress_rewind_once();
		device_state_toggle_play_pause();
	}
	// Written through: stopping on purpose is exactly the moment somebody puts
	// the player down.
	audiobook_note_position(seconds, 0, true);
}

// Runs on every poll while a book is loaded.
//
// Only the chapter boundary: the sleep timers live in sleeptimer.c, where all
// three behave the same way.
static bool audiobook_auto_stop(const device_state_t *state) {
	if (state->status != AUDIO_STATUS_PLAYING || !audiobook_stop_at_chapter_end()) {
		return false;
	}
	double end = current_chapter_end(state->progress_current_secs);
	if (end > 0 && state->progress_current_secs >= end - 0.5) {
		pause_book_at(end);
		return true;
	}
	return false;
}

// The jump both the on-screen buttons and the side keys make. Clamped at both
// ends: asking for -10 s in the first second means the beginning, and running
// off the end of the file would stop the book instead of moving in it.
static void audiobook_seek_by(double delta, const device_state_t *state) {
	double target = state->progress_current_secs + delta;
	if (target < 0) {
		target = 0;
	}
	double length = state->progress_total_secs > 0 ? state->progress_total_secs : current_total_length;
	if (length > 1.0 && target > length - 1.0) {
		target = length - 1.0;
	}

	device_state_seek(target);
	// Written through immediately: a jump is a deliberate move, and the ten
	// second throttle would lose it if the player were switched off next.
	audiobook_note_position(target, length, true);
}

// Applies a playback status to the play/pause button and the progress timer.
// Called both optimistically (right after a button press, before the audio
// thread has caught up) and from update_progress() every poll, which is what
// keeps the UI from going stale if the track stops on its own.
// Which sleep timer, if any, owns what is playing.
//
// Books and podcasts have their own because they are listened to differently: a
// stretch that is right for falling asleep to music is not the one somebody
// chose for a chapter, and a podcast timer set at bedtime should not be counting
// down over an album the next morning. Everything else the transport plays --
// the card, Tidal, Qobuz -- is one thing and gets one timer.
//
// Three sources are none of them, and for the same reason: they do not go
// through the player's transport at all. The radio, the Game Boy and the
// Bluetooth receiver push their sound out through the external path, and there
// is no pause to give them -- stopping a station is a disconnection, stopping
// the emulator is stopping the game, and stopping the receiver is silence in a
// room where somebody else's phone is still playing. Only the radio ever
// reports playing here; the other two are written down so that it stays true if
// they ever start to. A muted Game Boy leaves the music transport in charge.
static sleeptimer_kind_t sleeptimer_kind_playing(void) {
	if (radio_is_active() || (gearboy_running() && !gearboy_muted()) || btreceiver_is_active()) {
		return SLEEPTIMER_COUNT;
	}
	if (audiobook_is_playing()) {
		return SLEEPTIMER_AUDIOBOOK;
	}
	char path[512];
	audio_get_current_file(path, sizeof(path));
	if (podcastcache_is_episode(path)) {
		return SLEEPTIMER_PODCAST;
	}
	return SLEEPTIMER_MUSIC;
}

// The play/pause button, in whichever look is chosen: the glyph in the accent,
// and under it, with the legacy look on, the disc. The original player's disc
// was white over artwork and in the dark palettes, and the palette's pressed
// surface in the light one when there is no cover to stand out against;
// playbutton.c keeps it white for an album tint; for theme accents it
// adjusts the colours where those would not read.
//
// Poster's deck stands on its own ground and not on the sleeve (see
// set_over_cover), so it is only "over artwork" in the other arrangements.
//
// Every path that can move one of the colours ends up here -- a new sleeve, a
// new palette, the cover tint, the legacy switch itself -- and it is cheap
// enough to run whenever the glyph is set.
static void paint_play_button(void) {
	if (!play_btn || !play_btn_icon) {
		return;
	}
	if (layout_sticker_now) {
		playbutton_paint(play_btn, play_btn_icon, true, lv_color_hex(STICKER_PINK_HEX), true, false);
		lv_obj_set_style_pad_all(play_btn, 0, 0);
		lv_obj_set_style_bg_color(play_btn, lv_color_hex(STICKER_PINK_HEX), 0);
		lv_obj_set_style_bg_opa(play_btn, LV_OPA_COVER, 0);
		lv_obj_set_style_border_width(play_btn, 2, 0);
		lv_obj_set_style_border_color(play_btn, lv_color_hex(STICKER_YELLOW_HEX), 0);
		lv_obj_set_style_border_opa(play_btn, LV_OPA_COVER, 0);
		lv_obj_set_style_image_recolor(play_btn_icon, lv_color_white(), 0);
		lv_obj_set_style_image_recolor_opa(play_btn_icon, LV_OPA_COVER, 0);
		if (sticker_view.play_ring) {
			int side = STICKER_PLAY_BTN - 2 * STICKER_PLAY_RING_PAD;
			if (side < 8)
				side = 8;
			lv_obj_set_size(sticker_view.play_ring, side, side);
			lv_obj_center(sticker_view.play_ring);
			lv_obj_set_hidden(sticker_view.play_ring, false);
		}
		lv_obj_center(play_btn_icon);
		lv_obj_move_foreground(play_btn_icon);
		return;
	}
	bool over_artwork = layout_vinyl_now || (chrome_over_cover && !layout_poster_now);
	// Waveform also uses the sleeve's colour without the explicit tint switch,
	// except in palettes which intentionally override it in chrome_accent().
	bool album_tinted = album_tone && (cover_tint ||
		(layout_wave_now && !theme_is_monochrome() && !theme_is_tokyo_night()));
	playbutton_paint(play_btn, play_btn_icon, play_legacy, chrome_accent(), over_artwork || theme()->dark,
					 album_tinted);
}

static void apply_playback_status(audio_status_t status) {
	bool playing = (status == AUDIO_STATUS_PLAYING);

	// The glyph is the accent colour: play and pause are the same control in
	// two states, and only the glyph changes between them. Under it there is
	// nothing, or -- with the legacy look on -- the disc (see paint_play_button).
	//
	// On a live stream there is no pause -- stopping and starting again does
	// not resume, it reconnects -- so the button says stop while it is on.
	// Stopped, it goes back to play: the station stays loaded, and pressing
	// it opens a fresh connection to the same one.
	lv_image_set_src(play_btn_icon,
					 live_mode ? (playing ? &icon_stop : &icon_play) : (playing ? &icon_pause : &icon_play));
	paint_play_button();

	// Keep polling either way, just less often when nothing is playing. The
	// timer must never be paused here: a track change is briefly reported as
	// STOPPED, and a timer paused on that reading leaves nothing running to
	// correct the progress bar and the play/pause icon.
	//
	// Dropping straight to the slow period on STOPPED is wrong too: the end of
	// a track is reported as STOPPED and the queue only advances on the next
	// poll, so the gap between two tracks would become the slow period, seconds
	// of silence reading as a player that stopped instead of going on. Stay on
	// the fast period for a moment after playback stops, which is exactly the
	// window the handover needs.
	if (playing) {
		polls_since_stop = 0;
	} else if (polls_since_stop < POLLS_FAST_AFTER_STOP) {
		polls_since_stop++;
	}

	bool settling = polls_since_stop < POLLS_FAST_AFTER_STOP;
	lv_timer_set_period(progress_slider_timer, (playing || settling) ? POLL_PERIOD_PLAYING_MS : POLL_PERIOD_IDLE_MS);
	lv_timer_resume(progress_slider_timer);

	// The status bar shows the same state, and told here rather than left to
	// wait for its own five-second poll.
	topbar_refresh_playback();

	// Every route into and out of playing comes through here -- the button, the
	// side keys, the end of a track, a remote, the poll putting the screen back
	// in step with the engine -- so it is the one place the sleep timers can be
	// told without being told twice. It is also the one place that knows what
	// is playing well enough to say which of the three it belongs to.
	sleeptimer_note_playing(playing ? sleeptimer_kind_playing() : SLEEPTIMER_COUNT);
	if (sleep_timer) {
		if (sleeptimer_any_running()) {
			lv_timer_resume(sleep_timer);
		} else {
			lv_timer_pause(sleep_timer);
		}
	}
}

// "3/24": which track of the queue is playing.
//
// It reads the queue itself, so it says the same thing whatever filled it --
// tracks off the card, a podcast's episodes, a Tidal or Qobuz album.
//
// The number is the track's place in the LIST, not in the dealt order: under
// shuffle those are two different things, and the list is the one that means
// something. Counting the deal gives a number that climbs by one at every
// track, which reads as a position in an album but is not one, since the
// tracks are picked at random from all over the card. Outside shuffle the two
// orders are the same array and the reading is identical.
//
// Blank rather than "1/1" when there is nothing to be lost in: a single track,
// a book (one long file), a stream (no queue at all), or playback that belongs
// to a phone over DLNA.
bool player_queue_position(int *position, int *count) {
	*position = 0;
	*count = 0;
	if (live_mode) {
		int index;
		int total;
		if (live_custom_nav && radio_list_position(&index, &total)) {
			*position = index + 1;
			*count = total;
			return true;
		}
		return false;
	}
	int total = playlist_count();
	int index = playlist_current_index();
	if (total <= 1 || index < 0 || audiobook_mode || dlna_owns_playback()) {
		return false;
	}
	*position = (int)playlist_current_entry() + 1;
	*count = total;
	return true;
}

static void update_queue_position(void) {
	if (!queue_position_label) {
		return;
	}

	if (live_mode) {
		int index;
		int count;
		if (live_custom_nav && radio_list_position(&index, &count)) {
			lv_label_set_text_fmt(queue_position_label, "%d/%d", index + 1, count);
		} else {
			lv_label_set_text(queue_position_label, "");
		}
		aam_strip_fit();
		return;
	}

	int count = playlist_count();
	int index = playlist_current_index();
	bool worth_saying = (layout_sticker_now ? count >= 1 : count > 1) && index >= 0 && !audiobook_mode && !dlna_owns_playback();

	if (!worth_saying) {
		lv_label_set_text(queue_position_label, "");
		aam_strip_fit(); // the room it has given back is the names' again
		sticker_pills_sync();
		return;
	}
	lv_label_set_text_fmt(queue_position_label, "%d/%d", (int)playlist_current_entry() + 1, count);
	aam_strip_fit();
	sticker_pills_sync();
}

// Works out view_start and view_length for playback at `position` in a file
// `total` seconds long. Asked on every poll rather than at a chapter change:
// a seek, a skip or the book simply playing on moves into another chapter, and
// nothing has to be told.
static void view_update(double position, double total) {
	view_start = 0;
	view_length = total > 0 ? total : 0;
	if (view_length <= 0 || !audiobook_mode || !audiobook_has_chapters || !audiobook_duration_per_chapter()) {
		return;
	}
	int index = audiobook_chapter_at(position);
	double start = 0;
	if (index < 0 || !audiobook_chapter(index, NULL, 0, &start)) {
		return;
	}
	double end = total;
	if (!audiobook_chapter(index + 1, NULL, 0, &end) || end > total) {
		end = total; // the last chapter ends where the file does
	}
	if (start < 0 || end - start < 1.0) {
		return; // a mark with nothing after it: the whole file is the better answer
	}
	view_start = start;
	view_length = end - start;
}

// Where `position` sits along the bar, 0 to 1000, the slider's range.
static int view_value(double position) {
	if (view_length <= 0) {
		return 0;
	}
	double fraction = (position - view_start) / view_length;
	if (fraction < 0) {
		fraction = 0;
	}
	if (fraction > 1) {
		fraction = 1;
	}
	return (int)(fraction * 1000);
}

// The other way round: the second of the file that slider value `value` is.
static double view_seconds(int value) { return view_start + view_length * value / 1000.0; }

// Writes the two clocks that sit under the ends of the progress bar: elapsed
// on the left, total length on the right -- both of the file, or both of the
// chapter (see view_start).
static void set_progress_label(double current_secs, double total_secs) {
	view_update(current_secs, total_secs);
	double shown = 0;
	if (view_length > 0) {
		lv_slider_set_value(progress_slider, view_value(current_secs), LV_ANIM_OFF);
		shown = current_secs - view_start;
		if (shown < 0) {
			shown = 0;
		}
	}

	formatDoubleSeconds(shown, progress_label_text, sizeof(progress_label_text));
	lv_label_set_text(elapsed_label, progress_label_text);

	formatDoubleSeconds(view_length, progress_label_text, sizeof(progress_label_text));
	lv_label_set_text(remaining_label, progress_label_text);

	// Written from here because this is the one place that runs on every poll
	// and on every track change, which is exactly when the answer can move.
	update_queue_position();
	sticker_seek_fit();

	// The LCD page redraws the same answer as segments and dots: the clocks
	// say what the labels say, the dots say where the bar stands.
	if (layout_lcd_now && lcd_up) {
		lcd_clock_update();
		lcd_progress_apply(lv_slider_get_value(progress_slider));
	}
}

// The A-B loop points on the progress bar, drawn over it rather than as part
// of it: the slider is the bar and its own parts draw the track, so the two
// ticks are separate objects placed from the slider's own rect on every
// poll. The fraction is the same one view_value() uses, so a tick and the
// playhead can never disagree about where a point sits -- whatever the view
// (a chapter of a book, say) or the playback speed.
static void update_ab_markers(void) {
	if (!progress_slider || !ab_marker_a_line || !ab_marker_a_label ||
		!ab_marker_b_line || !ab_marker_b_label) {
		return;
	}

	double a = audio_ab_a();
	double b = audio_ab_b();
	if (a < 0.0 || b < 0.0 || view_length <= 0.0) {
		lv_obj_set_hidden(ab_marker_a_line, true);
		lv_obj_set_hidden(ab_marker_a_label, true);
		lv_obj_set_hidden(ab_marker_b_line, true);
		lv_obj_set_hidden(ab_marker_b_label, true);
		return;
	}

	lv_area_t s;
	lv_obj_get_coords(progress_slider, &s);
	int bar_w = s.x2 - s.x1 + 1;
	int bar_h = s.y2 - s.y1 + 1;
	int label_h = (int)lv_font_get_line_height(bp_format_label_font());

	// On the LCD page the ticks are drawn from the layout's own numbers
	// rather than from the slider's rect: the slider is the host whole, its
	// band down the middle, and the letter stands in the thumb's room above
	// it. Their colour is the page's, not the deck's.
	if (layout_lcd_now && lcd_up) {
		int band_w = (int)lv_obj_get_width(player_screen) - 2 * LCD_MARGIN;
		for (int i = 0; i < 2; i++) {
			lv_obj_t *line = i == 0 ? ab_marker_a_line : ab_marker_b_line;
			lv_obj_t *label = i == 0 ? ab_marker_a_label : ab_marker_b_label;
			double p = i == 0 ? a : b;
			double frac = (p - view_start) / view_length;
			if (frac < 0.0) {
				frac = 0.0;
			}
			if (frac > 1.0) {
				frac = 1.0;
			}
			int x = LCD_MARGIN + (int)(frac * (double)band_w);
			if (line) {
				lv_obj_set_size(line, 3, LCD_DOT);
				lv_obj_set_pos(line, x - 1, LCD_DOTS_REACH);
				lv_obj_set_style_bg_color(line, lcd_accent(), 0);
				lv_obj_set_hidden(line, false);
			}
			if (label) {
				lv_obj_set_size(label, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
				lv_obj_set_pos(label, x - 8, LCD_DOTS_REACH - label_h - 2);
				lv_obj_set_style_text_color(label, lcd_accent(), 0);
				lv_obj_set_hidden(label, false);
			}
		}
		return;
	}

	for (int i = 0; i < 2; i++) {
		lv_obj_t *line = i == 0 ? ab_marker_a_line : ab_marker_b_line;
		lv_obj_t *label = i == 0 ? ab_marker_a_label : ab_marker_b_label;
		double p = i == 0 ? a : b;

		double frac = (p - view_start) / view_length;
		if (frac < 0.0) {
			frac = 0.0;
		}
		if (frac > 1.0) {
			frac = 1.0;
		}
		int x = s.x1 + (int)(frac * (double)bar_w);

		// The line stands on the bar's own track; the letter sits just above
		// it, clear of the knob that travels along the same axis.
		lv_obj_set_size(line, 3, bar_h);
		lv_obj_set_pos(line, x - 1, s.y1);
		lv_obj_set_size(label, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
		lv_obj_set_pos(label, x - 8, s.y1 - label_h - 4);

		lv_obj_set_hidden(line, false);
		lv_obj_set_hidden(label, false);
	}
}

// True while a decode is in flight at the worker.
static bool cover_request_outstanding;

// What the artwork on screen IS, as cover_source_id() reports it, so the next
// track can be asked "the same picture?" before anything is thrown away. 0 when
// it is not known -- the answer has not come back yet, or there is no artwork.
static uint64_t cover_shown_id;

// The id of the picture now being decoded, when it was already known before the
// decode was asked for. Saves hashing the same file twice.
static uint64_t cover_incoming_id;

// Hashing never happens on this thread: it reads the picture out of the file,
// which is the work the loader exists to keep off the interface. So there is a
// question outstanding, and two reasons to have asked it.
static enum {
	COVER_ID_IDLE,
	COVER_ID_NEW_TRACK, // is the next track's picture the one already up?
	COVER_ID_MEASURE,   // what is the picture that just went up?
} cover_id_state;

// How often the loader's answers are looked for while one is outstanding. The
// progress poll comes round only every half second (two seconds when paused),
// and a track change asks twice -- what the picture is, then the picture -- so
// waiting for it added up to a second, or four, on top of the work itself.
// This timer runs only while a question is out and stops itself after.
#define COVER_POLL_MS 30
static lv_timer_t *cover_poll_timer;
static void cover_poll_start(void);
static void prefetch_next_cover(void);

// With artwork loaded the controls sit on the always-dark blurred backdrop,
// so the chrome -- titles, clocks, transport glyphs, the chevron -- is light
// in the existing themes. Amber on Black keeps its signal accent in either
// state. Local style props are laid over the theme styles and removed again
// when needed so the no-cover panel keeps following the selected palette.
// Poster's fade, up or down with the sleeve it melts: see the Poster section.
static void poster_fade_apply(void);

// The picture at the width of the screen, and the note that stands in for it.
//
// One place, because Studio hides both -- the sleeve there is a smaller picture
// of its own over the blurred copy -- and the artwork arrives on a worker, so
// whatever the arrangement did when it was set up would be undone the moment a
// cover landed.
static void cover_show(bool have_cover) {
	if (!cover_img) {
		return;
	}
	bool studio = layout_studio_now;
	if (have_cover && !studio) {
		lv_obj_set_hidden(cover_img, false);
	} else {
		lv_obj_set_hidden(cover_img, true);
	}
	if (!cover_placeholder_icon) {
		return;
	}
	if (!have_cover && !studio) {
		lv_obj_set_hidden(cover_placeholder_icon, false);
	} else {
		lv_obj_set_hidden(cover_placeholder_icon, true);
	}
	// On the V1 the cover panel is clear, so the empty sleeve is drawn by the
	// frame itself: a rounded square of the cover colour with the note on it.
	// Only while there is nothing in it -- under a picture it is covered, and
	// in Studio, which draws its own empty square, it would show through.
	if (cover_art_group && backdrop_full) {
		lv_obj_set_style_bg_opa(cover_art_group, (!have_cover && !studio) || layout_sticker_now ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
	}
	poster_fade_apply(); // the melt at the sleeve's foot follows the picture
}

static void set_over_cover(bool on) {
	chrome_over_cover = on;

	// Poster's deck stands on its own opaque ground rather than on the blurred
	// sleeve, so the chrome on it keeps the theme's colours whatever is
	// playing; the chevron still parks over the artwork, which reaches the top
	// of the screen in that arrangement.
	bool over = layout_vinyl_now || (on && !layout_poster_now);

	// Amber on Black and OLED: the deck's own role colours, over artwork or not.
	bool mono = theme_is_monochrome();
	bool tokyo = theme_is_tokyo_night();
	lv_obj_t *const text_objs[] = {song_title_label, elapsed_label, remaining_label};
	lv_obj_t *const dim_objs[] = {song_artist_label, format_label, queue_position_label};
	lv_obj_t *const icon_objs[] = {prev_icon, next_icon};

	for (size_t i = 0; i < sizeof(text_objs) / sizeof(text_objs[0]); i++) {
		if (!text_objs[i]) {
			continue;
		}
		if (mono) {
			lv_obj_set_style_text_color(text_objs[i],
									   theme_player_chrome_color(THEME_PLAYER_CHROME_PRIMARY), 0);
		} else if (tokyo && text_objs[i] == song_title_label) {
			// The track name keeps the deck's violet over artwork and over the
			// plain page alike; the two clocks beside it stay light.
			lv_obj_set_style_text_color(text_objs[i], theme_player_chrome_color(THEME_PLAYER_CHROME_PRIMARY), 0);
		} else if (over) {
			lv_obj_set_style_text_color(text_objs[i], lv_color_white(), 0);
		} else {
			lv_obj_remove_local_style_prop(text_objs[i], LV_STYLE_TEXT_COLOR, 0);
		}
	}
	for (size_t i = 0; i < sizeof(dim_objs) / sizeof(dim_objs[0]); i++) {
		if (!dim_objs[i]) {
			continue;
		}
		if (mono) {
			lv_obj_set_style_text_color(dim_objs[i],
									   theme_player_chrome_color(THEME_PLAYER_CHROME_SECONDARY), 0);
		} else if (tokyo && dim_objs[i] == song_artist_label) {
			lv_obj_set_style_text_color(dim_objs[i], theme_semantic_color(THEME_SEMANTIC_CYAN), 0);
		} else if (tokyo && dim_objs[i] == format_label) {
			lv_obj_set_style_text_color(dim_objs[i], theme_player_chrome_color(THEME_PLAYER_CHROME_SECONDARY), 0);
		} else if (over) {
			lv_obj_set_style_text_color(dim_objs[i], lv_color_make(200, 200, 200), 0);
		} else {
			lv_obj_remove_local_style_prop(dim_objs[i], LV_STYLE_TEXT_COLOR, 0);
		}
	}
	// Album Art Max's strip and header are drawn in the record's colour: the
	// artist's name beside the title, the format line and the place in the queue
	// are all the sleeve's, and so is the band under them (paint_progress_tint).
	// Set here, at the end of the dimming above, so that every path which
	// recolours the chrome -- a new palette, a new sleeve -- leaves them saying
	// the same thing.
	if (layout_aam_now) {
		lv_color_t ink = aam_accent();
		lv_obj_t *const tinted[] = {song_artist_label, format_label, queue_position_label};
		for (size_t i = 0; i < sizeof(tinted) / sizeof(tinted[0]); i++) {
			if (tinted[i]) {
				lv_obj_set_style_text_color(tinted[i], ink, 0);
			}
		}
	}
	// The cover-tint option owns the artist, format/year and queue-position
	// lines too. Apply this after the ordinary over-cover and palette rules so
	// every route into this function (new artwork, layout change, or theme
	// change) agrees.
	if (cover_tint && album_tone) {
		lv_color_t ink = aam_accent();
		lv_obj_t *const tinted[] = {song_artist_label, format_label, queue_position_label};
		for (size_t i = 0; i < sizeof(tinted) / sizeof(tinted[0]); i++) {
			if (tinted[i]) {
				lv_obj_set_style_text_color(tinted[i], ink, 0);
			}
		}
	}

	for (size_t i = 0; i < sizeof(icon_objs) / sizeof(icon_objs[0]); i++) {
		if (!icon_objs[i]) {
			continue;
		}
		if (mono) {
			lv_obj_set_style_image_recolor(icon_objs[i],
									   theme_player_chrome_color(THEME_PLAYER_CHROME_PRIMARY), 0);
			lv_obj_set_style_image_recolor_opa(icon_objs[i], LV_OPA_COVER, 0);
		} else if (tokyo) {
			// The skip glyphs are cyan on this deck whether or not artwork is
			// behind them: the blurred backdrop is dark in either case.
			lv_obj_set_style_image_recolor(icon_objs[i], theme_semantic_color(THEME_SEMANTIC_CYAN), 0);
			lv_obj_set_style_image_recolor_opa(icon_objs[i], LV_OPA_COVER, 0);
		} else if (over) {
			lv_obj_set_style_image_recolor(icon_objs[i], lv_color_white(), 0);
			lv_obj_set_style_image_recolor_opa(icon_objs[i], LV_OPA_COVER, 0);
		} else if (theme_uses_function_glyphs() && !theme_is_liquid_glass()) {
			lv_obj_set_style_image_recolor(icon_objs[i], theme_semantic_color(THEME_SEMANTIC_CYAN), 0);
			lv_obj_set_style_image_recolor_opa(icon_objs[i], LV_OPA_COVER, 0);
		} else {
			// Liquid Glass keeps the deck's default icon colouring: the player
			// is left exactly as it is under the standard themes.
			lv_obj_remove_local_style_prop(icon_objs[i], LV_STYLE_IMAGE_RECOLOR, 0);
			lv_obj_remove_local_style_prop(icon_objs[i], LV_STYLE_IMAGE_RECOLOR_OPA, 0);
		}
	}

	paint_play_button(); // the glyph, and the disc under it where there is one

	// Repeat/shuffle is repainted here as well as by the transport painter:
	// this is the common path for a newly decoded sleeve and a palette change,
	// so the mode glyph cannot be left behind in the theme accent.
	if (repeat_btn_icon) {
		update_repeat_button();
	}

	// The floating chevron parks over the artwork's top-left corner.
	back_btn_over_cover(on || layout_sticker_now);

	if (layout_sticker_now) {
		back_btn_cover_tint(true, lv_color_hex(STICKER_YELLOW_HEX));
		lv_color_t ink = lv_color_hex(STICKER_INK_DARK_HEX);
		lv_color_t cyan = lv_color_hex(STICKER_CYAN_HEX);
		lv_obj_t *const dark_labels[] = {song_title_label, song_artist_label, format_label, queue_position_label};
		for (size_t i = 0; i < sizeof(dark_labels) / sizeof(dark_labels[0]); i++) {
			if (dark_labels[i]) {
				lv_obj_set_style_text_color(dark_labels[i], ink, 0);
				lv_obj_set_style_text_opa(dark_labels[i], LV_OPA_COVER, 0);
			}
		}
		lv_obj_t *const cyan_labels[] = {elapsed_label, remaining_label, sticker_view.album_label};
		for (size_t i = 0; i < sizeof(cyan_labels) / sizeof(cyan_labels[0]); i++) {
			if (cyan_labels[i])
				lv_obj_set_style_text_color(cyan_labels[i], cyan, 0);
		}
		if (speed_btn_label)
			lv_obj_set_style_text_color(speed_btn_label, lv_color_white(), 0);
		for (size_t i = 0; i < sizeof(icon_objs) / sizeof(icon_objs[0]); i++) {
			if (icon_objs[i]) {
				lv_obj_set_style_image_recolor(icon_objs[i], lv_color_white(), 0);
				lv_obj_set_style_image_recolor_opa(icon_objs[i], LV_OPA_COVER, 0);
			}
		}
	}
}

// Told before the loaded track's artwork is freed. The screensaver borrows
// those pixels and can still be up behind a blanked panel when a track
// changes, so it has to let go first.
static void (*cover_release_cb)(void);

void player_set_cover_release_cb(void (*cb)(void)) { cover_release_cb = cb; }

// The path whose artwork is currently up. A live stream refreshes its text
// several times a minute (every new on-air title), and re-decoding the same
// station icon each time would be pointless work on the UI thread.
static char cover_shown_path[512];

static void reload_cover(const char *filepath);

// Shows the placeholder and asks the worker for the album art of `filepath`.
// Nothing is read or decoded here: on the X1600E that work is seconds long,
// and doing it on this thread at every track change -- including the automatic
// one when a song ends -- froze whatever the user was doing at that moment,
// the file browser most of all. The finished pictures are collected by
// apply_cover_result() from the progress timer tick.
// Rec. 601 luma, which is what "how bright does this look" means to an eye and
// not to a sum of three channels.
static int luma_of(int r, int g, int b) { return (r * 299 + g * 587 + b * 114) / 1000; }

// The sleeve's colour with its strength cut to `sat` per cent of the distance
// from grey and its brightness moved to `want`. Darkening is a plain ratio, so
// no channel can clip; brightening walks each channel the same fraction of the
// way to white, which keeps the hue where it was.
static lv_color_t tone_shaped(int sat, int want) {
	uint32_t raw = album_tone;
	if (!raw) {
		lv_color_t accent = theme()->accent;
		raw = ((uint32_t)accent.red << 16) | ((uint32_t)accent.green << 8) | accent.blue;
	}
	int r = (int)((raw >> 16) & 0xFF), g = (int)((raw >> 8) & 0xFF), b = (int)(raw & 0xFF);

	int grey = luma_of(r, g, b);
	r = grey + (r - grey) * sat / 100;
	g = grey + (g - grey) * sat / 100;
	b = grey + (b - grey) * sat / 100;

	int luma = luma_of(r, g, b);
	if (luma > want && luma > 0) {
		r = r * want / luma;
		g = g * want / luma;
		b = b * want / luma;
	} else if (luma < want && luma < 255) {
		int step = (want - luma) * 255 / (255 - luma);
		r += (255 - r) * step / 255;
		g += (255 - g) * step / 255;
		b += (255 - b) * step / 255;
	}
	return lv_color_make((uint8_t)r, (uint8_t)g, (uint8_t)b);
}

// What the pills and the disc are filled with, and what the waveform is drawn
// in. Cover Flow throws the same hue under the record in the middle, which is
// what makes the two pages look like they belong to the same player.
static lv_color_t alt_surface(void) { return tone_shaped(ALT_SURFACE_SAT, ALT_SURFACE_LUMA); }
static lv_color_t alt_mark(void) {
	return theme_is_monochrome()
			   ? theme_player_chrome_color(THEME_PLAYER_CHROME_PLAYBACK)
			   : tone_shaped(ALT_MARK_SAT, ALT_MARK_LUMA);
}

// The sleeve's colour as the cover tint switch asks for it: alt_mark() without
// its monochrome guard. That guard is the palettes' own business -- Amber on
// Black and OLED are one hue on purpose, and the Waveform arrangement
// respects it -- but a switch the user has found and turned on is an
// instruction, and leaving it silently doing nothing on those two themes
// makes it read as broken rather than as a palette being kept. So where the
// switch is on, the record wins on every theme; where it is off, nothing here
// is asked at all and the guard stands exactly as it did.
static lv_color_t cover_mark(void) { return tone_shaped(ALT_MARK_SAT, ALT_MARK_LUMA); }

static lv_color_t chrome_accent(void) {
	// Switched on, the sleeve's colour comes before every palette answer
	// below, the monochrome ones included: the record winning over the theme
	// is the whole of what the switch says. album_tone is 0 until a cover is
	// on screen, so a track with no artwork keeps exactly the colours it has
	// always had.
	if (cover_tint && album_tone) {
		return cover_mark();
	}
	if (theme_is_monochrome()) {
		return theme_player_chrome_color(THEME_PLAYER_CHROME_PLAYBACK);
	}
	// Tokyo Night's play/pause glyph, and whatever else lights up with it,
	// wears the deck's violet rather than the theme accent: the accent stays
	// with the progress bar, which is what the palette preview promises.
	if (theme_is_tokyo_night()) {
		return theme_player_chrome_color(THEME_PLAYER_CHROME_PLAYBACK);
	}
	return layout_wave_now ? alt_mark() : theme()->accent;
}

// What the played stretch of the progress bar and the middle of its knob are
// drawn in. Its own answer and not chrome_accent()'s: the two have never been
// the same colour on every palette -- Tokyo Night's bar keeps the theme
// accent while its play glyph wears the deck's violet -- so the cover tint
// needs a way to take the bar over that leaves that alone. The unplayed
// stretch follows the same tint at its usual translucent strength.
static lv_color_t progress_tint(void) {
	// Album Art Max is the record's page and not the theme's: there the sleeve's
	// colour is the design, whether or not the cover tint is switched on for the
	// rest of the player.
	if (album_tone && (cover_tint || layout_aam_now)) {
		return cover_mark(); // the switch's colour, on the monochrome palettes too
	}
	return theme_is_monochrome() ? theme_player_chrome_color(THEME_PLAYER_CHROME_PLAYBACK) : theme()->accent;
}

// What Album Art Max draws its own marks in: the band, the artist's name, the
// heart, the format line and the place in the queue are all one colour, and that
// colour is the sleeve's. The theme takes over only when there is no artwork to
// take it from.
static lv_color_t aam_accent(void) { return album_tone ? cover_mark() : chrome_accent(); }

static void paint_progress_tint(void) {
	if (!progress_slider) {
		return;
	}
	if (layout_sticker_now) {
		lv_obj_set_style_bg_color(progress_slider, lv_color_hex(STICKER_TRACK_HEX), LV_PART_MAIN);
		lv_obj_set_style_bg_opa(progress_slider, LV_OPA_COVER, LV_PART_MAIN);
		lv_obj_set_style_bg_color(progress_slider, lv_color_hex(STICKER_PINK_HEX), LV_PART_INDICATOR);
		lv_obj_set_style_bg_opa(progress_slider, LV_OPA_COVER, LV_PART_INDICATOR);
		lv_obj_set_style_bg_grad_dir(progress_slider, LV_GRAD_DIR_NONE, LV_PART_INDICATOR);
		lv_obj_set_style_bg_color(progress_slider, lv_color_hex(STICKER_YELLOW_HEX), LV_PART_KNOB);
		lv_obj_set_style_bg_opa(progress_slider, LV_OPA_COVER, LV_PART_KNOB);
		lv_obj_set_style_border_width(progress_slider, 0, LV_PART_KNOB);
		lv_obj_set_style_pad_all(progress_slider, 3, LV_PART_KNOB);
		lv_obj_set_style_shadow_width(progress_slider, 0, LV_PART_KNOB);
		return;
	}
	lv_color_t tint = progress_tint();
	// LCD paints no bar of its own: the dots are the bar, the slider's parts
	// stay as lcd_put() left them -- transparent -- and the deck's colours
	// have nothing to say here. Writing them back was what put a band of the
	// deck behind the dots.
	if (layout_lcd_now) {
		return;
	}
	lv_obj_set_style_bg_color(progress_slider, tint, LV_PART_INDICATOR);
	lv_obj_set_style_bg_color(progress_slider, tint, LV_PART_KNOB);
	if (!layout_aam_now && !layout_wave_now) {
		bool tinted_rest = cover_tint && album_tone;
		lv_color_t rest = tinted_rest ? tint
			: theme_is_monochrome()
				? theme_player_chrome_color(THEME_PLAYER_CHROME_PROGRESS_REST)
				: lv_color_white();
		lv_obj_set_style_bg_color(progress_slider, rest, LV_PART_MAIN);
		lv_obj_set_style_bg_opa(progress_slider,
			tinted_rest ? LV_OPA_30 : theme_is_monochrome() ? LV_OPA_COVER : LV_OPA_30,
			LV_PART_MAIN);
	}
	if (layout_aam_now) {
		// Album Art Max's band is read as a stretch of colour rather than as a
		// line: the played part starts a step lighter at the first second and
		// deepens to the accent at the head (the concept's peach into its
		// pink). Written here because this is where the colour is decided --
		// the theme's, or the sleeve's with the cover tint on.
		lv_obj_set_style_bg_color(progress_slider, lv_color_lighten(tint, AAM_BAR_LIGHTEN), LV_PART_INDICATOR);
		lv_obj_set_style_bg_grad_color(progress_slider, tint, LV_PART_INDICATOR);
		lv_obj_set_style_bg_grad_dir(progress_slider, LV_GRAD_DIR_HOR, LV_PART_INDICATOR);
	}
}

// The type on that surface. Worked out rather than fixed so that a change to
// ALT_SURFACE_LUMA cannot quietly leave the title unreadable.
static lv_color_t alt_ink(void) {
	lv_color_t s = alt_surface();
	return luma_of(s.red, s.green, s.blue) > 140 ? lv_color_hex(0x1A1A1A) : lv_color_white();
}

static void lyrics_repaint_lit(void);

// The ellipsis's colour. It trails the transport's accent whenever that accent
// is the sleeve's -- the cover-tint switch, or the alternative arrangement's
// sleeve-coloured glyphs -- so the overflow menu does not sit grey among
// controls all wearing the record. Everywhere else it keeps the muted menu
// grey it has always had: the theme accent is a page-wide accent, and the
// overflow menu is deliberately not wearing it.
static void paint_overflow_tint(void) {
	if (!more_btn_icon) {
		return;
	}
	lv_color_t color;
	if (layout_sticker_now) {
		color = lv_color_white();
	} else if (album_tone && (cover_tint || layout_wave_now)) {
		color = chrome_accent();
	} else if (theme_is_monochrome() || theme_is_tokyo_night()) {
		// The deck's own muted role: grey-violet on Tokyo Night, the muted
		// grey on Amber on Black and OLED.
		color = theme_player_chrome_color(THEME_PLAYER_CHROME_OVERFLOW);
	} else {
		color = lv_color_make(150, 150, 150);
	}
	lv_obj_set_style_image_recolor(more_btn_icon, color, 0);
	lv_obj_set_style_image_recolor_opa(more_btn_icon, LV_OPA_COVER, 0);
	// Album Art Max's menu is three drawn lines rather than the ellipsis, and
	// they are the one thing on that page that has to look like the same
	// button: same colour, decided in the one place that decides it.
	for (int i = 0; i < 3; i++) {
		if (aam_menu_bar[i]) {
			lv_obj_set_style_bg_color(aam_menu_bar[i], color, 0);
		}
	}
}

// The two glyphs that wear the accent, and the bar that wears its own,
// repainted whenever the accent of the moment can have moved: the play/pause
// glyph, the repeat/shuffle mode and the played stretch of the progress bar.
// The ellipsis with them, whenever the accent is the sleeve's.
static void paint_transport_tint(void) {
	if (layout_sticker_now) {
		back_btn_cover_tint(true, lv_color_hex(STICKER_YELLOW_HEX));
	} else {
		bool tinted = cover_tint && album_tone;
		back_btn_cover_tint(tinted, tinted ? cover_mark() : theme()->accent);
	}
	paint_play_button();
	if (repeat_btn_icon) {
		update_repeat_button();
	}
	paint_overflow_tint();
	paint_progress_tint();
	wave_drawn = -1; // the bars, where they are up, are the old colour
	lyrics_repaint_lit(); // the sung line wears it too
}

// Hides the artist's pill when there is no artist. An empty pill is a blank
// lozenge sitting on the sleeve for no reason, and a stream between titles has
// no artist for seconds at a time.
static void alt_pills_sync(void) {
	sticker_pills_sync();
	if (!alt_artist_pill || !song_artist_label) {
		return;
	}
	const char *artist = lv_label_get_text(song_artist_label);
	if (artist && artist[0]) {
		lv_obj_set_hidden(alt_artist_pill, false);
	} else {
		lv_obj_set_hidden(alt_artist_pill, true);
	}
}

// Puts the sleeve's colour on everything the alternative layout tints -- and,
// in the standard layout, takes it off again. That second half is the point:
// these are local style properties on widgets the two arrangements share, so
// leaving them behind painted the standard page in the last sleeve's ink.
static void paint_alt_tint(void) {
	if (!alt_title_pill) {
		return;
	}

	if (!layout_alt_now) {
		if (song_artist_label) {
			lv_obj_remove_local_style_prop(song_artist_label, LV_STYLE_TEXT_OPA, 0);
		}
		// And the title and the artist go back to being whatever the page they
		// are on says they are. Asked of the one function that knows -- the
		// colour depends on whether there is artwork behind them, not on the
		// theme alone, and a second copy of that rule here would be a second
		// place for it to go out of date.
		set_over_cover(chrome_over_cover);
		update_fav_button(); // which owns the star's colour in both arrangements
		paint_transport_tint();
		wave_drawn = -1;
		return;
	}

	lv_color_t surface = alt_surface();
	bool mono = theme_is_monochrome();
	lv_color_t title_ink = mono
						 ? theme_player_chrome_color(THEME_PLAYER_CHROME_PRIMARY)
						 : alt_ink();
	lv_color_t artist_ink = mono
						  ? theme_player_chrome_color(THEME_PLAYER_CHROME_SECONDARY)
						  : title_ink;

	lv_obj_set_style_bg_color(alt_title_pill, surface, 0);
	lv_obj_set_style_bg_color(alt_artist_pill, surface, 0);
	lv_obj_set_style_bg_color(alt_fav_circle, surface, 0);

	if (song_title_label) {
		lv_obj_set_style_text_color(song_title_label, title_ink, 0);
	}
	if (song_artist_label) {
		lv_obj_set_style_text_color(song_artist_label, artist_ink, 0);
		lv_obj_set_style_text_opa(song_artist_label, mono ? LV_OPA_COVER : LV_OPA_80, 0);
	}
	update_fav_button();
	alt_pills_sync();
	paint_transport_tint();

	wave_drawn = -1; // the bars are the old colour
}

// Whether what is playing is an ordinary file on the card.
//
// Asked of the state and the caches rather than of a flag raised at the start,
// for the reason written at apply_audiobook_mode(): a flag has to be cleared on
// every route by which the track can change, and the first route forgotten
// leaves the player dressed as the wrong thing.
//
// Everything that is not a file on the card is somebody else's audio passing
// through: the radio has no length, Qobuz, Tidal, a podcast and a phone pushing
// over DLNA all play out of a cache folder that is emptied behind them, and
// AirPlay does not go through the decoder at all -- during an AirPlay session
// `current_file` still names whatever local track was loaded last, so it has to
// be asked separately rather than inferred from the path.
//
// An audiobook is the one exception that IS a file on the card. It is left out
// anyway: the page is already dressed as a book -- chapters instead of a queue,
// skips instead of tracks, no star -- and none of what the alternative
// arrangement adds means anything to one. A shape drawn across nine hours of
// speech is a flat stripe, and the nine hours would have to be decoded to find
// that out.
static bool playing_local_file(const device_state_t *state) {
	if (state->live || !state->current_file[0] || audiobook_is_playing()) {
		return false;
	}
	airplay_state_t air;
	airplay_get_state(&air);
	if (air.playing) {
		return false;
	}
	const char *f = state->current_file;
	return !subsonicstream_owns(f) && !absstream_owns(f) && !qobuzcache_owns(f) && !tidalcache_owns(f) &&
		   !jellyfincache_owns(f) &&
		   !podcastcache_is_episode(f) && !dlna_owns_path(f) && !dlna_owns_playback();
}

// Puts the progress slider over the waveform, or back where it belongs.
//
// The slider is the only thing on the page that knows how to turn a finger into
// a seek -- the waveform is a picture and nothing more -- so the alternative
// layout must not hide it. It moves inside the waveform's box instead,
// stretched over the whole of it so that a press anywhere on the bars is a
// press on the slider, with every part of it drawn as nothing. What is seen is
// the waveform; what is dragged is the slider.
// Leaves the shape of the track, where the panel above it overlaps it, to the
// slider laid over it.
static void cover_panel_hit_test_cb(lv_event_t *e) {
	lv_hit_test_info_t *info = lv_event_get_hit_test_info(e);
	if (!info || !wave_box || lv_obj_is_hidden(wave_box)) {
		return;
	}
	lv_area_t wave;
	lv_obj_get_coords(wave_box, &wave);
	const lv_point_t *p = info->point;
	if (p->x >= wave.x1 && p->x <= wave.x2 && p->y >= wave.y1 && p->y <= wave.y2) {
		info->res = false;
	}
}

static void slider_over_waveform(bool over) {
	if (!progress_slider) {
		return;
	}

	if (over && wave_box) {
		lv_obj_set_parent(progress_slider, wave_box);
		lv_obj_set_size(progress_slider, lv_pct(100), wave_h);
		lv_obj_align(progress_slider, LV_ALIGN_CENTER, 0, 0);
		lv_obj_set_style_bg_opa(progress_slider, LV_OPA_TRANSP, LV_PART_MAIN);
		lv_obj_set_style_bg_opa(progress_slider, LV_OPA_TRANSP, LV_PART_INDICATOR);
		lv_obj_set_style_opa(progress_slider, LV_OPA_TRANSP, LV_PART_KNOB);
		lv_obj_move_foreground(progress_slider); // over the canvas, which takes no presses anyway
		return;
	}

	if (lv_obj_get_parent(progress_slider) == wave_box) {
		lv_obj_set_parent(progress_slider, player_menu);
		lv_obj_move_to_index(progress_slider, lv_obj_get_index(wave_box) + 1);
	}
	lv_obj_set_size(progress_slider, compact_progress_width > 0 ? compact_progress_width : lv_pct(100),
				 PROGRESS_TRACK_HEIGHT);
	lv_obj_remove_local_style_prop(progress_slider, LV_STYLE_BG_OPA, LV_PART_MAIN);
	lv_obj_set_style_bg_opa(progress_slider,
							 theme_is_monochrome() ? LV_OPA_COVER : LV_OPA_30, LV_PART_MAIN);
	lv_obj_remove_local_style_prop(progress_slider, LV_STYLE_BG_OPA, LV_PART_INDICATOR);
	lv_obj_remove_local_style_prop(progress_slider, LV_STYLE_OPA, LV_PART_KNOB);
}

// ---------------------------------------------------------------------------
// Studio: the sleeve in the middle, the blurred artwork behind the whole screen
//
// Nothing here is drawn by hand. The sleeve is the picture the page already
// decoded, shown at the size this arrangement wants, and the background is the
// blurred copy the page already makes for behind the controls, asked for at the
// size of the whole screen instead. What this section owns is where they go and
// when.
// ---------------------------------------------------------------------------

#define STUDIO_MARGIN 14 // what the sleeve keeps to the side edges
// What the head of words and the line of format under the sleeve keep to the
// side edges. The sleeve keeps STUDIO_MARGIN because it is a picture; the two
// lines of words keep the padding every other row on the page is measured in --
// 6 px on the V1, the inset the standard arrangement sets the names and the
// bitrate back by -- so the same sentence does not start at one margin here and
// another there. The wide panels have always taken the sleeve's number, and do.
#define STUDIO_INFO_MARGIN bp_pick(6, STUDIO_MARGIN)
// What each end of the head holds back for the button that sits there, gutter
// included: the chevron's 36 px slot at the panel's padding on the left, the
// ellipsis's 36 px at the head's own edge on the right, which on the V1 is the
// same inset -- forty-two either way. The names are centred in what is left, so
// a long title is cut before it reaches a button instead of drawn under one.
#define STUDIO_HEAD_SIDE_ROOM bp_pick(42, 68)
// The regular numbers are the wide panels'. The V1's head holds two lines of
// 16 and 14 px faces -- forty-odd pixels of words -- and at 78, with the gaps
// the wide panels keep, the head, the line under the sleeve and the controls
// left a 70 px sleeve on a 240 px screen, against 174 in the standard
// arrangement. The compact numbers hand the sleeve 120 px instead.
#define STUDIO_HEAD_H bp_pick(48, 78)		// the title, the artist and the ellipsis
#define STUDIO_COVER_GAP bp_pick(10, 24)	// between the head and the top of the sleeve
#define STUDIO_BADGE_GAP 6					// between the head and the source mark under the ellipsis
#define STUDIO_QUALITY_GAP bp_pick(6, 10)	// between the sleeve and the line under it
#define STUDIO_QUALITY_H 30
#define STUDIO_BOTTOM bp_pick(6, 10)		// under that line, before the controls begin
#define STUDIO_COVER_MAX_PCT 83

static lv_obj_t *studio_bg;		  // the blurred sleeve, the size of the screen
static lv_obj_t *studio_box;	  // what everything else is laid out on
static lv_obj_t *studio_head;	  // title and artist across the top
static lv_obj_t *studio_text_col; // the two of them, stacked and centred
static lv_obj_t *studio_cover;
static lv_obj_t *studio_empty;		  // the square shown where a track has no artwork
static lv_obj_t *studio_empty_icon;
static lv_obj_t *studio_quality;	  // the icon and the format line under the sleeve
static lv_obj_t *studio_quality_icon;
static bool studio_up;
static int studio_box_w, studio_box_h; // the panel this arrangement is laid out on
static bool lyrics_look_on;			   // the words have Studio's look up, see lyrics_look()

// OLED keeps the page black behind Now Playing: the blurred copy of the sleeve
// the V1 lays behind the standard and alternative arrangements, and behind the
// words, is a lit background, and the theme has none. Studio and Immersive keep
// theirs -- there the artwork is what the arrangement is.
static bool backdrop_blur_wanted(void) { return !theme_is_oled(); }

// The bar follows the ground of the chosen player layout independently of
// whether album-colored icons are enabled.
static void player_status_background_apply(void) {
	bool visible = sheet_open && (player_status_bar || layout_aam_now || layout_lcd_now);
	bool layout_blur = visible && (layout_aam_now
		? statusbarlayout_aam_uses_blur(player_aam_blur, backdrop_is_full)
		: statusbarlayout_uses_blur(
			layout_poster_now, layout_vinyl_now, layout_sticker_now,
			layout_studio_now, layout_immersive_now,
			theme_is_oled(), backdrop_is_full, backdrop_is_band, layout_lcd_now));
	bool use_blur = current_backdrop.pixels && layout_blur;
	// Vinyl's page is deliberately solid black, independently of the theme;
	// Sticker uses its deep violet-black ground; LCD's page is its palette's
	// own ground -- the theme's, or the concept's paper and night -- and the
	// bar is part of that page, so on the two fixed palettes the bar's words
	// and glyphs take the palette's ink as well (a light ground under dark
	// ink is the one reading neither the ground luminance nor the white-text
	// palette can express); Poster and the missing-art fallback use the
	// theme's panel style.
	lv_color_t solid = layout_sticker_now ? lv_color_hex(STICKER_BG_HEX)
				  : layout_lcd_now ? lcd_ground()
						   : lv_color_black();
	topbar_set_player_ground(visible && (layout_vinyl_now || layout_sticker_now || layout_lcd_now), solid);
	topbar_set_player_ink(visible && layout_lcd_now && lcd_colors != PLAYER_LCD_COLORS_THEME, lcd_ink(),
			      lcd_accent());
	topbar_set_player_palette(visible && layout_sticker_now, lv_color_hex(STICKER_CYAN_HEX));
	topbar_set_player_frost(use_blur ? &current_backdrop.dsc : NULL);
}


// Puts the V1's screen-sized blur up behind the standard and alternative
// arrangements, or takes it down, to match whether there is a backdrop on
// hand (and whether the theme wants one, backdrop_blur_wanted()). Studio draws the same object itself and the words borrow it while they
// are up, so both of those are left alone here; the cover panel and the deck
// are already clear on this board (compact_clear_style), so there is nothing
// else to switch.
static void full_backdrop_apply(void) {
	if (!backdrop_full || !studio_bg || layout_studio_now || lyrics_look_on) {
		return;
	}
	bool blur_wanted = layout_aam_now ? player_aam_blur : backdrop_blur_wanted();
	bool have = !layout_vinyl_now && !layout_sticker_now && blur_wanted &&
		current_backdrop.pixels != NULL && backdrop_is_full;
	lv_image_set_src(studio_bg, have ? &current_backdrop.dsc : NULL);
	lv_obj_set_hidden(studio_bg, !have);
	if (have) {
		lv_obj_move_background(studio_bg);
	}
}
static int menu_pad_ver = PLAYER_MENU_PAD_VER; // the controls block's spacing, see PLAYER_MENU_REF_HEIGHT
static int menu_gap = PLAYER_MENU_GAP;
static int studio_cover_size;
// The controls block's height, and so the cover panel's. The V1's deck is as
// tall as the arrangement on show needs (compact_deck_height), so these move
// when the arrangement changes: see player_apply_geometry().
static int menu_height;

// ---------------------------------------------------------------------------
// Immersive: the sleeve fills the space above the deck, centre-cropped to
// that rectangle. Below it the deck sits on a blurred vertical reflection of
// the bottom of the same crop. The panel spans both regions so lyrics can
// slide across the sleeve without changing the transport's position.
// ---------------------------------------------------------------------------

// How much of its own light the frost keeps, in per cent of the photograph.
// On the device this turned out to be a question about the type, not about the
// picture: at 80 per cent a pale sleeve frosts to a light wash and the cream
// title and the amber clocks float on it with nothing to hold them. At this
// number the glass sits at the darkness the type reads on, and what the sleeve
// keeps of itself in the band is hue rather than light -- which the tint in
// make_backdrop() looks after. The colour masses still stand in it, the blur
// being light, so the band stays a window: a window in the evening, which is
// the light a player's chrome has always wanted to be read in.
#define IMMERSIVE_FROST_PCT 55

// How far above the deck the frost reaches, frosting the foot of the sleeve
// along with the band. The band used to start exactly at the deck's top row,
// so the title and the star sat flush against the cutout between the
// photograph and the glass. Reaching a bit over the sleeve's foot instead
// gives the names a margin of ground between them and the cutout, which is
// where a deck's first row wants its headroom anyway.

// The height of Immersive's frosted band: the deck's own rows, plus the reach
// above them (see IMMERSIVE_FROST_OVERHEAD). The band is cut from the foot of
// the sleeve's crop and decoded to exactly this height, so the reach is rows
// of the photograph itself, blurred, rather than the band stretched.
static int immersive_frost_height(void) { return menu_height + IMMERSIVE_FROST_OVERHEAD; }

static lv_obj_t *immersive_blur; // the frosted foot the deck stands on
static bool immersive_up;
// Where the controls' block sat among the page's children before this
// arrangement lifted it to the front, so putting it down again is putting it
// back and not merely below the picture (see immersive_take_back()).
static int immersive_menu_index;

// ---------------------------------------------------------------------------
// Lyrics
//
// For a file on the card, a page of words beside the sleeve: a finger
// drawing the artwork from right to left pulls the words in as the sleeve
// goes out, and drawing them back from left to right brings the sleeve back.
// The bar and the buttons stay exactly where they are. Everything else turns
// into Studio's look as the words come in: the blurred sleeve behind the whole
// screen, and the title and artist at the top. That blur is made in the
// background as soon as the artwork arrives, so it is there before the first
// swipe; Studio already has it, and there the words only take the sleeve's
// place.
//
// Timed lyrics follow the music, the line being sung lit in the accent colour
// and held in the middle of the column, the words moving up under it one line
// at a time; a finger scrolling them takes over for a few seconds, and a tap
// on a line plays from there. The column fades out at its top and bottom
// edges the way a scrolling title does at its ends.
//
// The swipe is there on every file, words or not. On one without, it asks
// whether to look for them on LRCLIB (lrclib.h); what is found is listed to
// pick from (lyricsearch.h), the one picked is saved beside the file, and the
// page comes in with it.
// ---------------------------------------------------------------------------

#define LYRICS_FADE_PX 56
#define LYRICS_LINE_GAP 16
#define LYRICS_DIM_OPA LV_OPA_40
#define LYRICS_USER_HOLD_MS 4000
#define LYRICS_STEP_MS 320 // one line moving up into the middle
#define LYRICS_SLIDE_MS 220
// The page comes or goes once the finger has carried it this fraction of the
// way; short of it, it goes back.
#define LYRICS_COMMIT_FRACTION 4
#define LYRICS_DRAG_PX 10 // sideways past this, a swipe and not a tap
// Behind the words on a track with no artwork: dark in either theme, since
// the words are white.
#define LYRICS_FULL 1000 // lyrics_progress with the page all the way in

static bool lyrics_wanted;  // pulled in by a swipe
static bool lyrics_allowed; // wanted, and a file on the card playing
static bool lyrics_now;		// on screen: allowed, and the file has words
static lv_obj_t *lyrics_pane; // full-player overlay: the column and the note
static lv_obj_t *lyrics_overlay_bg;
static lv_obj_t *lyrics_head; // the title and artist at the top while the words are up
static lv_obj_t *lyrics_head_title;
static lv_obj_t *lyrics_head_artist;
static lv_obj_t *lyrics_find_btn;
static lv_obj_t *lyrics_find_icon;
static lv_obj_t *lyrics_size_btn;
static lv_obj_t *lyrics_size_icon;
static lv_obj_t *lyrics_offset_btn;
static lv_obj_t *lyrics_offset_icon;
static int lyrics_offset_ms; // added to playback time, like a positive LRC offset
static int lyrics_offset_saved_ms;
static bool lyrics_offset_editing;
static int lyrics_text_size;
static cover_image_t lyrics_screen_pic; // the blurred sleeve at the shape of the screen
static unsigned lyrics_bg_generation;
static int32_t lyrics_progress; // 0 the sleeve, LYRICS_FULL the words
// A line tapped: where it plays from, and until when the column waits for the
// player to get there rather than follow the position from before the jump.
static int32_t lyrics_tap_ms = -1;
static uint32_t lyrics_tap_until;
#define LYRICS_TAP_WAIT_MS 2000
static int lyrics_pane_x;		// where the page rests
static lv_obj_t *lyrics_view;
static lv_obj_t *lyrics_note; // "no lyrics", in the middle of the column
static lyrics_t lyrics_cur;
static bool lyrics_loaded;		   // lyrics_cur belongs to lyrics_path, found or not
static char lyrics_path[1024];	   // the file the view is for
static unsigned lyrics_generation; // stale answers from the loader are dropped
static int lyrics_lit = -1;		   // the line drawn as being sung
static uint32_t lyrics_user_until; // no following until then: a finger is reading
static bool lyrics_centred;		   // the lit line is where it belongs
static lv_image_dsc_t lyrics_mask;
static uint8_t *lyrics_mask_pixels;
static int lyrics_view_h;

// Timed lines have room above the first and below the last, so either can be
// brought to the middle; untimed ones read from the top.
static void lyrics_pad(void) {
	int line_h = fonts_lyrics(lyrics_text_size)->line_height;
	int around = lyrics_cur.synced ? LV_MAX(0, (lyrics_view_h - line_h) / 2) : LYRICS_FADE_PX / 2;
	lv_obj_set_style_pad_top(lyrics_view, around, 0);
	lv_obj_set_style_pad_bottom(lyrics_view, lyrics_cur.synced ? around : LYRICS_FADE_PX, 0);
}

// An A8 mask the size of the column, opaque but for a ramp at the top and at
// the bottom. Built again only when the size changes.
static void lyrics_mask_build(int w, int h) {
	if (lyrics_mask_pixels && (int)lyrics_mask.header.w == w && (int)lyrics_mask.header.h == h) {
		return;
	}
	if (lyrics_view) {
		lv_obj_set_style_bitmap_mask_src(lyrics_view, NULL, 0);
	}
	free(lyrics_mask_pixels);
	lyrics_mask_pixels = NULL;
	if (w <= 0 || h <= 2 * LYRICS_FADE_PX) {
		return;
	}
	lyrics_mask_pixels = malloc((size_t)w * (size_t)h);
	if (!lyrics_mask_pixels) {
		return;
	}
	for (int y = 0; y < h; y++) {
		int edge = y < h - 1 - y ? y : h - 1 - y;
		uint8_t a = edge >= LYRICS_FADE_PX ? 255 : (uint8_t)(edge * 255 / LYRICS_FADE_PX);
		memset(lyrics_mask_pixels + (size_t)y * (size_t)w, a, (size_t)w);
	}
	memset(&lyrics_mask, 0, sizeof(lyrics_mask));
	lyrics_mask.header.magic = LV_IMAGE_HEADER_MAGIC;
	lyrics_mask.header.cf = LV_COLOR_FORMAT_A8;
	lyrics_mask.header.w = (uint32_t)w;
	lyrics_mask.header.h = (uint32_t)h;
	lyrics_mask.header.stride = (uint32_t)w;
	lyrics_mask.data = lyrics_mask_pixels;
	lyrics_mask.data_size = (uint32_t)((size_t)w * (size_t)h);
	lv_obj_set_style_bitmap_mask_src(lyrics_view, &lyrics_mask, 0);
}

static void lyrics_note_show(const char *tag) {
	if (!lyrics_note) {
		return;
	}
	if (tag) {
		lv_label_set_text(lyrics_note, tr(tag));
		lv_obj_set_hidden(lyrics_note, false);
	} else {
		lv_obj_set_hidden(lyrics_note, true);
	}
}

// The column's scroll position, for its step animation.
static void lyrics_scroll_exec(void *obj, int32_t y) { lv_obj_scroll_to_y(obj, y, LV_ANIM_OFF); }

// The column's lines, one label each, from lyrics_cur.
static void lyrics_fill(void) {
	if (!lyrics_view) {
		return;
	}
	lv_obj_clean(lyrics_view);
	lyrics_pad();
	lyrics_lit = -1;
	lyrics_user_until = 0;
	lyrics_centred = false;
	lv_anim_delete(lyrics_view, lyrics_scroll_exec);
	lv_obj_scroll_to_y(lyrics_view, 0, LV_ANIM_OFF);

	if (!lyrics_loaded) {
		lyrics_note_show(NULL); // still being read
		return;
	}
	if (lyrics_cur.count == 0) {
		lyrics_note_show("lyrics_none");
		return;
	}
	lyrics_note_show(NULL);

	const lv_font_t *font = fonts_lyrics(lyrics_text_size);
	for (int i = 0; i < lyrics_cur.count; i++) {
		lv_obj_t *line = lv_label_create(lyrics_view);
		lv_label_set_text(line, lyrics_cur.lines[i].text[0] ? lyrics_cur.lines[i].text : " ");
		lv_label_set_long_mode(line, LV_LABEL_LONG_WRAP);
		lv_obj_set_width(line, lv_pct(100));
		lv_obj_set_style_text_align(line, LV_TEXT_ALIGN_CENTER, 0);
		lv_obj_set_style_text_font(line, font, 0);
		lv_obj_set_style_text_opa(line, lyrics_cur.synced ? LYRICS_DIM_OPA : LV_OPA_COVER, 0);
		lv_obj_set_event_bubble(line, true);
		lv_obj_set_clickable(line, false);
	}
}

typedef struct {
	unsigned generation;
	char path[1024];
	char title[256];
	lyrics_t lyrics;
	int offset_ms;
} lyrics_job_t;

static void lyrics_settle(void);
static void lyrics_header_sync(bool full);

static void lyrics_arrived(void *user) {
	lyrics_job_t *job = user;
	if (job->generation == lyrics_generation && strcmp(job->path, lyrics_path) == 0) {
		lyrics_free(&lyrics_cur);
		lyrics_cur = job->lyrics; // handed over, found or empty
		lyrics_loaded = true;
		lyrics_offset_ms = lyrics_offset_saved_ms = job->offset_ms;
		lyrics_header_sync(lyrics_progress == LYRICS_FULL);
		lyrics_fill();
		lyrics_settle();
	} else {
		lyrics_free(&job->lyrics);
	}
	free(job);
}

static void *lyrics_worker(void *arg) {
	lyrics_job_t *job = arg;
	if (lyrics_load(job->path, job->title, &job->lyrics) && job->lyrics.synced) {
		job->offset_ms = library_lyrics_offset(job->path);
	}
	if (!gui_post(lyrics_arrived, job)) {
		lyrics_free(&job->lyrics);
		free(job);
	}
	return NULL;
}

// Only a file on the card has words to show.
static bool lyrics_available(void) {
	device_state_t state;
	device_state_get(&state);
	return playing_local_file(&state);
}

// The page is up, or on its way in or out under a finger.
static bool lyrics_on_screen(void) { return lyrics_pane && !lv_obj_is_hidden(lyrics_pane); }

// The words of the file playing are known before any swipe: on a track with
// none the swipe asks to download them, and the page goes away by itself on
// one.
static bool lyrics_has_words(void) { return lyrics_loaded && lyrics_cur.count > 0; }

// The lyrics of the file playing, read on a thread of their own as soon as it
// starts: the tags of a FLAC are read whole, pictures included, and that is
// not the interface's to wait for. Asked again only when the file changes.
static void lyrics_request(const device_state_t *state) {
	if (!state->current_file[0] || !playing_local_file(state)) {
		if (lyrics_offset_editing) popover_close();
		return;
	}
	if (strcmp(state->current_file, lyrics_path) == 0) {
		return;
	}
	if (lyrics_offset_editing) popover_close(); // commit before replacing the path and its offset
	snprintf(lyrics_path, sizeof(lyrics_path), "%s", state->current_file);
	lyrics_free(&lyrics_cur);
	lyrics_loaded = false;
	lyrics_offset_ms = 0;
	lyrics_tap_ms = -1;
	lyrics_header_sync(lyrics_progress == LYRICS_FULL);
	lyrics_generation++;
	lyrics_fill();

	lyrics_job_t *job = calloc(1, sizeof(*job));
	if (!job) {
		return;
	}
	job->generation = lyrics_generation;
	snprintf(job->path, sizeof(job->path), "%s", state->current_file);
	snprintf(job->title, sizeof(job->title), "%s", state->metadata.title);
	pthread_t thread;
	if (pthread_create(&thread, NULL, lyrics_worker, job) == 0) {
		pthread_detach(thread);
	} else {
		free(job);
	}
}

// Brings `label` to the middle of the column, always in the same short time
// whatever the distance, so the words step up like a typewriter's paper.
static void lyrics_centre(lv_obj_t *label, bool animate) {
	lv_obj_update_layout(lyrics_view);
	lv_area_t line_area;
	lv_area_t view_area;
	lv_obj_get_coords(label, &line_area);
	lv_obj_get_coords(lyrics_view, &view_area);
	int32_t from = lv_obj_get_scroll_y(lyrics_view);
	int32_t to = from + (line_area.y1 + line_area.y2) / 2 - (view_area.y1 + view_area.y2) / 2;
	if (to < 0) {
		to = 0;
	}

	lv_anim_delete(lyrics_view, lyrics_scroll_exec);
	if (!animate) {
		lv_obj_scroll_to_y(lyrics_view, to, LV_ANIM_OFF);
		return;
	}
	if (to == from) {
		return;
	}
	lv_anim_t a;
	lv_anim_init(&a);
	lv_anim_set_var(&a, lyrics_view);
	lv_anim_set_exec_cb(&a, lyrics_scroll_exec);
	lv_anim_set_values(&a, from, to);
	lv_anim_set_duration(&a, LYRICS_STEP_MS);
	lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
	lv_anim_start(&a);
}

static void lyrics_paint_line(int index, bool lit) {
	if (!lyrics_view || index < 0 || index >= (int)lv_obj_get_child_count(lyrics_view)) {
		return;
	}
	lv_obj_t *label = lv_obj_get_child(lyrics_view, index);
	// Unlit, the line wears the column's colour (see lyrics_look()).
	if (lit) {
		lv_obj_set_style_text_color(label, chrome_accent(), 0);
	} else {
		lv_obj_remove_local_style_prop(label, LV_STYLE_TEXT_COLOR, 0);
	}
	lv_obj_set_style_text_opa(label, lit ? LV_OPA_COVER : LYRICS_DIM_OPA, 0);
}

static void lyrics_repaint_lit(void) { lyrics_paint_line(lyrics_lit, true); }

// The line being sung, lit and held in the middle of the column. Once a
// finger has scrolled the words, the column comes back to it a few seconds
// after the finger stops -- or, with the music paused, once it plays again:
// until then the words stay where the finger left them.
static void lyrics_follow(double seconds) {
	if (!lyrics_on_screen() || !lyrics_view || !lyrics_cur.synced || lyrics_cur.count == 0) {
		return;
	}
	int64_t ms = (int64_t)(seconds * 1000.0 + 0.5);
	if (lyrics_tap_ms >= 0) {
		// Until the player reports a position near the tapped line, the one
		// it reports is from before the jump: following it would send the
		// column back there and then forward again.
		if ((int32_t)(lv_tick_get() - lyrics_tap_until) < 0 && LV_ABS(ms - lyrics_tap_ms) > 1500) {
			return;
		}
		lyrics_tap_ms = -1;
	}
	int line = lyrics_line_at(&lyrics_cur, ms + lyrics_offset_ms);
	if (line != lyrics_lit) {
		lyrics_paint_line(lyrics_lit, false);
		lyrics_lit = line;
		lyrics_paint_line(line, true);
		lyrics_centred = false;
	}

	if (lyrics_centred) {
		return;
	}
	if (lyrics_user_until &&
		((int32_t)(lv_tick_get() - lyrics_user_until) < 0 || audio_get_status() != AUDIO_STATUS_PLAYING)) {
		return;
	}
	lyrics_user_until = 0;
	lyrics_centred = true;
	if (line >= 0 && line < (int)lv_obj_get_child_count(lyrics_view)) {
		lyrics_centre(lv_obj_get_child(lyrics_view, line), true);
	} else {
		lyrics_centre(lv_obj_get_child(lyrics_view, 0), true);
	}
}

static void lyrics_scroll_cb(lv_event_t *e) {
	(void)e;
	// A finger, not the column following the music: that scrolls from a timer.
	lv_indev_t *indev = lv_indev_active();
	if (indev && lv_indev_get_scroll_obj(indev) == lyrics_view) {
		lv_anim_delete(lyrics_view, lyrics_scroll_exec);
		lyrics_user_until = lv_tick_get() + LYRICS_USER_HOLD_MS;
		lyrics_centred = false;
	}
}

// The blurred sleeve the words sit on: Studio's own, or the one made for the
// other two arrangements. NULL while there is none.
static const lv_image_dsc_t *lyrics_backdrop(void) {
	// None on OLED outside Studio and Immersive: the words stand on the page's
	// own black, in the theme's colours.
	if (!layout_studio_now && !layout_immersive_now && !backdrop_blur_wanted()) {
		return NULL;
	}
	// Studio's copy is already the shape of the screen, and so is the V1's in
	// every arrangement: nothing to make a second one from.
	if (layout_studio_now || backdrop_is_full) {
		return current_backdrop.pixels ? &current_backdrop.dsc : NULL;
	}
	return lyrics_screen_pic.pixels ? &lyrics_screen_pic.dsc : NULL;
}

// Keeps the title and artist at the top saying what the row below says.
static void lyrics_head_sync(void) {
	if (!lyrics_head || !song_title_label || !song_artist_label) {
		return;
	}
	scrolltext_set(lyrics_head_title, lv_label_get_text(song_title_label));
	scrolltext_set(lyrics_head_artist, lv_label_get_text(song_artist_label));
}

// Repaint the overlay without changing the layout beneath it.
static void lyrics_look(bool on) {
	const lv_image_dsc_t *backdrop = on ? lyrics_backdrop() : NULL;
	// The overlay has its own image; the player backdrop remains independent.
	if (lyrics_overlay_bg) {
		lv_image_set_src(lyrics_overlay_bg, backdrop);
		lv_obj_set_hidden(lyrics_overlay_bg, backdrop == NULL);
	}
	// A solid theme surface is used until the blurred cover is ready.
	lv_obj_set_style_bg_color(lyrics_pane, backdrop ? lv_color_black() : theme()->cover_bg, 0);
	lv_color_t ink = backdrop ? lv_color_white() : theme()->text_primary;
	lv_obj_set_style_text_color(lyrics_view, ink, 0);
	lv_obj_set_style_text_color(lyrics_note, ink, 0);
	if (lyrics_find_icon) lv_obj_set_style_image_recolor(lyrics_find_icon, ink, 0);
	if (lyrics_size_icon) lv_obj_set_style_image_recolor(lyrics_size_icon, ink, 0);
	if (lyrics_offset_icon) lv_obj_set_style_image_recolor(lyrics_offset_icon, ink, 0);
}

// What travels with the sleeve: it goes out to the left as the words come in.
static void lyrics_shift(lv_obj_t *obj, int32_t x) {
	if (!obj) {
		return;
	}
	if (x == 0) {
		lv_obj_remove_local_style_prop(obj, LV_STYLE_TRANSLATE_X, 0);
	} else {
		lv_obj_set_style_translate_x(obj, x, 0);
	}
}

// Lyrics header controls are visible only once the page is all the way in.
#define LYRICS_HEADER_BTN bp_pick(COMPACT_CORNER_BTN, 56)
#define LYRICS_HEADER_HIT_SLOP bp_pick(COMPACT_CORNER_BTN_EXT_CLICK, 10)

// Alternative (Studio) already has an ellipsis in the right-hand slot. Move
// it inboard of whichever mark takes that corner. Limit the names to the room
// left between the controls without changing lyrics' own width setting.
static void studio_hires_fit(void) {
	if (!studio_up) return;
	int extra_left = 0, extra_right = 0;
	if (hires_header_pos != PLAYER_HIRES_OFF && !lv_obj_is_hidden(hires_badge.box)) {
		lv_area_t ink = back_btn_player_ink_bounds();
		int badge_room = ink.x1 - STUDIO_INFO_MARGIN + hiresbadge_header_width(&hires_badge, lv_area_get_height(&ink));
		if (hires_header_pos == PLAYER_HIRES_LEFT) {
			extra_left = LV_MAX(0, badge_room + bp_header_button_gap() - STUDIO_HEAD_SIDE_ROOM);
			extra_right = bp_header_button_size() + COMPACT_CORNER_BTN_EXT_CLICK;
		} else {
			extra_right = badge_room + COMPACT_CORNER_BTN_EXT_CLICK;
		}
	}
	int names_w = studio_box_w - 2 * (STUDIO_INFO_MARGIN + STUDIO_HEAD_SIDE_ROOM);
	int extra = extra_left + extra_right;
	int max_w = extra ? LV_MAX(1, names_w - extra) : LV_COORD_MAX;
	if (lv_obj_get_style_max_width(studio_text_col, 0) != max_w) {
		lv_obj_set_style_max_width(studio_text_col, max_w, 0);
	}
	lv_obj_set_x(studio_text_col, (extra_left - extra_right) / 2);
	lv_obj_set_x(more_btn_obj, -extra_right);
}

static void hires_size_changed_cb(lv_event_t *e) {
	(void)e;
	if (hires_header_pos != PLAYER_HIRES_OFF) studio_hires_fit();
}

static void hires_present(bool show, bool back_right) {
	back_btn_player_right_set(back_right);
	lv_obj_set_hidden(hires_badge.box, !show);
	if (show) lv_obj_move_foreground(hires_badge.box);
	studio_hires_fit();
}

static void lyrics_header_sync(bool full) {
	if (!lyrics_find_btn) {
		return;
	}
	bool show = full && lyrics_now;
	lv_obj_set_hidden(lyrics_find_btn, !show);
	lv_obj_set_hidden(lyrics_size_btn, !show);
	lv_obj_set_hidden(lyrics_offset_btn, !show || !lyrics_cur.synced);
	if (!show) {
		return;
	}
	// The chevron is on the right in Sticker (unless a hi-res badge moved it
	// back to the left). The search button takes the opposite corner, with
	// the size and timing buttons inboard. Keep their hit areas disjoint.
	bool back_right = layout_sticker_now && hires_header_pos == PLAYER_HIRES_OFF;
	int size = LYRICS_HEADER_BTN;
	int x = back_right ? STUDIO_INFO_MARGIN : lv_obj_get_width(player_screen) - STUDIO_INFO_MARGIN - size;
	int y = back_btn_centre_y() - lv_obj_get_y(player_screen) - size / 2;
	int step = (size + 2 * LYRICS_HEADER_HIT_SLOP) * (back_right ? 1 : -1);
	lv_obj_set_pos(lyrics_find_btn, x, y);
	lv_obj_set_pos(lyrics_size_btn, x + step, y);
	lv_obj_set_pos(lyrics_offset_btn, x + 2 * step, y);
}

static int aam_chevron_inset(void);
static void lyrics_overlay_geometry(void);

// Everything the swipe moves, at `progress` of the way from the sleeve (0)
// to the words (LYRICS_FULL). Only positions change from one frame to the
// next; at 0 every style touched is handed back, so the arrangement is
// exactly what it was before the first swipe.
static void lyrics_progress_apply(int32_t progress) {
	if (!lyrics_pane) {
		return;
	}
	if (progress < 0) {
		progress = 0;
	}
	if (progress > LYRICS_FULL) {
		progress = LYRICS_FULL;
	}
	bool rest = progress == 0;
	bool sleeve_changed = rest != (lyrics_progress == 0);
	lyrics_progress = progress;
	if (sleeve_changed && sheet_open) {
		// The status bar follows the same setting on the words as on the
		// sleeve, so opening or dismissing the overlay changes neither it
		// nor the chevron's place under it; only the column's geometry is
		// re-measured in case the chevron moved for another reason.
		topbar_set_hidden(!(layout_aam_now || layout_lcd_now || player_status_bar));
		back_btn_player_top_inset(layout_aam_now ? aam_chevron_inset() : player_content_top());
		lyrics_overlay_geometry();
	}
	// The header badge makes way for the lyrics' search button and star.
	// While it is hidden, put the chevron back in the lyrics' left slot.
	if (sleeve_changed && hires_header_pos != PLAYER_HIRES_OFF) {
		hires_present(rest, rest && hires_header_pos == PLAYER_HIRES_LEFT);
	}
	lyrics_header_sync(progress == LYRICS_FULL);
	int32_t travel = lv_obj_get_width(player_screen);
	if (rest) {
		lv_obj_set_hidden(lyrics_pane, true);
	} else if (lv_obj_is_hidden(lyrics_pane)) {
		lv_obj_set_hidden(lyrics_pane, false);
		lv_obj_move_foreground(lyrics_pane);
	}
	lv_obj_set_x(lyrics_pane, lyrics_pane_x + travel * (LYRICS_FULL - progress) / LYRICS_FULL);
	if (sleeve_changed) lyrics_look(!rest);
}

// While the page moves, the fade at its edges is left off: it is drawn by
// rendering the column into a layer of its own and masking it, which is fine
// once a scroll step and far too much for every frame of a swipe.
static void lyrics_fade(bool on) {
	if (lyrics_view && lyrics_mask_pixels) {
		lv_obj_set_style_bitmap_mask_src(lyrics_view, on ? &lyrics_mask : NULL, 0);
	}
}

static void lyrics_progress_exec(void *obj, int32_t value) {
	(void)obj;
	lyrics_progress_apply(value);
}

static void lyrics_slid_cb(lv_anim_t *a) {
	(void)a;
	lyrics_fade(true);
}

static void lyrics_slide_to(int32_t progress) {
	lv_anim_delete(lyrics_pane, lyrics_progress_exec);
	if (lyrics_progress == progress) {
		lyrics_progress_apply(progress);
		lyrics_fade(true);
		return;
	}
	lyrics_fade(false);
	lv_anim_t a;
	lv_anim_init(&a);
	lv_anim_set_var(&a, lyrics_pane);
	lv_anim_set_exec_cb(&a, lyrics_progress_exec);
	lv_anim_set_values(&a, lyrics_progress, progress);
	lv_anim_set_duration(&a, LYRICS_SLIDE_MS);
	lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
	lv_anim_set_completed_cb(&a, lyrics_slid_cb);
	lv_anim_start(&a);
}

// The column fills the player below its header, independent of the artwork.
static void lyrics_overlay_geometry(void) {
	int w = lv_obj_get_width(player_screen);
	int h = lv_obj_get_height(player_screen);
	int top = back_btn_centre_y() - lv_obj_get_y(player_screen) + bp_header_button_size() / 2 + 4;
	if (top < 0) top = 0;
	if (top > h) top = h;
	lyrics_pane_x = 0;
	lv_obj_set_y(lyrics_pane, 0);
	lv_obj_set_size(lyrics_pane, w, h);
	lv_obj_set_pos(lyrics_overlay_bg, 0, 0);
	int margin = STUDIO_MARGIN;
	int view_w = LV_MAX(1, w - 2 * margin);
	int view_h = h - top;
	lv_obj_set_pos(lyrics_view, margin, top);
	lv_obj_set_size(lyrics_view, view_w, view_h);
	lyrics_view_h = view_h;
	lyrics_pad();
	lyrics_mask_build(view_w, view_h);
	lv_obj_set_size(lyrics_note, view_w, LV_SIZE_CONTENT);
	lv_obj_set_pos(lyrics_note, margin, top + view_h / 2 - 20);
	lyrics_centred = false;
}

static void lyrics_layout(void) {
	if (!lyrics_pane) return;
	lv_anim_delete(lyrics_pane, lyrics_progress_exec);
	lyrics_progress_apply(0);
	lyrics_overlay_geometry();
	lyrics_progress_apply(lyrics_now ? LYRICS_FULL : 0);
}

// Brings the page up, or puts it away, and remembers it either way: it stays
// up from one track to the next.
static void lyrics_commit(bool on) {
	lyrics_wanted = on;
	device_state_t state;
	device_state_get(&state);
	lyrics_allowed = addons_enabled("lyrics") && on && playing_local_file(&state);
	lyrics_now = lyrics_allowed && lyrics_has_words();
	if (lyrics_now) {
		lyrics_slide_to(LYRICS_FULL);
		lyrics_request(&state);
		lyrics_follow(state.progress_current_secs);
	} else {
		lyrics_slide_to(0);
	}
}

// The shared player chevron returns to the layout before closing the player.
bool player_lyrics_back(void) {
	if (lyrics_offset_editing) {
		popover_close();
		return true;
	}
	if (!lyrics_now && lyrics_progress == 0) return false;
	lyrics_commit(false);
	return true;
}

// The words for the file playing have been read: a page wanted and up stays
// up if there are any and goes if there are none; one wanted and put away for
// a track without words comes back on the first track that has some.
static void lyrics_settle(void) {
	bool now = lyrics_allowed && lyrics_has_words();
	if (now == lyrics_now || !lyrics_pane) {
		return;
	}
	lyrics_now = now;
	lyrics_slide_to(now ? LYRICS_FULL : 0);
	if (now) {
		device_state_t state;
		device_state_get(&state);
		lyrics_follow(state.progress_current_secs);
	}
}

// ---------------------------------------------------------------------------
// Words from LRCLIB, for a file with none
// ---------------------------------------------------------------------------

typedef struct {
	char path[1024];
	char title[256];
	char artist[256];
	char album[256];
	int duration;
	bool title_only;
} lyrics_query_t;

typedef struct {
	lyrics_query_t query;
	lrclib_result_t result;
	lrclib_record_t *records;
	int count;
} lyrics_fetch_t;

// The track a question or Wi-Fi wait belongs to. A worker gets its own copy;
// a new swipe or tap starts over with the ordinary title-and-artist search.
static lyrics_query_t lyrics_query;
static bool lyrics_fetching; // one search at a time

static bool lyrics_search_current(const lyrics_query_t *query) {
	device_state_t state;
	device_state_get(&state);
	return sheet_open && strcmp(state.current_file, query->path) == 0 && playing_local_file(&state);
}

static void lyrics_download_cb(void *user);

static void lyrics_offer_title_only(const char *reason) {
	lyrics_query.title_only = true;
	confirm_show("lyrics_search_title_only", reason, "lyrics_download", lyrics_download_cb, NULL);
}

void player_lyrics_reload(const char *path) {
	device_state_t state;
	device_state_get(&state);
	if (!path || strcmp(state.current_file, path) != 0) {
		return;
	}
	// Read again, from the .lrc now beside the file. Words that were up stay up
	// and change in place; otherwise the page is wanted, and comes in when the
	// words arrive (lyrics_settle()).
	bool up = lyrics_now;
	if (lyrics_offset_editing) popover_close();
	lyrics_path[0] = '\0';
	lyrics_request(&state);
	if (!up) {
		lyrics_commit(true);
	}
}

static void lyrics_fetched(void *user) {
	lyrics_fetch_t *job = user;
	lyrics_fetching = false;
	toast_busy_end();

	if (lyrics_search_current(&job->query)) {
		switch (job->result) {
		case LRCLIB_OK:
			lyricsearch_open(job->query.path, job->records, job->count);
			job->records = NULL;
			break;
		case LRCLIB_INSTRUMENTAL:
			toast_plain("lyrics_instrumental");
			break;
		case LRCLIB_NOT_FOUND:
			if (job->query.title_only) {
				toast_plain("lyrics_not_found");
			} else {
				lyrics_offer_title_only("lyrics_not_found");
			}
			break;
		case LRCLIB_NO_TAGS:
			toast_error("lyrics_no_tags");
			break;
		default:
			toast_error("lyrics_download_failed");
			break;
		}
	}
	lrclib_free(job->records, job->count);
	free(job);
}

static void *lyrics_fetch_worker(void *arg) {
	lyrics_fetch_t *job = arg;
	const lyrics_query_t *q = &job->query;
	if (q->title_only) {
		job->result = lrclib_search_title(q->title, q->album, q->duration, &job->records, &job->count);
	} else {
		job->result = lrclib_search(q->title, q->artist, q->album, q->duration, &job->records, &job->count);
	}
	if (!gui_post(lyrics_fetched, job)) {
		lrclib_free(job->records, job->count);
		free(job);
	}
	return NULL;
}

static void lyrics_search_run(void);

// ---------------------------------------------------------------------------
// Wi-Fi switched on for a search
//
// With Wi-Fi off the question offers to switch it on instead of searching; the
// search then starts by itself once the link has an address, for the file that
// was playing when the lookup was requested.
// ---------------------------------------------------------------------------

#define LYRICS_WIFI_POLL_MS 500
#define LYRICS_WIFI_WAIT_MS 30000

static lv_timer_t *lyrics_wifi_timer;
static uint32_t lyrics_wifi_since;

static bool lyrics_wifi_online(void) {
	wifi_status_t wifi;
	wifi_get_status(&wifi);
	return wifi.state == WIFI_STATE_CONNECTED && wifi.ip[0] != '\0';
}

static void lyrics_wifi_wait_end(void) {
	if (lyrics_wifi_timer) {
		lv_timer_delete(lyrics_wifi_timer);
		lyrics_wifi_timer = NULL;
	}
}

static void lyrics_wifi_tick_cb(lv_timer_t *t) {
	(void)t;
	// Another track, a closed player or Wi-Fi switched off again: stop waiting.
	if (!wifi_get_enabled() || !lyrics_search_current(&lyrics_query)) {
		lyrics_wifi_wait_end();
		toast_busy_end();
		return;
	}
	if (lyrics_wifi_online()) {
		lyrics_wifi_wait_end();
		toast_busy_end();
		lyrics_search_run();
		return;
	}
	if (lv_tick_elaps(lyrics_wifi_since) >= LYRICS_WIFI_WAIT_MS) {
		lyrics_wifi_wait_end();
		toast_busy_end();
		toast_error("lyrics_wifi_failed");
	}
}

static void lyrics_enable_wifi_cb(void *user) {
	(void)user;
	if (!lyrics_search_current(&lyrics_query)) {
		return;
	}
	wifi_set_enabled(true);
	lyrics_wifi_since = lv_tick_get();
	if (!lyrics_wifi_timer) {
		lyrics_wifi_timer = lv_timer_create(lyrics_wifi_tick_cb, LYRICS_WIFI_POLL_MS, NULL);
	}
	toast_busy_dismissable("lyrics_wifi_connecting");
}

// Wi-Fi is off and can be switched on: the question offers that in place of
// the search.
static bool lyrics_offer_wifi(void) {
	if (wifi_get_enabled() || !wifi_available()) {
		return false;
	}
	confirm_show("lyrics_download_title", "lyrics_wifi_off_note", "lyrics_enable_wifi", lyrics_enable_wifi_cb, NULL);
	return true;
}

// The file playing looked up on LRCLIB, on a thread of its own; what is found
// is listed to pick from.
static void lyrics_search_run(void) {
	wifi_status_t wifi;
	wifi_get_status(&wifi);
	if (wifi.state != WIFI_STATE_CONNECTED) {
		toast_error("lyrics_no_wifi");
		return;
	}
	lyrics_fetch_t *job = calloc(1, sizeof(*job));
	if (!job) {
		return;
	}
	job->query = lyrics_query;

	pthread_t thread;
	if (pthread_create(&thread, NULL, lyrics_fetch_worker, job) != 0) {
		free(job);
		return;
	}
	pthread_detach(thread);
	lyrics_fetching = true;
	// A tap puts the spinner away while LRCLIB is asked again after a failure;
	// the list still opens when the answer comes.
	toast_busy_dismissable("lyrics_downloading");
}

static bool lyrics_search_busy(void) {
	if (lyrics_fetching || lyrics_wifi_timer) {
		toast_busy_dismissable(lyrics_fetching ? "lyrics_downloading" : "lyrics_wifi_connecting");
		return true;
	}
	return false;
}

// Both confirmations (initial search and title-only retry) can be left up
// while the track changes. Neither should start a search for a different file.
static void lyrics_download_cb(void *user) {
	(void)user;
	if (lyrics_search_current(&lyrics_query) && !lyrics_search_busy() && !lyrics_offer_wifi()) {
		lyrics_search_run();
	}
}

static void lyrics_search_begin(bool ask_download) {
	if (lyrics_search_busy()) {
		return;
	}
	device_state_t state;
	device_state_get(&state);
	if (!sheet_open || !playing_local_file(&state)) {
		return;
	}
	snprintf(lyrics_query.path, sizeof(lyrics_query.path), "%s", state.current_file);
	snprintf(lyrics_query.title, sizeof(lyrics_query.title), "%s", state.metadata.title);
	// Prefer the track's performer over a compilation's album artist.
	snprintf(lyrics_query.artist, sizeof(lyrics_query.artist), "%s",
			 state.metadata.artist[0] ? state.metadata.artist : state.metadata.album_artist);
	snprintf(lyrics_query.album, sizeof(lyrics_query.album), "%s", state.metadata.album);
	lyrics_query.duration = (int)(state.progress_total_secs + 0.5);
	lyrics_query.title_only = false;

	if (!lyrics_query.title[0]) {
		toast_error("lyrics_no_tags");
		return;
	}
	if (!lyrics_query.artist[0]) {
		lyrics_offer_title_only("trackmenu_no_artist");
		return;
	}
	if (lyrics_offer_wifi()) {
		return;
	}
	if (ask_download) {
		confirm_show("lyrics_download_title", "lyrics_download_note", "lyrics_download", lyrics_download_cb, NULL);
	} else {
		lyrics_search_run();
	}
}

// The button over the words: other words for the same file, in their place.
static void lyrics_find_cb(lv_event_t *e) {
	(void)e;
	if (!player_sheet_drag_active()) {
		lyrics_search_begin(false);
	}
}

static void lyrics_offset_closed(void) {
	lyrics_offset_editing = false;
	if (lyrics_offset_ms == lyrics_offset_saved_ms) return;
	if (library_set_lyrics_offset(lyrics_path, lyrics_offset_ms)) {
		lyrics_offset_saved_ms = lyrics_offset_ms;
	} else {
		toast_error(tr("addon_save_failed")); // still usable for this playback
	}
}

static void lyrics_offset_label(void) {
	char reset[128];
	snprintf(reset, sizeof(reset), "%s (%+.1f s)", tr("reset"), lyrics_offset_ms / 1000.0);
	popover_set_item_text(2, reset);
}

static void lyrics_offset_pick(void *user) {
	device_state_t state;
	device_state_get(&state);
	if (!lyrics_now || !lyrics_cur.synced || strcmp(state.current_file, lyrics_path) != 0) {
		popover_close(); // playback has moved on; finish the old track's edit
		return;
	}

	int step = (int)(intptr_t)user;
	int64_t ms = step ? (int64_t)lyrics_offset_ms + step : 0;
	if (ms < INT32_MIN || ms > INT32_MAX) return;
	lyrics_offset_ms = (int)ms;
	lyrics_tap_ms = -1;
	lyrics_follow(state.progress_current_secs);
	if (step) lyrics_offset_label();
	else popover_close(); // Reset ends the edit
}

static void lyrics_offset_cb(lv_event_t *e) {
	(void)e;
	if (player_sheet_drag_active() || !lyrics_cur.synced || lyrics_offset_editing) return;
	popover_item_t items[] = {
		{.label = "-0.1s", .verbatim = true, .action = lyrics_offset_pick, .user = (void *)(intptr_t)-100},
		{.label = "+0.1s", .verbatim = true, .action = lyrics_offset_pick, .user = (void *)(intptr_t)100},
		{.label = "reset", .action = lyrics_offset_pick},
	};
	popover_show_editor(lyrics_offset_btn, items, 3, lyrics_offset_closed);
	lyrics_offset_editing = true;
	lyrics_offset_label();
}

// Reflow the labels in place: the highlight, timestamps and any manual
// scroll hold belong to the same lines before and after the change.
static void lyrics_size_pick(void *user) {
	int size = (int)(intptr_t)user;
	if (size == lyrics_text_size) {
		return;
	}
	lyrics_text_size = size;
	config_set_int("ui", "lyrics_text_size", size);
	config_save();

	lv_anim_delete(lyrics_view, lyrics_scroll_exec);
	lv_obj_update_layout(lyrics_view);
	uint32_t count = lv_obj_get_child_count(lyrics_view);
	bool following = lyrics_cur.synced && !lyrics_user_until;
	lv_obj_t *anchor = NULL;
	lv_area_t view_area, line_area;
	int32_t anchor_y = 0;
	const lv_font_t *font = fonts_lyrics(size);
	lv_obj_get_coords(lyrics_view, &view_area);
	for (uint32_t i = 0; i < count; i++) {
		lv_obj_t *line = lv_obj_get_child(lyrics_view, i);
		if (!following && !anchor) {
			lv_obj_get_coords(line, &line_area);
			if (line_area.y2 >= view_area.y1) {
				anchor = line;
				anchor_y = line_area.y1;
			}
		}
		lv_obj_set_style_text_font(line, font, 0);
	}
	lyrics_pad();
	lv_obj_update_layout(lyrics_view);
	if (following && count > 0) {
		lyrics_centre(lv_obj_get_child(lyrics_view, LV_MAX(0, lyrics_lit)), false);
	} else if (anchor) {
		lv_obj_get_coords(anchor, &line_area);
		int32_t scroll_y = lv_obj_get_scroll_y(lyrics_view) + line_area.y1 - anchor_y;
		lv_obj_scroll_to_y(lyrics_view, scroll_y, LV_ANIM_OFF);
	}
}

static void lyrics_size_cb(lv_event_t *e) {
	if (player_sheet_drag_active()) {
		return;
	}
	popover_item_t items[] = {
		{.label = "appearance_text_small", .action = lyrics_size_pick,
		 .user = (void *)(intptr_t)FONTS_TEXT_SMALL, .checked = lyrics_text_size == FONTS_TEXT_SMALL},
		{.label = "appearance_text_normal", .action = lyrics_size_pick,
		 .user = (void *)(intptr_t)FONTS_TEXT_NORMAL, .checked = lyrics_text_size == FONTS_TEXT_NORMAL},
		{.label = "appearance_text_large", .action = lyrics_size_pick,
		 .user = (void *)(intptr_t)FONTS_TEXT_LARGE, .checked = lyrics_text_size == FONTS_TEXT_LARGE},
	};
	popover_show(lv_event_get_current_target(e), items, sizeof(items) / sizeof(items[0]));
}

// The swipe that pulls the page in (on the sleeve, right to left) or pushes it
// out (on the words, left to right). `opening` is the user data. Sideways
// only: a movement that reads as vertical is the column being scrolled, and
// a swipe the other way on the sleeve is the player being put away.
static bool lyrics_swiped; // the release that ends a swipe is not a tap on a line

static void lyrics_swiped_clear_cb(void *unused) {
	(void)unused;
	lyrics_swiped = false;
}

static void lyrics_drag_cb(lv_event_t *e) {
	static lv_point_t start;
	static bool tracking;
	static bool engaged;
	static bool asking; // no words to pull in: the swipe offers to download them

	bool opening = (bool)(uintptr_t)lv_event_get_user_data(e);
	lv_event_code_t code = lv_event_get_code(e);
	lv_indev_t *indev = lv_indev_active();
	if (!indev || !lyrics_pane) {
		return;
	}

	if (code == LV_EVENT_PRESSED) {
		tracking = opening ? !lyrics_now && lyrics_available() && lyrics_loaded : lyrics_now;
		asking = opening && !lyrics_has_words();
		engaged = false;
		lv_indev_get_point(indev, &start);
		return;
	}
	if (!tracking) {
		return;
	}

	lv_point_t p;
	lv_indev_get_point(indev, &p);
	int dx = p.x - start.x;
	int dy = p.y - start.y;

	if (code == LV_EVENT_PRESSING) {
		if (!engaged) {
			if (lv_indev_get_scroll_obj(indev)) {
				tracking = false; // the column is being scrolled
				return;
			}
			if (LV_ABS(dy) >= LYRICS_DRAG_PX && LV_ABS(dy) > LV_ABS(dx)) {
				tracking = false;
				return;
			}
			if (LV_ABS(dx) < LYRICS_DRAG_PX || LV_ABS(dx) < 2 * LV_ABS(dy)) {
				return;
			}
			if ((opening && dx > 0) || (!opening && dx < 0)) {
				tracking = false; // the other way: not this gesture
				return;
			}
			engaged = true;
			lyrics_swiped = true;
			if (asking) {
				return; // the sleeve stays: there is no page to bring
			}
			lv_anim_delete(lyrics_pane, lyrics_progress_exec);
			lyrics_fade(false);
			if (opening) {
				lyrics_progress_apply(1); // up, so the request below finds it on screen
				device_state_t state;
				device_state_get(&state);
				lyrics_request(&state);
				lyrics_follow(state.progress_current_secs);
			}
		}
		if (asking) {
			return;
		}
		int32_t moved = (int32_t)dx * LYRICS_FULL / cover_box_w;
		lyrics_progress_apply(opening ? -moved : LYRICS_FULL - moved);
		return;
	}

	if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
		tracking = false;
		if (!engaged) {
			return;
		}
		engaged = false;
		bool far = LV_ABS(dx) > cover_box_w / LYRICS_COMMIT_FRACTION;
		if (asking) {
			if (far) {
				lyrics_search_begin(true);
			}
		} else {
			lyrics_commit(opening ? far : !far);
		}
		// Cleared after this gesture's CLICKED has been seen, as for the sheet.
		lv_async_call(lyrics_swiped_clear_cb, NULL);
	}
}

static int32_t lyrics_seek_ms(int32_t line_ms) {
	int64_t target = (int64_t)line_ms - lyrics_offset_ms;
	return (int32_t)LV_CLAMP(0, target, INT32_MAX);
}

// A tap on a timed line plays from where it is sung.
static void lyrics_tap_cb(lv_event_t *e) {
	(void)e;
	if (lyrics_swiped || !lyrics_cur.synced || !lyrics_view) {
		return;
	}
	lv_indev_t *indev = lv_indev_active();
	if (!indev) {
		return;
	}
	lv_point_t p;
	lv_indev_get_point(indev, &p);
	uint32_t count = lv_obj_get_child_count(lyrics_view);
	for (uint32_t i = 0; i < count && i < (uint32_t)lyrics_cur.count; i++) {
		lv_area_t area;
		lv_obj_get_coords(lv_obj_get_child(lyrics_view, i), &area);
		// The gap between two lines belongs to the one above it.
		if (p.y >= area.y1 && p.y <= area.y2 + LYRICS_LINE_GAP) {
			int32_t ms = lyrics_seek_ms(lyrics_cur.lines[i].ms);
			lyrics_tap_ms = -1;
			device_state_seek((double)ms / 1000.0);
			// Back to following at once: the finger chose this line.
			lyrics_user_until = 0;
			lyrics_centred = false;
			lyrics_follow((double)ms / 1000.0);
			lyrics_tap_ms = ms;
			lyrics_tap_until = lv_tick_get() + LYRICS_TAP_WAIT_MS;
			return;
		}
	}
}

static lv_obj_t *lyrics_header_button(const lv_image_dsc_t *src, int drawn_px, lv_event_cb_t cb, lv_obj_t **icon) {
	lv_obj_t *btn = lv_btn_create(lyrics_pane);
	lv_obj_set_size(btn, LYRICS_HEADER_BTN, LYRICS_HEADER_BTN);
	lv_obj_set_style_bg_opa(btn, LV_OPA_TRANSP, 0);
	lv_obj_set_style_shadow_width(btn, 0, 0);
	lv_obj_set_style_border_width(btn, 0, 0);
	lv_obj_set_ext_click_area(btn, LYRICS_HEADER_HIT_SLOP);
	lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, NULL);
	lv_obj_set_hidden(btn, true);
	*icon = lv_image_create(btn);
	lv_image_set_src(*icon, src);
	theme_icon_fit_scale(*icon, src, drawn_px);
	lv_obj_add_style(*icon, &theme_style_icon, 0);
	lv_obj_set_style_image_recolor_opa(*icon, LV_OPA_COVER, 0);
	lv_obj_center(*icon);
	return btn;
}

static void lyrics_size_load(void) {
	long size = config_get_int("ui", "lyrics_text_size", FONTS_TEXT_NORMAL);
	lyrics_text_size = size >= 0 && size < FONTS_TEXT_COUNT ? (int)size : FONTS_TEXT_NORMAL;
}

static void lyrics_build(void) {
	lyrics_size_load();
	lyrics_pane = lv_obj_create(player_screen);
	lv_obj_remove_style_all(lyrics_pane);
	lv_obj_set_ignore_layout(lyrics_pane, true);
	lv_obj_set_scrollable(lyrics_pane, false);
	// Block taps from reaching the covered player controls.
	lv_obj_set_clickable(lyrics_pane, true);
	lv_obj_set_style_bg_opa(lyrics_pane, LV_OPA_COVER, 0);
	lv_obj_set_hidden(lyrics_pane, true);

	lyrics_overlay_bg = lv_image_create(lyrics_pane);
	lv_obj_set_clickable(lyrics_overlay_bg, false);
	lv_obj_set_hidden(lyrics_overlay_bg, true);

	lyrics_view = lv_obj_create(lyrics_pane);
	lv_obj_remove_style_all(lyrics_view);
	lv_obj_set_ignore_layout(lyrics_view, true);
	lv_obj_set_flex_flow(lyrics_view, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_flex_align(lyrics_view, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
	lv_obj_set_style_pad_row(lyrics_view, LYRICS_LINE_GAP, 0);
	lv_obj_set_style_pad_hor(lyrics_view, 8, 0);
	lv_obj_set_scroll_dir(lyrics_view, LV_DIR_VER);
	lv_obj_set_scrollbar_mode(lyrics_view, LV_SCROLLBAR_MODE_OFF);
	lv_obj_add_event_cb(lyrics_view, lyrics_scroll_cb, LV_EVENT_SCROLL_BEGIN, NULL);
	lv_obj_add_event_cb(lyrics_view, lyrics_tap_cb, LV_EVENT_CLICKED, NULL);
	lv_obj_add_event_cb(lyrics_view, lyrics_drag_cb, LV_EVENT_PRESSED, (void *)(uintptr_t) false);
	lv_obj_add_event_cb(lyrics_view, lyrics_drag_cb, LV_EVENT_PRESSING, (void *)(uintptr_t) false);
	lv_obj_add_event_cb(lyrics_view, lyrics_drag_cb, LV_EVENT_RELEASED, (void *)(uintptr_t) false);
	lv_obj_add_event_cb(lyrics_view, lyrics_drag_cb, LV_EVENT_PRESS_LOST, (void *)(uintptr_t) false);

	lyrics_note = lv_label_create(lyrics_pane);
	lv_obj_set_ignore_layout(lyrics_note, true);
	lv_label_set_long_mode(lyrics_note, LV_LABEL_LONG_WRAP);
	lv_obj_set_style_text_align(lyrics_note, LV_TEXT_ALIGN_CENTER, 0);
	lv_obj_set_style_text_font(lyrics_note, &font_ui_24, 0);
	lv_obj_set_style_text_color(lyrics_note, lv_color_white(), 0);
	lv_obj_set_style_text_opa(lyrics_note, LV_OPA_70, 0);
	lv_obj_set_hidden(lyrics_note, true);

	// The title and artist at the top, Studio's head, over the whole screen and
	// above the sleeve. Copies of the two in the row below, which keeps its
	// place so the controls do not move.
	lyrics_head = lv_obj_create(player_screen);
	lv_obj_remove_style_all(lyrics_head);
	lv_obj_set_ignore_layout(lyrics_head, true);
	lv_obj_set_scrollable(lyrics_head, false);
	lv_obj_set_clickable(lyrics_head, false);
	lv_obj_set_hidden(lyrics_head, true);

	lv_obj_t *col = lv_obj_create(lyrics_head);
	lv_obj_remove_style_all(col);
	lv_obj_set_size(col, cover_box_w - 2 * STUDIO_INFO_MARGIN - 2 * STUDIO_HEAD_SIDE_ROOM, LV_SIZE_CONTENT);
	lv_obj_align(col, LV_ALIGN_CENTER, 0, 0);
	lv_obj_set_flex_flow(col, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_flex_align(col, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
	lv_obj_set_style_pad_row(col, 4, 0);
	lv_obj_set_scrollable(col, false);
	lv_obj_set_clickable(col, false);

	lyrics_head_title = lv_label_create(col);
	lv_obj_set_width(lyrics_head_title, lv_pct(100));
	lv_obj_set_style_text_align(lyrics_head_title, LV_TEXT_ALIGN_CENTER, 0);
	lv_obj_set_style_text_font(lyrics_head_title, lv_obj_get_style_text_font(song_title_label, 0), 0);
	lv_obj_set_style_text_color(lyrics_head_title, lv_color_white(), 0);
	scrolltext_apply(lyrics_head_title);

	lyrics_head_artist = lv_label_create(col);
	lv_obj_set_width(lyrics_head_artist, lv_pct(100));
	lv_obj_set_style_text_align(lyrics_head_artist, LV_TEXT_ALIGN_CENTER, 0);
	lv_obj_set_style_text_font(lyrics_head_artist, lv_obj_get_style_text_font(song_artist_label, 0), 0);
	lv_obj_set_style_text_color(lyrics_head_artist, lv_color_make(200, 200, 200), 0);
	scrolltext_apply(lyrics_head_artist);

	lyrics_find_btn = lyrics_header_button(&icon_lyrics_search, bp_pick(24, 32), lyrics_find_cb, &lyrics_find_icon);
	lyrics_size_btn = lyrics_header_button(&icon_ebook_font, bp_pick(24, 32), lyrics_size_cb, &lyrics_size_icon);
	lyrics_offset_btn = lyrics_header_button(&icon_radio_recent, bp_pick(24, 32), lyrics_offset_cb, &lyrics_offset_icon);

	// The sleeve is where the page is pulled in from.
	lv_obj_add_event_cb(cover_panel, lyrics_drag_cb, LV_EVENT_PRESSED, (void *)(uintptr_t) true);
	lv_obj_add_event_cb(cover_panel, lyrics_drag_cb, LV_EVENT_PRESSING, (void *)(uintptr_t) true);
	lv_obj_add_event_cb(cover_panel, lyrics_drag_cb, LV_EVENT_RELEASED, (void *)(uintptr_t) true);
	lv_obj_add_event_cb(cover_panel, lyrics_drag_cb, LV_EVENT_PRESS_LOST, (void *)(uintptr_t) true);
}

// Studio's background for the other two arrangements -- the sleeve blurred at
// the shape of the screen, the right way up -- made off the interface thread
// from a copy of the sleeve on screen: a few hundred milliseconds of this
// processor, and it has to be ready before the words are first pulled in.
typedef struct {
	unsigned generation;
	int w, h; // the screen
	cover_image_t src;
	cover_image_t out;
} lyrics_bg_job_t;

static void lyrics_bg_arrived(void *user) {
	lyrics_bg_job_t *job = user;
	if (job->generation == lyrics_bg_generation && job->out.pixels) {
		cover_free(&lyrics_screen_pic);
		lyrics_screen_pic = job->out;
		lyrics_screen_pic.dsc.data = lyrics_screen_pic.pixels; // struct moved, buffer didn't
		if (lyrics_progress > 0) {
			lyrics_look(true);
		}
	} else {
		cover_free(&job->out);
	}
	free(job);
}

static void *lyrics_bg_worker(void *arg) {
	lyrics_bg_job_t *job = arg;
	cover_blur_fill(&job->src, job->w, job->h, &job->out);
	cover_free(&job->src);
	if (!gui_post(lyrics_bg_arrived, job)) {
		cover_free(&job->out);
		free(job);
	}
	return NULL;
}

// Drops the blur that belongs to the sleeve going away, and Studio's look
// with it while the words are up.
static void lyrics_bg_forget(void) {
	lyrics_bg_generation++;
	if (lyrics_overlay_bg) {
		lv_image_set_src(lyrics_overlay_bg, NULL);
		lv_obj_set_hidden(lyrics_overlay_bg, true);
	}
	if (lyrics_pane) lyrics_look(false);
	if (!layout_studio_now && studio_bg && lv_image_get_src(studio_bg) == &lyrics_screen_pic.dsc) {
		lv_image_set_src(studio_bg, NULL);
	}
	cover_free(&lyrics_screen_pic);
}

// Starts the blur of the sleeve just put up. Not in Studio, which has its own
// blurred copy behind the whole screen already.
static void lyrics_bg_prepare(void) {
	if (layout_studio_now || backdrop_is_full || !current_cover.pixels) {
		return; // the copy on hand is the screen's shape already
	}
	lyrics_bg_job_t *job = calloc(1, sizeof(*job));
	if (!job) {
		return;
	}
	size_t size = current_cover.dsc.data_size;
	job->src = current_cover;
	job->src.pixels = malloc(size);
	if (!job->src.pixels) {
		free(job);
		return;
	}
	memcpy(job->src.pixels, current_cover.pixels, size);
	job->src.dsc.data = job->src.pixels;
	job->generation = lyrics_bg_generation;
	job->w = (int)lv_obj_get_width(player_screen);
	job->h = (int)lv_obj_get_height(player_screen);

	pthread_t thread;
	if (pthread_create(&thread, NULL, lyrics_bg_worker, job) == 0) {
		pthread_detach(thread);
	} else {
		cover_free(&job->src);
		free(job);
	}
}

// The Liquid Glass background option: the menus and lists sit on the playing
// track's cover, blurred to the panel, instead of the wallpaper. Built off the
// interface thread from a copy of the sleeve on hand, exactly like the words'
// background above, and handed to glassbg -- which owns the choice, the dim and
// the fallback to the wallpaper when no track or no cover is up.
typedef struct {
	unsigned generation;
	int w, h; // the panel
	cover_image_t src;
	cover_image_t out;
} glass_artwork_job_t;

static unsigned glass_artwork_generation;
static int glass_artwork_last_mode = -1;
static int glass_artwork_last_glass = -1;

static void glass_artwork_arrived(void *user) {
	glass_artwork_job_t *job = user;
	if (job->generation == glass_artwork_generation && job->out.pixels &&
		glassbg_artwork_enabled() && theme_is_liquid_glass()) {
		// Ownership of the buffer moves to glassbg; the descriptor it builds
		// points at the same pixels, so nothing here is freed.
		glassbg_install_artwork(job->out.pixels, job->w, job->h);
		job->out.pixels = NULL;
	}
	cover_free(&job->out);
	free(job);
}

static void *glass_artwork_worker(void *arg) {
	glass_artwork_job_t *job = arg;
	cover_blur_glass(&job->src, job->w, job->h, &job->out);
	cover_free(&job->src);
	if (!gui_post(glass_artwork_arrived, job)) {
		cover_free(&job->out);
		free(job);
	}
	return NULL;
}

// Rebuild the background for the cover on hand now, or drop it back to the
// wallpaper. Called when a cover lands or goes away, and when the option or the
// theme changes -- not on a dim drag, which leaves the picture itself alone.
static void glass_artwork_rebuild(void) {
	glass_artwork_generation++;
	if (!glassbg_artwork_enabled() || !theme_is_liquid_glass() || !current_cover.pixels) {
		glassbg_clear_artwork();
		return;
	}
	glass_artwork_job_t *job = calloc(1, sizeof(*job));
	if (!job) {
		return;
	}
	size_t size = current_cover.dsc.data_size;
	job->src = current_cover;
	job->src.pixels = malloc(size);
	if (!job->src.pixels) {
		free(job);
		return;
	}
	memcpy(job->src.pixels, current_cover.pixels, size);
	job->src.dsc.data = job->src.pixels;
	job->generation = glass_artwork_generation;
	job->w = (int)lv_obj_get_width(player_screen);
	job->h = (int)lv_obj_get_height(player_screen);

	pthread_t thread;
	if (pthread_create(&thread, NULL, glass_artwork_worker, job) == 0) {
		pthread_detach(thread);
	} else {
		cover_free(&job->src);
		free(job);
	}
}

// Which of the four quality marks belongs to what is playing.
//
// Asked of the stream and not of the library, so a radio station and a track
// still downloading are answered as well as a file that has been indexed.
//
// A podcast gets none of them. The marks rank an encoding against what music
// needs, and an episode is speech at whatever bitrate the publisher chose:
// "lossy" beside it is true and says nothing anyone would act on.
static const lv_image_dsc_t *studio_quality_mark(const device_state_t *state) {
	if (!state->live && podcastcache_is_episode(state->current_file)) {
		return NULL;
	}
	if (state->live) {
		radio_now_t now;
		radio_get_now(&now);
		if (now.bits > 0 && now.sample_rate > 0) {
			return (now.sample_rate > 48000 || now.bits > 16) ? &icon_quality_hifi : &icon_quality_cd;
		}
		return &icon_quality_lossy;
	}
	if (audio_get_dsd_multiple() > 0) {
		return &icon_quality_dsd;
	}
	if (audio_stream_is_lossy()) {
		return &icon_quality_lossy;
	}
	int rate = 0, channels = 0;
	audio_get_stream_info(&rate, &channels);
	int bits = audio_get_stream_bits();
	if (rate > 48000 || bits > 16) {
		return &icon_quality_hifi;
	}
	if (rate > 0) {
		return &icon_quality_cd;
	}
	return NULL;
}

static void studio_empty_rescale(void);

// The top of the sleeve, and how large it is.
//
// The sleeve is as large as the narrower of the two constraints allows: the
// width left between the margins, and the height left between the head and the
// line under it, which on this panel is what decides.
//
// Worked out from the numbers rather than from the widgets, so it can be asked
// before the panel has been laid out -- which is where the artwork is ordered
// at the size this arrangement will draw it.
static int studio_cover_geometry(int *top_out) {
	int head_top = (back_btn_centre_y() - player_content_top()) - STUDIO_HEAD_H / 2;
	if (head_top < 2) {
		head_top = 2;
	}

	int top = head_top + STUDIO_HEAD_H + STUDIO_COVER_GAP;
	// Never wider than STUDIO_COVER_MAX_PCT of the panel: where the height
	// allows the full width (the R1), a sleeve from edge to edge crowds the
	// title above it and reads as the standard arrangement.
	int size = studio_box_w * STUDIO_COVER_MAX_PCT / 100;
	int room = studio_box_h - top - STUDIO_QUALITY_GAP - STUDIO_QUALITY_H - STUDIO_BOTTOM;
	if (size > room) {
		size = room;
	}
	if (size < 64) {
		size = 64;
	}
	if (top_out) {
		*top_out = top + (room - size) / 2;
	}
	return size;
}

// The four marks that say where a track comes from -- Qobuz, Tidal, podcast,
// and the red one for a live stream -- share the top right corner of the
// artwork, which in this arrangement is where the ellipsis went. They move
// down under it and keep its right edge, so the two read as one column.
//
// `parent` of NULL leaves them where they are and only re-places them, which
// is what studio_place() wants on a relayout.
static void studio_badges_move(lv_obj_t *parent, int y) {
	lv_obj_t *const marks[] = {live_badge, qobuz_badge, tidal_badge, podcast_badge, soundcloud_badge, jellyfin_badge};
	for (size_t i = 0; i < sizeof(marks) / sizeof(marks[0]); i++) {
		if (!marks[i]) {
			continue;
		}
		if (parent) {
			lv_obj_set_parent(marks[i], parent);
		}
		lv_obj_align(marks[i], LV_ALIGN_TOP_RIGHT, -STUDIO_INFO_MARGIN, y);
	}
}

// Where everything goes.
static void studio_place(void) {
	if (!studio_box) {
		return;
	}

	int screen_w = studio_box_w;
	int head_top = (back_btn_centre_y() - player_content_top()) - STUDIO_HEAD_H / 2;
	if (head_top < 2) {
		head_top = 2;
	}

	int cover_y = 0;
	int size = studio_cover_geometry(&cover_y);
	studio_cover_size = size;

	int cover_x = (screen_w - size) / 2;

	lv_obj_set_pos(studio_head, STUDIO_INFO_MARGIN, head_top);
	lv_obj_set_size(studio_head, screen_w - 2 * STUDIO_INFO_MARGIN, STUDIO_HEAD_H);

	studio_badges_move(NULL, head_top + STUDIO_HEAD_H + STUDIO_BADGE_GAP);

	lv_obj_set_size(studio_cover, size, size);
	lv_obj_set_pos(studio_cover, cover_x, cover_y);

	// The same square, so a track with no artwork keeps the arrangement rather
	// than leaving a bare screen.
	lv_obj_set_size(studio_empty, size, size);
	lv_obj_set_pos(studio_empty, cover_x, cover_y);
	studio_empty_rescale(); // the mark scales with the square it sits in

	// The line under the sleeve is as wide as the panel, not as wide as the
	// sleeve: on the V1 the sleeve is narrower than "24/176.4 FLAC", and a
	// line laid out at the sleeve's width clipped the format and the mark.
	// Centred, so the mark stays under the middle of the sleeve.
	lv_obj_set_size(studio_quality, screen_w - 2 * STUDIO_INFO_MARGIN, STUDIO_QUALITY_H);
	lv_obj_set_pos(studio_quality, STUDIO_INFO_MARGIN, cover_y + size + STUDIO_QUALITY_GAP);

	lyrics_layout();
}

// Points the sleeve and the background at the pictures the page already holds.
static void studio_refresh_cover(void) {
	if (!studio_cover) {
		return;
	}
	bool have = current_cover.pixels != NULL;
	lv_image_set_src(studio_cover, have ? &current_cover.dsc : NULL);
	if (have) {
		lv_obj_set_hidden(studio_cover, false);
	} else {
		lv_obj_set_hidden(studio_cover, true);
	}

	// One of the two squares is always up. Without this a track with no artwork
	// left the arrangement with nothing in it at all: no sleeve, no blurred
	// background behind it, and the page's own colour across the whole screen.
	if (studio_empty) {
		if (have) {
			lv_obj_set_hidden(studio_empty, true);
		} else {
			lv_obj_set_hidden(studio_empty, false);
		}
	}
	if (studio_empty_icon) {
		// The same mark the full-width cover panel stands in with: the note, the
		// headphones for a book, the aerial for a station.
		lv_image_set_src(studio_empty_icon, lv_image_get_src(cover_placeholder_icon));
		lv_obj_set_style_image_recolor(studio_empty_icon, theme()->text_secondary, 0);
		studio_empty_rescale(); // the mark's native size is read off its source
	}

	if (studio_bg) {
		lv_image_set_src(studio_bg, current_backdrop.pixels ? &current_backdrop.dsc : NULL);
		if (current_backdrop.pixels) {
			lv_obj_set_hidden(studio_bg, false);
		} else {
			lv_obj_set_hidden(studio_bg, true);
		}
	}
}

// In the standard arrangement the title is lowered until the middle of its
// capitals meets the middle of the star beside it. Only the title moves: the
// star, the format under it and the artist stay where the row puts them, and a
// translation is not layout, so nothing else on the page moves either. The
// middle of the capitals is read from the font, so it holds at either text
// size. In the pills, in Studio, and beside no star (a book), the title is not
// moved.
static void align_title_with_star(void) {
	if (!song_title_label) {
		return;
	}
	int32_t shift = 0;
	if (song_text_obj && song_side_obj && fav_btn_obj && lv_obj_get_parent(song_title_label) == song_text_obj &&
		lv_obj_get_parent(fav_btn_obj) == song_side_obj && !lv_obj_is_hidden(fav_btn_obj) &&
		!lv_obj_is_hidden(song_side_obj)) {
		const lv_font_t *font = lv_obj_get_style_text_font(song_title_label, 0);
		int32_t line = lv_font_get_line_height(font);
		int32_t title_mid = line / 2;
		lv_font_glyph_dsc_t g;
		if (lv_font_get_glyph_dsc(font, &g, 'H', 0) && g.box_h > 0) {
			// A glyph's box is placed box_h + ofs_y above the baseline, which is
			// base_line up from the bottom of the line.
			int32_t cap_top = line - font->base_line - g.box_h - g.ofs_y;
			title_mid = cap_top + g.box_h / 2;
		}
		// Where the row put the title, without the shift already on it.
		lv_area_t title, star;
		lv_obj_get_coords(song_title_label, &title);
		lv_obj_get_coords(fav_btn_obj, &star);
		int32_t title_top = title.y1 - lv_obj_get_style_translate_y(song_title_label, 0) +
							lv_obj_get_style_pad_top(song_title_label, 0);
		shift = (star.y1 + star.y2) / 2 - (title_top + title_mid);
	}
	// Only when it changes: a new translation lays the column out again, and
	// that comes back here.
	if (lv_obj_get_style_translate_y(song_title_label, 0) != shift) {
		lv_obj_set_style_translate_y(song_title_label, shift, 0);
	}
}

static void song_info_layout_cb(lv_event_t *e) {
	(void)e;
	align_title_with_star();
}

// Puts the ellipsis and the star back where every other arrangement keeps them,
// and takes the panel down. Called before each arrangement is laid out, so the
// two that know nothing about Studio find the page as they left it.
static void studio_take_back(void) {
	if (!studio_box) {
		return;
	}
	lv_obj_set_hidden(studio_box, true);
	if (studio_bg) {
		lv_obj_set_hidden(studio_bg, true);
	}
	if (studio_empty) {
		lv_obj_set_hidden(studio_empty, true);
	}

	// The surfaces this arrangement made transparent, and the light chrome that
	// goes with the blurred sleeve. Only put back by the arrangement that took
	// them away: every other path leaves the cover to decide, as it always has.
	if (studio_up) {
		studio_up = false;
		lv_obj_remove_local_style_prop(cover_panel, LV_STYLE_BG_OPA, 0);
		lv_obj_set_height(cover_panel, cover_box_h);
		if (player_menu) {
			lv_obj_remove_local_style_prop(player_menu, LV_STYLE_BG_OPA, 0);
			lv_obj_remove_local_style_prop(player_menu, LV_STYLE_BG_IMAGE_OPA, 0);
			// The V1's deck is laid out from its top edge with its own bottom
			// padding (see player_init); the others centre their rows.
			lv_obj_set_flex_align(player_menu, backdrop_full ? LV_FLEX_ALIGN_START : LV_FLEX_ALIGN_CENTER,
								  LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
			lv_obj_set_style_pad_ver(player_menu, menu_pad_ver, 0);
			if (backdrop_full) {
				lv_obj_set_style_pad_bottom(player_menu, COMPACT_DECK_PAD_BOTTOM, 0);
			}
			lv_obj_set_style_pad_gap(player_menu, menu_gap, 0);
		}
		// The standard-size picture comes back, and the note with it when
		// there is no picture. studio_up is already down, so cover_show() agrees.
		cover_show(current_cover.pixels != NULL);
		if (format_label && song_side_obj) {
			lv_obj_set_parent(format_label, song_side_obj);
			lv_obj_set_style_text_align(format_label, LV_TEXT_ALIGN_RIGHT, 0);
		}
		// The marks go back to the corner of the artwork they share with every
		// other arrangement.
		lv_obj_t *const marks[] = {live_badge, qobuz_badge, tidal_badge, podcast_badge, soundcloud_badge, jellyfin_badge};
		for (size_t i = 0; i < sizeof(marks) / sizeof(marks[0]); i++) {
			if (marks[i]) {
				lv_obj_set_parent(marks[i], cover_art_group);
				lv_obj_align(marks[i], LV_ALIGN_TOP_RIGHT, -BADGE_INSET, BADGE_INSET);
			}
		}
		set_over_cover(current_cover.pixels != NULL);
	}

	if (more_btn_obj && controls_row) {
		lv_obj_set_parent(more_btn_obj, controls_row);
		lv_obj_set_ignore_layout(more_btn_obj, true);
		lv_obj_align(more_btn_obj, LV_ALIGN_RIGHT_MID, 0, 0);
	}
	if (fav_btn_obj) {
		// Laid out by its row again: the next step decides which row that is.
		lv_obj_set_ignore_layout(fav_btn_obj, false);
	}
}

static void studio_put(void) {
	if (!studio_box) {
		return;
	}

	if (song_title_label) {
		lv_obj_set_parent(song_title_label, studio_text_col);
		lv_obj_move_to_index(song_title_label, 0);
		lv_obj_set_width(song_title_label, lv_pct(100));
		lv_obj_set_style_max_width(song_title_label, LV_COORD_MAX, 0);
	}
	if (song_artist_label) {
		lv_obj_set_parent(song_artist_label, studio_text_col);
		lv_obj_move_to_index(song_artist_label, 1);
		lv_obj_set_width(song_artist_label, lv_pct(100));
		lv_obj_set_style_max_width(song_artist_label, LV_COORD_MAX, 0);
	}
	lv_obj_set_hidden(song_text_obj, true);
	if (song_side_obj) {
		lv_obj_set_hidden(song_side_obj, true);
	}

	// The line under the sleeve is the same label the standard arrangement
	// keeps beside the artist -- it already knows how to say "16/44.1 FLAC",
	// "320 kbps MP3" and "DSD256", a station included. Moved, not copied.
	if (format_label) {
		lv_obj_set_parent(format_label, studio_quality);
		lv_obj_set_hidden(format_label, false);
		lv_obj_set_width(format_label, LV_SIZE_CONTENT);
		lv_obj_set_style_text_align(format_label, LV_TEXT_ALIGN_LEFT, 0);
	}

	// The two buttons change places: the ellipsis belongs beside the title it
	// is about, and the star takes the corner of the transport row it left.
	if (more_btn_obj && studio_head) {
		lv_obj_set_parent(more_btn_obj, studio_head);
		lv_obj_set_ignore_layout(more_btn_obj, true);
		lv_obj_align(more_btn_obj, LV_ALIGN_RIGHT_MID, 0, 0);
	}
	if (fav_btn_obj && controls_row) {
		lv_obj_set_parent(fav_btn_obj, controls_row);
		lv_obj_set_ignore_layout(fav_btn_obj, true);
		lv_obj_align(fav_btn_obj, LV_ALIGN_RIGHT_MID, 0, 0);
	}

	// Onto the panel, so they draw over the sleeve rather than under it, and
	// below the ellipsis. studio_place() settles where.
	studio_badges_move(studio_box, 0);

	// The blurred sleeve is the whole background here, so everything that would
	// otherwise cover it gets out of the way: the two panels' own fills, the
	// picture at full width, and the note that stands in for it.
	studio_up = true;
	lv_obj_set_style_bg_opa(cover_panel, LV_OPA_TRANSP, 0);
	// The panel with the sleeve reaches down over the top of the controls
	// block, which in this arrangement holds its rows at the bottom. Grown
	// rather than left to overflow: a band of the screen redrawn below the
	// panel's own area would skip it and cut the sleeve off.
	lv_obj_set_height(cover_panel, studio_box_h);
	if (player_menu) {
		lv_obj_set_flex_align(player_menu, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
		lv_obj_set_style_pad_ver(player_menu, PLAYER_MENU_PAD_VER, 0);
		lv_obj_set_style_pad_gap(player_menu, menu_gap, 0);
		lv_obj_set_style_bg_opa(player_menu, LV_OPA_TRANSP, 0);
		// Its own blurred copy too: it is the same picture at a different crop,
		// and two of them meeting at the controls is a seam across the screen.
		lv_obj_set_style_bg_image_opa(player_menu, LV_OPA_TRANSP, 0);
	}
	cover_show(current_cover.pixels != NULL);

	lv_obj_set_hidden(studio_box, false);
	lv_obj_move_foreground(studio_box);
	if (studio_bg) {
		lv_obj_move_background(studio_bg);
	}
	studio_place();
	studio_refresh_cover();
}

// Moves the pieces between the two arrangements.
//
// Reparenting and not rebuilding: the title label carries its scrolling, the
// star carries what it does when pressed, and copying either of them would be
// copying behaviour.
static void player_apply_geometry(bool force);
static void placeholder_place(void);
static void placeholder_rescale(void);

// The controls' block, made clear. On this board it always is; on the others it
// carries the panel's fill, and a picture is behind it here rather than beside
// it. Its own copy of the blurred artwork goes too: there is nothing for it to
// be a reflection of.
static void immersive_deck_clear(void) {
	if (!player_menu) {
		return;
	}
	lv_obj_set_style_bg_opa(player_menu, LV_OPA_TRANSP, 0);
	lv_obj_set_style_bg_image_opa(player_menu, LV_OPA_TRANSP, 0);
}

// Show the reflected band under the deck only while Immersive is active and
// its backdrop has arrived. The lyrics view supplies its own full-screen blur.
static void immersive_blur_apply(void) {
	if (!immersive_blur) {
		return;
	}
	bool have = layout_immersive_now && !lyrics_look_on && backdrop_is_band && current_backdrop.pixels != NULL;
	lv_image_set_src(immersive_blur, have ? &current_backdrop.dsc : NULL);
	lv_obj_set_hidden(immersive_blur, !have);
	if (have) {
		// The deck's own rectangle, plus the reach above it: as wide as the
		// page, at the foot of the screen. Resized here rather than where the
		// geometry moves, so a band on hand follows a deck that grew or shrank
		// without waiting for the next track.
		lv_obj_set_size(immersive_blur, cover_box_w, immersive_frost_height());
		lv_obj_align(immersive_blur, LV_ALIGN_BOTTOM_MID, 0, 0);
	}
}

// The sleeve above the controls, with a reflected band under the deck.
static void immersive_put(void) {
	if (!cover_art_group) {
		return;
	}
	int screen_w = (int)lv_obj_get_width(player_screen);
	int screen_h = (int)lv_obj_get_height(player_screen);
	if (screen_w <= 0 || screen_h <= menu_height) {
		return;
	}

	// Where the block belongs, remembered before it is lifted: this runs again
	// every time the arrangement is re-applied, and what it must give back is
	// the order the page was built in, not whichever one the last arrangement
	// left behind.
	if (player_menu) {
		if (!immersive_up) {
			immersive_menu_index = lv_obj_get_index(player_menu);
		}
	}

	immersive_up = true;

	// The panel spans the screen, but the artwork occupies only the space
	// above the deck. Its centre crop is decoded at exactly that size.
	cover_box_h = screen_h;
	lv_obj_set_size(cover_panel, screen_w, screen_h);
	lv_obj_set_style_bg_opa(cover_panel, LV_OPA_TRANSP, 0);
	cover_art_w = screen_w;
	cover_art_h = screen_h - menu_height;
	lv_obj_set_size(cover_art_group, cover_art_w, cover_art_h);
	lv_obj_set_pos(cover_art_group, 0, 0);
	lv_obj_set_style_radius(cover_art_group, 0, 0);
	lv_obj_set_style_radius(cover_img, 0, 0);

	immersive_deck_clear();
	// And over the artwork, which fills the screen behind it: the block is
	// built before the panel is, so without this the picture would be drawn
	// over the controls it is the ground for. Where it was is written down
	// above, on the way in.
	if (player_menu) {
		// Keep the frost and crop fixed, but lift all its controls together a
		// few pixels into the overhead so the glass has balanced top/bottom space.
		player_deck_place(player_menu, true);
		lv_obj_move_foreground(player_menu);
	}
	// The frosted foot, reaching over the sleeve's foot above the deck: up if
	// a band is on hand, down until the worker brings one.
	immersive_blur_apply();

	// The picture or the note: cover_show() is the one place that knows which.
	cover_show(current_cover.pixels != NULL);
	lyrics_layout(); // the words' page is measured against this one
}

// Puts the frame, the panel and the block back where every other arrangement
// keeps them. Returns true when it was the arrangement in force, which is what
// the geometry has to be told: the sleeve is not the panel's size any more, and
// the geometry's own answer only changes when the deck does.
static bool immersive_take_back(void) {
	if (!immersive_up) {
		return false;
	}
	immersive_up = false;

	// The frost goes too: what stands behind the controls from here is
	// whichever blur the arrangement now in force asked for.
	immersive_blur_apply();

	// The sleeve's own corners: where it sits and how big it is belong to the
	// geometry, which is asked for them again below.
	lv_obj_set_style_radius(cover_art_group, sleeve_radius, 0);
	lv_obj_set_style_radius(cover_img, sleeve_radius, 0);

	lv_obj_remove_local_style_prop(cover_panel, LV_STYLE_BG_OPA, 0);
	if (player_menu) {
		player_deck_place(player_menu, false);
		lv_obj_remove_local_style_prop(player_menu, LV_STYLE_BG_OPA, 0);
		lv_obj_remove_local_style_prop(player_menu, LV_STYLE_BG_IMAGE_OPA, 0);
		// Back where the page was built with it: the block is a child of the
		// page from the start and only ever moved to the front here, so the
		// index written down on the way in is the whole of what it is owed.
		// Asking for the panel's own index instead would put it a place lower
		// than it belongs, since a move takes the object out of the list first.
		lv_obj_move_to_index(player_menu, immersive_menu_index);
	}
	cover_show(current_cover.pixels != NULL);
	return true;
}

// ---------------------------------------------------------------------------
// Poster: the sleeve at the width of the screen, the deck on its own ground
//
// The sleeve is scaled to the width of the screen and held at its top, with
// square corners and no inset: the whole picture from side to side, nothing
// cropped off its sides and nothing stretched -- which is the difference from
// Immersive, where the photograph fills the screen and, the screen not being
// square, takes its crop from the two sides. What Poster cannot show is the
// part of the picture below the top of the deck: the deck stands in front of
// the sleeve rather than over it, on its own opaque ground, so the foot of the
// sleeve is behind the deck and not cut out of the picture. The split of the
// panel is the standard one's (compact_deck_height), so what stands above the
// deck is as much of the sleeve as the deck leaves room for, at the largest
// size the screen allows.
// ---------------------------------------------------------------------------

static bool poster_up;
static int poster_saved_art_h; // the sleeve's height before Poster moved it, see poster_take_back()

// The foot of the sleeve, melted into the deck: a gradient from nothing to the
// deck's own colour over the last pixels of the picture, so the photograph and
// the controls read as one ground rather than two panels meeting at a line.
static lv_obj_t *poster_fade;
static lv_style_t poster_fade_style;
static lv_grad_dsc_t poster_fade_grad; // its two stops: nothing, then the deck's colour

// The colour the deck stands on in Poster -- the theme's panel colour, which is
// what the sleeve has to melt into.
static lv_color_t poster_deck_ground(void) {
	return lv_obj_get_style_bg_color(player_menu, LV_PART_MAIN);
}

// Retints the fade's stops to the deck's colour and asks for it to be drawn
// again: once at creation, and after every change of theme.
static void poster_fade_paint(void) {
	if (!poster_fade) {
		return;
	}
	lv_color_t ground = poster_deck_ground();
	poster_fade_grad.stops[0].color = ground;
	poster_fade_grad.stops[1].color = ground;
	lv_obj_report_style_change(&poster_fade_style);
}

// The fade up or down. It belongs to a loaded sleeve in Poster and to nothing
// else: an empty sleeve keeps its own foot, and every other arrangement either
// has no edge here to soften or wants the one it has.
static void poster_fade_apply(void) {
	if (!poster_fade) {
		return;
	}
	lv_obj_set_hidden(poster_fade, !(layout_poster_now && current_cover.pixels != NULL));
}

static void poster_put(void) {
	if (!cover_art_group || !cover_panel) {
		return;
	}
	if (!poster_up) {
		poster_saved_art_h = cover_art_h;
	}
	poster_up = true;

	// The sleeve at the width of the screen, and square: the picture was
	// asked for at exactly that size (reload_cover), so it is drawn one
	// pixel to one. Held at the top of the panel; what the deck leaves no
	// room for falls under the panel's own clip.
	cover_art_w = cover_box_w;
	cover_art_h = cover_box_w;
	lv_obj_set_size(cover_art_group, cover_art_w, cover_art_h);
	lv_obj_align(cover_art_group, LV_ALIGN_TOP_MID, 0, 0);
	// Square corners: rounded ones would leave four arcs of the panel's
	// colour inside the edges the picture is meant to reach.
	lv_obj_set_style_radius(cover_art_group, 0, 0);
	lv_obj_set_style_radius(cover_img, 0, 0);

	// The deck stands on the page's own panel colour rather than on the
	// blurred sleeve: opaque ground, not glass. A local property, over both
	// the theme's panel style and the clear style this board's deck wears.
	if (player_menu) {
		lv_obj_set_style_bg_opa(player_menu, LV_OPA_COVER, 0);
	}

	placeholder_rescale();
	cover_show(current_cover.pixels != NULL);
	lyrics_layout(); // the words' page is measured against this one
}

// Gives back the frame, the corners and the deck's ground as every other
// arrangement keeps them. Returns true when it was the arrangement in force,
// which is what the geometry has to be told: the sleeve is not the square it
// hands out any more, and its own answer only changes when the deck does.
static bool poster_take_back(void) {
	if (!poster_up) {
		return false;
	}
	poster_up = false;

	lv_obj_set_style_radius(cover_art_group, sleeve_radius, 0);
	lv_obj_set_style_radius(cover_img, sleeve_radius, 0);
	if (cover_art_h != poster_saved_art_h) {
		cover_art_h = poster_saved_art_h;
		lv_obj_set_size(cover_art_group, cover_art_w, cover_art_h);
	}
	if (player_menu) {
		lv_obj_remove_local_style_prop(player_menu, LV_STYLE_BG_OPA, 0);
	}
	placeholder_rescale();
	cover_show(current_cover.pixels != NULL);
	return true;
}

// ---------------------------------------------------------------------------
// Album Art Max: the sleeve over the page, the media controls traded for it
//
// The concept this comes from puts it plainly: "it trades media controls for
// bigger AA (assumes you'll just use the physical controls)". So nothing on
// this page is a transport button. The artwork is the page -- the full width of
// the panel and everything from the status bar down to the strip -- and the
// controls that are left are the ones that are not transport: the repeat mode,
// the overflow menu and the star, in a row with the format under the status
// bar, where the standard deck keeps them at the other end of the screen.
//
// The status bar comes back. The player hides it so that artwork can run to the
// bezel, but here it is doing real work: with the transport gone, its play/pause
// mark is the only thing on the panel saying which way the hardware key will
// go. It is also, in the concept, drawn as part of the arrangement -- hence
// back_btn_player_top_inset(), which puts the chevron under it rather than in
// it.
//
// Progress is a minimal band along the foot of the picture -- a stretch of the
// accent that deepens towards a tab-shaped head -- with the title, the artist in
// the record's colour and the place in the queue on a black strip under it. The
// two clocks are not on the page at all: they appear in the middle of the
// artwork, large, while the track is being scrubbed and only for as long as
// that lasts, with the picture dropped in brightness behind them so the numbers
// read over any sleeve. Scrubbing is the hardware keys' hold
// (device_state_scrub_active) or a drag on the band -- the same two routes the
// rest of the player seeks by.
//
// Nothing is written over the photograph itself. The concept puts the artist
// and the album in its top corners; the artist belongs on the strip beside the
// track's name where it can be read at a full line's width, and the album is
// not on this page at all.
//
// "Leftie", the concept's second drawing, stands the band up along the left
// edge: the artwork gives up AAM_RAIL_W pixels of width and the thumb travels
// vertically, which is the whole of the argument for it.
//
// Measured for the 240x320 V1 panel only. The wide panels fall back to the
// standard arrangement (see update_layout), because every number here is the
// V1's: a 24 px status bar, a 40 px header row and a strip the height of one
// line of 14 px type.
// ---------------------------------------------------------------------------

static bool aam_up;
// The strip's own index for the bar, so leaving the arrangement puts it back
// between the waveform and the clocks rather than after the transport.
static int aam_slider_index;
// A finger on the band, as opposed to a held skip key: either one is a scrub.
static bool aam_scrub_touch;
static bool aam_scrub_shown;

// What the chevron asks the shell for, so that it stands centred in the header
// row rather than merely under the status bar: the player's own top offset and
// padding are ten pixels together, and the row centres a 36 px button two
// pixels into its own height. `inset` is what the status bar adds on top.
static int aam_chevron_inset(void) { return aam_status_h > 10 ? aam_status_h - 8 : 0; }

// The rows of this arrangement, measured from the widgets and the face in
// force and handed to aam_layout_box() -- which is where the arithmetic lives,
// and where it can be read (and tested) without a display.
static aam_box_t aam_box(void) {
	int screen_w = player_screen ? (int)lv_obj_get_width(player_screen) : 0;
	int screen_h = player_screen ? (int)lv_obj_get_height(player_screen) : 0;
	if (screen_w <= 0) {
		screen_w = bp_screen_w();
	}
	if (screen_h <= 0) {
		screen_h = bp_screen_h();
	}
	int strip_h = lv_font_get_line_height(bp_title_font()) + 2 * AAM_STRIP_PAD_V + 2;
	return aam_layout_box(screen_w, screen_h, aam_status_h, LV_MAX(AAM_HEADER_H, bp_header_button_size()),
						  strip_h, aam_leftie);
}

// The scrub bar's own dressing in this arrangement: a thin band with square
// ends and a small round head, played part in the accent, the rest a dark
// wash over the picture. The other arrangements' bar -- a 10 px track with a
// ringed knob and a shadow under it -- is what aam_slider_style(false) puts
// back, and the two sets are written out together so the return trip cannot
// disagree with the page it returns to.
static void aam_slider_style(bool aam) {
	if (!progress_slider) {
		return;
	}
	if (aam) {
		// The band: square ends, no track round it, and a marker that is a
		// tab across it rather than a knob on it -- the concept's playhead is
		// a block of the accent standing the height of the band and a little
		// wider, not a disc.
		lv_obj_set_style_radius(progress_slider, 0, LV_PART_MAIN);
		lv_obj_set_style_radius(progress_slider, 0, LV_PART_INDICATOR);
		lv_obj_set_style_radius(progress_slider, 2, LV_PART_KNOB);
		lv_obj_set_style_bg_color(progress_slider, lv_color_black(), LV_PART_MAIN);
		lv_obj_set_style_bg_opa(progress_slider, LV_OPA_50, LV_PART_MAIN);
		lv_obj_set_style_shadow_width(progress_slider, 0, LV_PART_MAIN);
		lv_obj_set_style_border_width(progress_slider, 0, LV_PART_KNOB);
		lv_obj_set_style_pad_all(progress_slider, 0, LV_PART_KNOB);
		lv_obj_set_style_shadow_width(progress_slider, 0, LV_PART_KNOB);
		lv_obj_set_style_width(progress_slider, AAM_BAR_TAB, LV_PART_KNOB);
		lv_obj_set_style_height(progress_slider, AAM_BAR_H, LV_PART_KNOB);
	} else {
		// Back to the deck's own bar: a ringed disc on a rounded track, with
		// the marker sized by its padding again rather than by a width.
		lv_obj_set_style_width(progress_slider, LV_SIZE_CONTENT, LV_PART_KNOB);
		lv_obj_set_style_height(progress_slider, LV_SIZE_CONTENT, LV_PART_KNOB);
		lv_obj_set_style_bg_grad_dir(progress_slider, LV_GRAD_DIR_NONE, LV_PART_INDICATOR);
		lv_obj_set_style_radius(progress_slider, LV_RADIUS_CIRCLE, LV_PART_MAIN);
		lv_obj_set_style_radius(progress_slider, LV_RADIUS_CIRCLE, LV_PART_INDICATOR);
		lv_obj_set_style_radius(progress_slider, LV_RADIUS_CIRCLE, LV_PART_KNOB);
		lv_obj_set_style_bg_color(progress_slider, lv_color_white(), LV_PART_MAIN);
		lv_obj_set_style_bg_opa(progress_slider, theme_is_monochrome() ? LV_OPA_COVER : LV_OPA_30,
								LV_PART_MAIN);
		lv_obj_set_style_border_width(progress_slider, bp_pick(2, PROGRESS_KNOB_RING), LV_PART_KNOB);
		lv_obj_set_style_pad_all(progress_slider, bp_pick(4, PROGRESS_KNOB_GROW), LV_PART_KNOB);
		lv_obj_set_style_shadow_width(progress_slider, 8, LV_PART_KNOB);
	}
	paint_progress_tint(); // the accent, or the sleeve's with the cover tint on
}

// How wide a label's words are on one line, in its own font. The strip shares
// its width between two names and the queue position, and the point of the
// sharing is that a name which fits is not made to scroll -- which cannot be
// answered by the boxes, because the boxes are what is being set.
static int aam_text_width(lv_obj_t *label) {
	if (!label || lv_obj_is_hidden(label)) {
		return 0;
	}
	const char *text = lv_label_get_text(label);
	const lv_font_t *font = lv_obj_get_style_text_font(label, LV_PART_MAIN);
	if (!text || !text[0] || !font) {
		return 0;
	}
	lv_point_t size;
	lv_text_get_size(&size, text, font, lv_obj_get_style_text_letter_space(label, LV_PART_MAIN),
					 lv_obj_get_style_text_line_space(label, LV_PART_MAIN), LV_COORD_MAX, LV_TEXT_FLAG_NONE);
	return size.x;
}

// The two names and the queue position on one row: how wide each of them gets
// for the words it is holding right now.
//
// The room is what the panel has left after the padding and the queue position,
// and the split is aam_strip_shares()'s -- the artist first, and a name that
// fits is never made to scroll. Measured rather than divided into thirds,
// because a third of a 240 px panel is seven letters, which is what left the
// artist of a real record reading \"Knxwled\".
//
// Called wherever either name or the count can change -- a new track, a new
// place in the queue, the arrangement being entered -- and it writes only what
// differs, since this is reached from the poll as well as from a track change.
static void aam_strip_fit(void) {
	if (!aam_strip) {
		return;
	}
	// Only while the strip is the row those names are in.
	//
	// This is reached from every track change and from every change of place
	// in the queue, whatever arrangement is up -- and the shares it works out
	// are measured for Album Art Max's own row, which is the full width of the
	// panel. Written onto the deck's two labels they are a cap, not a share:
	// on the V1 the deck's column is a hundred and twenty-three pixels and the
	// strip's room is a hundred and seventy-nine, so "For Detroit (14KT Remix)"
	// and "Conway The Machine" were held to ninety-nine and eighty of the
	// hundred and twenty-three they had -- the artist losing a third of its
	// width to an arrangement nobody was looking at. With only the strip's own
	// labels being written, the deck's names keep the column the layout gave
	// them, and their scrolling starts where the panel really ends.
	//
	// aam_take_back() hands the widths back on the way out, so nothing of the
	// strip's measuring is left behind for the next arrangement either.
	if (!layout_aam_now) {
		return;
	}
	int screen_w = (int)lv_obj_get_width(aam_strip);
	if (screen_w <= 0 && player_screen) {
		screen_w = (int)lv_obj_get_width(player_screen);
	}
	if (screen_w <= 0) {
		return;
	}

	// The queue position is as wide as its own words, not as wide as the
	// longest one it could ever hold: "3/13" and "12/123" are three pixels
	// apart, and the room it does not need is room the names get -- which is
	// the difference between a title that fits and one that has to scroll.
	int queue_px = aam_text_width(queue_position_label);
	if (queue_px < AAM_QUEUE_MIN) {
		queue_px = AAM_QUEUE_MIN;
	}
	int room = screen_w - 2 * AAM_STRIP_PAD_H - queue_px - AAM_STRIP_GAPS * AAM_STRIP_GAP;
	if (room < 40) {
		room = 40;
	}
	int want[2];
	aam_strip_shares(room, aam_text_width(song_artist_label), aam_text_width(song_title_label), want);

	// A name with nothing to show keeps its zero: a width of 0 on an empty
	// label is a divider with no words in it. Compared against the style's own
	// answer rather than a copy kept here, so that a label whose width was taken
	// off on the way out of the arrangement is always given it again on the way
	// back in.
	lv_obj_t *const named[] = {song_artist_label, song_title_label};
	for (size_t i = 0; i < 2; i++) {
		if (named[i] && want[i] > 0 && lv_obj_get_style_max_width(named[i], 0) != want[i]) {
			lv_obj_set_style_max_width(named[i], want[i], 0);
		}
	}
}

// Where the pieces stand: the header under the status bar, the band along the
// foot of the sleeve or up its left edge, and the strip at the bottom. Called
// from the geometry, so it runs before the widgets have been moved here on the
// way in and after they have been put back on the way out.
static void aam_place(void) {
	if (!aam_top || !aam_bar_host) {
		return;
	}
	aam_box_t b = aam_box();
	int screen_w = b.art_x + b.art_w;

	lv_obj_set_size(aam_top, screen_w, b.header_h);
	lv_obj_set_pos(aam_top, 0, b.status_h);

	// The band is six pixels; the block it stands in is the band plus the room
	// a thumb needs around it (AAM_BAR_REACH each side), because the way to an
	// object is through its parent: LVGL looks for a press among a parent's
	// children only while the press is inside the parent's own box, so a
	// slider whose reach hangs outside the block can never be reached out
	// there. The block itself takes no presses -- it is a shape, not a target
	// -- so what it overlaps is only overlapped on the way past.
	if (aam_leftie) {
		// Up the left edge: the band down the middle of the rail, and the
		// block a thumb's width wide, reaching into the picture past the rail.
		int host_w = LV_MIN(b.art_x + AAM_BAR_REACH, b.art_w);
		lv_obj_set_pos(aam_bar_host, 0, b.art_y);
		lv_obj_set_size(aam_bar_host, host_w, b.art_h);
	} else {
		// Flush with the foot of the sleeve: the band's own foot keeps
		// AAM_BAR_GAP off the picture's edge, so it reads as the picture's
		// last line rather than as something floating over it.
		int band_top = b.art_y + b.art_h - AAM_BAR_GAP - AAM_BAR_H;
		lv_obj_set_pos(aam_bar_host, 0, band_top - AAM_BAR_REACH);
		lv_obj_set_size(aam_bar_host, screen_w, AAM_BAR_H + 2 * AAM_BAR_REACH);
	}

	if (aam_up && progress_slider) {
		// Vertical or horizontal is the slider's own business, decided from
		// the shape it is given -- but said out loud here, because a slider
		// that once stood up and was then handed a wide box is not always
		// asked again by itself. It is then put in its place by hand rather
		// than centred, so that the band stays where the page says it is
		// whatever the reach around it comes to.
		lv_slider_set_orientation(progress_slider, aam_leftie ? LV_SLIDER_ORIENTATION_VERTICAL
															: LV_SLIDER_ORIENTATION_HORIZONTAL);
		if (aam_leftie) {
			lv_obj_set_size(progress_slider, AAM_BAR_H, b.art_h - 4);
			lv_obj_align(progress_slider, LV_ALIGN_LEFT_MID, (AAM_RAIL_W - AAM_BAR_H) / 2, 0);
		} else {
			lv_obj_set_size(progress_slider, screen_w, AAM_BAR_H);
			lv_obj_align(progress_slider, LV_ALIGN_TOP_MID, 0, AAM_BAR_REACH);
		}
	}

	// The format has the header's left end, up to where the first of the three
	// marks begins -- measured from the marks themselves (aam_head_slots), so a
	// change to their size or spacing cannot leave the line running under them.
	int format_room = aam_head_marks_left(screen_w) - AAM_FORMAT_X - 4;
	if (format_label && format_room > 20) {
		lv_obj_set_style_max_width(format_label, format_room, 0);
	}

	// The strip: the artist, the title beside it, the queue position at the
	// right -- all three sharing one row of words (see aam_strip_shares).
	if (aam_strip) {
		lv_obj_set_size(aam_strip, screen_w, lv_pct(100));
		aam_strip_fit();
	}
}

// The two clocks, at the artwork's top-right while the veil is up: the same
// pair the deck keeps under the bar, read straight out of the labels that
// already know how to write themselves -- a book's chapter included
// (set_progress_label). Keeping them out of the leftie rail leaves them clear
// of the thumb scrubbing down the sleeve's left edge.
static void aam_time_update(void) {
	if (!aam_time) {
		return;
	}
	const char *elapsed = elapsed_label ? lv_label_get_text(elapsed_label) : "0:00";
	const char *total = remaining_label ? lv_label_get_text(remaining_label) : "0:00";
	lv_label_set_text_fmt(aam_time, "%s/%s", elapsed, total);
}

// The veil and the clocks, up while a scrub is running and down again the
// moment it ends. Idempotent: the poll asks on every tick.
static void aam_scrub_apply(bool on) {
	if (!layout_aam_now || !aam_up) {
		on = false;
	}
	if (on == aam_scrub_shown) {
		if (on) {
			aam_time_update();
		}
		return;
	}
	aam_scrub_shown = on;
	if (aam_scrim) {
		lv_obj_set_hidden(aam_scrim, !on);
	}
	if (aam_time) {
		lv_obj_set_hidden(aam_time, !on);
	}
	if (on) {
		aam_time_update();
	}
}

// Puts the arrangement up. Reparenting and not rebuilding, as everywhere else
// on this page: the title carries its scrolling, the buttons carry what they do
// when pressed, and the slider carries the seeking.
static void aam_put(void) {
	if (!aam_top || !aam_bar_host) {
		return;
	}
	aam_up = true;

	// The deck, reduced to the strip under the sleeve. Its ground is the
	// photograph's own foot rather than the theme's panel -- black, because
	// that is what the concept puts the title on -- and both of those are
	// local properties, taken off again in aam_take_back().
	if (player_menu) {
		lv_obj_set_style_bg_color(player_menu, lv_color_black(), 0);
		lv_obj_set_style_bg_opa(player_menu, LV_OPA_COVER, 0);
		lv_obj_set_style_bg_image_opa(player_menu, LV_OPA_TRANSP, 0);
		// The deck keeps its rows in from the panel's edges and off its own top
		// and bottom; the strip fills the deck it now *is*, so both of those are
		// taken off and given back in aam_take_back().
		lv_obj_set_style_pad_hor(player_menu, 0, 0);
		lv_obj_set_style_pad_ver(player_menu, 0, 0);
	}
	// The strip: the artist in the record's colour, then the title in the
	// theme's ink, then the place in the queue pushed out to the right. The
	// three are reparented and then put in that order, because flex lays a row
	// out in the order its children were made and not in the order they were
	// handed over.
	if (aam_strip) {
		// The artist first, then the track: who it is before what it is called,
		// in the record's colour against the title's plain ink.
		if (song_artist_label) {
			lv_obj_set_parent(song_artist_label, aam_strip);
			lv_obj_set_ignore_layout(song_artist_label, false);
			lv_obj_set_width(song_artist_label, LV_SIZE_CONTENT);
			lv_obj_move_to_index(song_artist_label, 0);
		}
		if (song_title_label) {
			lv_obj_set_parent(song_title_label, aam_strip);
			lv_obj_set_ignore_layout(song_title_label, false); // the row places it
			lv_obj_set_style_translate_y(song_title_label, 0, 0);
			lv_obj_set_width(song_title_label, LV_SIZE_CONTENT);
			lv_obj_move_to_index(song_title_label, 1);
		}
		if (aam_strip_space) {
			lv_obj_move_to_index(aam_strip_space, 2);
		}
		if (queue_position_label) {
			lv_obj_set_parent(queue_position_label, aam_strip);
			lv_obj_set_ignore_layout(queue_position_label, false);
			lv_obj_move_to_index(queue_position_label, 3);
		}
		lv_obj_set_hidden(aam_strip, false);
	}
	// What the deck used to carry and this arrangement does not.
	lv_obj_t *const gone[] = {song_text_obj, song_side_obj, wave_box, below_slider_obj, controls_row};
	for (size_t i = 0; i < sizeof(gone) / sizeof(gone[0]); i++) {
		if (gone[i]) {
			lv_obj_set_hidden(gone[i], true);
		}
	}

	// The header: the format at the left, the three buttons at the right.
	if (format_label) {
		lv_obj_set_parent(format_label, aam_top);
		lv_obj_set_ignore_layout(format_label, true);
		lv_obj_set_width(format_label, LV_SIZE_CONTENT);
		lv_obj_set_style_text_align(format_label, LV_TEXT_ALIGN_LEFT, 0);
		lv_obj_align(format_label, LV_ALIGN_LEFT_MID, AAM_FORMAT_X, 0);
		lv_obj_set_hidden(format_label, false);
	}
	// Three slots on one pitch, measured in from the right edge by the layout
	// (aam_head_slots): the star, the menu, then the mode.
	int slots[3];
	aam_head_slots((int)lv_obj_get_width(player_screen), slots);
	if (fav_btn_obj && aam_top) {
		lv_obj_set_parent(fav_btn_obj, aam_top);
		lv_obj_set_ignore_layout(fav_btn_obj, true);
		lv_obj_align(fav_btn_obj, LV_ALIGN_RIGHT_MID, -slots[0], 0);
	}
	if (more_btn_obj && aam_top) {
		lv_obj_set_parent(more_btn_obj, aam_top);
		lv_obj_set_ignore_layout(more_btn_obj, true);
		lv_obj_align(more_btn_obj, LV_ALIGN_RIGHT_MID, -slots[1], 0);
	}
	// The repeat mode and, on a book, the speed gauge stand in the same place.
	lv_obj_t *const modes[] = {repeat_btn_obj, speed_btn_obj};
	for (size_t i = 0; i < sizeof(modes) / sizeof(modes[0]); i++) {
		if (modes[i] && aam_top) {
			lv_obj_set_parent(modes[i], aam_top);
			lv_obj_set_ignore_layout(modes[i], true);
			lv_obj_align(modes[i], LV_ALIGN_RIGHT_MID, -slots[2], 0);
		}
	}
	// The three marks are drawn at one weight: update_repeat_button() and
	// update_fav_button() own their sizes and know this arrangement by name.

	// The menu: three lines here, the ellipsis everywhere else (see aam_build).
	if (more_btn_icon) {
		lv_obj_set_hidden(more_btn_icon, true);
	}
	if (aam_menu_glyph) {
		lv_obj_set_hidden(aam_menu_glyph, false);
	}
	paint_overflow_tint();

	// The band, into the block that stands over the picture.
	if (progress_slider) {
		if (lv_obj_get_parent(progress_slider) == player_menu) {
			aam_slider_index = lv_obj_get_index(progress_slider);
		}
		lv_obj_set_parent(progress_slider, aam_bar_host);
		aam_slider_style(true);
		// A six pixel band is a thing to look at, not a thing to hit. The
		// reach grows around it without the band itself getting heavier, and
		// what it takes is the sleeve's last few pixels, which is where a
		// thumb after the end of a track goes anyway.
		lv_obj_set_ext_click_area(progress_slider, 8);
	}
	if (aam_bar_host) {
		lv_obj_set_hidden(aam_bar_host, false);
	}
	if (aam_top) {
		lv_obj_set_hidden(aam_top, false);
	}
	if (aam_scrim) {
		lv_obj_set_hidden(aam_scrim, true);
	}
	if (aam_time) {
		lv_obj_set_hidden(aam_time, true);
	}
	aam_scrub_shown = false;

	aam_place();
	lv_obj_move_foreground(aam_top);
	lv_obj_move_foreground(aam_bar_host);
	cover_show(current_cover.pixels != NULL);
	lyrics_layout(); // the words' page is measured against this one
}

// Gives everything back: the two labels to the deck, the buttons to the
// transport row, the bar to its own row and its own shape, and the deck to the
// theme's ground. Returns true when it was the arrangement in force, which is
// what the geometry has to be told -- the sleeve is not the page's size any
// more, and the geometry's own answer only changes when the deck does.
static bool aam_take_back(void) {
	if (!aam_up) {
		return false;
	}
	aam_up = false;
	aam_scrub_touch = false;
	aam_scrub_shown = false;
	if (aam_scrim) {
		lv_obj_set_hidden(aam_scrim, true);
	}
	if (aam_time) {
		lv_obj_set_hidden(aam_time, true);
	}
	if (aam_top) {
		lv_obj_set_hidden(aam_top, true);
	}
	if (aam_bar_host) {
		lv_obj_set_hidden(aam_bar_host, true);
	}
	if (aam_strip) {
		lv_obj_set_hidden(aam_strip, true);
	}
	// The artist line goes back to the colour its own style gives it, and the
	// three marks back to the sizes the deck draws them at.
	if (song_artist_label) {
		lv_obj_remove_local_style_prop(song_artist_label, LV_STYLE_TEXT_COLOR, 0);
		lv_obj_set_style_max_width(song_artist_label, LV_COORD_MAX, 0);
	}
	if (song_title_label) {
		lv_obj_set_style_max_width(song_title_label, LV_COORD_MAX, 0);
	}
	if (repeat_btn_icon) {
		theme_icon_fit_scale(repeat_btn_icon, lv_image_get_src(repeat_btn_icon), 30);
	}

	if (format_label && song_side_obj) {
		lv_obj_set_parent(format_label, song_side_obj);
		lv_obj_set_ignore_layout(format_label, false);
		lv_obj_set_style_text_align(format_label, LV_TEXT_ALIGN_RIGHT, 0);
		lv_obj_set_style_max_width(format_label, LV_COORD_MAX, 0);
	}
	if (more_btn_obj && controls_row) {
		lv_obj_set_parent(more_btn_obj, controls_row);
		lv_obj_set_ignore_layout(more_btn_obj, true);
		lv_obj_align(more_btn_obj, LV_ALIGN_RIGHT_MID, 0, 0);
	}
	if (repeat_btn_obj && controls_row) {
		lv_obj_set_parent(repeat_btn_obj, controls_row);
		lv_obj_set_ignore_layout(repeat_btn_obj, true);
		lv_obj_align(repeat_btn_obj, LV_ALIGN_LEFT_MID, 0, 0);
	}
	if (speed_btn_obj && controls_row) {
		lv_obj_set_parent(speed_btn_obj, controls_row);
		lv_obj_set_ignore_layout(speed_btn_obj, true);
		lv_obj_align(speed_btn_obj, LV_ALIGN_LEFT_MID, 0, 0);
	}
	if (fav_btn_obj) {
		// Laid out by its row again: apply_layout's standard branch decides
		// which row that is.
		lv_obj_set_ignore_layout(fav_btn_obj, false);
	}
	if (more_btn_icon) {
		lv_obj_set_hidden(more_btn_icon, false);
	}
	if (aam_menu_glyph) {
		lv_obj_set_hidden(aam_menu_glyph, true);
	}

	// The bar, back into the deck where it was built: between the shape of the
	// track and the clocks.
	if (progress_slider && player_menu) {
		lv_slider_set_orientation(progress_slider, LV_SLIDER_ORIENTATION_HORIZONTAL);
		lv_obj_set_parent(progress_slider, player_menu);
		lv_obj_move_to_index(progress_slider, aam_slider_index);
		lv_obj_set_size(progress_slider, compact_progress_width > 0 ? compact_progress_width : lv_pct(100),
						PROGRESS_TRACK_HEIGHT);
		lv_obj_set_ext_click_area(progress_slider, 0);
		aam_slider_style(false);
	}
	if (queue_position_label && below_slider_obj) {
		lv_obj_set_parent(queue_position_label, below_slider_obj);
		lv_obj_set_ignore_layout(queue_position_label, false);
		lv_obj_align(queue_position_label, LV_ALIGN_CENTER, 0, 0);
	}
	// The two labels are put back by the branch of apply_layout that follows:
	// the column under the title, or the alternative arrangement's pills. All
	// that is left to undo here is the room this arrangement gave them.
	if (song_title_label) {
		lv_obj_set_ignore_layout(song_title_label, false);
	}

	// The strip goes back to being the deck: the theme's ground (or the clear
	// style this board wears) and the blurred copy behind its rows.
	if (player_menu) {
		lv_obj_remove_local_style_prop(player_menu, LV_STYLE_BG_COLOR, 0);
		lv_obj_remove_local_style_prop(player_menu, LV_STYLE_BG_OPA, 0);
		lv_obj_remove_local_style_prop(player_menu, LV_STYLE_BG_IMAGE_OPA, 0);
		// The deck's own side inset, as player_init worked it out: the bar's
		// width is the row's, and the two numbers differ by that inset twice.
		int side = compact_progress_width > 0
					   ? ((int)lv_obj_get_width(player_screen) - compact_progress_width) / 2
					   : bp_padding();
		lv_obj_set_style_pad_hor(player_menu, side, 0);
		// The rows' own top and bottom, as player_init worked them out for the
		// board in force (AAM is only ever offered on the compact one).
		lv_obj_set_style_pad_ver(player_menu, menu_pad_ver, 0);
		lv_obj_set_style_pad_bottom(player_menu, COMPACT_DECK_PAD_BOTTOM, 0);
	}
	if (below_slider_obj) {
		lv_obj_set_hidden(below_slider_obj, live_mode && !live_custom_nav);
	}
	if (controls_row) {
		lv_obj_set_hidden(controls_row, false);
	}
	if (song_text_obj) {
		lv_obj_set_hidden(song_text_obj, false);
	}
	if (song_side_obj) {
		lv_obj_set_hidden(song_side_obj, false);
	}

	// The page itself: the panel back at the top of the screen, at its own
	// width, and the sleeve's corners where everything else keeps them. Its
	// size is the geometry's, which is told to look again.
	if (cover_panel) {
		lv_obj_align(cover_panel, LV_ALIGN_TOP_MID, 0, 0);
	}
	cover_box_w = (int)lv_obj_get_width(player_screen);
	if (cover_art_group) {
		lv_obj_set_style_radius(cover_art_group, sleeve_radius, 0);
	}
	if (cover_img) {
		lv_obj_set_style_radius(cover_img, sleeve_radius, 0);
	}
	placeholder_rescale();
	cover_show(current_cover.pixels != NULL);
	return true;
}

// Builds what this arrangement owns: the header row, the block the bar stands
// in, the veil and the clocks over the sleeve, the two corners, and the three
// lines that stand in for the ellipsis.
//
// The menu glyph is drawn rather than decoded from an icon: the three bars are
// three rounded rectangles, which is the shape the concept draws and the one
// shape a bitmap would only be a copy of. It also keeps the generated icon
// table out of this change.
static void aam_build(void) {
	int screen_w = bp_screen_w();

	aam_top = lv_obj_create(player_screen);
	lv_obj_remove_style_all(aam_top);
	lv_obj_set_size(aam_top, screen_w, AAM_HEADER_H);
	lv_obj_set_pos(aam_top, 0, aam_status_h);
	lv_obj_set_scrollable(aam_top, false);
	lv_obj_set_clickable(aam_top, false);
	lv_obj_set_hidden(aam_top, true);

	aam_bar_host = lv_obj_create(player_screen);
	lv_obj_remove_style_all(aam_bar_host);
	lv_obj_set_size(aam_bar_host, screen_w, AAM_BAR_H + 2 * AAM_BAR_REACH);
	lv_obj_set_scrollable(aam_bar_host, false);
	lv_obj_set_clickable(aam_bar_host, false);
	lv_obj_set_hidden(aam_bar_host, true);

	// Over the picture, and under the clocks: the veil dims the sleeve while a
	// scrub runs, and what has to stay legible over it is the time at the top
	// right, clear of the leftie thumb's path down the opposite edge.
	aam_scrim = lv_obj_create(cover_art_group);
	lv_obj_remove_style_all(aam_scrim);
	lv_obj_set_size(aam_scrim, lv_pct(100), lv_pct(100));
	lv_obj_align(aam_scrim, LV_ALIGN_CENTER, 0, 0);
	lv_obj_set_style_bg_color(aam_scrim, lv_color_black(), 0);
	lv_obj_set_style_bg_opa(aam_scrim, AAM_SCRIM_OPA, 0);
	lv_obj_set_clickable(aam_scrim, false);
	lv_obj_set_hidden(aam_scrim, true);

	// The strip at the foot: the artist, the title and the place in the queue
	// against the right edge, in a row of its own. It lives in the deck (which
	// is the strip's own height in this arrangement) but lays its children out
	// itself, so that each name follows the other of any length instead of
	// standing at a position worked out from the last one.
	aam_strip = lv_obj_create(player_menu);
	lv_obj_remove_style_all(aam_strip);
	lv_obj_set_size(aam_strip, screen_w, lv_pct(100));
	lv_obj_set_ignore_layout(aam_strip, true); // the deck's column does not place it
	lv_obj_align(aam_strip, LV_ALIGN_CENTER, 0, 0);
	lv_obj_set_style_pad_hor(aam_strip, AAM_STRIP_PAD_H, 0);
	lv_obj_set_style_pad_column(aam_strip, AAM_STRIP_GAP, 0);
	lv_obj_set_style_pad_ver(aam_strip, 0, 0);
	lv_obj_set_scrollable(aam_strip, false);
	lv_obj_set_clickable(aam_strip, false);
	lv_obj_set_flex_flow(aam_strip, LV_FLEX_FLOW_ROW);
	lv_obj_set_flex_align(aam_strip, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
	lv_obj_set_hidden(aam_strip, true);

	// What pushes the queue position out to the right end of the row.
	aam_strip_space = lv_obj_create(aam_strip);
	lv_obj_remove_style_all(aam_strip_space);
	lv_obj_set_size(aam_strip_space, 1, 1);
	lv_obj_set_flex_grow(aam_strip_space, 1);
	lv_obj_set_clickable(aam_strip_space, false);

	aam_time = lv_label_create(cover_art_group);
	lv_label_set_text(aam_time, "");
	lv_obj_set_style_text_font(aam_time, &font_ui_32, 0); // the V1 draws 32 at 21 px
	lv_obj_set_style_text_color(aam_time, lv_color_white(), 0);
	lv_obj_align(aam_time, LV_ALIGN_TOP_RIGHT, -AAM_TIME_INSET_X, AAM_TIME_INSET_Y);
	lv_obj_set_clickable(aam_time, false);
	lv_obj_set_hidden(aam_time, true);

	// The menu's three lines, inside the button the ellipsis already lives in.
	aam_menu_glyph = lv_obj_create(more_btn_obj);
	lv_obj_remove_style_all(aam_menu_glyph);
	lv_obj_set_size(aam_menu_glyph, AAM_MENU_W, AAM_MENU_H);
	lv_obj_center(aam_menu_glyph);
	lv_obj_set_clickable(aam_menu_glyph, false);
	lv_obj_set_hidden(aam_menu_glyph, true);
	for (int i = 0; i < 3; i++) {
		lv_obj_t *bar = lv_obj_create(aam_menu_glyph);
		lv_obj_remove_style_all(bar);
		lv_obj_set_size(bar, AAM_MENU_W, AAM_MENU_BAR);
		lv_obj_set_pos(bar, 0, i * AAM_MENU_PITCH);
		lv_obj_set_style_radius(bar, LV_RADIUS_CIRCLE, 0);
		lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
		lv_obj_set_style_bg_color(bar, lv_color_white(), 0);
		lv_obj_set_clickable(bar, false);
		aam_menu_bar[i] = bar;
	}
}

// Edge-to-edge arrangements deliberately keep square corners. The waveform
// overlays sit outside a circular image rather than being clipped by it.
static void apply_art_shape(void) {
	int radius = art_shape == PLAYER_ART_SQUARE ? 0 :
		art_shape == PLAYER_ART_VINYL ? LV_RADIUS_CIRCLE : sleeve_radius;
	if (layout_vinyl_now) {
		vinyl_paint();
		return;
	}
	if (layout_sticker_now) {
		sticker_paint();
		return;
	}
	// Edge-to-edge arrangements deliberately keep square corners. The waveform
	// overlays sit outside a circular image rather than being clipped by it.
	bool edge = layout_immersive_now || layout_poster_now || layout_aam_now || layout_lcd_now;
	if (cover_art_group) {
		lv_obj_set_style_radius(cover_art_group, edge ? 0 : radius, 0);
		// Do not clip Waveform's pills at the edge of a circular sleeve.
		lv_obj_set_style_clip_corner(cover_art_group, !(layout_alt_now && art_shape == PLAYER_ART_VINYL), 0);
	}
	if (cover_img) lv_obj_set_style_radius(cover_img, edge ? 0 : radius, 0);
	if (studio_cover) lv_obj_set_style_radius(studio_cover, radius, 0);
	if (studio_empty) lv_obj_set_style_radius(studio_empty, radius, 0);
}

static void apply_layout(void) {
	if (!alt_title_pill || !song_text_obj) {
		return;
	}

	// Always first: the arrangements below know nothing about Studio, Immersive
	// or Poster, so they have to find the ellipsis and the star where those
	// left them, and the sleeve the shape they gave it.
	studio_take_back();
	bool was_immersive = immersive_take_back();
	bool was_poster = poster_take_back();
	bool was_aam = aam_take_back();
	bool was_vinyl = vinyl_take_back();
	bool was_sticker = sticker_take_back();
	bool was_lcd = lcd_take_back();

	// The panel split follows the arrangement (the alternative one leaves the
	// names on the sleeve, so its deck is shorter and the sleeve taller).
	// Before the pill room is worked out below, which is measured from the
	// sleeve.
	int content_top = player_content_top();
	back_btn_player_top_inset(layout_aam_now ? aam_chevron_inset() : content_top);
	bool resized = lv_obj_get_height(player_screen) != player_screen_height - content_top;
	lv_obj_set_height(player_screen, player_screen_height - content_top);
	lv_obj_set_y(player_screen, content_top);
	lv_obj_update_layout(player_screen);
	player_apply_geometry(resized || was_immersive || was_poster || was_aam || was_vinyl || was_sticker || was_lcd);
	player_deck_show_info(song_info_obj, layout_alt_now);
	if (bp_is_tempotec_v1()) {
		lv_obj_set_style_pad_top(player_menu, layout_alt_now ? COMPACT_WAVE_DECK_PAD_TOP : COMPACT_DECK_PAD_TOP, 0);
		lv_obj_set_style_pad_bottom(player_menu, player_deck_bottom_padding(layout_alt_now), 0);
		lv_obj_set_style_pad_gap(player_menu, layout_alt_now ? COMPACT_WAVE_DECK_GAP : COMPACT_DECK_GAP, 0);
	}

	if (layout_alt_now) {
		// A pill each, and not one pill with two lines in it: the title and the
		// album's artist are two different things, a single box around both
		// pads the shorter one out to the length of the longer, and each has to
		// be able to scroll on its own.
		//
		// Both pills reserve space beside the disc: its upper edge can reach
		// the title with larger fonts, and without an artist the title drops
		// into the bottom row. Long labels continue to scroll in their boxes.
		int text_room = waveform_pill_text_room(cover_art_w, alt_pad, alt_fav_size, alt_pill_pad_h,
												 bp_pick(4, 12));
		if (song_title_label) {
			lv_obj_set_parent(song_title_label, alt_title_pill);
			lv_obj_set_width(song_title_label, LV_SIZE_CONTENT);
			lv_obj_set_style_max_width(song_title_label, text_room, 0);
		}
		if (song_artist_label) {
			lv_obj_set_parent(song_artist_label, alt_artist_pill);
			lv_obj_set_width(song_artist_label, LV_SIZE_CONTENT);
			lv_obj_set_style_max_width(song_artist_label, text_room, 0);
		}

		if (fav_btn_obj && alt_fav_circle) {
			lv_obj_set_parent(fav_btn_obj, alt_fav_circle);
			lv_obj_center(fav_btn_obj);
		}
		if (format_label) {
			lv_obj_set_hidden(format_label, true); // the sleeve is not the place for a bitrate
		}
		if (song_side_obj) {
			lv_obj_set_hidden(song_side_obj, true);
		}
		lv_obj_set_hidden(song_text_obj, true); // empty now, and it would still take a row

		lv_obj_set_hidden(alt_text_col, false);
		lv_obj_set_hidden(alt_fav_circle, false);
		// Over the sleeve and not under it: both were built before the picture
		// so that the picture would not have to be rebuilt around them.
		lv_obj_move_foreground(alt_text_col);
		lv_obj_move_foreground(alt_fav_circle);
		if (wave_canvas) {
			lv_obj_set_hidden(wave_box, false);
			lv_obj_move_to_index(wave_box, lv_obj_get_index(progress_slider));
			slider_over_waveform(true);
		}
	} else {
		if (song_title_label) {
			lv_obj_set_parent(song_title_label, song_text_obj);
			lv_obj_move_to_index(song_title_label, 0);
			lv_obj_set_width(song_title_label, lv_pct(100));
			lv_obj_set_style_max_width(song_title_label, LV_COORD_MAX, 0);
		}
		if (song_artist_label) {
			lv_obj_set_parent(song_artist_label, song_text_obj);
			lv_obj_move_to_index(song_artist_label, 1);
			lv_obj_set_width(song_artist_label, lv_pct(100));
			lv_obj_set_style_max_width(song_artist_label, LV_COORD_MAX, 0);
		}
		lv_obj_set_hidden(song_text_obj, false);

		if (fav_btn_obj && song_side_obj) {
			lv_obj_set_parent(fav_btn_obj, song_side_obj);
			lv_obj_move_to_index(fav_btn_obj, 0);
		}
		if (format_label) {
			lv_obj_set_hidden(format_label, false);
		}
		if (song_side_obj) {
			lv_obj_set_hidden(song_side_obj, false);
		}

		lv_obj_set_hidden(alt_text_col, true);
		lv_obj_set_hidden(alt_fav_circle, true);
		if (layout_wave_now && wave_canvas) {
			lv_obj_set_hidden(wave_box, false);
			lv_obj_move_to_index(wave_box, lv_obj_get_index(progress_slider));
			slider_over_waveform(true);
		} else {
			slider_over_waveform(false);
			if (wave_box) {
				lv_obj_set_hidden(wave_box, true);
			}
		}
	}

	if (layout_aam_now) {
		aam_put(); // which places the words' page with it
		// The page's own ground behind the header row: the same screen-sized
		// blur the standard arrangement stands the sleeve on, with the sleeve
		// covering all but the two rows this arrangement leaves around it.
		full_backdrop_apply();
	} else if (layout_lcd_now) {
		lcd_put(); // which places the words' page with it
	} else if (layout_immersive_now) {
		immersive_put(); // which places the words' page with it
	} else if (layout_studio_now) {
		studio_put(); // likewise, through studio_place()
	} else {
		if (layout_poster_now) {
			poster_put(); // which places the words' page with it
		}
		if (layout_vinyl_now) vinyl_put();
		if (layout_sticker_now) sticker_put();
		lyrics_layout();
		// studio_take_back() took the V1's blur down with Studio's, and Poster
		// wants it down as well: its deck is opaque ground and the sleeve
		// covers everything above it. What is on hand is settled by the reload
		// a change of arrangement triggers; until it lands, the deck's own
		// opacity hides the blur behind it.
		full_backdrop_apply();
	}
	apply_art_shape();
	align_title_with_star(); // the title may have just left its row, or come back to it

	placeholder_place();
	paint_alt_tint();
	update_fav_button(); // the marker's shape and size follow the arrangement

	// Album Art Max keeps the shell's status bar, and the chevron belongs under
	// it rather than in it; every other arrangement hides the bar so artwork
	// can reach the top edge, unless the user asked for it above the player.
	// The words follow the same setting, so the overlay changes nothing here.
	// Only while the sheet is actually up: the setting can be changed from a
	// page the player is not on.
	if (sheet_open) {
		topbar_set_hidden(!(layout_aam_now || layout_lcd_now || player_status_bar));
		player_status_background_apply();
		player_status_color_apply();
		back_btn_player_top_inset(layout_aam_now ? aam_chevron_inset() : player_content_top());
		// And its stroke, not its button: the glyph is drawn with a third of its
		// canvas empty on either side, so a chevron whose *button* starts where
		// the star's does sits visibly further in. AAM_HEAD_END_PAD is the air
		// the star's own stroke keeps from the edge, and the way back mirrors it.
		back_btn_player_ink_inset(layout_aam_now ? AAM_HEAD_END_PAD : 0);
		back_btn_player_mode(true);
		// The LCD page has no corner for the chevron -- it would sit on the
		// sleeve of a readout drawn to its own margins -- so there it is not
		// drawn at all. The sheet is still dragged shut from anywhere.
		back_btn_player_chevron_hidden(layout_lcd_now);
		if (lyrics_progress > 0) { lyrics_overlay_geometry(); lyrics_header_sync(lyrics_progress == LYRICS_FULL); }
	}
}

// Decides which arrangement the thing now playing gets, and moves the pieces
// only if the answer changed.
//
// Called from every now-playing refresh and from the live-mode watch in the
// poll, which is what makes the arrangement follow the source instead of being
// settled once at startup. It has to run on the way out of a stream as well as
// on the way in, or the ordinary progress bar is left behind on top of the
// waveform: the bar's parent, size and transparency are decided here and
// nowhere else.
static void update_layout(const device_state_t *state) {
	// Studio and Immersive only want a picture and a name, and take whatever
	// is playing: a file, a cached Qobuz or Tidal track, a podcast, a book, a
	// station.
	bool local = playing_local_file(state);
	bool lyrics = lyrics_wanted && local;
	bool studio = layout_choice == PLAYER_LAYOUT_STUDIO;
	bool immersive = layout_choice == PLAYER_LAYOUT_IMMERSIVE;
	bool poster = layout_choice == PLAYER_LAYOUT_POSTER;
	bool vinyl = layout_choice == PLAYER_LAYOUT_VINYL && bp_is_tempotec_v1();
	bool sticker = layout_choice == PLAYER_LAYOUT_STICKER && bp_is_tempotec_v1();
	// Album Art Max is measured for the 240x320 panel, and every number in it
	// is one of that panel's. On the wide boards the choice is remembered but
	// the page keeps the standard arrangement -- the same way Waveform falls
	// back for a source with no file to draw.
	bool aam = layout_choice == PLAYER_LAYOUT_ALBUM_ART_MAX && bp_is_tempotec_v1();
	// LCD is measured for the same panel and offered on it alone.
	bool lcd = layout_choice == PLAYER_LAYOUT_LCD && bp_is_tempotec_v1();
	bool wave = layout_choice == PLAYER_LAYOUT_ALTERNATIVE && local;
	bool alt = wave;
	bool alt_changed = alt != layout_alt_now;

	if (studio == layout_studio_now && immersive == layout_immersive_now && poster == layout_poster_now &&
		aam == layout_aam_now && vinyl == layout_vinyl_now && sticker == layout_sticker_now &&
		lcd == layout_lcd_now &&
		alt == layout_alt_now && wave == layout_wave_now &&
		lyrics == lyrics_allowed && alt_title_pill) {
		return;
	}
	layout_studio_now = studio;
	layout_immersive_now = immersive;
	layout_poster_now = poster;
	layout_aam_now = aam;
	layout_vinyl_now = vinyl;
	layout_sticker_now = sticker;
	layout_lcd_now = lcd;
	layout_alt_now = alt;
	layout_wave_now = wave;
	lyrics_allowed = addons_enabled("lyrics") && lyrics;
	// Up only with words for this very file; while they are still being read,
	// as they were, so a track change does not take the page down and up again.
	bool same_file = strcmp(state->current_file, lyrics_path) == 0;
	if (!lyrics) {
		lyrics_now = false;
	} else if (same_file && lyrics_loaded) {
		lyrics_now = lyrics_cur.count > 0;
	}
	apply_layout();
	lyrics_request(state);

	// The blurred copy is made at the shape of whatever shows it, and the
	// sleeve at the size the arrangement draws it, so moving in or out of
	// Studio, Immersive, Poster or Album Art Max means the ones on hand are the
	// wrong shape and the picture is asked for again. Only on a change of
	// arrangement, which is a setting the user has just touched.
	if ((studio != backdrop_is_studio || immersive != cover_shape_immersive || poster != cover_shape_poster ||
		aam != cover_shape_aam || vinyl != cover_shape_vinyl || sticker != cover_shape_sticker ||
		lcd != cover_shape_lcd || alt_changed) &&
		cover_shown_path[0]) {
		reload_cover(cover_shown_path);
	}
}

// ---------------------------------------------------------------------------
// the shape of the track
// ---------------------------------------------------------------------------

// Paints the bars into the canvas buffer by hand.
//
// RGB565A8, and written directly rather than through the drawing pipeline: the
// gaps between the bars have to let the blurred sleeve through, an RGB565
// canvas would lay an opaque rectangle over it, and one LVGL object per bar is
// one more thing to lay out on every track change.
//
// The buffer is the colour plane followed by the alpha plane, which is what
// LVGL means by RGB565A8.
//
// Each bar is a capsule rather than a rectangle: `cap` is how far the drawn
// column is pulled in at that horizontal offset, from the circle of diameter
// `solid` that rounds the ends. A silent stretch is then a row of dots rather
// than a row of ticks, which is the shape this player's buttons and pills are
// already drawn in.
// The bars all start at the same place and are all the same width, and two
// callers besides the painter need to know where: one to work out how far along
// the playhead is in pixels, the other to compare that with what is on screen.
static void wave_geometry(int *bar_w, int *left) {
	int w = wave_w;
	int b = w / WAVEFORM_BARS;
	if (b < 1) {
		b = 1;
	}
	*bar_w = b;
	*left = (w - b * WAVEFORM_BARS) / 2;
}

// How far along the strip the playhead is, in pixels of the canvas.
//
// Pixels and not columns: a column is a forty-eighth of the track, so a column
// boundary stands still for several seconds and then jumps. In pixels the
// playhead moves by one every half second or so, and the bar it is inside is
// lit up to the playhead rather than all at once.
//
// Along the same stretch as the bar laid over it (see view_start), so a finger
// on the strip lands where the lit part says it will.
static int wave_played_px(double position) {
	int bar_w, left;
	wave_geometry(&bar_w, &left);
	double fraction = view_length > 0.1 ? view_value(position) / 1000.0 : 0.0;
	return left + (int)(fraction * bar_w * WAVEFORM_BARS);
}

static void wave_paint(int played_px) {
	if (!wave_buf || !wave_canvas) {
		return;
	}

	// The buffer's own width, and never the object's: an object that has not
	// been laid out yet answers with something else, and painting to that
	// number writes past the end of the buffer.
	int w = wave_w;
	int h = wave_h;
	if (w <= 0) {
		return;
	}

	uint16_t *colour = (uint16_t *)wave_buf;
	uint8_t *alpha = wave_buf + (size_t)w * h * 2;
	memset(alpha, 0, (size_t)w * h);

	// The arrangement's own colour normally -- on a monochrome palette that
	// is the deck's, not the sleeve's -- and the switch's where that is on, so
	// the bars and the rest of the transport never disagree about it.
	lv_color_t tint = cover_tint && album_tone ? cover_mark() : alt_mark();
	uint16_t packed = (uint16_t)(((tint.red & 0xF8) << 8) | ((tint.green & 0xFC) << 3) | (tint.blue >> 3));

	int bar_w, left;
	wave_geometry(&bar_w, &left);
	int solid = bar_w - WAVE_BAR_GAP;
	if (solid < 1) {
		solid = 1;
	}
	int middle = h / 2;

	// The tallest a bar may be drawn, with the cap and a pixel of air left over
	// so that a loud passage does not end flat against the top edge -- which is
	// exactly what reads as clipped audio.
	int reach = h / 2 - 1 - solid / 2;
	if (reach < WAVE_MIN_BAR) {
		reach = WAVE_MIN_BAR;
	}

	for (int i = 0; i < WAVEFORM_BARS; i++) {
		int value = wave_have ? wave_bars[i] : 0;
		int half = value * reach / 255;
		if (half < WAVE_MIN_BAR) {
			half = WAVE_MIN_BAR;
		}
		int x0 = left + i * bar_w;
		for (int dx = 0; dx < solid; dx++) {
			int x = x0 + dx;
			if (x < 0 || x >= w) {
				continue;
			}
			// Decided per column of pixels rather than per bar, which is what
			// lets the playhead stand in the middle of a bar.
			uint8_t opa = x < played_px ? WAVE_PAST_OPA : WAVE_TODO_OPA;
			// Doubled coordinates, so that an even-width bar can have its
			// centre between two pixels without any rounding.
			int d2 = 2 * dx - (solid - 1);
			int cap = (solid - (int)utils_isqrt32((uint32_t)(solid * solid - d2 * d2))) / 2;

			for (int y = middle - half + cap; y <= middle + half - cap; y++) {
				if (y < 0 || y >= h) {
					continue;
				}
				size_t at = (size_t)y * w + x;
				colour[at] = packed;
				alpha[at] = opa;
			}
		}
	}

	lv_obj_invalidate(wave_canvas);
}

// Moves the played part of the shape to `seconds`, if that has moved it at all.
//
// The guard is what keeps this cheap enough to call at fifteen frames a second:
// repainting is eighty kilobytes of buffer and an invalidate, and on a track of
// any length the answer changes about twice a second.
static void wave_preview(double seconds) {
	if (!layout_wave_now || !wave_canvas || view_length <= 0.1) {
		return;
	}
	int px = wave_played_px(seconds);
	if (px == wave_drawn) {
		return;
	}
	wave_drawn = px;
	wave_paint(px);
}

// Asks for this track's shape and repaints when either the shape or the
// playhead has moved. Called from the progress poll, so it runs twice a second
// while something is playing and once every two seconds otherwise.
static void wave_refresh(const char *path, double position) {
	if (!layout_wave_now || !wave_canvas) {
		return;
	}

	bool had = wave_have;
	if (path && path[0]) {
		wave_have = waveform_get(path, wave_bars);
	} else {
		wave_have = false;
	}

	int px = wave_played_px(position);
	uint32_t tone = album_tone;
	if (px == wave_drawn && wave_have == had && tone == wave_drawn_tone) {
		return;
	}
	wave_drawn = px;
	wave_drawn_tone = tone;
	wave_paint(px);
}

// The size the sleeve is asked for in the arrangement in force (see
// reload_cover()).
static void cover_request_size(int *w, int *h) {
	*w = layout_studio_now ? studio_cover_geometry(NULL) : cover_art_w;
	*h = layout_studio_now ? *w : cover_art_h;
	if (layout_lcd_now) {
		// The sleeve is its own 88 px square; its hairline is drawn inside
		// the box, not at the picture's cost.
		return;
	}
	if (layout_vinyl_now || layout_sticker_now) {
		int border = layout_sticker_now ? STICKER_ART_BORDER : VINYL_ART_BORDER;
		*w -= 2 * border;
		*h -= 2 * border;
		if (*w < 1) *w = 1;
		if (*h < 1) *h = 1;
	}
}

// The next track's cover, made and kept in the cache while this one plays, so
// that skipping to it, or reaching it, finds it ready instead of decoding it
// then. Only with the screen on: with it off nobody sees the cover arrive, and
// the decode would be battery spent on a guess.
static void prefetch_next_cover(void) {
	if (!power_screen_is_on() || live_mode) {
		return;
	}
	char next[512];
	if (!playlist_peek_auto(next, sizeof(next)) || strcmp(next, cover_shown_path) == 0) {
		return;
	}
	int w, h;
	cover_request_size(&w, &h);
	coverloader_prefetch_player(next, w, h);
}

// Throws away what is on screen and asks for the artwork of `filepath`. The
// half of refresh_cover() that runs once it is known that the picture really is
// changing.
static void reload_cover(const char *filepath) {
	if (cover_release_cb) {
		cover_release_cb();
	}

	// Detach the old pixels before freeing them, so nothing can draw from a
	// buffer that's already gone. The placeholder covers the gap while the
	// worker decodes.
	lv_image_set_src(cover_img, NULL);
	lv_obj_set_style_bg_image_src(player_menu, NULL, 0);
	// The blur of the picture going away goes with it, from behind the words
	// too: until the new one is made they are on a plain dark page.
	lyrics_bg_forget();
	if (studio_bg && lv_image_get_src(studio_bg) == &current_backdrop.dsc) {
		lv_image_set_src(studio_bg, NULL); // Studio's, or the V1's, points at the backdrop freed below
	}
	topbar_set_player_frost(NULL); // detach the borrowed image before freeing it
	cover_free(&current_cover);
	cover_free(&current_backdrop);
	player_status_color_apply();
	full_backdrop_apply(); // nothing to show behind the V1's page until the next one lands
	immersive_blur_apply(); // and nothing for the frost to be made of, likewise

	cover_show(false);
	// Studio holds pointers to both of those, so it is told in the same breath:
	// its sleeve and its background come down and the empty square goes up for
	// as long as the decode takes.
	if (layout_studio_now) {
		studio_refresh_cover();
	}

	// Backdrop gone: the chrome goes back to following the theme.
	set_over_cover(false);
	// The sleeve's colour is not dropped here when another picture has been
	// asked for. It used to be, and for the whole of the decode the page was
	// then painted as if there were no sleeve at all -- the theme's colours,
	// the accent included -- until the new picture landed and its colour took
	// over: a flash of a colour belonging to neither record, between the old
	// sleeve's and the new one's. So the old colour stands until the picture
	// it describes is replaced, which is what the cover itself already does
	// while refresh_cover() is asking whether the next track's artwork is the
	// one on screen. A track with nothing coming loses it at once, here or --
	// where that is only known once the worker answers -- in
	// apply_cover_result().
	if (!filepath || !filepath[0]) {
		album_tone = 0;
	}
	paint_alt_tint();

	lv_obj_invalidate(cover_panel);
	lv_obj_invalidate(player_menu);

	if (filepath && filepath[0]) {
		backdrop_is_studio = layout_studio_now;
		backdrop_is_band = layout_immersive_now;
		backdrop_is_full = backdrop_fills_screen() && !backdrop_is_band;
		cover_shape_immersive = layout_immersive_now;
		cover_shape_poster = layout_poster_now;
		cover_shape_aam = layout_aam_now;
		cover_shape_vinyl = layout_vinyl_now;
		cover_shape_sticker = layout_sticker_now;
		cover_shape_lcd = layout_lcd_now;
		// The reflected band is cut from the foot of the visible crop.
		// Full-screen backgrounds in other layouts remain upright.
		cover_set_backdrop_upright(backdrop_is_full || backdrop_is_band);
		cover_set_backdrop_from_bottom(backdrop_is_band);

		// The sleeve is asked for at the size the arrangement in force will
		// draw it. A picture that does not match its widget is resampled by
		// LVGL on every frame it is drawn, and every frame is what a sheet
		// being dragged, or the control centre coming up over it, means: in
		// Studio the picture is decoded at the width of the screen and shown
		// at two thirds of it, and that resampling is the interface's core
		// being spent again and again on an answer that never changes. In
		// Immersive the box is the space above the deck, so the picture comes
		// back cropped to fill it and is drawn at one pixel to one -- and the
		// band behind the deck is asked for taller than the deck itself, to
		// reach over the sleeve's foot (see immersive_frost_height()). In
		// Poster the box is the square
		// of the screen's width -- poster_put() has already put the frame at
		// that size -- so the whole picture comes back and is drawn at one
		// pixel to one, held at the top of the panel.
		int cover_w, cover_h;
		cover_request_size(&cover_w, &cover_h);
		coverloader_request_player(filepath, cover_w, cover_h, backdrop_w,
								   backdrop_is_full ? backdrop_studio_h
											   : backdrop_is_band ? immersive_frost_height()
															  : backdrop_h);
		cover_request_outstanding = true;

		// The collector rides on the progress timer too; make sure it is
		// ticking even when nothing is playing (paused player, theme change).
		lv_timer_resume(progress_slider_timer);
		cover_poll_start();
	} else {
		cover_request_outstanding = false;
	}
}

// A track change.
//
// The next track of a record carries the record's cover, and so does the next
// file in a folder that keeps its picture beside the music. Decoding it again
// is a second of this processor's time for a picture that does not change, and
// the cover blinking out to the placeholder and back is the part the user sees.
//
// So nothing is thrown away yet: the loader is asked what the new track's
// artwork is -- which it answers by reading the picture, not by decoding it --
// and only an answer that differs from what is on screen costs anything. When
// it does differ the old cover stays up for the one poll that takes, which
// still reads better than a placeholder in the gap.
static void refresh_cover(const char *filepath) {
	if (!cover_img)
		return;

	snprintf(cover_shown_path, sizeof(cover_shown_path), "%s", filepath ? filepath : "");

	if (cover_shown_id != 0 && current_cover.pixels && filepath && filepath[0]) {
		cover_id_state = COVER_ID_NEW_TRACK;
		coverloader_request_player_id(filepath);
		lv_timer_resume(progress_slider_timer);
		cover_poll_start();
		return;
	}

	cover_id_state = COVER_ID_IDLE;
	cover_incoming_id = 0;
	reload_cover(filepath);
}

// The answer to whichever question was asked, picked up on the progress poll.
static void apply_cover_id_result(void) {
	if (cover_id_state == COVER_ID_IDLE) {
		return;
	}
	uint64_t id = 0;
	bool finished = false;
	coverloader_take_player_id(&id, &finished);
	if (!finished) {
		return;
	}

	if (cover_id_state == COVER_ID_MEASURE) {
		cover_id_state = COVER_ID_IDLE;
		cover_shown_id = id;
		return;
	}

	cover_id_state = COVER_ID_IDLE;

	// The same picture: the cover, the backdrop, the sleeve colour and the
	// chrome all stay exactly as they are. This is the whole point.
	if (id != 0 && id == cover_shown_id) {
		prefetch_next_cover();
		return;
	}

	// Different, and its id is already known: the decode does not have to be
	// asked what it produced.
	cover_incoming_id = id;
	reload_cover(cover_shown_path);
}

// Picks up the worker's finished artwork, if any. Runs on the UI thread from
// the progress timer, so touching widgets here is allowed.
static void apply_cover_result(void) {
	if (!cover_request_outstanding) {
		return;
	}

	cover_image_t new_cover, new_backdrop;
	bool finished = false;
	bool has_cover = coverloader_take_player(&new_cover, &new_backdrop, &finished);

	if (!finished) {
		return; // still decoding; the placeholder stays up
	}
	cover_request_outstanding = false;

	if (has_cover) {
		// What is now on screen, so the next track can be asked whether its
		// artwork is this same picture. Usually known already; when it is not
		// -- the first cover after the player opens, a station's icon -- the
		// loader is asked, because working the id out reads the file and this
		// is the interface thread.
		cover_shown_id = cover_incoming_id;
		if (cover_shown_id == 0 && cover_shown_path[0]) {
			cover_id_state = COVER_ID_MEASURE;
			coverloader_request_player_id(cover_shown_path);
			cover_poll_start();
		}

		current_cover = new_cover;
		current_cover.dsc.data = current_cover.pixels; // struct moved, buffer didn't

		lv_image_set_src(cover_img, &current_cover.dsc);
		lv_obj_set_size(cover_img, current_cover.dsc.header.w, current_cover.dsc.header.h);
		lv_obj_center(cover_img);

		cover_show(true);

		if (new_backdrop.pixels) {
			current_backdrop = new_backdrop;
			current_backdrop.dsc.data = current_backdrop.pixels;
			player_status_background_apply();
			if (backdrop_is_band) {
				// Immersive's reflected band stands below the picture,
				// at the foot of the screen under the deck.
				immersive_blur_apply();
			} else if (backdrop_full) {
				// The screen-sized copy goes behind the whole page; the deck
				// is clear and shows it through (full_backdrop_apply).
				full_backdrop_apply();
			} else {
				lv_obj_set_style_bg_image_src(player_menu, &current_backdrop.dsc, 0);
			}
		}

		// The sleeve's own colour first, and only then the chrome: what
		// set_over_cover() paints is then painted in it straight away, with no
		// repaint after it between the picture landing and the controls
		// taking its colour.
		album_tone = cover_dominant_tone(&current_cover);
		player_status_color_apply();

		// The dark backdrop is up: light chrome, in both themes.
		set_over_cover(true);
		paint_alt_tint();

		// The words' background, ready before they are pulled in.
		lyrics_bg_prepare();

		lv_obj_invalidate(cover_panel);
		lv_obj_invalidate(player_menu);
	}
	if (!has_cover) {
		cover_shown_id = 0; // nothing to compare the next track against
		lyrics_bg_forget(); // no picture, nothing to blur
		// And the previous sleeve's colour goes with it: reload_cover() held
		// it over the decode so the controls never sat in the theme's accent
		// in between, and this -- no artwork after all -- is where the track
		// it belonged to stops standing for the page.
		if (album_tone) {
			album_tone = 0;
			paint_alt_tint();
		}
	}
	if (lyrics_progress > 0) {
		lyrics_look(true); // Studio's backdrop has arrived, or there is none
	}
	cover_incoming_id = 0;

	// Studio draws both of these itself -- the sleeve smaller and the blurred
	// copy across the whole screen -- so it is told here, where they land,
	// rather than asked on a timer.
	if (layout_studio_now) {
		studio_refresh_cover();
	}
	// No artwork: the placeholder is already showing.

	// The glass background follows the sleeve that just landed (or goes back to
	// the wallpaper when there is none), whether or not the player is up.
	glass_artwork_rebuild();

	prefetch_next_cover();
}

// Collects whatever the loader has answered, quickly, for as long as anything
// is outstanding; then the timer stops until the next question.
static void cover_poll_cb(lv_timer_t *timer) {
	apply_cover_id_result();
	apply_cover_result();
	if (!cover_request_outstanding && cover_id_state == COVER_ID_IDLE) {
		lv_timer_pause(timer);
	}
}

static void cover_poll_start(void) {
	if (!cover_poll_timer) {
		cover_poll_timer = lv_timer_create(cover_poll_cb, COVER_POLL_MS, NULL);
	}
	lv_timer_resume(cover_poll_timer);
}

// The artwork the player has already decoded for the loaded track, lent to
// anything else that wants to draw it (the screensaver). NULL while a track
// has no cover or its decode is still in flight -- never a stale pointer:
// refresh_cover() zeroes both before the buffers are freed.
const lv_image_dsc_t *player_cover_image(void) { return current_cover.pixels ? &current_cover.dsc : NULL; }

const lv_image_dsc_t *player_backdrop_image(void) {
	return current_backdrop.pixels ? &current_backdrop.dsc : NULL;
}

// Only while there are pixels to go with it. cover_shown_path moves to the next
// track before the loader has said whether that track's picture is the same
// one (see refresh_cover); in that gap it already names the track whose
// artwork is about to be up, which is the picture a caller asking now wants.
const char *player_cover_path(void) {
	return current_cover.pixels && cover_shown_path[0] ? cover_shown_path : NULL;
}

static void update_repeat_button(void);

// Keep the player footer edge-free. Its border is already zeroed by the deck,
// but its default focus outline or shadow can still show as a grey one-pixel
// seam along the bottom in Amber on Black.
static void player_clear_footer_edge(void) {
	if (player_menu) {
		lv_obj_set_style_border_width(player_menu, 0, 0);
		lv_obj_set_style_border_opa(player_menu, LV_OPA_TRANSP, 0);
		lv_obj_set_style_outline_width(player_menu, 0, 0);
		lv_obj_set_style_outline_opa(player_menu, LV_OPA_TRANSP, 0);
		lv_obj_set_style_shadow_width(player_menu, 0, 0);
		lv_obj_remove_local_style_prop(player_menu, LV_STYLE_BG_GRAD_DIR, 0);
		lv_obj_remove_local_style_prop(player_menu, LV_STYLE_BG_GRAD_COLOR, 0);
	}
	// The deck and the sleeve box must not wear the Liquid Glass specular rim
	// or gradient: the player keeps its own look, never the menu's glass edge.
	if (cover_panel) {
		lv_obj_set_style_outline_width(cover_panel, 0, 0);
		lv_obj_set_style_outline_opa(cover_panel, LV_OPA_TRANSP, 0);
		lv_obj_set_style_border_width(cover_panel, 0, 0);
		lv_obj_set_style_shadow_width(cover_panel, 0, 0);
	}
}

// Liquid Glass makes the shared screen style transparent so menus read as
// glass over the wallpaper. The Now Playing deck must NOT be see-through (it
// is a sheet over the live page), so keep its ground opaque exactly as the
// default theme's is. This only restores opacity -- it changes no layout,
// colour scheme or artwork treatment; the player is otherwise untouched.
static void player_glass_ground_apply(void) {
	if (!player_screen) {
		return;
	}
	if (theme_is_liquid_glass()) {
		lv_obj_set_style_bg_opa(player_screen, LV_OPA_COVER, 0);
		lv_obj_set_style_bg_color(player_screen, theme()->screen_bg, 0);
	} else {
		lv_obj_remove_local_style_prop(player_screen, LV_STYLE_BG_OPA, 0);
		lv_obj_remove_local_style_prop(player_screen, LV_STYLE_BG_COLOR, 0);
	}
}

// Repaints the bits that are coloured by hand, and rebuilds the blurred
// artwork behind the controls -- it is dimmed towards the page background, so
// it has to be regenerated when that background changes.
static void player_refresh_theme(void) {
	if (!cover_panel)
		return;

	player_glass_ground_apply();

	// The blurred-artwork background follows the option and the theme, not the
	// dim slider: rebuild only when one of those two has actually moved, so a
	// dim drag never costs a blur.
	int ga_mode = glassbg_artwork_enabled() ? 1 : 0;
	int ga_glass = theme_is_liquid_glass() ? 1 : 0;
	if (ga_mode != glass_artwork_last_mode || ga_glass != glass_artwork_last_glass) {
		glass_artwork_last_mode = ga_mode;
		glass_artwork_last_glass = ga_glass;
		glass_artwork_rebuild();
	}
	bool mono = theme_is_monochrome();
	// Liquid Glass leaves the player's own layout alone: strip the menu's glass
	// rim/gradient from the deck so no white edge lines appear over the artwork.
	if (mono || theme_is_liquid_glass()) {
		player_clear_footer_edge();
	}
	lv_color_t progress_rest = lv_color_make(255, 255, 255);
	if (mono) {
		progress_rest = theme_player_chrome_color(THEME_PLAYER_CHROME_PROGRESS_REST);
	}

	if (studio_box) {
		lv_obj_set_style_bg_color(studio_box, theme()->screen_bg, 0);
	}

	lv_obj_set_style_bg_color(cover_panel, theme()->cover_bg, 0);
	if (cover_art_group && backdrop_full) {
		lv_obj_set_style_bg_color(cover_art_group, theme()->cover_bg, 0);
	}
	poster_fade_paint(); // the deck's ground may have moved with the palette
	if (layout_vinyl_now) vinyl_paint();
	if (layout_sticker_now) sticker_paint();
	lv_obj_set_style_image_recolor(cover_placeholder_icon, theme()->text_secondary, 0);
	// The backdrop over a loaded cover is always the dark treatment -- same
	// look in both themes; only the no-cover panel follows the theme.
	cover_set_backdrop_light(false);
	// LCD draws no track under its dots: the slider's own parts stay as the
	// arrangement's lcd_put() left them, transparent.
	if (!layout_lcd_now) {
		lv_obj_set_style_bg_color(progress_slider, progress_rest, LV_PART_MAIN);
		if (!layout_wave_now) {
			lv_obj_set_style_bg_opa(progress_slider, mono ? LV_OPA_COVER : LV_OPA_30, LV_PART_MAIN);
		}
	}
	paint_progress_tint(); // the theme's colour, or the sleeve's while the tint is on
	// Album Art Max's band is not the deck's bar: it keeps its own shape and
	// its dark wash over the photograph, and the two lines above have just
	// given it the standard one back.
	if (layout_aam_now) {
		aam_slider_style(true);
	}
	set_over_cover(chrome_over_cover); // recolours the player chrome for the new palette
	lcd_paint(); // after it: the readout's own ink, on the theme now in force
	update_fav_button();
	paint_overflow_tint(); // the muted menu grey, or the sleeve's with the tint on
	update_repeat_button();
	update_speed_button();

	device_state_t state;
	device_state_get(&state);
	refresh_cover(state.current_file);
	// The same picture keeps its backdrop as it was, so whether the theme
	// wants the V1's blur behind the page at all is asked again here.
	full_backdrop_apply();
	player_status_background_apply();
	if (lyrics_pane) {
		lyrics_look(lyrics_progress > 0); // the words in the new theme's colours
	}
}

static void update_qobuz_badge(void);

static bool podcast_current_feed(long long *id_out, podcast_feed_t *feed_out);

// Refreshes the now-playing info (title + artist) from the current
// device state and resets the per-track length cache. Used both when the user
// picks a file and when playback auto-advances to a new track.
static void refresh_now_playing(void) {
	current_total_length = 0; // unknown until the playback thread reports it

	// The library lists carry an accent mark on the playing track (and on the
	// album and artist it belongs to). This is the one place every track
	// change goes through, so it is where they are told.
	medialist_notify_now_playing();
	browser_notify_now_playing();
	trackmenu_notify_now_playing();

	// Wind the progress display back to the start straight away, so the bar
	// never sits at the previous track's position while the new one loads.
	lv_slider_set_value(progress_slider, 0, LV_ANIM_OFF);
	set_progress_label(0, 0);

	device_state_t state;
	device_state_get(&state);

	apply_live_mode(state.live);
	apply_connecting();
	// Before anything is drawn: which arrangement this source gets decides
	// where the title goes and what colour everything is.
	update_layout(&state);
	// Decided from the path every time, as for books: a flag raised at start
	// would have to be cleared on every route by which the track can change,
	// and the first one forgotten leaves the player dressed as a podcast over
	// a song.
	apply_audiobook_mode(!state.live && audiobook_is_playing(),
						 !state.live && podcastcache_is_episode(state.current_file));
	if (state.live) {
		// The station on top, what it says is on air underneath -- the same
		// two lines as a track, carrying the two things a radio knows.
		char shown[sizeof(state.metadata.title) + sizeof(EXPLICIT_MARK)];
		explicit_decorate(shown, sizeof(shown), state.metadata.title, state.metadata.is_explicit);
		scrolltext_set(song_title_label, shown);
		scrolltext_set(song_artist_label, state.metadata.artist);
		sticker_album_sync(&state);
		lcd_album_sync(&state);
		lcd_next_sync();
		lyrics_head_sync();
		alt_pills_sync();

		update_fav_button();
		update_format_label(&state);

		// The artwork is the station's own icon, downloaded when it started.
		// An empty path simply leaves the radio placeholder up.
		refresh_cover(state.live_cover);
		return;
	}

	const char *file = state.current_file;
	const char *slash = strrchr(file, '/');
	const char *base_title = state.metadata.title[0] ? state.metadata.title : (slash ? slash + 1 : file);
	char shown[sizeof(state.metadata.title) + sizeof(EXPLICIT_MARK)];
	explicit_decorate(shown, sizeof(shown), base_title, state.metadata.is_explicit);
	scrolltext_set(song_title_label, shown);
	aam_strip_fit(); // the strip shares its row by what the two names now say

	// Whose name goes under the title: a podcast episode names its show's
	// author and its show, not the artist tag -- which holds only the show,
	// because that is what the queue, the lists and the sleep timer want
	// there. The author lives in the sidecar alone, so it is read from there;
	// an episode copied to the card by hand has no sidecar and keeps the tag.
	char podcast_artist[256] = "";
	if (!state.live && podcastcache_is_episode(state.current_file)) {
		podcast_feed_t feed;
		if (podcast_current_feed(NULL, &feed)) {
			if (feed.author[0] && feed.title[0] && strcmp(feed.author, feed.title) != 0) {
				snprintf(podcast_artist, sizeof(podcast_artist), "%.120s - %.128s", feed.author, feed.title);
			} else if (feed.author[0]) {
				snprintf(podcast_artist, sizeof(podcast_artist), "%s", feed.author);
			} else if (feed.title[0]) {
				snprintf(podcast_artist, sizeof(podcast_artist), "%s", feed.title);
			}
		}
		if (!podcast_artist[0]) {
			char author[128] = "";
			char feed_title[128] = "";
			podcastcache_tag(state.current_file, "feed_author", author, sizeof(author));
			podcastcache_tag(state.current_file, "artist", feed_title, sizeof(feed_title));
			if (author[0] && feed_title[0] && strcmp(author, feed_title) != 0) {
				snprintf(podcast_artist, sizeof(podcast_artist), "%.120s - %.120s", author, feed_title);
			} else if (author[0]) {
				snprintf(podcast_artist, sizeof(podcast_artist), "%s", author);
			} else if (feed_title[0]) {
				snprintf(podcast_artist, sizeof(podcast_artist), "%s", feed_title);
			}
		}
	}
	const char *artist = podcast_artist[0] ? podcast_artist : metadata_shown_artist(&state.metadata);
	scrolltext_set(song_artist_label, artist);
	sticker_album_sync(&state);
	lcd_album_sync(&state);
	lcd_next_sync();
	lyrics_head_sync();
	alt_pills_sync();

	update_fav_button();
	update_format_label(&state);
	update_qobuz_badge();

	lyrics_request(&state);

	refresh_cover(file);
}

// The parts of the now-playing display a live stream changes while it runs:
// the station name (the stream's own name arrives with the connection), what
// is on air (an ICY title, every few minutes), the bitrate, and the artwork
// once the icon has been downloaded. Deliberately not a full
// refresh_now_playing(): that throws the decoded cover away and asks for it
// again, which for a station whose icon has not changed is work for nothing.
static void refresh_live_texts(const device_state_t *state) {
	char shown[sizeof(state->metadata.title) + sizeof(EXPLICIT_MARK)];
	explicit_decorate(shown, sizeof(shown), state->metadata.title, state->metadata.is_explicit);
	scrolltext_set(song_title_label, shown);
	scrolltext_set(song_artist_label, state->metadata.artist);
	sticker_album_sync(state);
	lcd_album_sync(state);
	lyrics_head_sync();
	alt_pills_sync();
	update_fav_button();
	update_format_label(state);

	if (strcmp(cover_shown_path, state->live_cover) != 0) {
		refresh_cover(state->live_cover);
	}
}

// The mirror of the Qobuz favourites has arrived, so the star may need to
// change face. It comes from the qobuzsync worker, hence the bounce onto the
// UI thread.
static void update_fav_button(void);

static void fav_refresh_async(void *user) {
	(void)user;
	update_fav_button();
}

static void qobuz_favorites_changed(void) { gui_post(fav_refresh_async, NULL); }
static void tidal_favorites_changed(void) { gui_post(fav_refresh_async, NULL); }

// The Qobuz id of the loaded track, 0 when what is playing does not come from
// Qobuz. This is the question that splits the star and "add to playlist" in
// two: a user's own file is written to the local database, a Qobuz track to
// the account.
static long current_qobuz_track(void) {
	device_state_t state;
	device_state_get(&state);
	return state.current_file[0] ? qobuzcache_track_id(state.current_file) : 0;
}

// The podcast the playing episode belongs to, plus what following it needs:
// title, author and cover. All from the sidecar written when the episode was
// downloaded -- no network, which listening to an already cached episode may
// well not have.
static bool podcast_current_feed(long long *id_out, podcast_feed_t *feed_out) {
	device_state_t state;
	device_state_get(&state);
	if (state.live || !state.current_file[0]) {
		return false;
	}
	long long id = 0;
	if (!podcastcache_feed_id(state.current_file, &id) || id <= 0) {
		return false;
	}
	if (id_out) {
		*id_out = id;
	}
	if (feed_out) {
		memset(feed_out, 0, sizeof(*feed_out));
		feed_out->id = id;
		// The podcast name is also the episode's album tag: see
		// podcastcache_write_sidecars(), which writes it to both places on
		// purpose.
		snprintf(feed_out->title, sizeof(feed_out->title), "%.*s", (int)sizeof(feed_out->title) - 1,
				 state.metadata.album);
		podcastcache_tag(state.current_file, "feed_author", feed_out->author, sizeof(feed_out->author));
		podcastcache_tag(state.current_file, "feed_image", feed_out->image, sizeof(feed_out->image));
	}
	return true;
}

static bool current_podcast_episode(void) {
	device_state_t state;
	device_state_get(&state);
	return state.current_file[0] && podcastcache_is_episode(state.current_file);
}

// The playing episode's podcast, for callers outside the player (the control
// centre): the same lookup the player uses for its own star, exposed so both
// stars say the same thing.
bool player_current_podcast_feed(long long *id_out, podcast_feed_t *feed_out) {
	return podcast_current_feed(id_out, feed_out);
}

// The same for Tidal. Two separate questions rather than one returning "which
// service": the two caches live in different directories, so a path can answer
// yes to at most one, which makes it impossible by construction for the player
// to believe a track comes from both.
static long current_tidal_track(void) {
	device_state_t state;
	device_state_get(&state);
	return state.current_file[0] ? tidalcache_track_id(state.current_file) : 0;
}

static long long current_soundcloud_track(void) {
	device_state_t state;
	device_state_get(&state);
	return state.current_file[0] ? soundcloudcache_track_id_of(state.current_file) : 0;
}

static bool current_jellyfin_track(char *out, size_t out_size) {
	device_state_t state;
	device_state_get(&state);
	return state.current_file[0] && jellyfincache_item_id_of(state.current_file, out, out_size);
}

// The Qobuz mark, top right, when what is playing comes from there. Same place
// and same purpose as the live badge for radio: say where the music comes from
// without taking space from anything else.
//
// The question is the star's own -- is the file in the Qobuz cache? -- so
// there is no extra state to keep in step.
static void update_qobuz_badge(void) {
	// The marks share one corner and can never appear together: a track comes
	// from one service only. So which one shows is decided here, rather than
	// leaving each badge to hide itself -- which is how they would eventually
	// have overlapped.
	bool from_qobuz = !live_mode && current_qobuz_track() != 0;
	bool from_tidal = !live_mode && !from_qobuz && current_tidal_track() != 0;
	bool from_podcast = !live_mode && !from_qobuz && !from_tidal && current_podcast_episode();
	bool from_soundcloud = !live_mode && !from_qobuz && !from_tidal && !from_podcast && current_soundcloud_track() > 0;
	char jf_id[JELLYFIN_ID_MAX];
	bool from_jellyfin =
		!live_mode && !from_qobuz && !from_tidal && !from_podcast && !from_soundcloud &&
		current_jellyfin_track(jf_id, sizeof(jf_id));

	if (qobuz_badge) {
		if (from_qobuz) {
			lv_obj_set_hidden(qobuz_badge, false);
			lv_obj_move_foreground(qobuz_badge);
		} else {
			lv_obj_set_hidden(qobuz_badge, true);
		}
	}
	if (tidal_badge) {
		if (from_tidal) {
			lv_obj_set_hidden(tidal_badge, false);
			lv_obj_move_foreground(tidal_badge);
		} else {
			lv_obj_set_hidden(tidal_badge, true);
		}
	}
	if (podcast_badge) {
		if (from_podcast) {
			lv_obj_set_hidden(podcast_badge, false);
			lv_obj_move_foreground(podcast_badge);
		} else {
			lv_obj_set_hidden(podcast_badge, true);
		}
	}
	if (soundcloud_badge) {
		if (from_soundcloud) {
			lv_obj_set_hidden(soundcloud_badge, false);
			lv_obj_move_foreground(soundcloud_badge);
		} else {
			lv_obj_set_hidden(soundcloud_badge, true);
		}
	}
	if (jellyfin_badge) {
		if (from_jellyfin) {
			lv_obj_set_hidden(jellyfin_badge, false);
			lv_obj_move_foreground(jellyfin_badge);
		} else {
			lv_obj_set_hidden(jellyfin_badge, true);
		}
	}
}

// Repaints the favourite marker: filled when the loaded track is a favourite,
// outlined otherwise, in the theme-specific colour (a heart in Immersive and
// Poster).
static void update_fav_button(void) {
	if (!fav_btn_icon) {
		return;
	}

	// A station is starred in the radio favourites, not the music library:
	// there is no file to put in the database, and the list the star feeds is
	// the one on the Radio page.
	radio_station_t station;
	bool starred = false;
	long qobuz_id = 0;
	long tidal_id = 0;
	long long sc_id = 0;
	long long feed_id = 0;
	if (radio_current_station(&station)) {
		starred = radio_fav_contains_station(&station);
	} else if (podcast_current_feed(&feed_id, NULL)) {
		// On a podcast the star does not mark a liked track: it follows the
		// podcast, so it turns up in the followed list without searching. The
		// list is on the card, so the answer is immediate and nothing has to
		// be asked of the network.
		starred = podcastsubs_is_followed(feed_id);
	} else if ((qobuz_id = current_qobuz_track()) > 0) {
		// A Qobuz track: the star reports what is on the account, not what is
		// in the local database. Until the mirror arrives it is drawn empty
		// and asked for -- one request per session, not one per song.
		starred = qobuzsync_is_favorite(qobuz_id);
		qobuzsync_favorites_refresh(qobuz_favorites_changed);
	} else if ((tidal_id = current_tidal_track()) > 0) {
		starred = tidalsync_is_favorite(tidal_id);
		tidalsync_favorites_refresh(tidal_favorites_changed);
	} else if ((sc_id = current_soundcloud_track()) > 0) {
		starred = soundcloud_is_liked(sc_id);
	} else {
		char jf_id[JELLYFIN_ID_MAX];
		if (current_jellyfin_track(jf_id, sizeof(jf_id))) {
			starred = jellyfin_is_favorite(jf_id);
		} else {
			// device_state, not audio_get_current_file(): the star is drawn from
			// one source and toggled from another, and when the two disagreed the
			// star never filled in -- the tap wrote the right track to the
			// database while the drawing looked up a different one.
			device_state_t state;
			device_state_get(&state);
			starred = state.current_file[0] && library_fav_contains(state.current_file);
		}
	}

	// The favorite marker's colour is decided here and nowhere else. This
	// function runs last on every track change, so anything that tints it
	// elsewhere is overwritten.
	//
	// Tokyo Night matches the artist line's cyan in both states. Amber's marker
	// stays in the subdued brown sampled from the reference, instead of
	// competing with the cream title and playback accent; OLED's in its muted
	// grey, for the same reason.
	lv_color_t favorite_color;
	if (layout_sticker_now) {
		favorite_color = lv_color_white();
	} else if (cover_tint && album_tone) {
		// The explicit cover-tint option wins over the palette and favourite
		// yellow alike, in both the outline and filled states.
		favorite_color = cover_mark();
	} else if (layout_aam_now) {
		// The sleeve's colour, as everything else on that page is: the star sits
		// between two other marks drawn in it, and a grey one among them would
		// read as the button being unavailable.
		favorite_color = aam_accent();
	} else if (theme_is_tokyo_night()) {
		favorite_color = theme_semantic_color(THEME_SEMANTIC_CYAN);
	} else if (theme_is_monochrome()) {
		favorite_color = theme_player_chrome_color(THEME_PLAYER_CHROME_MUTED);
	} else if (starred) {
		favorite_color = lv_color_make(246, 211, 45); // Adwaita yellow
	} else {
		favorite_color = layout_alt_now ? alt_ink() : lv_color_make(150, 150, 150);
	}

	// A heart in the arrangements that stand the page on the photograph -- and
	// Album Art Max is one of them: its header has no transport to share the row
	// with, and the mark that says "this one is mine" is the one thing in it that
	// is about the record rather than about playing it.
	const bool heart = layout_immersive_now || layout_poster_now || layout_aam_now || layout_sticker_now;
	const lv_image_dsc_t *favorite_icon = heart
			? (starred ? &icon_heart_filled : &icon_heart_outline)
			: (starred ? &icon_star_filled : &icon_star);
	lv_image_set_src(fav_btn_icon, favorite_icon);
	// The heart fills more of its 32 px canvas than the star does, and
	// Poster's deck is a row of type rather than a picture to stand over:
	// there the heart is drawn a step under the star's size, so it marks
	// the row without leading it. Immersive keeps the star's size -- over
	// the photograph the heart is the one mark on it, and a small one is a
	// lost one. Leaving Poster puts the star's size back.
	// Album Art Max draws the star as one of three marks in a row of its own,
	// all of them AAM_HEAD_GLYPH px, so it takes that size rather than the
	// deck's here.
	// Drawn sizes (the constants these replace were canvas fractions of the
	// 32 px built-ins; SD art arrives at its own resolution, so scale is
	// derived from the source at a fixed visible size).
	int fav_drawn = layout_sticker_now ? 19
			: layout_aam_now ? AAM_HEAD_GLYPH
			: layout_poster_now ? bp_pick(22, 26)
			: layout_alt_now && bp_is_tempotec_v1() ? 22
			: bp_pick(26, 32);
	theme_icon_fit_scale(fav_btn_icon, favorite_icon, fav_drawn);
	lv_obj_set_style_image_recolor(fav_btn_icon, favorite_color, 0);
	lv_obj_set_style_image_recolor_opa(fav_btn_icon, LV_OPA_COVER, 0);
}

// The outcome of a Qobuz star, from the qobuzsync worker. Success says
// nothing -- the filled star already did; failure has to be said, because the
// star had filled in optimistically and is about to empty again.
static char fav_error[192];

static void fav_error_async(void *user) {
	(void)user;
	if (fav_error[0]) {
		gui_notify_popup(fav_error);
	}
	update_fav_button();
}

static void qobuz_fav_done(bool ok, const char *error, void *user) {
	(void)user;
	snprintf(fav_error, sizeof(fav_error), "%s", ok ? "" : (error && error[0] ? error : tr("qobuz_favourites_failed")));
	gui_post(fav_error_async, NULL);
}

static void tidal_fav_done(bool ok, const char *error, void *user) {
	(void)user;
	snprintf(fav_error, sizeof(fav_error), "%s", ok ? "" : (error && error[0] ? error : tr("tidal_favourites_failed")));
	gui_post(fav_error_async, NULL);
}

static void soundcloud_fav_done(bool ok, const char *error, void *user) {
	(void)user;
	snprintf(fav_error, sizeof(fav_error), "%s",
			 ok ? "" : (error && error[0] ? error : tr("soundcloud_connection_failed")));
	gui_post(fav_error_async, NULL);
}

static void jellyfin_fav_done(bool ok, const char *error, void *user) {
	(void)user;
	snprintf(fav_error, sizeof(fav_error), "%s",
			 ok ? "" : (error && error[0] ? error : tr("jellyfin_connection_failed")));
	gui_post(fav_error_async, NULL);
}

static void fav_btn_event_cb(lv_event_t *e) {
	(void)e;

	radio_station_t station;
	if (radio_current_station(&station)) {
		if (radio_fav_contains_station(&station)) {
			radio_fav_remove_station(&station);
		} else {
			radio_fav_add(&station);
		}
		update_fav_button();
		return;
	}

	// A podcast: the star follows or unfollows it. Written to the card at
	// once, so switching the player off a moment later does not lose it.
	long long feed_id = 0;
	podcast_feed_t feed;
	if (podcast_current_feed(&feed_id, &feed)) {
		if (podcastsubs_is_followed(feed_id)) {
			podcastsubs_unfollow(feed_id);
		} else {
			podcastsubs_follow(&feed);
		}
		update_fav_button();
		return;
	}

	device_state_t state;
	device_state_get(&state);
	if (!state.current_file[0]) {
		return;
	}

	// A Qobuz track goes into the account's favourites. Saving it in the local
	// database would mean keeping the path of a cache file that will be gone
	// twenty tracks from now, and invisible from any other device.
	long qobuz_id = qobuzcache_track_id(state.current_file);
	if (qobuz_id > 0) {
		bool want = !qobuzsync_is_favorite(qobuz_id);
		qobuzsync_favorite_toggle(qobuz_id, want, qobuz_fav_done, NULL);
		update_fav_button(); // the mirror has already flipped: shows at once
		return;
	}

	long tidal_id = tidalcache_track_id(state.current_file);
	if (tidal_id > 0) {
		bool want = !tidalsync_is_favorite(tidal_id);
		tidalsync_favorite_toggle(tidal_id, want, tidal_fav_done, NULL);
		update_fav_button();
		return;
	}

	long long sc_id = soundcloudcache_track_id_of(state.current_file);
	if (sc_id > 0) {
		soundcloudpage_toggle_favorite_async(sc_id, soundcloud_fav_done, NULL);
		update_fav_button();
		return;
	}

	char jf_id[JELLYFIN_ID_MAX];
	if (jellyfincache_item_id_of(state.current_file, jf_id, sizeof(jf_id))) {
		jellyfinpage_toggle_favorite_async(jf_id, jellyfin_fav_done, NULL);
		update_fav_button();
		return;
	}

	const char *title = state.metadata.title[0] ? state.metadata.title : strrchr(state.current_file, '/') + 1;
	// No notification popup: the star filling in is the whole feedback.
	library_fav_toggle(state.current_file, title, state.metadata.artist);
	update_fav_button();
}

// Use the actual arrangement, not the selected one: Waveform may fall back
// to Standard for a stream, and its badge should follow the visible layout.
static player_layout_t hires_current_layout(void) {
	if (layout_aam_now) return PLAYER_LAYOUT_ALBUM_ART_MAX;
	if (layout_studio_now) return PLAYER_LAYOUT_STUDIO;
	if (layout_immersive_now) return PLAYER_LAYOUT_IMMERSIVE;
	if (layout_poster_now) return PLAYER_LAYOUT_POSTER;
	if (layout_vinyl_now) return PLAYER_LAYOUT_VINYL;
	if (layout_sticker_now) return PLAYER_LAYOUT_STICKER;
	if (layout_lcd_now) return PLAYER_LAYOUT_LCD;
	if (layout_wave_now) return PLAYER_LAYOUT_ALTERNATIVE;
	return PLAYER_LAYOUT_STANDARD;
}

static void update_hires_badge(const device_state_t *state) {
	if (!hires_badge.box) return;
	player_layout_t layout = hires_current_layout();
	player_hires_position_t pos = player_hires_position_get(layout);
	bool hi = false;
	if (state->live) {
		radio_now_t now;
		radio_get_now(&now);
		hi = hiresbadge_qualifies(now.playing && (strcmp(now.codec, "FLAC") == 0 || strcmp(now.codec, "Ogg FLAC") == 0),
			false, now.bits, now.sample_rate, false);
	} else if (state->current_file[0] && !podcastcache_is_episode(state->current_file)) {
		airplay_state_t air;
		airplay_get_state(&air);
		hi = hiresbadge_qualifies(!air.playing && !btreceiver_is_active(), audio_stream_is_lossy(),
			audio_get_stream_bits(), state->stream_sample_rate, audio_get_dsd_multiple() > 0);
	}
	bool source = state->live || current_qobuz_track() != 0 || current_tidal_track() != 0;
	// The source mark can push a visible right-hand badge into the left corner.
	bool edge_back_right = hiresbadge_back_right(layout == PLAYER_LAYOUT_IMMERSIVE || layout == PLAYER_LAYOUT_POSTER,
		hi, pos == PLAYER_HIRES_LEFT, pos == PLAYER_HIRES_RIGHT, source);
	bool back_right = layout_sticker_now || edge_back_right;
	// Move source marks below the right-hand chevron on edge-to-edge sleeves.
	// On inset sleeves they stay on the art when the header badge swaps sides.
	if (!layout_studio_now) {
		lv_obj_t *const marks[] = {live_badge, qobuz_badge, tidal_badge, podcast_badge, soundcloud_badge, jellyfin_badge};
		int y = edge_back_right ? (back_btn_centre_y() - player_content_top()) + bp_header_button_size() / 2 + 4
			: BADGE_INSET;
		for (size_t i = 0; i < sizeof(marks) / sizeof(marks[0]); i++) {
			if (marks[i] && lv_obj_get_parent(marks[i]) == cover_art_group)
				lv_obj_align(marks[i], LV_ALIGN_TOP_RIGHT, -BADGE_INSET, y);
		}
	}
	bool show = hi && pos != PLAYER_HIRES_OFF && layout != PLAYER_LAYOUT_ALBUM_ART_MAX &&
		layout != PLAYER_LAYOUT_STICKER && layout != PLAYER_LAYOUT_LCD;
	// Vinyl art uses the saved corner in the header instead of on the sleeve.
	bool use_header = show && art_shape == PLAYER_ART_VINYL &&
		(layout == PLAYER_LAYOUT_STANDARD || layout == PLAYER_LAYOUT_ALTERNATIVE ||
		 layout == PLAYER_LAYOUT_STUDIO || layout == PLAYER_LAYOUT_VINYL);
	hires_header_pos = use_header ? pos : PLAYER_HIRES_OFF;
	if (use_header) {
		lv_area_t ink = back_btn_player_ink_bounds();
		int height = lv_area_get_height(&ink);
		int centre_y = ink.y1 + height / 2 - player_content_top();
		bool left = pos == PLAYER_HIRES_LEFT;
		hiresbadge_place_in_header(&hires_badge, player_screen, left, ink.x1, centre_y, height);
		show = lyrics_progress == 0;
		back_right = show && left;
	} else if (show) {
		// Studio draws a separate sleeve. On artwork, a source mark takes
		// precedence in the right corner; use the left rather than stacking.
		lv_obj_t *parent = layout_studio_now
			? (lv_obj_is_hidden(studio_cover) ? studio_empty : studio_cover) : cover_art_group;
		hiresbadge_place_on_art(&hires_badge, parent, pos == PLAYER_HIRES_LEFT || source, BADGE_INSET);
	}
	hires_present(show, back_right);
}

// The format line, the way the stock player writes it: "16/44.1 FLAC".
// Every writer of the format line ends here: the sticker's pills take their
// text from it, and the LCD page's foot stands where its own words put it.
static void format_label_synced(void) {
	sticker_pills_sync();
	lcd_foot_fit();
}

static void update_format_label(const device_state_t *state) {
	update_hires_badge(state);
	// The mark beside it in Studio, which is the same question asked of the
	// stream rather than of the library. Here because this is where the format
	// line is worked out, and the two say one thing between them.
	bool year_visible = show_recording_year && layout_choice != PLAYER_LAYOUT_STANDARD &&
		(layout_wave_now || layout_studio_now || layout_immersive_now || layout_poster_now ||
		 layout_aam_now || layout_lcd_now) &&
		!state->live && state->metadata.year > 0 && state->current_file[0] &&
		!podcastcache_is_episode(state->current_file);
	if (layout_studio_now && studio_quality_icon) {
		const lv_image_dsc_t *mark = year_visible ? NULL : studio_quality_mark(state);
		if (mark) {
			lv_image_set_src(studio_quality_icon, mark);
			lv_obj_set_hidden(studio_quality_icon, false);
		} else {
			lv_obj_set_hidden(studio_quality_icon, true);
		}
	}

	if (!format_label) {
		return;
	}
	if (year_visible) {
		lv_label_set_text_fmt(format_label, "%d", state->metadata.year);
		format_label_synced();
		return;
	}

	if (state->live) {
		// Nothing at all until the first frame has been decoded. A FLAC
		// station is shown like a track ("16/44.1 FLAC"), the rest by bitrate.
		radio_now_t now;
		radio_get_now(&now);
		// The format was written "MP3" because that was the only thing the
		// stream path could decode. It reads AAC and FLAC too now, and a
		// station that says MP3 while another decoder is running on it is a
		// lie the log cannot correct.
		if (now.bits > 0 && now.sample_rate > 0 && now.codec[0]) {
			lv_label_set_text_fmt(format_label, "%d/%g %s", now.bits, now.sample_rate / 1000.0, now.codec);
		} else if (now.bitrate > 0) {
			lv_label_set_text_fmt(format_label, "%d kbps %s", now.bitrate, now.codec[0] ? now.codec : "MP3");
		} else if (now.codec[0]) {
			lv_label_set_text(format_label, now.codec);
		} else {
			lv_label_set_text(format_label, "");
		}
		format_label_synced();
		return;
	}

	if (state->stream_sample_rate <= 0 || !state->current_file[0]) {
		lv_label_set_text(format_label, "");
		format_label_synced();
		return;
	}

	// A podcast episode is measured like anything else: an episode arrives at
	// whatever rate and bitrate the publisher chose, and the two say whether
	// the download is the one the show puts out or a smaller one. The line is
	// the same one a track gets, so nothing extra is read to draw it.

	const char *dot = strrchr(state->current_file, '.');
	char kind[8] = "";
	if (dot) {
		size_t k = 0;
		for (const char *c = dot + 1; *c && k < sizeof(kind) - 1; c++) {
			kind[k++] = (char)((*c >= 'a' && *c <= 'z') ? *c - 32 : *c);
		}
		kind[k] = '\0';
	}

	// A DSD track says what it is rather than what carries it: "24/176.4 DSF"
	// is true of a DSD64 file and of a DSD256 one, and tells the listener
	// nothing. How it gets there is not said: DoP is the only way it does.
	int dsd = audio_get_dsd_multiple();
	if (dsd > 0) {
		lv_label_set_text_fmt(format_label, "DSD%d", dsd);
		format_label_synced();
		return;
	}

	// The codec name comes from the decoder, not the extension: an .m4a holds
	// either AAC or ALAC, and those read as two different things under a
	// cover. When the decoder has no name to give -- the libsndfile formats --
	// the extension still serves.
	char codec[16] = "";
	audio_get_stream_codec(codec, sizeof(codec));
	const char *name = codec[0] ? codec : kind;

	// A lossy format has no bit depth of its own: "16/44.1 MP3" describes the
	// PCM leaving the decoder, not the file, and is equally true of a 96 kbps
	// MP3 and a 320 kbps one. What an MP3, an AAC or an Opus is -- exactly as
	// for a radio station -- is its bitrate.
	if (audio_stream_is_lossy()) {
		// The nominal figure first, the one written in the file. It is the
		// only one showable on a Qobuz or Tidal track: the cache file is still
		// growing while it plays, so the bytes-over-seconds average climbed on
		// screen until the download finished and it settled.
		int kbps = audio_get_stream_bitrate_kbps();

		// When the file does not declare one (a variable-bitrate MP3, a silent
		// AAC) the real average stands in -- but only once the download has
		// finished, for the reason just given.
		struct stat st;
		if (kbps <= 0 && !qobuzcache_owns(state->current_file) && !tidalcache_owns(state->current_file) &&
			!jellyfincache_owns(state->current_file) && state->progress_total_secs > 0.5 &&
			stat(state->current_file, &st) == 0 && st.st_size > 0) {
			kbps = (int)((double)st.st_size * 8.0 / state->progress_total_secs / 1000.0 + 0.5);
		}

		if (kbps > 0) {
			lv_label_set_text_fmt(format_label, "%d kbps %s", kbps, name);
			format_label_synced();
			return;
		}
		// Neither one: the format name alone beats quoting a bit depth the
		// file does not have.
		lv_label_set_text(format_label, name);
		format_label_synced();
		return;
	}

	int bits = audio_get_stream_bits();
	lv_label_set_text_fmt(format_label, "%d/%g %s", bits > 0 ? bits : 16, state->stream_sample_rate / 1000.0, name);
	format_label_synced();
}

// The speed setting of what is playing: an episode has its own, apart from the
// books'.
static bool speed_is_podcast(void) { return podcast_mode && !audiobook_mode; }

static int speed_current_permille(void) {
	return speed_is_podcast() ? podcast_speed_permille() : audiobook_speed_permille();
}

// The speed label shows the current rate (e.g. "1x", "1.5x", "2x").
// Uses the accent colour when not at normal speed, muted otherwise.
static void update_speed_button(void) {
	if (!speed_btn_label) {
		return;
	}
	int permille = speed_current_permille();
	bool normal = permille == AUDIOBOOK_SPEED_NORMAL;

	// Format as "1x", "1.5x", "2x", etc. (permille is 1000 = 1.0x)
	char buf[8];
	if (permille % 1000 == 0) {
		snprintf(buf, sizeof(buf), "%dx", permille / 1000);
	} else {
		// e.g. 1250 -> "1.25x", 1750 -> "1.75x"
		snprintf(buf, sizeof(buf), "%.2fx", permille / 1000.0);
	}
	lv_label_set_text(speed_btn_label, buf);

	lv_color_t color = normal ? (theme_is_monochrome()
		    	  	  ? theme_player_chrome_color(THEME_PLAYER_CHROME_MUTED)
		    	  	  : lv_color_make(100, 100, 100))
		    	  	: (theme_is_monochrome()
		    	  	? theme_player_chrome_color(THEME_PLAYER_CHROME_PLAYBACK)
		    	  	: theme()->accent);
	lv_obj_set_style_text_color(speed_btn_label, color, 0);
}

static void speed_pick(void *user) {
	int permille = (int)(intptr_t)user;
	if (speed_is_podcast()) {
		podcast_set_speed_permille(permille);
		permille = podcast_speed_permille();
	} else {
		audiobook_set_speed_permille(permille);
		permille = audiobook_speed_permille();
	}
	// Straight through to the playback thread: it picks the factor up on the
	// next block, so the change is heard within a period rather than at the
	// next track.
	audio_set_speed((double)permille / 1000.0);
	update_speed_button();
}

static void speed_btn_event_cb(lv_event_t *e) {
	static const int CHOICES[] = {500, 750, 1000, 1250, 1500, 1750, 2000};
	static const char *const LABELS[] = {"0.5x", "0.75x", "1.0x", "1.25x", "1.5x", "1.75x", "2.0x"};
	enum { CHOICE_COUNT = sizeof(CHOICES) / sizeof(CHOICES[0]) };

	// Zeroed, not just filled field by field: popover_item_t also has
	// `checked`, and stack garbage in it puts a tick on a random entry -- along
	// with the different row layout a tick brings.
	//
	// The tick belongs here for the same reason it does in the Qobuz quality
	// menu: this is a choice between alternatives, not a list of actions, so
	// the current one has to be visible.
	popover_item_t items[CHOICE_COUNT] = {0};
	int current = speed_current_permille();
	for (int i = 0; i < CHOICE_COUNT; i++) {
		items[i].label = LABELS[i];
		items[i].action = speed_pick;
		items[i].user = (void *)(intptr_t)CHOICES[i];
		items[i].checked = CHOICES[i] == current;
	}
	popover_show(lv_event_get_current_target(e), items, CHOICE_COUNT);
}

// Updates the repeat-mode button's icon and colour to reflect the active mode.
// The icons are the white ARGB bitmaps generated from assets/icons/*.svg;
// recolouring them is what marks the mode as active or not.
static void update_repeat_button(void) {
	// Active playback modes use the reference's dark orange, or explicitly
	// the sleeve's colour while cover tint is on. The inactive glyph follows
	// the sleeve too; otherwise it keeps its own muted palette role.
	lv_color_t active = cover_tint && album_tone ? cover_mark() : chrome_accent();
	lv_color_t inactive = cover_tint && album_tone
		? cover_mark()
		: (theme_is_monochrome() || theme_is_tokyo_night())
			? theme_player_chrome_color(THEME_PLAYER_CHROME_SHUFFLE_IDLE)
			: lv_color_make(100, 100, 100);

	const lv_image_dsc_t *icon;
	lv_color_t color;

	switch (playlist_get_mode()) {
	case PLAYBACK_MODE_REPEAT_ONE:
		icon = &icon_repeat_one;
		color = active;
		break;
	case PLAYBACK_MODE_REPEAT_ALL:
		icon = &icon_repeat_all;
		color = active;
		break;
	case PLAYBACK_MODE_SHUFFLE:
		icon = &icon_shuffle;
		color = active;
		break;
	case PLAYBACK_MODE_SHUFFLE_REPEAT:
		icon = &icon_shuffle_repeat;
		color = active;
		break;
	case PLAYBACK_MODE_NORMAL:
	default:
		icon = &icon_repeat_off;
		color = inactive;
		break;
	}

	lv_image_set_src(repeat_btn_icon, icon);
	// And at the deck's size everywhere but in Album Art Max, whose header row
	// carries it beside the star and the menu at one weight.
	theme_icon_fit_scale(repeat_btn_icon, lv_image_get_src(repeat_btn_icon),
			     layout_sticker_now ? 18 : layout_aam_now ? AAM_HEAD_GLYPH : 30);
	if (layout_sticker_now) {
		color = lv_color_white();
	}
	lv_obj_set_style_image_recolor(repeat_btn_icon, color, 0);
	lv_obj_set_style_image_recolor_opa(repeat_btn_icon,
		(layout_sticker_now && playlist_get_mode() == PLAYBACK_MODE_NORMAL) ? LV_OPA_70 : LV_OPA_COVER, 0);
}

// Called when the current track finished on its own: advances the folder queue
// per the active playback mode. If a next track starts, refresh the UI to it;
// otherwise playback simply stays stopped (end of folder in normal mode).
static void handle_track_finished(void) {
	// What is playing came from DLNA: the queue belongs to the phone, not to
	// the player. Tell it the track finished and wait for the next URL,
	// instead of drawing from a local queue one entry long.
	if (dlna_owns_playback()) {
		dlna_notify_finished();
		return;
	}

	// "Stop at the end of the episode": the queue is left exactly where it is,
	// which is what the player already does when a queue simply runs out. Asked
	// here and not at a boundary inside the file, because for a podcast the end
	// of the episode IS the end of the track -- there is no chapter to watch
	// for, which is what makes this the cheaper half of the audiobook's version.
	char path[512];
	audio_get_current_file(path, sizeof(path));

	// Heard to the end: that is what marks an episode listened, and it is the
	// only place that can be sure -- a stop or a skip is not an ending, and
	// audio.c's completion only fires when the file itself ran out. Marked
	// before the early return below, so an episode that ends under "Stop at end
	// of episode" is counted as heard too.
	if (podcastcache_is_episode(path)) {
		long long episode = podcastcache_episode_id(path);
		podcastplayed_set(episode, true);
		// The episode is over, so there is no place in it to come back to.
		// Cleared here as well as by the position checkpoint, because the
		// last few seconds of a file can run out between two checkpoints.
		podcastbookmark_clear(path);
		// The lists that carry the mark are behind this sheet, not unloaded:
		// closing it reloads no screen, so the rows are told now. Each does
		// nothing unless it is the list on screen, and only rebinds the row
		// that shows this episode.
		podcastpage_episode_heard(episode);
		podcastsaved_episode_heard(episode);
	}

	if (podcast_stop_at_episode_end() && podcastcache_is_episode(path)) {
		fprintf(stderr, "player: end of the episode; not starting the next\n");
		refresh_now_playing();
		return;
	}

	if (device_state_advance_auto(NULL, 0)) {
		refresh_now_playing();
	}
}

// A track ended on its own: the next one is started now rather than at the
// next poll, while the PCM held for gapless still has its queue to play.
static void track_end_async(void *user) {
	(void)user;
	if (device_state_take_completion()) {
		handle_track_finished();
	}
}

static void xfade_handoff_async(void *user) {
	(void)user;
	if (device_state_take_crossfade_handoff()) {
		refresh_now_playing();
	}
}

// Playback thread.
static void track_end_hook(void) { gui_post(track_end_async, NULL); }
static void xfade_handoff_hook_cb(void) { gui_post(xfade_handoff_async, NULL); }

// Reads the current device state and reconciles the UI against it. This is the
// single point that keeps the play/pause button and the progress bar from
// going stale once a track finishes on its own.
static void update_progress(void) {
	if (device_state_take_crossfade_handoff()) {
		refresh_now_playing();
	}

	// Auto-advance or loop the folder when the track has played through.
	if (device_state_take_completion()) {
		handle_track_finished();
	}

	device_state_sync_crossfade();

	device_state_t state;
	device_state_get(&state);
	lv_obj_set_clickable(progress_slider,
						 !subsonicstream_owns(state.current_file) && !absstream_owns(state.current_file));

	// The live source moves under the player: the station's own name comes
	// with the connection, the on-air title arrives later and keeps changing,
	// the artwork lands when its download finishes -- and the whole thing
	// ends by itself when a station drops for good. None of that goes through
	// a track change, so it is followed here.
	{
		static bool was_live;
		static unsigned last_serial;
		unsigned serial = radio_now_serial();

		if (state.live != was_live) {
			was_live = state.live;
			last_serial = serial;
			// In or out of live: the whole display changes hands.
			refresh_now_playing();
			device_state_get(&state);
		} else if (state.live && serial != last_serial) {
			last_serial = serial;
			refresh_live_texts(&state);
		}
	}

	// Asked on every poll and not only at a track change, for the routes that
	// are not one: a phone claiming the output over AirPlay does not change the
	// track -- it takes the DAC away under the one that is loaded -- and the
	// answer here has to follow it. Two string compares and a struct copy,
	// twice a second.
	update_layout(&state);
	// Likewise the transport: radio.txt can be reloaded under a station, which
	// decides whether previous and next are there for it.
	apply_live_mode(state.live);
	apply_connecting();

	// The bar itself is set by set_progress_label() below, which knows
	// whether it stands for the file or for the chapter.
	if (state.progress_total_secs > 0) {
		current_total_length = state.progress_total_secs;
	}

	// The truth the smoothing works from, and the moment it was true. Taken
	// here and not in the smoothing itself, so the two can never drift: every
	// poll puts the interpolation back on the playback thread's own figure.
	progress_anchor_secs = state.progress_current_secs;
	progress_anchor_tick = lv_tick_get();
	progress_running = state.status == AUDIO_STATUS_PLAYING && state.progress_total_secs > 0;
	if (smooth_timer) {
		if (progress_running) {
			lv_timer_resume(smooth_timer);
		} else {
			lv_timer_pause(smooth_timer);
		}
	}

	set_progress_label(state.progress_current_secs, current_total_length);
	update_ab_markers();
	// Album Art Max: the two clocks are not on the page, and come up over the
	// dimmed picture while a scrub is running. This poll can only see half of
	// that -- a held skip key, which the playback side reports -- because a
	// finger on the band pauses this very timer while it is down; that half is
	// the slider's own callbacks (progress_slider_event_cb).
	if (layout_aam_now) {
		aam_scrub_apply(aam_scrub_touch || device_state_scrub_active(NULL));
	}
	wave_refresh(cover_shown_path, state.progress_current_secs);
	lyrics_request(&state);
	lyrics_follow(state.progress_current_secs);
	apply_playback_status(state.status);
	// Asked every poll rather than only on a track change: the answer comes
	// from the audiobook index, which a scan finishing can change under a
	// track that is already playing. Both answers come from the path every
	// time -- a flag raised at start would have to be cleared on every route
	// by which the track can change, and the first one forgotten leaves the
	// player dressed as a podcast over a song.
	apply_audiobook_mode(!state.live && audiobook_is_playing(),
						 !state.live && podcastcache_is_episode(state.current_file));
	update_format_label(&state); // the rate/bits settle shortly after the start

	// Where the book got to. Not the same thing as "remember track" below and
	// not subject to its switch: that setting is about which track comes back
	// on the next boot, while this is the whole point of a book -- it is
	// remembered per book, it survives listening to something else in between,
	// and turning it off would make the feature meaningless. Throttled inside
	// audiobook_note_position(); forced whenever playback stops or pauses, so
	// a shutdown loses at most a few seconds.
	if (!state.live && audiobook_mode) {
		bool stopped_itself = audiobook_auto_stop(&state);

		static audio_status_t book_last_status = AUDIO_STATUS_STOPPED;
		bool changed = state.status != book_last_status;
		book_last_status = state.status;
		// Not when it has just stopped itself: that path already wrote the
		// position it stopped at, and this snapshot is from before the seek.
		if (!stopped_itself) {
			audiobook_note_position(state.progress_current_secs, state.progress_total_secs,
									changed || state.status != AUDIO_STATUS_PLAYING);
		}
	}

	// "Remember track". The decision, and the writing, live in device_state.c:
	// the power menu and the automatic shutdown have to do the same thing on
	// their way out, and neither of them comes through here.
	device_state_poll();

	// The Stats page's own clock. Handed the position from this poll rather
	// than one of its own: how far the track moved between two polls is the
	// listening, and this is the only place that already asks for it. The
	// poll runs twice a second while something plays, so the module works
	// from the distance and not the call count. Only files: a station, a
	// podcast episode or a streamed cache file has no card record to file a
	// day against, and this is the same test the rest of the page uses for
	// "is what plays a file in the library".
	if (playing_local_file(&state)) {
		stats_note_playback(state.current_file, state.progress_current_secs, state.progress_total_secs,
							lv_tick_get());
	} else {
		// Nothing local playing: told so the module forgets the position it was
		// comparing against. A pause of ten minutes must not come back as ten
		// minutes of listening when the track resumes, and a seek made while
		// paused must not read as one when it does. This holds whether the
		// stream has stopped or is still going: a podcast episode or a radio
		// station that is playing is not a library file, and leaving the last
		// file's position behind would turn the next local track's first poll
		// into a jump of however long the station had been on.
		stats_note_idle();
	}
}

static void play_btn_event_cb(lv_event_t *e) {
	(void)e;

	// A live stream has no position to come back to, so this is a stop, not a
	// pause: the connection goes, the station stays on screen, and pressing
	// play again reconnects to it. Not while it is still connecting.
	if (radio_is_active()) {
		if (radio_is_connecting()) {
			return;
		}
		if (radio_is_playing()) {
			radio_stop();
		} else {
			radio_resume();
		}
		player_refresh_now_playing();
		return;
	}

	audio_status_t new_status = device_state_toggle_play_pause();
	apply_playback_status(new_status); // optimistic UI update; next poll reconciles against the real status
}

// What the on-screen prev/next buttons do. On a book or a podcast they are
// jumps of seconds; on a track they are previous/next, Spotify style -- within
// the first few seconds of a track prev moves to the previous one, later it
// restarts the current one. Public so the control centre can do exactly this:
// the same buttons cannot mean two different things in the two places. (The
// physical side keys stay episode changes on a podcast: see
// player_key_prev/next.)
// Previous and next on a stream. True when the press was the stream's: it
// changed station along the list the station came from, or there was nowhere
// to go, or the station is still connecting (see apply_connecting()), and it
// did nothing. False when no station is loaded and the press is the queue's.
static bool live_step(int step) {
	if (!radio_is_active()) {
		return false;
	}
	if (radio_is_connecting()) {
		return true;
	}
	if (radio_step(step)) {
		refresh_now_playing();
	}
	return true;
}

void player_screen_prev(void) {
	if (live_step(-1)) {
		return;
	}

	device_state_t state;
	device_state_get(&state);

	// On a book these two are not "previous chapter" and "next chapter": they
	// are ten seconds back and ten seconds on, which is what somebody who
	// missed a sentence reaches for. Chapters have their own list.
	if (audiobook_mode || podcast_mode) {
		int back = podcast_mode && !audiobook_mode ? podcast_skip_back() : audiobook_skip_back();
		audiobook_seek_by(-(double)back, &state);
		update_progress();
		return;
	}

	// Past the first three seconds, prev restarts the track instead of leaving
	// it: the same rule every player follows, so a double press is what goes
	// back.
	if (state.progress_current_secs > 3.0) {
		device_state_seek(0); // far enough in -> restart current track
	} else if (device_state_prev(NULL, 0)) {
		refresh_now_playing(); // near the start -> go to previous track
	} else {
		device_state_seek(0); // no queue -> just restart
	}

	update_progress();
}

void player_screen_next(void) {
	if (live_step(1)) {
		return;
	}

	if (audiobook_mode || podcast_mode) {
		device_state_t state;
		device_state_get(&state);
		int fwd = podcast_mode && !audiobook_mode ? podcast_skip_forward() : audiobook_skip_forward();
		audiobook_seek_by((double)fwd, &state);
		update_progress();
		return;
	}

	if (device_state_next(NULL, 0)) {
		refresh_now_playing();
	}
	update_progress();
}

static void prev_btn_event_cb(lv_event_t *e) {
	(void)e;
	player_screen_prev();
}

static void next_btn_event_cb(lv_event_t *e) {
	(void)e;
	player_screen_next();
}

// --- the sleeve as transport (Album Art Max) ---
//
// That arrangement trades the on-screen buttons for the picture, so the picture
// gets their two jobs: a double tap on its left side goes back a track, on its
// right side forward. One tap does nothing -- the gesture has to be unambiguous,
// because a finger meant to drag the player away or call the control centre up
// starts the same way.
//
// Double taps are LVGL's own (LV_EVENT_DOUBLE_CLICKED): the indev already counts
// short clicks in the same place within its configured double-click time, which
// is the answer a page should be using rather than a second clock of its own.
//
// The handler hangs on the panel the sheet is dragged by rather than on the
// sleeve frame: that frame is deliberately not clickable, and making it so would
// take presses away from the drag. The panel already sees every press that lands
// on the artwork; all this adds is a second one.
#define AAM_TAP_EDGE_SHARE 3 // the sleeve is split into this many columns

static void aam_sleeve_tap_cb(lv_event_t *e) {
	(void)e;
	// LCD shares the gesture, but not the answer: its page has no transport
	// either, and on a readout a double tap is play/pause -- the one press
	// that needs no look at the page -- rather than a step along the queue.
	if (layout_lcd_now) {
		if (!cover_art_group || player_sheet_drag_active()) {
			return;
		}
		lv_indev_t *indev = lv_indev_active();
		if (!indev) {
			return;
		}
		lv_point_t at;
		lv_indev_get_point(indev, &at);
		lv_area_t sleeve;
		lv_obj_get_coords(cover_art_group, &sleeve);
		if (at.x < sleeve.x1 || at.x > sleeve.x2 || at.y < sleeve.y1 || at.y > sleeve.y2) {
			return; // not on the picture
		}
		play_btn_event_cb(NULL); // the play button's own answer, radio included
		return;
	}
	if (!layout_aam_now || !cover_art_group || player_sheet_drag_active()) {
		return;
	}

	lv_indev_t *indev = lv_indev_active();
	if (!indev) {
		return;
	}
	lv_point_t at;
	lv_indev_get_point(indev, &at);

	lv_area_t sleeve;
	lv_obj_get_coords(cover_art_group, &sleeve);
	if (at.x < sleeve.x1 || at.x > sleeve.x2 || at.y < sleeve.y1 || at.y > sleeve.y2) {
		return; // not on the picture
	}

	// Which side of it the pair landed on. The middle column does nothing: the
	// edges are where a thumb reaches without covering the sleeve, and a tap in
	// the middle is more likely to be somebody looking at it.
	int span = (sleeve.x2 - sleeve.x1 + 1) / AAM_TAP_EDGE_SHARE;
	int x = at.x - sleeve.x1;
	if (x < span) {
		player_screen_prev();
	} else if (x >= span * 2) {
		player_screen_next();
	}
}

// --- a held sleeve opens the queue (issue #379) ---
//
// The queue is behind the ellipsis: the menu, then the row. A finger already
// resting on the artwork is a better way in, so a press held still on the
// sleeve for HOLD_SLEEVE_MS opens the queue directly and the lift that ends it
// does nothing more -- no tap on a row, no drag, no seek.
//
// It is a hold of our own rather than LV_EVENT_LONG_PRESSED. That event needs
// the object it lands on to be the pressed one at the moment it comes due, and
// the sleeve frame is deliberately not clickable: it is part of the panel the
// sheet is dragged by, and the lyric swipe and the Album Art Max double tap
// both start there too. So the press is watched where it lands (on the panel,
// as every gesture on the artwork already is), and the sleeve's own rectangle
// is asked whether it was on the picture. Movement past HOLD_SLOP_PX drops it:
// a finger that wanders is a drag, and every sideways drag that starts here
// belongs to the lyric swipe or to pushing the player away.
//
// Nothing follows the press sideways -- there is no preview and no animation
// while the finger is down -- so the only thing this can take away from those
// gestures is a press held still for most of a second, which none of them use.
#define HOLD_SLEEVE_MS 500
#define HOLD_SLOP_PX 12

static lv_timer_t *sleeve_hold_timer;
static lv_point_t sleeve_hold_from;

// The device the finger went down on. A timer callback runs outside LVGL's
// input processing, where lv_indev_active() is NULL, so the device that has to
// be told the gesture is over is remembered here instead.
static lv_indev_t *sleeve_hold_indev;

// Set while a held sleeve is taking the sheet down to open the queue. The
// panel's drag handler listens to the same press, and the end of that press
// reads to it as a finished swipe, which puts the player straight back over the
// queue that has just opened. It stands down while this is set, and is the one
// that clears it: an end of press is exactly what it is waiting for.
static bool sheet_leaving_for_queue;

// Whether the queue is worth opening at all. It is the ellipsis's own question
// asked a step earlier: a row the menu does not carry is a page the hold must
// not open either. A book has chapters instead of a queue, a phone casting to
// the player keeps the queue on the phone, and a queue of one is the track
// playing and nothing after it. What is left -- a podcast's episodes, a
// station's list, anything a library list lined up -- is a real queue.
static bool sleeve_hold_queue_there(void) {
	if (audiobook_mode || dlna_owns_playback()) {
		return false;
	}
	if (live_mode) {
		return live_custom_nav;
	}
	return playlist_count() > 1;
}

static bool point_in_box(lv_obj_t *obj, const lv_point_t *at) {
	lv_area_t box;
	lv_obj_get_coords(obj, &box);
	return at->x >= box.x1 && at->x <= box.x2 && at->y >= box.y1 && at->y <= box.y2;
}

// Is the finger on the picture, in whichever arrangement is up?
//
// The frame's own rectangle answers for most of them. Studio draws a square of
// its own instead, and Poster's picture reaches past the foot of the panel,
// where a press belongs to the scrub bar and not to the sleeve: what can be
// seen of that one is the part the deck is not standing in front of, which is
// the panel.
//
// The rounded corners are not subtracted: a press that lands in one of the four
// little arcs over the sleeve is on the picture as far as this gesture is
// concerned.
static bool sleeve_hold_on_art(const lv_point_t *at) {
	if (layout_studio_now) {
		lv_obj_t *shown = studio_cover && !lv_obj_is_hidden(studio_cover) ? studio_cover : studio_empty;
		return shown && point_in_box(shown, at);
	}
	if (layout_poster_now) {
		return cover_panel && point_in_box(cover_panel, at);
	}
	return cover_art_group && point_in_box(cover_art_group, at);
}

static void sleeve_hold_done(void) {
	if (sleeve_hold_timer) {
		lv_timer_delete(sleeve_hold_timer); // a timer may delete itself here
		sleeve_hold_timer = NULL;
	}
	sleeve_hold_indev = NULL;
}

// The hold fired: the gesture is over, and the finger is still down.
//
// Left alone, that finger is two problems. LVGL looks for a pressed object
// again on every frame a finger is held, so the lift would land on one of the
// queue's own rows -- the single tap the hold was there to replace. And the
// panel's drag handler has been listening to this same press all along, so the
// end of it reads as a finished swipe, which is the gesture that puts the
// player away: the queue opens and the player slides straight back over it.
//
// lv_indev_active() is no help here: a timer callback runs outside the input
// processing, where it is NULL, so the device is the one remembered at press
// time. Telling it to wait for a release drops the rest of this gesture on the
// spot -- and it is what ends the press for the drag handler too, which is told
// in so many words not to read that end as a swipe (see sheet_drag_cb).
static void sleeve_hold_fire_cb(lv_timer_t *timer) {
	(void)timer;
	sleeve_hold_done(); // one shot: held once is asked once
	sheet_leaving_for_queue = true;
	if (sleeve_hold_indev) {
		lv_indev_wait_release(sleeve_hold_indev);
	}
	trackmenu_open_queue();
}

static void sleeve_hold_end(void) {
	if (!sleeve_hold_timer) {
		return;
	}
	sleeve_hold_done();
}

// LV_EVENT_PRESSED, PRESSING, RELEASED and PRESS_LOST, on the panel.
static void sleeve_hold_cb(lv_event_t *e) {
	lv_event_code_t code = lv_event_get_code(e);

	if (code == LV_EVENT_PRESSED) {
		sheet_leaving_for_queue = false; // a new gesture, whatever the last one did
		sleeve_hold_done(); // a gesture that never reported its end
		lv_indev_t *indev = lv_indev_active();
		if (!indev || !sheet_open || lyrics_progress > 0 || layout_aam_now || !sleeve_hold_queue_there()) {
			return;
		}
		lv_indev_get_point(indev, &sleeve_hold_from);
		if (!sleeve_hold_on_art(&sleeve_hold_from)) {
			return;
		}
		sleeve_hold_indev = indev;
		sleeve_hold_timer = lv_timer_create(sleeve_hold_fire_cb, HOLD_SLEEVE_MS, NULL);
		if (sleeve_hold_timer) {
			lv_timer_set_repeat_count(sleeve_hold_timer, 1);
		}
		return;
	}

	if (!sleeve_hold_timer) {
		return;
	}

	if (code == LV_EVENT_PRESSING) {
		lv_indev_t *indev = lv_indev_active();
		if (!indev) {
			return;
		}
		lv_point_t at;
		lv_indev_get_point(indev, &at);
		int dx = at.x - sleeve_hold_from.x;
		int dy = at.y - sleeve_hold_from.y;
		// Sideways is a swipe, and so is a scroll the panel handed to
		// something else: either way the finger is doing something that is not
		// holding still.
		if (LV_ABS(dx) >= HOLD_SLOP_PX || LV_ABS(dy) >= HOLD_SLOP_PX ||
			lv_indev_get_scroll_obj(indev) || player_sheet_drag_active()) {
			sleeve_hold_done();
		}
		return;
	}

	if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
		sleeve_hold_end();
	}
}

// A press that is never reported as over leaves the timer armed, and one that
// fires then is a hold nobody made: after the player was put away, after the
// words were pulled up, after the screen went dark. The indev says so with
// LV_EVENT_INDEV_RESET, which is where every other gesture on this page is told
// the same thing.
static void sleeve_hold_forget_cb(lv_event_t *e) {
	(void)e;
	sleeve_hold_done();
}

// Puts the gesture on the panel the artwork is dragged by.
static void sleeve_hold_attach(lv_obj_t *panel) {
	if (!panel) {
		return;
	}
	lv_obj_add_event_cb(panel, sleeve_hold_cb, LV_EVENT_PRESSED, NULL);
	lv_obj_add_event_cb(panel, sleeve_hold_cb, LV_EVENT_PRESSING, NULL);
	lv_obj_add_event_cb(panel, sleeve_hold_cb, LV_EVENT_RELEASED, NULL);
	lv_obj_add_event_cb(panel, sleeve_hold_cb, LV_EVENT_PRESS_LOST, NULL);
	lv_obj_add_event_cb(panel, sleeve_hold_forget_cb, LV_EVENT_INDEV_RESET, NULL);
}

// --- hardware transport keys ---
//
// They do exactly what the on-screen buttons do, whichever page is showing:
// the player does not have to be open for the keys on the side of the device
// to work.

void player_key_play_pause(void) {
	apply_playback_status(device_state_toggle_play_pause());
}

void player_key_next(void) {
	if (live_step(1)) {
		return;
	}

	// On a track coming from DLNA, "next" is a question for the phone: the
	// queue is its own.
	if (dlna_owns_playback()) {
		dlna_request_next();
		return;
	}

	// The side keys stay previous/next track on a podcast, deliberately. A
	// book is a single file, so "next track" means nothing there and the keys
	// become jumps. A podcast sits in a real queue of episodes: if the side
	// keys also jumped thirty seconds, there would be no way to reach the next
	// episode without opening the queue. This way both exist -- jumps on
	// screen, episode change under the finger.
	if (audiobook_mode) {
		device_state_t state;
		device_state_get(&state);
		audiobook_seek_by((double)audiobook_skip_forward(), &state);
		update_progress();
		return;
	}

	if (device_state_next(NULL, 0)) {
		refresh_now_playing();
	}
	update_progress();
}

void player_key_prev(void) {
	if (live_step(-1)) {
		return;
	}

	device_state_t state;
	device_state_get(&state);

	if (dlna_owns_playback()) {
		// As elsewhere: within the first few seconds go back to the start,
		// later ask for the previous track -- only here the phone is asked.
		if (state.progress_current_secs > 3.0) {
			device_state_seek(0);
		} else {
			dlna_request_prev();
		}
		return;
	}

	if (audiobook_mode) {
		audiobook_seek_by(-(double)audiobook_skip_back(), &state);
		update_progress();
		return;
	}

	if (state.progress_current_secs > 3.0) {
		device_state_seek(0);
	} else if (device_state_prev(NULL, 0)) {
		refresh_now_playing();
	} else {
		device_state_seek(0);
	}
	update_progress();
}

// The book's menu. A book with no chapters still lists them, and says so when
// asked: a plainer answer than an entry that comes and goes between books.
static void book_chapters_action(void *user) {
	(void)user;
	if (audiobook_has_chapters) {
		chapters_open();
	} else {
		gui_notify_popup("player_this_audiobook_has_no_chapters_2");
	}
}

static void book_add_bookmark_action(void *user) {
	(void)user;
	audiobookextras_add_bookmark();
}

static void book_bookmarks_action(void *user) {
	(void)user;
	audiobookextras_open_current_bookmarks();
}

static void book_summary_action(void *user) {
	(void)user;
	audiobookextras_open_current_summary();
}

// The overflow button: the book's menu on a book, the episode queue on a
// podcast, the track menu on anything else.
static void more_btn_event_cb(lv_event_t *e) {
	if (audiobook_mode) {
		static const popover_item_t BOOK_ITEMS[] = {
			{"chapters", book_chapters_action, NULL},
			{"ab_loop", trackmenu_ab_loop_open, NULL},
			{"audiobook_add_bookmark", book_add_bookmark_action, NULL},
			{"bookmarks", book_bookmarks_action, NULL},
			{"audiobook_summary", book_summary_action, NULL},
		};
		trackmenu_show_items(lv_event_get_current_target(e), BOOK_ITEMS,
						  (int)(sizeof(BOOK_ITEMS) / sizeof(BOOK_ITEMS[0])));
		return;
	}
	// A podcast has no chapters: it has episodes, and the episodes are already
	// the queue. The button goes straight there.
	if (podcast_mode) {
		trackmenu_open_queue();
		return;
	}
	trackmenu_open(lv_event_get_current_target(e));
}

// Steps to the next playback mode: normal, loop the queue, loop the track,
// shuffle once through, shuffle round and round.
static void repeat_btn_event_cb(lv_event_t *e) {
	(void)e;
	playlist_cycle_mode();
	device_state_refresh_normalization();
	update_repeat_button();
}

static void progress_slider_event_cb(lv_event_t *e) {
	lv_event_code_t code = lv_event_get_code(e);

	if (code == LV_EVENT_PRESSED) {
		lv_timer_pause(progress_slider_timer); // the poll must not fight the finger
		if (smooth_timer) {
			lv_timer_pause(smooth_timer); // nor the smoothing, which would drag it back
		}
		// Album Art Max has no clocks on the page: they come up over the
		// dimmed picture for as long as the scrub lasts (aam_scrub_apply).
		aam_scrub_touch = true;
		aam_scrub_apply(true);
	}

	if (code == LV_EVENT_RELEASED) {
		lv_timer_resume(progress_slider_timer);

		int value = lv_slider_get_value(progress_slider);

		double seconds = view_seconds(value);

		device_state_seek(seconds);

		lv_timer_resume(progress_slider_timer);

		// The finger is up; a held skip key may still be running the track
		// through, in which case the clocks stay up until it lets go.
		aam_scrub_touch = false;
		aam_scrub_apply(device_state_scrub_active(NULL));
	}

	if (code == LV_EVENT_PRESS_LOST) {
		// The press went away without a release -- another object took the
		// focus, or the sheet was dragged shut under the finger. Nothing was
		// seeked, but the clocks over the picture must come down.
		aam_scrub_touch = false;
		aam_scrub_apply(device_state_scrub_active(NULL));
	}

	if (code == LV_EVENT_VALUE_CHANGED) {
		// While dragging, the left clock previews where the knob would land.
		int value = lv_slider_get_value(progress_slider);

		double seconds = view_seconds(value);

		formatDoubleSeconds(seconds - view_start, progress_label_text, sizeof(progress_label_text));
		lv_label_set_text(elapsed_label, progress_label_text);
		if (layout_aam_now && aam_scrub_shown) {
			aam_time_update();
		}
		// The LCD page has no knob to look at while dragging: the dots take
		// its place, moved by the same value the preview seeks to.
		if (layout_lcd_now) {
			lcd_clock_update();
			lcd_progress_apply(value);
		}

		// And so does the waveform, when that is what is being dragged. The
		// poll is paused for the duration of the press, so without this the
		// bars would stand still under the finger and only jump at the release.
		wave_preview(seconds);
	}
}

// The poll: collects finished artwork and reconciles the UI with playback.
// Carries the bar and the shape of the track forward between polls.
//
// Draws nothing unless the picture would change: the slider is told a value
// only when its own scale says a different one, and the waveform only when the
// playhead has crossed into another pixel. Both are compared against what was
// last drawn rather than against what was last computed, so a tick that changes
// nothing costs nothing.
static void smooth_timer_cb(lv_timer_t *timer) {
	(void)timer;
	if (!progress_running || view_length <= 0.1) {
		return;
	}
	// Nothing is drawn for a screen nobody is looking at, or for a page that is
	// not the one on show. Drawing a dark panel is work this device cannot
	// spare and has paid for before.
	if (!sheet_open || !power_screen_is_on()) {
		return;
	}

	double seconds = progress_anchor_secs + (double)lv_tick_elaps(progress_anchor_tick) / 1000.0;
	if (seconds > view_start + view_length) {
		seconds = view_start + view_length; // the poll will say what happens next
	}

	int value = view_value(seconds);
	if (value != lv_slider_get_value(progress_slider)) {
		lv_slider_set_value(progress_slider, value, LV_ANIM_OFF);
	}
	wave_preview(seconds);
	lyrics_follow(seconds);
}

static void progress_slider_timer_cb(lv_timer_t *timer) {
	(void)timer;
	apply_cover_id_result(); // "is the new track's picture the one already up?"
	apply_cover_result();	 // artwork the worker has finished since last tick
	update_progress();
}

// The boot-time restore: the remembered track, paused at its position.
void player_restore_track(const char *filepath, double position) {
	device_state_restore_file(filepath, position);
	player_refresh_now_playing();
}

// The same, with the queue that was saved alongside it.
void player_restore_index(library_index_t *ix, int start_index, const char *const *extra, const int *extra_slots,
						  int extra_count, const char *filepath, double position) {
	device_state_restore_index(ix, start_index, extra, extra_slots, extra_count, filepath, position);
	player_refresh_now_playing();
}

void player_restore_list(const char *const *list, int count, int start_index, bool custom, bool ordered,
						 const char *filepath, double position) {
	device_state_restore_list(list, count, start_index, custom, ordered, filepath, position);
	player_refresh_now_playing();
}

// Loads and starts a new file, updating the now-playing info. Also rebuilds
// the folder queue inside device_state, so playback carries on to the
// following tracks when this one finishes.
void player_play_file(const char *filepath) {
	device_state_play_file(filepath); // builds folder queue, loads metadata, starts playback

	player_refresh_now_playing();
}

// audio_pause() rather than device_state_toggle_play_pause(): this is a pause,
// not a toggle, and the toggle would start a stopped radio station playing
// again. The button glyph is corrected here rather than left to the next poll
// because half a second of a pause button over a paused track reads as a
// control that did not take.
player_hires_position_t player_hires_position_get(player_layout_t layout) {
	if (layout < PLAYER_LAYOUT_STANDARD || layout > PLAYER_LAYOUT_LCD) return PLAYER_HIRES_OFF;
	char key[32];
	snprintf(key, sizeof(key), "player_hires_%d", (int)layout);
	int position = (int)config_get_int("screen", key, PLAYER_HIRES_OFF);
	return position >= PLAYER_HIRES_OFF && position <= PLAYER_HIRES_LEFT
		? (player_hires_position_t)position : PLAYER_HIRES_OFF;
}

void player_hires_position_set(player_layout_t layout, player_hires_position_t position) {
	if (layout < PLAYER_LAYOUT_STANDARD || layout > PLAYER_LAYOUT_LCD ||
		position < PLAYER_HIRES_OFF || position > PLAYER_HIRES_LEFT) return;
	char key[32];
	snprintf(key, sizeof(key), "player_hires_%d", (int)layout);
	config_set_int("screen", key, position);
	config_save();
	if (layout == PLAYER_LAYOUT_VINYL) vinyl_hires_fit();
	device_state_t state;
	device_state_get(&state);
	update_hires_badge(&state);
}

hiresbadge_style_t player_hires_style_get(void) {
	return hiresbadge_style_from_int((int)config_get_int("screen", "player_hires_style", HIRESBADGE_TWO_LINE));
}

void player_hires_style_set(hiresbadge_style_t style) {
	if (style < HIRESBADGE_TWO_LINE || style >= HIRESBADGE_STYLE_COUNT) return;
	config_set_int("screen", "player_hires_style", style);
	config_save();
	hires_style = style;
	if (hires_badge.box) hiresbadge_apply(&hires_badge, style);
	vinyl_hires_fit();
	device_state_t state;
	device_state_get(&state);
	update_hires_badge(&state);
}

bool player_status_color_get(void) { return player_status_color; }

void player_status_color_set(bool enabled) {
	if (!bp_is_tempotec_v1() || player_status_color == enabled) return;
	player_status_color = enabled;
	config_set_bool("screen", "player_status_color", enabled);
	config_save();
	player_status_color_apply();
}

bool player_aam_blur_get(void) { return player_aam_blur; }

void player_aam_blur_set(bool enabled) {
	if (!bp_is_tempotec_v1() || player_aam_blur == enabled) return;
	player_aam_blur = enabled;
	config_set_bool("screen", "player_aam_blur", enabled);
	config_save();
	full_backdrop_apply();
	player_status_background_apply();
}

player_lcd_colors_t player_lcd_colors_get(void) { return (player_lcd_colors_t)lcd_colors; }

void player_lcd_colors_set(player_lcd_colors_t mode) {
	if (!bp_is_tempotec_v1() || mode < PLAYER_LCD_COLORS_THEME || mode > PLAYER_LCD_COLORS_NIGHT ||
	    mode == (player_lcd_colors_t)lcd_colors) {
		return;
	}
	lcd_colors = (int)mode;
	config_set_int("screen", "player_lcd_colors", (int)mode);
	config_save();

	// Repaint the page in place: the palette lives in the colour helpers the
	// drawn pieces re-read at draw time, so an invalidate is the whole of it
	// -- the ground and the page under it included -- and the bar follows
	// through its own ground and ink.
	if (layout_lcd_now) {
		player_status_background_apply();
		player_status_color_apply();
		lcd_paint();
		lv_obj_invalidate(player_screen);
	}
}

bool player_status_bar_get(void) { return player_status_bar; }

void player_status_bar_set(bool enabled) {
	if (!bp_is_tempotec_v1() || player_status_bar == enabled) return;
	player_status_bar = enabled;
	config_set_bool("screen", "player_status_bar", enabled);
	config_save();
	apply_layout();
	if (cover_shown_path[0]) reload_cover(cover_shown_path);
	device_state_t state;
	device_state_get(&state);
	update_format_label(&state);
}

player_layout_t player_layout_get(void) { return layout_choice; }

void player_layout_set(player_layout_t layout) {
	if (layout == layout_choice) {
		return;
	}
	layout_choice = layout;
	config_set_int("screen", "player_layout_alt", (int)layout);
	config_save();

	// Not apply_layout() directly: choosing Alternative while a radio station
	// is on must not put the alternative arrangement up. What the setting does
	// is change the answer update_layout() will give, so it is asked again.
	device_state_t state;
	device_state_get(&state);
	update_layout(&state);
	update_format_label(&state);
}

player_art_shape_t player_art_shape_get(void) { return art_shape; }

void player_art_shape_set(player_art_shape_t shape) {
	if (shape < PLAYER_ART_ROUNDED || shape > PLAYER_ART_VINYL || shape == art_shape) return;
	art_shape = shape;
	config_set_int("screen", "player_art_shape", (int)shape);
	config_save();
	if (layout_vinyl_now) vinyl_hires_fit();
	else apply_art_shape();
	device_state_t state;
	device_state_get(&state);
	update_hires_badge(&state);
}

bool player_recording_year_get(void) { return show_recording_year; }

void player_recording_year_set(bool enabled) {
	if (show_recording_year == enabled) {
		return;
	}
	show_recording_year = enabled;
	config_set_bool("screen", "player_recording_year", enabled);
	config_save();
	device_state_t state;
	device_state_get(&state);
	update_format_label(&state);
}

bool player_aam_leftie_get(void) { return aam_leftie; }

void player_aam_leftie_set(bool enabled) {
	if (enabled == aam_leftie) {
		return;
	}
	aam_leftie = enabled;
	config_set_bool("screen", "player_aam_leftie", enabled);
	config_save();

	if (!layout_aam_now) {
		return; // nothing on screen moves until AAM is the arrangement in force
	}
	// The artwork gives up or takes back a strip of its width, so the page is
	// measured again and the picture asked for at the box it will be drawn in
	// -- looked at one pixel to one rather than resampled on every frame.
	apply_layout();
	if (cover_shown_path[0]) {
		reload_cover(cover_shown_path);
	}
}

bool player_cover_tint_get(void) { return cover_tint; }

void player_cover_tint_set(bool enabled) {
	if (enabled == cover_tint) {
		return;
	}
	cover_tint = enabled;
	config_set_bool("screen", "player_cover_tint", enabled);
	config_save();

	// The sleeve's colour is already at hand for whatever is on screen, so
	// the switch shows at once, in the middle of a track: no cover is decoded
	// again and nothing is laid out again. Repaint every owner of a local
	// colour, both into the sleeve's palette and back into the theme's.
	set_over_cover(chrome_over_cover);
	update_fav_button();
	paint_transport_tint();
}

bool player_legacy_play_get(void) { return play_legacy; }

void player_legacy_play_set(bool enabled) {
	if (enabled == play_legacy) {
		return;
	}
	play_legacy = enabled;
	config_set_bool("screen", "player_legacy_play", enabled);
	config_save();

	// One button, repainted where it stands: the page is not laid out again and
	// the colours it needs are the ones already worked out for the sleeve.
	paint_play_button();
}

void player_output_unplugged(const char *what) {
	if (audio_get_status() != AUDIO_STATUS_PLAYING) {
		return;
	}
	printf("player: %s unplugged; pausing\n", what ? what : "the output");
	audio_pause();
	apply_playback_status(AUDIO_STATUS_PAUSED);
}

// Pause what is playing before a stream is handed over to the decoder.
//
// A station is stopped rather than paused: it has no position to come back to,
// and leaving it open while the next thing loads leaves two audio paths open.
// The status is applied here so the transport and the title update at once,
// instead of showing "playing" over a stream that is still loading.
void player_pause_for_loading(void) {
	if (radio_is_active()) {
		radio_stop();
		player_refresh_now_playing();
	}
	if (audio_get_status() == AUDIO_STATUS_PLAYING) {
		audio_pause();
		apply_playback_status(AUDIO_STATUS_PAUSED);
	}
}

// A pause and not a stop, and for the same reason as the one above: the point
// of falling asleep to something is finding it where it was in the morning.
static void sleep_timer_cb(lv_timer_t *timer) {
	(void)timer;
	bool expired = false;
	for (int i = 0; i < SLEEPTIMER_COUNT; i++) {
		expired = sleeptimer_expired((sleeptimer_kind_t)i) || expired;
	}
	if (!expired || audio_get_status() != AUDIO_STATUS_PLAYING) {
		return;
	}

	// A book being put down has two things to settle that a track does not: the
	// rewind that the next play would otherwise add -- it is for a sentence
	// somebody interrupted, not for one the player stopped on purpose -- and
	// the position, written through rather than left to the ten second throttle.
	if (audiobook_is_playing()) {
		device_state_t state;
		device_state_get(&state);
		audiobook_suppress_rewind_once();
		audio_pause();
		apply_playback_status(AUDIO_STATUS_PAUSED);
		audiobook_note_position(state.progress_current_secs, 0, true);
		return;
	}

	audio_pause();
	apply_playback_status(AUDIO_STATUS_PAUSED);
}

// The artist line again, after "Use track artist" has been switched. Not a
// whole refresh_now_playing(): nothing else on the page has changed, and that
// would decode the cover and ask for the lyrics all over again.
void player_refresh_artist(void) {
	if (!song_artist_label) {
		return;
	}
	device_state_t state;
	device_state_get(&state);
	if (state.live || !state.current_file[0]) {
		return;
	}
	scrolltext_set(song_artist_label, metadata_shown_artist(&state.metadata));
	lyrics_head_sync();
	alt_pills_sync();
}

// Public face of refresh_now_playing, for callers that started playback
// through device_state themselves (the library lists hand over a whole
// queue rather than a single file).
void player_refresh_now_playing(void) {
	refresh_now_playing();

	// Playback may have been started by something that also set the mode --
	// the favourites shuffle button forces shuffle on its way in -- so the
	// repeat/shuffle glyph is refreshed here too, not only when it is tapped.
	update_repeat_button();

	device_state_t state;
	device_state_get(&state);
	apply_playback_status(state.status);
}


// ---------------------------------------------------------------------------
// the sheet: dragging the player in and out
// ---------------------------------------------------------------------------

// How far across the screen the drag has to get before letting go opens (or
// closes) it rather than snapping back. A third is enough to feel deliberate
// without demanding the whole width.
#define SHEET_COMMIT_FRACTION 3

#define SHEET_ANIM_MS 220

// Sideways movement past this is a drag, not a tap.
#define DRAG_COMMIT_PX 7

static int sheet_width;
static lv_obj_t *sheet_under; // the page the sheet first slid over

// Where the sheet was when the finger went down, and where the finger was.
static int drag_origin_x;
static lv_point_t drag_start_point;
static bool dragging;

// True once a gesture has moved far enough sideways to count as a drag. Read
// by the tap handlers on the pages behind, so that swiping across a menu tile
// does not also select it.
static bool drag_committed;


static void sheet_anim_x_cb(void *obj, int32_t value) {
	lv_obj_set_x((lv_obj_t *)obj, (int)value);
	// The chevron belongs to the sheet while it moves: ride its edge, and
	// snap back into the page's corner once the sheet is fully away.
	back_btn_translate(value >= sheet_width ? 0 : value);
}

// Moves the sheet to `x` (0 = fully open, sheet_width = fully out of the way).
static void sheet_move_to(int x, bool animate) {
	if (x < 0) {
		x = 0;
	}
	if (x > sheet_width) {
		x = sheet_width;
	}

	// Never race a slide that is still running. A slide left to finish after a
	// new one has started parks the sheet off screen while everything else
	// believes it is open -- the page underneath showing, no status bar, and no
	// way back to the player.
	lv_anim_delete(player_screen, sheet_anim_x_cb);

	if (!animate) {
		lv_obj_set_x(player_screen, x);
		back_btn_translate(x >= sheet_width ? 0 : x);
		return;
	}

	lv_anim_t a;
	lv_anim_init(&a);
	lv_anim_set_var(&a, player_screen);
	lv_anim_set_exec_cb(&a, sheet_anim_x_cb);
	lv_anim_set_values(&a, lv_obj_get_x(player_screen), x);
	lv_anim_set_duration(&a, SHEET_ANIM_MS);
	lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
	lv_anim_start(&a);
}

bool player_sheet_is_open(void) { return sheet_open; }

bool player_sheet_drag_active(void) { return drag_committed; }

void player_sheet_open(bool animate) {
	// Nothing to show while another mode owns the sound: the sheet is about a
	// track this player is playing, and in Bluetooth receiver mode the track is
	// on somebody else's machine. Refusing to open is the honest answer -- an
	// opened sheet would show the last thing played here, paused, over music
	// that is coming out of the jack right now.
	if (btreceiver_is_active()) {
		return;
	}

	if (!sheet_open) {
		// Remember the opener: leaving the player must always land back here,
		// whatever the pages under the sheet did in the meantime.
		sheet_under = lv_screen_active();
	}
	sheet_open = true;
	back_btn_player_mode(true);
	back_btn_player_chevron_hidden(layout_lcd_now);

	// Explicitly the bottom-most thing on the top layer: it covers the page it
	// slides over, while the status bar and the floating back button stay drawn
	// above it, exactly where the page underneath put them. Nothing shared is
	// moved or hidden, so nothing shared slides around during the drag.
	lv_obj_set_hidden(player_screen, false);
	lv_obj_move_background(player_screen);

	// Artwork runs to the top edge here, so the bar steps aside. It is hidden
	// rather than moved, which is why nothing slides during the drag.
	//
	// Album Art Max is the one arrangement that keeps it: with the transport
	// traded for the sleeve, the bar's play/pause mark is the only thing
	// saying which way the hardware key will go, and its row is where the
	// chevron and the format line are aligned from. The chevron moves under
	// it for the same reason (see apply_layout). The words follow the same
	// setting as the sleeve, so they change nothing here either.
	topbar_set_hidden(!(layout_aam_now || layout_lcd_now || player_status_bar));
	player_status_background_apply();
	player_status_color_apply();
	back_btn_player_top_inset(layout_aam_now ? aam_chevron_inset() : player_content_top());
	back_btn_player_ink_inset(layout_aam_now ? AAM_HEAD_END_PAD : 0);
	back_btn_player_mode(true);
	back_btn_player_chevron_hidden(layout_lcd_now);
	if (lyrics_progress > 0) { lyrics_overlay_geometry(); lyrics_header_sync(lyrics_progress == LYRICS_FULL); }

	sheet_move_to(0, animate);
}

static void sheet_hidden_anim_ready_cb(lv_anim_t *a) {
	(void)a;
	if (!sheet_open) {
		lv_obj_set_hidden(player_screen, true);
	}
	// Whatever page the close landed on, the chevron's visibility is settled
	// once more now that the last animation frame has run -- the fix for the
	// chevron flashing on the main menu for a frame on the way back to it.
	back_btn_sync_visibility();
}

void player_sheet_close(bool animate) {
	if (lyrics_offset_editing) popover_close();
	bool was_open = sheet_open;
	sheet_open = false;
	player_status_background_apply();
	player_status_color_apply();
	back_btn_player_ink_inset(0); // the chevron back in the middle of its slot
	back_btn_player_chevron_hidden(false); // the arrangement's hide goes with the sheet
	back_btn_player_mode(false);
	topbar_set_hidden(false);
	// The tab does not travel with the page: coming back to a player with a
	// panel hanging open is not what leaving it looked like.

	// Back where the player was opened from, always: if anything switched the
	// page underneath while the sheet was up, put the opener back.
	if (was_open && sheet_under && lv_screen_active() != sheet_under) {
		switch_screen_no_history(sheet_under);
	}
	// The page underneath stays loaded while the sheet covers it, so nothing
	// tells it to look at its list again.
	medialist_refresh_visible();

	if (!animate) {
		lv_obj_set_x(player_screen, sheet_width);
		back_btn_translate(0);
		lv_obj_set_hidden(player_screen, true);
		back_btn_sync_visibility();
		return;
	}

	lv_anim_t a;
	lv_anim_init(&a);
	lv_anim_set_var(&a, player_screen);
	lv_anim_set_exec_cb(&a, sheet_anim_x_cb);
	lv_anim_set_values(&a, lv_obj_get_x(player_screen), sheet_width);
	lv_anim_set_duration(&a, SHEET_ANIM_MS);
	lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
	lv_anim_set_completed_cb(&a, sheet_hidden_anim_ready_cb);
	lv_anim_start(&a);
}

// Runs from lv_async_call, one tick after the gesture's own events (RELEASED,
// then CLICKED) have all been delivered: the suppression the flag exists for
// has happened by then, and nothing later may still be blocked by it.
static void drag_committed_clear_cb(void *unused) {
	(void)unused;
	drag_committed = false;
}

// One handler for both directions. `opening` is passed as the user data: true
// when the drag starts on something behind the sheet, false when it starts on
// the sheet itself.
static void sheet_drag_cb(lv_event_t *e) {
	bool opening = (bool)(uintptr_t)lv_event_get_user_data(e);
	lv_event_code_t code = lv_event_get_code(e);

	lv_indev_t *indev = lv_indev_active();
	if (!indev) {
		return;
	}

	if (code == LV_EVENT_PRESSED) {
		// A new press: whatever the last one turned into, it is over.
		sheet_leaving_for_queue = false;
		if (opening == sheet_open) {
			return; // dragging the wrong way for the current state
		}

		lv_indev_get_point(indev, &drag_start_point);
		drag_origin_x = opening ? sheet_width : 0;
		dragging = true;

		drag_committed = false;

		if (opening) {
			// It has to be on screen to be dragged, even if only by a pixel.
			lv_obj_set_hidden(player_screen, false);
			lv_obj_move_background(player_screen);
			lv_obj_set_x(player_screen, sheet_width);
		}
		return;
	}

	if (!dragging) {
		return;
	}

	lv_point_t point;
	lv_indev_get_point(indev, &point);
	int dx = point.x - drag_start_point.x;

	if (code == LV_EVENT_PRESSING) {
		// Vertical scrolling must still work: the moment LVGL is scrolling
		// something this press is a scroll, and once the movement reads as
		// vertical it stays a scroll -- no more sideways shimmy of the page
		// during a fast flick.
		if (!drag_committed) {
			if (lv_indev_get_scroll_obj(indev)) {
				dragging = false;
				return;
			}
			int dy = point.y - drag_start_point.y;
			if (LV_ABS(dy) >= DRAG_COMMIT_PX && LV_ABS(dy) > LV_ABS(dx)) {
				dragging = false;
				return;
			}
			if (LV_ABS(dx) < DRAG_COMMIT_PX || LV_ABS(dx) < 2 * LV_ABS(dy)) {
				return;
			}
			drag_committed = true;
		}

		sheet_move_to(drag_origin_x + dx, false);
		return;
	}

	if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
		dragging = false;
		if (sheet_leaving_for_queue) {
			// This press was a held sleeve, and the queue is what it opened. The
			// end of it is not a swipe: the player stays down and the page the
			// hold asked for stays up. The flag goes with the gesture, and the
			// drag flag must not outlive it either -- the queue's rows are what
			// the finger is over now, not the artwork.
			sheet_leaving_for_queue = false;
			lv_async_call(drag_committed_clear_cb, NULL);
			return;
		}

		int travelled = opening ? -dx : dx;
		bool commit = travelled > (sheet_width / SHEET_COMMIT_FRACTION);

		if (opening) {
			commit ? player_sheet_open(true) : player_sheet_close(true);
		} else {
			commit ? player_sheet_close(true) : player_sheet_open(true);
		}

		// The flag must not outlive the gesture. Waiting for the next PRESSED on
		// an attached object is not enough -- the browser list is not one, so
		// every tap on a row after a swipe would be discarded as part of a drag.
		// Deferred rather than cleared here, because the CLICKED event of this
		// same gesture still has to see it.
		lv_async_call(drag_committed_clear_cb, NULL);
	}
}

// The status bar's pull, from the player too.
//
// Every other page pulls a sheet down from the status bar, and this page hides
// the status bar so its artwork can run to the top edge, so there is nothing to
// pull. This strip stands in for it: the same gesture, at the same edge, on a
// piece of the artwork that has nothing else to do. Which sheet it brings is the
// setting in gestures.h -- the control centre in the classic arrangement, Cover
// Flow in the stock one -- exactly as on every other page.
//
// Vertical dominance is required before it engages: a sideways drag across the
// top of the artwork is somebody putting the player away, not somebody reaching
// for the brightness or the records.
static void player_top_sheet_pull_cb(lv_event_t *e) {
	static lv_point_t start;
	static bool tracking;
	static bool engaged;

	lv_indev_t *indev = lv_indev_active();
	if (!indev) {
		return;
	}

	lv_event_code_t code = lv_event_get_code(e);
	if (code == LV_EVENT_PRESSED) {
		lv_indev_get_point(indev, &start);
		tracking = !coverflow_is_open() && !quickpanel_is_open();
		engaged = false;
		return;
	}
	if (!tracking) {
		return;
	}

	lv_point_t p;
	lv_indev_get_point(indev, &p);
	int dy = p.y - start.y;
	int dx = p.x - start.x;

	if (code == LV_EVENT_PRESSING) {
		if (!engaged) {
			int adx = dx < 0 ? -dx : dx;
			if (dy < 6 || dy <= adx) {
				return; // still just a press, or a sideways one
			}
			// A closed library, the setting, or a device busy with something
			// else all say no here, and the finger is left alone.
			if (gestures_stock()) {
				if (!coverflow_drag_begin()) {
					tracking = false;
					return;
				}
			} else {
				quickpanel_drag_begin();
			}
			engaged = true;
		}
		if (gestures_stock()) {
			coverflow_drag_update(dy);
		} else {
			quickpanel_drag_update(dy);
		}
		return;
	}

	if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
		tracking = false;
		if (engaged) {
			engaged = false;
			if (gestures_stock()) {
				coverflow_drag_end();
			} else {
				quickpanel_drag_end();
			}
		}
	}
}

void player_sheet_attach_drag(lv_obj_t *obj, bool opening) {
	if (!obj) {
		return;
	}

	lv_obj_set_clickable(obj, true);
	lv_obj_add_event_cb(obj, sheet_drag_cb, LV_EVENT_PRESSED, (void *)(uintptr_t)opening);
	lv_obj_add_event_cb(obj, sheet_drag_cb, LV_EVENT_PRESSING, (void *)(uintptr_t)opening);
	lv_obj_add_event_cb(obj, sheet_drag_cb, LV_EVENT_RELEASED, (void *)(uintptr_t)opening);
	lv_obj_add_event_cb(obj, sheet_drag_cb, LV_EVENT_PRESS_LOST, (void *)(uintptr_t)opening);
}

// The standard sleeve starts at the visible top of the back chevron, not
// below its touch slot. Derive it from the shell's player position so moving
// the chevron cannot leave the artwork on a different top line.
static vinyl_box_t vinyl_box(void) {
	int title_h = lv_font_get_line_height(bp_title_font());
	int artist_h = lv_font_get_line_height(bp_artist_font());
	int format_h = lv_font_get_line_height(bp_format_label_font());
	int info_h = LV_MAX(title_h + artist_h, COMPACT_FAV_BTN_H + format_h);
	// Unlike the other layouts' circular art, Vinyl keeps its rounded sleeve.
	// Keep the frame clear of wider header badges without resizing it from
	// track to track: reserve room from the settings, not stream quality.
	int side_margin = VINYL_SIDE_MARGIN;
	if (art_shape == PLAYER_ART_VINYL && hires_badge.box &&
		player_hires_position_get(PLAYER_LAYOUT_VINYL) != PLAYER_HIRES_OFF) {
		lv_area_t ink = back_btn_player_ink_bounds();
		side_margin = ink.x1 + hiresbadge_header_width(&hires_badge, lv_area_get_height(&ink)) + bp_header_button_gap();
	}
	return vinyl_layout_box((int)lv_obj_get_width(player_screen),
						 (int)lv_obj_get_height(player_screen), vinyl_deck_height(info_h), side_margin);
}

static void vinyl_paint(void) {
	if (!vinyl_record.disc || !cover_art_group) return;
	lv_color_t rim = lv_color_white();
	vinyl_box_t b = vinyl_box();
	if (cover_panel)
		vinyl_place_sleeve(cover_panel, cover_art_group, &b, (int)lv_obj_get_width(player_screen));
	vinyl_record_apply(&vinyl_record, &b, rim);
	lv_obj_set_style_border_width(cover_art_group, VINYL_ART_BORDER, 0);
	lv_obj_set_style_border_color(cover_art_group, rim, 0);
	lv_obj_set_style_border_opa(cover_art_group, LV_OPA_COVER, 0);
	lv_obj_set_style_radius(cover_art_group, VINYL_ART_RADIUS, 0);
	lv_obj_set_style_radius(cover_img, VINYL_ART_RADIUS - VINYL_ART_BORDER, 0);
	lv_obj_set_style_clip_corner(cover_art_group, true, 0);
	/* The record is a sheet-level object so the sleeve can hide its top, but
	 * its exposed arc ends above the deck. It never reaches the names, seek
	 * bar or transport; keep it behind the sleeve for the tucked-in look. */
	lv_obj_move_background(vinyl_record.disc);
}

static void vinyl_put(void) {
	if (!cover_panel || !player_menu) return;
	vinyl_box_t b = vinyl_box();
	menu_height = (int)lv_obj_get_height(player_screen) - b.deck_y;
	cover_box_h = b.deck_y;
	cover_art_w = cover_art_h = b.art_side;
	lv_obj_set_size(player_menu, cover_box_w, menu_height);
	vinyl_place_sleeve(cover_panel, cover_art_group, &b, (int)lv_obj_get_width(player_screen));
	vinyl_ground_apply(player_screen, player_menu, studio_bg);
	if (below_slider_obj) lv_obj_set_hidden(below_slider_obj, true);
	vinyl_paint();
	placeholder_rescale();
	placeholder_place();
}

// Only re-request the artwork when a badge preference or font actually changes
// how wide the sleeve can be. Its shape and position above the deck stay fixed.
static void vinyl_hires_fit(void) {
	if (!layout_vinyl_now || vinyl_box().art_side == cover_art_w) return;
	vinyl_put();
	if (cover_shown_path[0]) reload_cover(cover_shown_path);
}

static bool vinyl_take_back(void) {
	if (!vinyl_record.disc) return false;
	bool was = !lv_obj_is_hidden(vinyl_record.disc);
	lv_obj_set_hidden(vinyl_record.disc, true);
	if (cover_art_group) {
		lv_obj_set_style_border_width(cover_art_group, 0, 0);
		lv_obj_set_style_radius(cover_art_group, sleeve_radius, 0);
	}
	if (cover_img) lv_obj_set_style_radius(cover_img, sleeve_radius, 0);
	if (player_menu) {
		lv_obj_remove_local_style_prop(player_menu, LV_STYLE_BG_OPA, 0);
		lv_obj_remove_local_style_prop(player_menu, LV_STYLE_BG_IMAGE_OPA, 0);
	}
	if (player_screen) {
		lv_obj_remove_local_style_prop(player_screen, LV_STYLE_BG_COLOR, 0);
		lv_obj_remove_local_style_prop(player_screen, LV_STYLE_BG_OPA, 0);
		lv_obj_remove_local_style_prop(player_screen, LV_STYLE_BG_GRAD_DIR, 0);
		lv_obj_remove_local_style_prop(player_screen, LV_STYLE_BG_IMAGE_OPA, 0);
	}
	if (below_slider_obj) lv_obj_set_hidden(below_slider_obj, live_mode && !live_custom_nav);
	return was;
}

static sticker_box_t sticker_box(void) {
	int title_fh = lv_font_get_line_height(bp_title_font());
	int artist_fh = lv_font_get_line_height(bp_artist_font());
	int album_fh = lv_font_get_line_height(bp_format_label_font());
	int time_fh = lv_font_get_line_height(bp_time_font());
	return sticker_layout_box((int)lv_obj_get_width(player_screen),
							  (int)lv_obj_get_height(player_screen),
							  title_fh, artist_fh, album_fh, time_fh);
}

static void sticker_pills_sync(void) {
	if (!layout_sticker_now || !sticker_up) return;
	if (sticker_view.artist_strip && song_artist_label) {
		const char *t = lv_label_get_text(song_artist_label);
		lv_obj_set_hidden(sticker_view.artist_strip, !t || !t[0]);
	}
	if (sticker_view.queue_pill && queue_position_label) {
		const char *t = lv_label_get_text(queue_position_label);
		lv_obj_set_hidden(sticker_view.queue_pill, !t || !t[0]);
	}
	if (sticker_view.format_pill && format_label) {
		const char *t = lv_label_get_text(format_label);
		lv_obj_set_hidden(sticker_view.format_pill, !t || !t[0]);
	}
	if (sticker_view.album_label) {
		const char *t = lv_label_get_text(sticker_view.album_label);
		lv_obj_set_hidden(sticker_view.album_label, !t || !t[0]);
	}
	if (sticker_view.repeat_disc) {
		lv_obj_set_hidden(sticker_view.repeat_disc, !repeat_btn_obj || lv_obj_is_hidden(repeat_btn_obj));
	}
	if (sticker_view.fav_disc) {
		lv_obj_set_hidden(sticker_view.fav_disc, !fav_btn_obj || lv_obj_is_hidden(fav_btn_obj));
	}
}

static void sticker_seek_fit(void) {
	if (!layout_sticker_now || !sticker_up || !sticker_view.seek_row || !progress_slider) return;
	sticker_box_t b = sticker_box();
	lv_obj_set_size(progress_slider, b.slider_w, STICKER_SLIDER_H);
	lv_obj_align(progress_slider, LV_ALIGN_CENTER, 0, 0);
	if (elapsed_label && lv_obj_get_parent(elapsed_label) == sticker_view.seek_row)
		sticker_align_label_cap(elapsed_label, LV_ALIGN_LEFT_MID, STICKER_SEEK_PAD_H);
	if (remaining_label && lv_obj_get_parent(remaining_label) == sticker_view.seek_row)
		sticker_align_label_cap(remaining_label, LV_ALIGN_RIGHT_MID, -STICKER_SEEK_PAD_H);
}

static void sticker_album_sync(const device_state_t *state) {
	if (!sticker_view.album_label || !state) return;
	const char *album = state->metadata.album;
	if (state->live && (!album || !album[0])) {
		album = state->metadata.genre;
	}
	char shown[sizeof(state->metadata.album) + sizeof(EXPLICIT_MARK)];
	// An album value is its name and its key: 300 bytes in the public API.
	char value[300];
	if (!library_track_album_value(state->current_file, value, sizeof(value))) {
		snprintf(value, sizeof(value), "%s", album ? album : "");
	}
	explicit_decorate(shown, sizeof(shown), album, library_album_explicit(value));
	lv_label_set_text(sticker_view.album_label, shown);
	sticker_pills_sync();
}

static void sticker_paint(void) {
	if (!sticker_view.tilted_cyan || !cover_art_group) return;
	sticker_box_t b = sticker_box();
	int screen_w = (int)lv_obj_get_width(player_screen);
	if (sticker_view.album_label)
		lv_obj_set_style_text_font(sticker_view.album_label, bp_format_label_font(), 0);
	if (cover_panel)
		sticker_place_sleeve(cover_panel, cover_art_group, &b, screen_w);
	sticker_view_apply(&sticker_view, &b, screen_w);
	lv_obj_set_style_border_width(cover_art_group, STICKER_ART_BORDER, 0);
	lv_obj_set_style_border_color(cover_art_group, lv_color_hex(STICKER_PINK_HEX), 0);
	lv_obj_set_style_border_opa(cover_art_group, LV_OPA_COVER, 0);
	lv_obj_set_style_radius(cover_art_group, STICKER_ART_RADIUS, 0);
	if (cover_img)
		lv_obj_set_style_radius(cover_img, STICKER_ART_RADIUS - STICKER_ART_BORDER, 0);
	lv_obj_set_style_clip_corner(cover_art_group, true, 0);
	if (sticker_up) {
		int tw = b.title_w - 12;
		if (tw < 8) tw = 8;
		int aw = b.artist_w - 12;
		if (aw < 8) aw = 8;
		if (song_title_label && lv_obj_get_parent(song_title_label) == sticker_view.title_strip) {
			lv_obj_set_width(song_title_label, tw);
			lv_obj_set_style_max_width(song_title_label, tw, 0);
			sticker_align_label_cap(song_title_label, LV_ALIGN_CENTER, 0);
		}
		if (song_artist_label && lv_obj_get_parent(song_artist_label) == sticker_view.artist_strip) {
			lv_obj_set_width(song_artist_label, aw);
			lv_obj_set_style_max_width(song_artist_label, aw, 0);
			sticker_align_label_cap(song_artist_label, LV_ALIGN_CENTER, 0);
		}
		if (queue_position_label && lv_obj_get_parent(queue_position_label) == sticker_view.queue_pill)
			sticker_align_label_cap(queue_position_label, LV_ALIGN_CENTER, 0);
		if (format_label && lv_obj_get_parent(format_label) == sticker_view.format_pill)
			sticker_align_label_cap(format_label, LV_ALIGN_CENTER, 0);
		if (live_badge && cover_panel && lv_obj_get_parent(live_badge) == cover_panel) {
			int lx = b.art_x - 12;
			if (lx < 4) lx = 4;
			lv_obj_align(live_badge, LV_ALIGN_BOTTOM_LEFT, lx,
						 -(b.deck_y - (b.art_y + b.art_side) + 2));
			lv_obj_move_foreground(live_badge);
		}
		sticker_seek_fit();
	}
}

static void sticker_put(void) {
	if (!cover_panel || !player_menu || !sticker_view.tilted_cyan) return;
	sticker_up = true;
	sticker_box_t b = sticker_box();
	int screen_w = (int)lv_obj_get_width(player_screen);
	const bool compact = bp_is_tempotec_v1();
	menu_height = b.deck_h;
	cover_box_h = b.deck_y;
	cover_art_w = cover_art_h = b.art_side;
	lv_obj_set_size(player_menu, cover_box_w, menu_height);
	/* Hold controls_row at the bottom of player_menu rather than letting
	 * LV_FLEX_ALIGN_START park it behind the tilted title/artist strips. */
	lv_obj_set_flex_align(player_menu, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
	lv_obj_set_style_pad_top(player_menu, 0, 0);
	lv_obj_set_style_pad_bottom(player_menu, STICKER_PAD_BOTTOM, 0);
	lv_obj_set_style_pad_gap(player_menu, 0, 0);
	if (play_btn) {
		lv_obj_set_size(play_btn, STICKER_PLAY_BTN, STICKER_PLAY_BTN);
		if (play_btn_icon) lv_obj_center(play_btn_icon);
	}
	if (prev_btn_obj) {
		lv_obj_set_size(prev_btn_obj, compact ? COMPACT_SKIP_BTN : 76, STICKER_PLAY_BTN);
		if (prev_icon) lv_obj_center(prev_icon);
	}
	if (next_btn_obj) {
		lv_obj_set_size(next_btn_obj, compact ? COMPACT_SKIP_BTN : 76, STICKER_PLAY_BTN);
		if (next_icon) lv_obj_center(next_icon);
	}

	sticker_place_sleeve(cover_panel, cover_art_group, &b, screen_w);
	sticker_ground_apply(player_screen, player_menu, studio_bg);
	sticker_view_set_hidden(&sticker_view, false);

	if (song_info_obj) lv_obj_set_hidden(song_info_obj, true);
	if (wave_box) lv_obj_set_hidden(wave_box, true);
	if (below_slider_obj) lv_obj_set_hidden(below_slider_obj, true);

	if (song_title_label && sticker_view.title_strip) {
		int tw = b.title_w - 12;
		if (tw < 8) tw = 8;
		lv_obj_set_parent(song_title_label, sticker_view.title_strip);
		lv_obj_set_width(song_title_label, tw);
		lv_obj_set_style_max_width(song_title_label, tw, 0);
		lv_obj_set_style_text_align(song_title_label, LV_TEXT_ALIGN_CENTER, 0);
		sticker_align_label_cap(song_title_label, LV_ALIGN_CENTER, 0);
	}
	if (song_artist_label && sticker_view.artist_strip) {
		int aw = b.artist_w - 12;
		if (aw < 8) aw = 8;
		lv_obj_set_parent(song_artist_label, sticker_view.artist_strip);
		lv_obj_set_width(song_artist_label, aw);
		lv_obj_set_style_max_width(song_artist_label, aw, 0);
		lv_obj_set_style_text_align(song_artist_label, LV_TEXT_ALIGN_CENTER, 0);
		sticker_align_label_cap(song_artist_label, LV_ALIGN_CENTER, 0);
	}
	if (queue_position_label && sticker_view.queue_pill) {
		lv_obj_set_parent(queue_position_label, sticker_view.queue_pill);
		lv_obj_set_width(queue_position_label, LV_SIZE_CONTENT);
		lv_obj_set_style_max_width(queue_position_label, 72, 0);
		sticker_align_label_cap(queue_position_label, LV_ALIGN_CENTER, 0);
	}
	if (format_label && sticker_view.format_pill) {
		lv_obj_set_parent(format_label, sticker_view.format_pill);
		lv_obj_set_width(format_label, LV_SIZE_CONTENT);
		lv_obj_set_style_max_width(format_label, 108, 0);
		lv_obj_set_hidden(format_label, false);
		sticker_align_label_cap(format_label, LV_ALIGN_CENTER, 0);
	}
	if (repeat_btn_obj && sticker_view.repeat_disc) {
		lv_obj_set_parent(repeat_btn_obj, sticker_view.repeat_disc);
		lv_obj_center(repeat_btn_obj);
	}
	if (fav_btn_obj && sticker_view.fav_disc) {
		lv_obj_set_parent(fav_btn_obj, sticker_view.fav_disc);
		lv_obj_center(fav_btn_obj);
	}
	if (sticker_view.seek_row) {
		if (elapsed_label) {
			lv_obj_set_parent(elapsed_label, sticker_view.seek_row);
			sticker_align_label_cap(elapsed_label, LV_ALIGN_LEFT_MID, STICKER_SEEK_PAD_H);
		}
		if (remaining_label) {
			lv_obj_set_parent(remaining_label, sticker_view.seek_row);
			sticker_align_label_cap(remaining_label, LV_ALIGN_RIGHT_MID, -STICKER_SEEK_PAD_H);
		}
		if (progress_slider) {
			if (lv_obj_get_parent(progress_slider) == player_menu)
				sticker_slider_index = lv_obj_get_index(progress_slider);
			lv_obj_set_parent(progress_slider, sticker_view.seek_row);
			lv_obj_set_size(progress_slider, b.slider_w, STICKER_SLIDER_H);
			lv_obj_align(progress_slider, LV_ALIGN_CENTER, 0, 0);
		}
		lv_obj_set_hidden(sticker_view.seek_row, live_mode);
	}
	// On a stream the repeat disc in the bottom-left corner is gone, while the
	// top-right corner belongs to the tilted format sticker and the centre to
	// the radio mark. Park the red LIVE pill in that free corner over the
	// sleeve rather than clipped inside it.
	if (live_badge && cover_panel) {
		lv_obj_set_parent(live_badge, cover_panel);
		lv_obj_set_style_pad_hor(live_badge, 8, 0);
		lv_obj_set_style_pad_ver(live_badge, 3, 0);
		lv_obj_set_style_radius(live_badge, LV_RADIUS_CIRCLE, 0);
	}

	sticker_paint();
	set_over_cover(chrome_over_cover);
	paint_progress_tint();
	paint_play_button();
	paint_overflow_tint();
	update_repeat_button();
	update_fav_button();
	update_queue_position();
	sticker_pills_sync();
	placeholder_rescale();
	placeholder_place();
	if (live_badge && lv_obj_get_parent(live_badge) == cover_panel)
		lv_obj_move_foreground(live_badge);
}

static bool sticker_take_back(void) {
	if (!sticker_up) return false;
	sticker_up = false;
	sticker_view_set_hidden(&sticker_view, true);
	const bool compact = bp_is_tempotec_v1();

	if (live_badge && cover_art_group && lv_obj_get_parent(live_badge) != cover_art_group) {
		lv_obj_set_parent(live_badge, cover_art_group);
		lv_obj_set_style_pad_hor(live_badge, 10, 0);
		lv_obj_set_style_pad_ver(live_badge, 5, 0);
		lv_obj_set_style_radius(live_badge, 6, 0);
		lyrics_shift(live_badge, 0);
		lv_obj_align(live_badge, LV_ALIGN_TOP_RIGHT, -BADGE_INSET, BADGE_INSET);
		lv_obj_move_foreground(live_badge);
	}

	if (cover_art_group) {
		lv_obj_set_style_border_width(cover_art_group, 0, 0);
		lv_obj_set_style_radius(cover_art_group, sleeve_radius, 0);
	}
	if (cover_img) lv_obj_set_style_radius(cover_img, sleeve_radius, 0);
	if (player_menu) {
		lv_obj_remove_local_style_prop(player_menu, LV_STYLE_BG_OPA, 0);
		lv_obj_remove_local_style_prop(player_menu, LV_STYLE_BG_IMAGE_OPA, 0);
		lv_obj_set_flex_align(player_menu, backdrop_full ? LV_FLEX_ALIGN_START : LV_FLEX_ALIGN_CENTER,
							  LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
		lv_obj_set_style_pad_ver(player_menu, menu_pad_ver, 0);
		if (backdrop_full)
			lv_obj_set_style_pad_bottom(player_menu, COMPACT_DECK_PAD_BOTTOM, 0);
		lv_obj_set_style_pad_gap(player_menu, menu_gap, 0);
	}
	if (player_screen) {
		lv_obj_remove_local_style_prop(player_screen, LV_STYLE_BG_COLOR, 0);
		lv_obj_remove_local_style_prop(player_screen, LV_STYLE_BG_OPA, 0);
		lv_obj_remove_local_style_prop(player_screen, LV_STYLE_BG_GRAD_DIR, 0);
		lv_obj_remove_local_style_prop(player_screen, LV_STYLE_BG_IMAGE_OPA, 0);
	}
	if (song_title_label && song_text_obj) {
		lv_obj_set_parent(song_title_label, song_text_obj);
		lv_obj_move_to_index(song_title_label, 0);
		lv_obj_set_width(song_title_label, lv_pct(100));
		lv_obj_set_style_max_width(song_title_label, LV_COORD_MAX, 0);
		lv_obj_set_pos(song_title_label, 0, 0);
		lv_obj_remove_local_style_prop(song_title_label, LV_STYLE_TEXT_OPA, 0);
		lv_obj_remove_local_style_prop(song_title_label, LV_STYLE_TEXT_ALIGN, 0);
		lv_obj_remove_local_style_prop(song_title_label, LV_STYLE_ALIGN, 0);
	}
	if (song_artist_label && song_text_obj) {
		lv_obj_set_parent(song_artist_label, song_text_obj);
		lv_obj_move_to_index(song_artist_label, 1);
		lv_obj_set_width(song_artist_label, lv_pct(100));
		lv_obj_set_style_max_width(song_artist_label, LV_COORD_MAX, 0);
		lv_obj_set_pos(song_artist_label, 0, 0);
		lv_obj_remove_local_style_prop(song_artist_label, LV_STYLE_TEXT_OPA, 0);
		lv_obj_remove_local_style_prop(song_artist_label, LV_STYLE_TEXT_ALIGN, 0);
		lv_obj_remove_local_style_prop(song_artist_label, LV_STYLE_ALIGN, 0);
	}
	if (fav_btn_obj && song_side_obj) {
		lv_obj_set_parent(fav_btn_obj, song_side_obj);
		lv_obj_move_to_index(fav_btn_obj, 0);
		lv_obj_set_pos(fav_btn_obj, 0, 0);
		lv_obj_remove_local_style_prop(fav_btn_obj, LV_STYLE_ALIGN, 0);
	}
	if (format_label && song_side_obj) {
		lv_obj_set_parent(format_label, song_side_obj);
		lv_obj_move_to_index(format_label, 1);
		lv_obj_set_pos(format_label, 0, 0);
		lv_obj_remove_local_style_prop(format_label, LV_STYLE_TEXT_OPA, 0);
		lv_obj_remove_local_style_prop(format_label, LV_STYLE_WIDTH, 0);
		lv_obj_remove_local_style_prop(format_label, LV_STYLE_MAX_WIDTH, 0);
		lv_obj_remove_local_style_prop(format_label, LV_STYLE_ALIGN, 0);
	}
	if (repeat_btn_obj && controls_row) {
		lv_obj_set_parent(repeat_btn_obj, controls_row);
		lv_obj_move_to_index(repeat_btn_obj, 0);
		lv_obj_align(repeat_btn_obj, LV_ALIGN_LEFT_MID, 0, 0);
	}
	if (below_slider_obj) {
		if (elapsed_label) {
			lv_obj_set_parent(elapsed_label, below_slider_obj);
			lv_obj_move_to_index(elapsed_label, 0);
			lv_obj_set_align(elapsed_label, LV_ALIGN_LEFT_MID);
			lv_obj_set_pos(elapsed_label, 0, 0);
		}
		if (remaining_label) {
			lv_obj_set_parent(remaining_label, below_slider_obj);
			lv_obj_move_to_index(remaining_label, 1);
			lv_obj_set_align(remaining_label, LV_ALIGN_RIGHT_MID);
			lv_obj_set_pos(remaining_label, 0, 0);
		}
		if (queue_position_label) {
			lv_obj_set_parent(queue_position_label, below_slider_obj);
			lv_obj_move_to_index(queue_position_label, 2);
			lv_obj_remove_local_style_prop(queue_position_label, LV_STYLE_TEXT_OPA, 0);
			lv_obj_remove_local_style_prop(queue_position_label, LV_STYLE_WIDTH, 0);
			lv_obj_remove_local_style_prop(queue_position_label, LV_STYLE_MAX_WIDTH, 0);
			lv_obj_set_align(queue_position_label, LV_ALIGN_CENTER);
			lv_obj_set_pos(queue_position_label, 0, 0);
		}
		lv_obj_set_hidden(below_slider_obj, live_mode && !live_custom_nav);
	}
	if (progress_slider && player_menu) {
		lv_obj_set_parent(progress_slider, player_menu);
		lv_obj_move_to_index(progress_slider, sticker_slider_index);
		lv_obj_set_size(progress_slider, compact_progress_width > 0 ? compact_progress_width : lv_pct(100),
						PROGRESS_TRACK_HEIGHT);
		lv_obj_remove_local_style_prop(progress_slider, LV_STYLE_ALIGN, 0);
		lv_obj_set_pos(progress_slider, 0, 0);
		aam_slider_style(false);
	}
	if (play_btn) {
		lv_obj_set_size(play_btn, compact ? COMPACT_PLAY_BTN : 84, compact ? COMPACT_PLAY_BTN : 84);
		lv_obj_set_style_border_width(play_btn, 0, 0);
		lv_obj_remove_local_style_prop(play_btn, LV_STYLE_PAD_TOP, 0);
		lv_obj_remove_local_style_prop(play_btn, LV_STYLE_PAD_BOTTOM, 0);
		lv_obj_remove_local_style_prop(play_btn, LV_STYLE_PAD_LEFT, 0);
		lv_obj_remove_local_style_prop(play_btn, LV_STYLE_PAD_RIGHT, 0);
		if (play_btn_icon) lv_obj_center(play_btn_icon);
	}
	if (prev_btn_obj) {
		lv_obj_set_size(prev_btn_obj, compact ? COMPACT_SKIP_BTN : 76, compact ? COMPACT_SKIP_BTN : 76);
		if (prev_icon) lv_obj_center(prev_icon);
	}
	if (next_btn_obj) {
		lv_obj_set_size(next_btn_obj, compact ? COMPACT_SKIP_BTN : 76, compact ? COMPACT_SKIP_BTN : 76);
		if (next_icon) lv_obj_center(next_icon);
	}
	if (speed_btn_label)
		lv_obj_remove_local_style_prop(speed_btn_label, LV_STYLE_TEXT_COLOR, 0);
	set_over_cover(chrome_over_cover);
	paint_transport_tint();
	update_fav_button();
	update_queue_position();
	return true;
}

// ---------------------------------------------------------------------------
// LCD: the mono/LCD readout.
//
// One set of margins and one rhythm (see docs/previews/now-playing-portrait-grid.png):
// the shell's status bar, a hairline under it, the sleeve at the left margin
// with the track's three names pitched down its right edge, two 7-segment
// clocks flush to the two margins, a bar of progress dots, a dotted rule, and
// a foot carrying the next track and the format line. The transport is not on
// the page: the physical keys are the transport, and a double tap on the
// sleeve's halves steps as it does in Album Art Max.
//
// The clocks, the dot bar and the rule are drawn rather than built out of
// objects: the segments relight on every tick of the clock, and one object
// repainting itself in its own DRAW_MAIN pass -- the screensaver's tape deck
// draws its plate the same way -- is cheaper than a hundred children laid out
// again. The colours are read at draw time, so a new palette repaints them
// through the invalidate that follows it.
// ---------------------------------------------------------------------------

// The unlit segments are a 17% mix of the ink into the ground, hairlines a
// 45% one, the sleeve's own line 35%: the mock's greys, on the theme in force.
#define LCD_DIM_OPA 43
#define LCD_HAIRLINE_OPA 115
#define LCD_SLEEVE_LINE_OPA 89
// How far into the ground the empty sleeve's square is tinted, so a track
// with no artwork still reads as a frame of the palette in force.
#define LCD_EMPTY_SLEEVE_OPA 24

// The concept's own readout, and its dark: the paper the mock drew on, and
// the same contrast the other way round. These are the palette the
// "paper"/"night" answer draws with, independently of the theme.
#define LCD_PAPER_BG_HEX 0xcbcbcb
#define LCD_PAPER_INK_HEX 0x101010
#define LCD_NIGHT_BG_HEX 0x141414
#define LCD_NIGHT_INK_HEX 0xebebeb

static lv_obj_t *lcd_bar_rule;   // the hairline under the shell's bar
static lv_obj_t *lcd_ground_obj; // the page's own ground, on the fixed palettes
static lv_obj_t *lcd_clock_l;    // elapsed, drawn as segments
static lv_obj_t *lcd_clock_r;    // remaining, drawn as segments
static lv_obj_t *lcd_dots;       // the progress bar, and the seek slider's host
static lv_obj_t *lcd_rule;       // the dotted rule
static lv_obj_t *lcd_next_tag;   // NEXT, in its fixed column
static lv_obj_t *lcd_next;       // the next track's name, scrolled when long
static lv_obj_t *lcd_album;      // the album, the third name
static int lcd_dots_filled = -1; // where the playhead was last drawn, in dots
static int lcd_slider_index;     // the bar's place in the deck, for the way back
static char lcd_clock_text[2][16];
static int lcd_clock_h[2];       // the height each clock is drawn at

// The palette in force: the theme's own, or the concept's paper and night.
// The greys -- unlit segments, hairlines, the sleeve's line -- are mixes of
// these two, so one answer each drives the whole page.
static lv_color_t lcd_ink(void) {
	if (lcd_colors == PLAYER_LCD_COLORS_PAPER) {
		return lv_color_hex(LCD_PAPER_INK_HEX);
	}
	if (lcd_colors == PLAYER_LCD_COLORS_NIGHT) {
		return lv_color_hex(LCD_NIGHT_INK_HEX);
	}
	return theme()->text_primary;
}
static lv_color_t lcd_ground(void) {
	if (lcd_colors == PLAYER_LCD_COLORS_PAPER) {
		return lv_color_hex(LCD_PAPER_BG_HEX);
	}
	if (lcd_colors == PLAYER_LCD_COLORS_NIGHT) {
		return lv_color_hex(LCD_NIGHT_BG_HEX);
	}
	return theme()->screen_bg;
}
// The played dots' colour: the theme's accent while the page follows the
// theme, the ink itself on the concept's paper and night (the mock drew them
// in one colour).
static lv_color_t lcd_accent(void) { return lcd_colors == PLAYER_LCD_COLORS_THEME ? theme()->accent : lcd_ink(); }
static lv_color_t lcd_dim(void) { return lv_color_mix(lcd_ink(), lcd_ground(), LCD_DIM_OPA); }
static lv_color_t lcd_hairline(void) { return lv_color_mix(lcd_ink(), lcd_ground(), LCD_HAIRLINE_OPA); }

// How far a glyph's cap top sits under its line's top: the labels stand on
// cap tops, so that a change of face cannot float them off the band they
// belong to.
static int lcd_cap_top(const lv_font_t *font) {
	if (!font) {
		return 0;
	}
	int line = lv_font_get_line_height(font);
	lv_font_glyph_dsc_t g;
	if (lv_font_get_glyph_dsc(font, &g, 'H', 0) && g.box_h > 0) {
		return line - font->base_line - (int)g.box_h - (int)g.ofs_y;
	}
	return 0;
}

static int lcd_cap_height(const lv_font_t *font) {
	lv_font_glyph_dsc_t g;
	if (font && lv_font_get_glyph_dsc(font, &g, 'H', 0) && g.box_h > 0) {
		return (int)g.box_h;
	}
	return font ? lv_font_get_line_height(font) / 2 : 8;
}

// The page's bands, at the faces in force.
static lcd_box_t lcd_box(void) {
	int screen_w = player_screen ? (int)lv_obj_get_width(player_screen) : 0;
	int screen_h = player_screen ? (int)lv_obj_get_height(player_screen) : 0;
	if (screen_w <= 0) {
		screen_w = bp_screen_w();
	}
	if (screen_h <= 0) {
		screen_h = bp_screen_h();
	}
	return lcd_layout_box(screen_w, screen_h, lcd_cap_height(&font_ui_16), lcd_cap_height(&font_ui_14));
}

static void lcd_rect(lv_layer_t *layer, lv_draw_rect_dsc_t *dsc, int x, int y, int w, int h) {
	if (w <= 0 || h <= 0) {
		return;
	}
	lv_area_t r = {x, y, x + w - 1, y + h - 1};
	lv_draw_rect(layer, dsc, &r);
}

// One digit of the deck, all seven cells drawn: a segment is its unlit parts
// as much as its lit ones, which is what makes it read as a deck rather than
// as seven bars.
static void lcd_digit_paint(lv_layer_t *layer, lv_draw_rect_dsc_t *dsc, int x, int y, int h, char ch,
			    const lcd_seg_metrics_t *m) {
	static const char *SEGS[10] = {"abcdef", "bc", "abged", "abgcd", "fgbc",
				       "afgcd", "afgedc", "abc", "abcdefg", "abcdfg"
				      };
	if (ch < '0' || ch > '9') {
		return;
	}
	const char *lit = SEGS[ch - '0'];
	int t = m->stroke, w = m->cell, g = m->air;
	int ya = y, yg = y + (h - t) / 2, yd = y + h - t;
	const struct {
		char key;
		int x, y, w, h;
	} cells[7] = {
		{'a', x, ya, w, t},           {'g', x, yg, w, t},           {'d', x, yd, w, t},
		{'f', x, ya + t + g, t, yg - g - ya - t - g}, {'b', x + w - t, ya + t + g, t, yg - g - ya - t - g},
		{'e', x, yg + t + g, t, yd - g - yg - t - g}, {'c', x + w - t, yg + t + g, t, yd - g - yg - t - g},
	};
	for (int i = 0; i < 7; i++) {
		dsc->bg_color = strchr(lit, cells[i].key) ? lcd_ink() : lcd_dim();
		lcd_rect(layer, dsc, cells[i].x, cells[i].y, cells[i].w, cells[i].h);
	}
}

static void lcd_clock_paint(lv_event_t *e) {
	lv_obj_t *obj = lv_event_get_target_obj(e);
	if (!lcd_up || (obj != lcd_clock_l && obj != lcd_clock_r)) {
		return;
	}
	int which = obj == lcd_clock_r ? 1 : 0;
	const char *text = lcd_clock_text[which];
	int h = lcd_clock_h[which];
	if (!text[0] || h < 1) {
		return;
	}
	lv_layer_t *layer = lv_event_get_layer(e);
	lv_area_t a;
	lv_obj_get_coords(obj, &a);
	lcd_seg_metrics_t m = lcd_seg_metrics(h);
	lv_draw_rect_dsc_t dsc;
	lv_draw_rect_dsc_init(&dsc);
	dsc.bg_opa = LV_OPA_COVER;
	dsc.border_width = 0;
	dsc.shadow_width = 0;

	int x = a.x1, y = a.y1;
	for (const char *c = text; *c; c++) {
		if (*c == ':') {
			dsc.bg_color = lcd_ink();
			lcd_rect(layer, &dsc, x, y + h / 3 - m.stroke / 2, m.colon, m.stroke);
			lcd_rect(layer, &dsc, x, y + 2 * h / 3 - m.stroke / 2, m.colon, m.stroke);
			x += m.colon + m.cell_gap;
		} else if (*c == '-') {
			dsc.bg_color = lcd_ink();
			lcd_rect(layer, &dsc, x, y + h / 2 - m.stroke / 2, m.minus, m.stroke);
			x += m.minus + m.cell_gap;
		} else {
			lcd_digit_paint(layer, &dsc, x, y, h, *c, &m);
			x += m.cell + m.cell_gap;
		}
	}
}

static void lcd_dots_paint(lv_event_t *e) {
	if (!lcd_up) {
		return;
	}
	lv_layer_t *layer = lv_event_get_layer(e);
	lv_area_t a;
	lv_obj_get_coords(lv_event_get_target_obj(e), &a);
	int screen_w = (int)lv_obj_get_width(player_screen);
	lv_draw_rect_dsc_t dsc;
	lv_draw_rect_dsc_init(&dsc);
	dsc.bg_opa = LV_OPA_COVER;
	dsc.border_width = 0;
	dsc.shadow_width = 0;
	// The host stands LCD_DOTS_REACH taller than the band on each side -- the
	// thumb's room -- so the dots themselves are drawn down its middle.
	for (int i = 0; i < LCD_DOTS; i++) {
		dsc.bg_color = i < lcd_dots_filled ? lcd_accent() : lcd_dim();
		int x = lcd_dot_x(screen_w, i);
		lcd_rect(layer, &dsc, a.x1 + x, a.y1 + LCD_DOTS_REACH, LCD_DOT, LCD_DOT);
	}
}

static void lcd_rule_paint(lv_event_t *e) {
	if (!lcd_up) {
		return;
	}
	lv_layer_t *layer = lv_event_get_layer(e);
	lv_area_t a;
	lv_obj_get_coords(lv_event_get_target_obj(e), &a);
	lv_draw_rect_dsc_t dsc;
	lv_draw_rect_dsc_init(&dsc);
	dsc.bg_opa = LV_OPA_COVER;
	dsc.border_width = 0;
	dsc.shadow_width = 0;
	dsc.bg_color = lcd_hairline();
	for (int x = a.x1; x <= a.x2; x += 2) {
		lcd_rect(layer, &dsc, x, a.y1, 1, 1);
	}
}

// One object per role, built once and hidden in every other arrangement, as
// AAM's header row and Studio's panel are. The labels that carry live text are
// the page's own; the names are the deck's, reparented in and out like AAM's
// strip does.
static void lcd_build(void) {
	lcd_ground_obj = lv_obj_create(player_screen);
	lv_obj_remove_style_all(lcd_ground_obj);
	lv_obj_set_size(lcd_ground_obj, bp_screen_w(), bp_screen_h());
	lv_obj_set_pos(lcd_ground_obj, 0, 0);
	lv_obj_set_scrollable(lcd_ground_obj, false);
	lv_obj_set_clickable(lcd_ground_obj, false);
	lv_obj_set_hidden(lcd_ground_obj, true);
	lv_obj_move_background(lcd_ground_obj);

	lcd_bar_rule = lv_obj_create(player_screen);
	lv_obj_remove_style_all(lcd_bar_rule);
	lv_obj_set_size(lcd_bar_rule, bp_screen_w(), LCD_HAIRLINE_H);
	lv_obj_set_pos(lcd_bar_rule, 0, 0);
	lv_obj_set_clickable(lcd_bar_rule, false);
	lv_obj_set_scrollable(lcd_bar_rule, false);
	lv_obj_set_hidden(lcd_bar_rule, true);

	lcd_clock_l = lv_obj_create(player_screen);
	lv_obj_remove_style_all(lcd_clock_l);
	lv_obj_set_scrollable(lcd_clock_l, false);
	lv_obj_set_clickable(lcd_clock_l, false);
	lv_obj_set_hidden(lcd_clock_l, true);
	lv_obj_add_event_cb(lcd_clock_l, lcd_clock_paint, LV_EVENT_DRAW_MAIN, NULL);

	lcd_clock_r = lv_obj_create(player_screen);
	lv_obj_remove_style_all(lcd_clock_r);
	lv_obj_set_scrollable(lcd_clock_r, false);
	lv_obj_set_clickable(lcd_clock_r, false);
	lv_obj_set_hidden(lcd_clock_r, true);
	lv_obj_add_event_cb(lcd_clock_r, lcd_clock_paint, LV_EVENT_DRAW_MAIN, NULL);

	// The dots' host spans the page's width so the dots need no offset of
	// their own; the seek slider stands over them with transparent parts,
	// the band being the thing looked at and the reach the thing touched.
	lcd_dots = lv_obj_create(player_screen);
	lv_obj_remove_style_all(lcd_dots);
	lv_obj_set_scrollable(lcd_dots, false);
	lv_obj_set_clickable(lcd_dots, false);
	lv_obj_set_hidden(lcd_dots, true);
	lv_obj_add_event_cb(lcd_dots, lcd_dots_paint, LV_EVENT_DRAW_MAIN, NULL);

	lcd_rule = lv_obj_create(player_screen);
	lv_obj_remove_style_all(lcd_rule);
	lv_obj_set_scrollable(lcd_rule, false);
	lv_obj_set_clickable(lcd_rule, false);
	lv_obj_set_hidden(lcd_rule, true);
	lv_obj_add_event_cb(lcd_rule, lcd_rule_paint, LV_EVENT_DRAW_MAIN, NULL);

	lcd_next_tag = lv_label_create(player_screen);
	lv_label_set_text(lcd_next_tag, "NEXT");
	lv_obj_set_style_text_font(lcd_next_tag, &font_ui_14, 0);
	lv_obj_set_clickable(lcd_next_tag, false);
	lv_obj_set_hidden(lcd_next_tag, true);

	lcd_next = lv_label_create(player_screen);
	scrolltext_apply(lcd_next);
	lv_obj_set_style_text_font(lcd_next, &font_ui_14, 0);
	lv_obj_set_clickable(lcd_next, false);
	lv_obj_set_hidden(lcd_next, true);

	lcd_album = lv_label_create(player_screen);
	scrolltext_apply(lcd_album);
	lv_obj_set_style_text_font(lcd_album, &font_ui_16, 0);
	lv_obj_set_clickable(lcd_album, false);
	lv_obj_set_hidden(lcd_album, true);
}

// The page's own colouring: the hairline's mix, the sleeve's line, and the
// ink the borrowed labels stand in. The drawn pieces re-read the theme in
// their own draw callbacks; these are the properties a style carries.
static void lcd_paint(void) {
	if (!lcd_up) {
		return;
	}
	// Paper and Night paint their own page: without this the ink is drawn on
	// the theme's screen background, and dark-on-dark was the "paper" the
	// device showed. Theme mode keeps the theme's own ground and glass.
	if (lcd_ground_obj) {
		bool own = lcd_colors != PLAYER_LCD_COLORS_THEME;
		lv_obj_set_style_bg_color(lcd_ground_obj, lcd_ground(), 0);
		lv_obj_set_style_bg_opa(lcd_ground_obj, LV_OPA_COVER, 0);
		lv_obj_set_hidden(lcd_ground_obj, !own);
		if (own) {
			lv_obj_move_background(lcd_ground_obj);
		}
	}
	if (lcd_bar_rule) {
		lv_obj_set_style_bg_color(lcd_bar_rule, lcd_hairline(), 0);
		lv_obj_set_style_bg_opa(lcd_bar_rule, LV_OPA_COVER, 0);
	}
	if (cover_art_group) {
		lv_obj_set_style_border_width(cover_art_group, 1, 0);
		lv_obj_set_style_border_color(cover_art_group, lv_color_mix(lcd_ink(), lcd_ground(), LCD_SLEEVE_LINE_OPA), 0);
		lv_obj_set_style_border_opa(cover_art_group, LV_OPA_COVER, 0);
		lv_obj_set_style_radius(cover_art_group, 0, 0);
		lv_obj_set_style_clip_corner(cover_art_group, false, 0);
		// The empty square is a frame of the palette in force, not the
		// theme's cover colour (which the paper and night palettes displace).
		lv_obj_set_style_bg_color(cover_art_group, lv_color_mix(lcd_ink(), lcd_ground(), LCD_EMPTY_SLEEVE_OPA), 0);
	}
	lv_obj_t *const inked[] = {lcd_next_tag, lcd_next, lcd_album, song_title_label, song_artist_label, format_label};
	for (size_t i = 0; i < sizeof(inked) / sizeof(inked[0]); i++) {
		if (inked[i]) {
			lv_obj_set_style_text_color(inked[i], lcd_ink(), 0);
		}
	}
	if (lcd_clock_l) lv_obj_invalidate(lcd_clock_l);
	if (lcd_clock_r) lv_obj_invalidate(lcd_clock_r);
	if (lcd_dots) lv_obj_invalidate(lcd_dots);
	if (lcd_rule) lv_obj_invalidate(lcd_rule);
}

// The two clocks: the deck's own labels have just been written by
// set_progress_label, and the segments redraw the same words. A clock whose
// pair is wider than the row is drawn shorter, centred in its band, rather
// than squeezing the other clock or running past the margin.
static void lcd_clock_update(void) {
	if (!lcd_clock_l || !lcd_clock_r || !player_screen) {
		return;
	}
	const char *left = elapsed_label ? lv_label_get_text(elapsed_label) : "0:00";
	const char *right = remaining_label ? lv_label_get_text(remaining_label) : "0:00";
	lcd_box_t b = lcd_box();
	int screen_w = (int)lv_obj_get_width(player_screen);
	int avail = screen_w - 2 * LCD_MARGIN;
	int h = lcd_clock_fit(avail, left, right, LCD_CLOCK_MIN, b.clock_h, LCD_CLOCK_GAP_MIN);
	if (h < 1) {
		h = 1;
	}
	int dy = (b.clock_h - h) / 2;

	bool changed = strcmp(lcd_clock_text[0], left) != 0 || strcmp(lcd_clock_text[1], right) != 0 ||
		       lcd_clock_h[0] != h || lcd_clock_h[1] != h;
	if (!changed) {
		return;
	}
	snprintf(lcd_clock_text[0], sizeof(lcd_clock_text[0]), "%s", left);
	snprintf(lcd_clock_text[1], sizeof(lcd_clock_text[1]), "%s", right);
	lcd_clock_h[0] = h;
	lcd_clock_h[1] = h;

	int lw = lcd_seg_width(h, left);
	int rw = lcd_seg_width(h, right);
	lv_obj_set_size(lcd_clock_l, lw, h);
	lv_obj_set_pos(lcd_clock_l, LCD_MARGIN, b.clock_y + dy);
	lv_obj_set_size(lcd_clock_r, rw, h);
	lv_obj_set_pos(lcd_clock_r, screen_w - LCD_MARGIN - rw, b.clock_y + dy);
	lv_obj_invalidate(lcd_clock_l);
	lv_obj_invalidate(lcd_clock_r);
}

// The playhead, in dots. Idempotent: the poll asks on every tick.
static void lcd_progress_apply(int value) {
	if (!lcd_dots) {
		return;
	}
	int filled = LCD_DOTS * value / 1000;
	if (filled < 0) {
		filled = 0;
	}
	if (filled > LCD_DOTS) {
		filled = LCD_DOTS;
	}
	if (filled == lcd_dots_filled) {
		return;
	}
	lcd_dots_filled = filled;
	lv_obj_invalidate(lcd_dots);
}

// Where the pieces stand: the hairline, the clocks, the dots, the rule, the
// three names and the foot. Called from the geometry, so it runs before the
// widgets have been moved here on the way in and after they have been put
// back on the way out.
static void lcd_place(void) {
	if (!lcd_bar_rule || !player_screen) {
		return;
	}
	lcd_box_t b = lcd_box();
	int screen_w = (int)lv_obj_get_width(player_screen);

	lv_obj_set_size(lcd_bar_rule, screen_w, LCD_HAIRLINE_H);
	lv_obj_set_pos(lcd_bar_rule, 0, 0);
	// The dots' host is the band plus a thumb's room on each side (the way to
	// an object is through its parent, see aam_place); the band itself is
	// drawn down the middle of it, and the slider fills it whole.
	lv_obj_set_size(lcd_dots, screen_w, LCD_DOT + 2 * LCD_DOTS_REACH);
	lv_obj_set_pos(lcd_dots, 0, b.dots_y - LCD_DOTS_REACH);
	lv_obj_set_size(lcd_rule, screen_w - 2 * LCD_MARGIN, 1);
	lv_obj_set_pos(lcd_rule, LCD_MARGIN, b.rule_y);

	// The three names, standing on cap tops: the fonts are the arrangement's
	// own, so their metrics are read off the labels themselves.
	if (song_title_label && lv_obj_get_parent(song_title_label) == player_screen) {
		const lv_font_t *font = lv_obj_get_style_text_font(song_title_label, 0);
		lv_obj_set_width(song_title_label, screen_w - b.text_x - LCD_MARGIN);
		lv_obj_set_style_max_width(song_title_label, screen_w - b.text_x - LCD_MARGIN, 0);
		lv_obj_set_pos(song_title_label, b.text_x, b.title_y - lcd_cap_top(font));
	}
	if (song_artist_label && lv_obj_get_parent(song_artist_label) == player_screen) {
		const lv_font_t *font = lv_obj_get_style_text_font(song_artist_label, 0);
		lv_obj_set_width(song_artist_label, screen_w - b.text_x - LCD_MARGIN);
		lv_obj_set_style_max_width(song_artist_label, screen_w - b.text_x - LCD_MARGIN, 0);
		lv_obj_set_pos(song_artist_label, b.text_x, b.artist_y - lcd_cap_top(font));
	}
	if (lcd_album) {
		const lv_font_t *font = lv_obj_get_style_text_font(lcd_album, 0);
		lv_obj_set_width(lcd_album, screen_w - b.text_x - LCD_MARGIN);
		lv_obj_set_style_max_width(lcd_album, screen_w - b.text_x - LCD_MARGIN, 0);
		lv_obj_set_pos(lcd_album, b.text_x, b.album_y - lcd_cap_top(font));
	}
	lcd_foot_fit();
}

// The foot: NEXT in its fixed column, the next track beside it, and the
// format line against the right margin, all on one cap top. The name gets
// what the format line does not take -- measured from the words themselves,
// because a long "16/44.1 FLAC" is room the name loses, not a constant.
static void lcd_foot_fit(void) {
	if (!lcd_next_tag || !lcd_next || !player_screen || !layout_lcd_now) {
		return;
	}
	lcd_box_t b = lcd_box();
	int screen_w = (int)lv_obj_get_width(player_screen);
	int right = screen_w - LCD_MARGIN;

	const lv_font_t *small = lv_obj_get_style_text_font(lcd_next_tag, 0);
	int cap_dy = -lcd_cap_top(small);
	lv_obj_set_pos(lcd_next_tag, LCD_MARGIN, b.foot_y + cap_dy);

	int format_w = aam_text_width(format_label);
	int name_right = format_w > 0 ? right - format_w - 8 : right;
	int name_w = name_right - b.next_x;
	if (name_w < 40) {
		name_w = 40; // too narrow to read: scroll, as the names beside the sleeve do
	}
	lv_obj_set_width(lcd_next, name_w);
	lv_obj_set_style_max_width(lcd_next, name_w, 0);
	lv_obj_set_pos(lcd_next, b.next_x, b.foot_y + cap_dy);

	if (format_label && lv_obj_get_parent(format_label) == player_screen) {
		lv_obj_set_width(format_label, LV_SIZE_CONTENT);
		lv_obj_set_style_max_width(format_label, LV_COORD_MAX, 0);
		int w = aam_text_width(format_label);
		lv_obj_set_pos(format_label, right - w, b.foot_y + cap_dy);
	}
}

// The next track's name. The queue is asked, not remembered: the mode, the
// queue's own edits and the track just finished all change the answer, and
// every one of them ends here. A station has no next; the row goes away.
static void lcd_next_sync(void) {
	if (!lcd_next) {
		return;
	}
	if (!layout_lcd_now || live_mode) {
		scrolltext_set(lcd_next, "");
		return;
	}
	char next[512];
	char title[300];
	title[0] = '\0';
	if (playlist_peek_auto(next, sizeof(next))) {
		if (!library_track_title(next, title, sizeof(title)) || !title[0]) {
			const char *slash = strrchr(next, '/');
			snprintf(title, sizeof(title), "%s", slash ? slash + 1 : next);
		}
	}
	scrolltext_set(lcd_next, title);
}

// The album line, the third name -- the same value the sticker's album line
// shows, arrived at the same way. A track with no album leaves the line out:
// the format line already stands at the foot, and repeating it under the
// artist would say the same thing twice.
static void lcd_album_sync(const device_state_t *state) {
	if (!lcd_album) {
		return;
	}
	if (!layout_lcd_now) {
		return;
	}
	const char *album = state->metadata.album;
	if (state->live && (!album || !album[0])) {
		album = state->metadata.genre;
	}
	char value[300];
	if (!library_track_album_value(state->current_file, value, sizeof(value))) {
		snprintf(value, sizeof(value), "%s", album ? album : "");
	}
	if (!album || !album[0]) {
		scrolltext_set(lcd_album, "");
		return;
	}
	char shown[sizeof(state->metadata.album) + sizeof(EXPLICIT_MARK)];
	explicit_decorate(shown, sizeof(shown), album, library_album_explicit(value));
	scrolltext_set(lcd_album, shown);
}

// Puts the arrangement up. Reparenting and not rebuilding, as everywhere else
// on this page: the names carry their scrolling, the slider carries the
// seeking, and the pieces carry nothing that has to be re-made.
static void lcd_put(void) {
	if (!lcd_bar_rule || !player_screen) {
		return;
	}
	lcd_up = true;

	// The deck is this page's ground, not a panel: nothing of the deck's own
	// look -- the theme's panel wash, or the blurred copy of the sleeve it
	// wears behind its rows -- may show behind the drawn bands. The deck
	// spans exactly the clock row down, so its wash was the band behind the
	// dots. The page's own ground (lcd_paint) shows through instead, and the
	// two properties are given back on the way out.
	if (player_menu) {
		lv_obj_set_style_bg_opa(player_menu, LV_OPA_TRANSP, 0);
		lv_obj_set_style_bg_image_opa(player_menu, LV_OPA_TRANSP, 0);
	}

	// The names: the arrangement's own faces, cap-aligned in their column.
	if (song_title_label) {
		lv_obj_set_parent(song_title_label, player_screen);
		lv_obj_set_ignore_layout(song_title_label, true);
		lv_obj_set_style_text_font(song_title_label, &font_ui_20, 0);
	}
	if (song_artist_label) {
		lv_obj_set_parent(song_artist_label, player_screen);
		lv_obj_set_ignore_layout(song_artist_label, true);
		lv_obj_set_style_text_font(song_artist_label, &font_ui_16, 0);
	}
	if (format_label) {
		lv_obj_set_parent(format_label, player_screen);
		lv_obj_set_ignore_layout(format_label, true);
		lv_obj_set_style_text_font(format_label, &font_ui_14, 0);
		lv_obj_set_style_text_align(format_label, LV_TEXT_ALIGN_RIGHT, 0);
		lv_obj_set_hidden(format_label, false);
	}

	// What the deck used to carry and this arrangement does not.
	lv_obj_t *const gone[] = {song_info_obj, song_side_obj, song_text_obj, wave_box, below_slider_obj, controls_row};
	for (size_t i = 0; i < sizeof(gone) / sizeof(gone[0]); i++) {
		if (gone[i]) {
			lv_obj_set_hidden(gone[i], true);
		}
	}

	// The bar: over the dots, its own parts transparent -- the dots are the
	// thing looked at, the reach is the thing touched.
	if (progress_slider && player_menu) {
		if (lv_obj_get_parent(progress_slider) == player_menu) {
			lcd_slider_index = lv_obj_get_index(progress_slider);
		}
		lv_obj_set_parent(progress_slider, lcd_dots);
		lv_obj_set_ignore_layout(progress_slider, true);
		// The slider is the host whole: the band to look at, the reach around
		// it to touch. Its own parts draw nothing -- the dots are the bar.
		lv_obj_set_size(progress_slider, (int)lv_obj_get_width(player_screen) - 2 * LCD_MARGIN,
				LCD_DOT + 2 * LCD_DOTS_REACH);
		lv_obj_set_pos(progress_slider, LCD_MARGIN, 0);
		lv_obj_set_style_radius(progress_slider, 0, LV_PART_MAIN);
		lv_obj_set_style_radius(progress_slider, 0, LV_PART_INDICATOR);
		lv_obj_set_style_radius(progress_slider, 0, LV_PART_KNOB);
		lv_obj_set_style_bg_opa(progress_slider, LV_OPA_TRANSP, LV_PART_MAIN);
		lv_obj_set_style_bg_opa(progress_slider, LV_OPA_TRANSP, LV_PART_INDICATOR);
		lv_obj_set_style_bg_opa(progress_slider, LV_OPA_TRANSP, LV_PART_KNOB);
		lv_obj_set_style_border_width(progress_slider, 0, LV_PART_KNOB);
		lv_obj_set_style_pad_all(progress_slider, 0, LV_PART_KNOB);
		lv_obj_set_style_shadow_width(progress_slider, 0, LV_PART_KNOB);
		lv_obj_set_style_shadow_width(progress_slider, 0, LV_PART_MAIN);
		lv_obj_set_ext_click_area(progress_slider, 8);
		lv_slider_set_orientation(progress_slider, LV_SLIDER_ORIENTATION_HORIZONTAL);
	}

	// The A-B ticks travel with the bar: they are drawn at positions worked
	// out against their own parent, so they go where the bar goes.
	lv_obj_t *const with_bar[] = {ab_marker_a_line, ab_marker_a_label, ab_marker_b_line, ab_marker_b_label};
	for (size_t i = 0; i < sizeof(with_bar) / sizeof(with_bar[0]); i++) {
		if (with_bar[i] && lv_obj_get_parent(with_bar[i]) == player_menu) {
			lv_obj_set_parent(with_bar[i], lcd_dots);
		}
	}

	if (lcd_next_tag) lv_obj_set_hidden(lcd_next_tag, false);
	if (lcd_next) lv_obj_set_hidden(lcd_next, false);
	if (lcd_album) lv_obj_set_hidden(lcd_album, false);
	if (lcd_clock_l) lv_obj_set_hidden(lcd_clock_l, false);
	if (lcd_clock_r) lv_obj_set_hidden(lcd_clock_r, false);
	if (lcd_dots) lv_obj_set_hidden(lcd_dots, false);
	if (lcd_rule) lv_obj_set_hidden(lcd_rule, false);
	if (lcd_bar_rule) lv_obj_set_hidden(lcd_bar_rule, false);

	lcd_dots_filled = -1; // the poll, or the drag, paints it where playback is
	lcd_paint();
	lcd_clock_update();
	lcd_place();
	lcd_next_sync();
	cover_show(current_cover.pixels != NULL);
	lyrics_layout(); // the words' page is measured against this one
}

// Gives everything back: the labels to the deck, the bar to its own row and
// its own shape, the pieces hidden. Returns true when it was the arrangement
// in force, which is what the geometry has to be told -- the sleeve is not
// the page's size any more, and the geometry's own answer only changes when
// the deck does.
static bool lcd_take_back(void) {
	if (!lcd_up) {
		return false;
	}
	lcd_up = false;

	// The deck's own look comes back: the theme's panel, and the blurred
	// sleeve behind its rows where the arrangement on show wants it.
	if (player_menu) {
		lv_obj_remove_local_style_prop(player_menu, LV_STYLE_BG_OPA, 0);
		lv_obj_remove_local_style_prop(player_menu, LV_STYLE_BG_IMAGE_OPA, 0);
	}
	if (lcd_ground_obj) {
		lv_obj_set_hidden(lcd_ground_obj, true);
	}

	if (song_title_label) {
		lv_obj_set_ignore_layout(song_title_label, false);
		lv_obj_remove_local_style_prop(song_title_label, LV_STYLE_TEXT_FONT, 0);
		lv_obj_set_style_max_width(song_title_label, LV_COORD_MAX, 0);
	}
	if (song_artist_label) {
		lv_obj_set_ignore_layout(song_artist_label, false);
		lv_obj_remove_local_style_prop(song_artist_label, LV_STYLE_TEXT_FONT, 0);
		lv_obj_set_style_max_width(song_artist_label, LV_COORD_MAX, 0);
	}
	if (format_label) {
		lv_obj_set_ignore_layout(format_label, false);
		lv_obj_remove_local_style_prop(format_label, LV_STYLE_TEXT_FONT, 0);
	}
	if (lcd_album) {
		scrolltext_set(lcd_album, "");
	}
	if (lcd_next) {
		scrolltext_set(lcd_next, "");
	}

	// The bar, back into the deck where it was built, with the shape the
	// other arrangements draw it in.
	if (progress_slider && player_menu) {
		lv_obj_set_parent(progress_slider, player_menu);
		lv_obj_set_ignore_layout(progress_slider, false);
		lv_obj_move_to_index(progress_slider, lcd_slider_index);
		lv_obj_set_size(progress_slider, compact_progress_width > 0 ? compact_progress_width : lv_pct(100),
				PROGRESS_TRACK_HEIGHT);
		lv_obj_set_ext_click_area(progress_slider, 0);
		aam_slider_style(false);
	}
	// The A-B ticks back to the deck with the bar, and back to the ink they
	// were built in.
	lv_obj_t *const with_bar[] = {ab_marker_a_line, ab_marker_a_label, ab_marker_b_line, ab_marker_b_label};
	for (size_t i = 0; i < sizeof(with_bar) / sizeof(with_bar[0]); i++) {
		if (with_bar[i] && lv_obj_get_parent(with_bar[i]) == lcd_dots) {
			lv_obj_set_parent(with_bar[i], player_menu);
		}
	}
	if (ab_marker_a_line) lv_obj_set_style_bg_color(ab_marker_a_line, chrome_accent(), 0);
	if (ab_marker_b_line) lv_obj_set_style_bg_color(ab_marker_b_line, chrome_accent(), 0);
	if (ab_marker_a_label) lv_obj_set_style_text_color(ab_marker_a_label, chrome_accent(), 0);
	if (ab_marker_b_label) lv_obj_set_style_text_color(ab_marker_b_label, chrome_accent(), 0);
	if (song_info_obj) lv_obj_set_hidden(song_info_obj, false);
	if (song_side_obj) lv_obj_set_hidden(song_side_obj, false);
	if (song_text_obj) lv_obj_set_hidden(song_text_obj, false);
	if (below_slider_obj) lv_obj_set_hidden(below_slider_obj, live_mode && !live_custom_nav);
	if (controls_row) lv_obj_set_hidden(controls_row, false);
	if (wave_box) lv_obj_set_hidden(wave_box, true);
	if (lcd_clock_l) lv_obj_set_hidden(lcd_clock_l, true);
	if (lcd_clock_r) lv_obj_set_hidden(lcd_clock_r, true);
	if (lcd_dots) lv_obj_set_hidden(lcd_dots, true);
	if (lcd_rule) lv_obj_set_hidden(lcd_rule, true);
	if (lcd_next_tag) lv_obj_set_hidden(lcd_next_tag, true);
	if (lcd_next) lv_obj_set_hidden(lcd_next, true);
	if (lcd_album) lv_obj_set_hidden(lcd_album, true);
	if (lcd_bar_rule) lv_obj_set_hidden(lcd_bar_rule, true);
	if (cover_art_group) {
		lv_obj_set_style_border_width(cover_art_group, 0, 0);
		// The empty square is the theme's cover colour again, as init and the
		// theme's repaint last wrote it.
		lv_obj_set_style_bg_color(cover_art_group, theme()->cover_bg, 0);
	}
	// The ink the page put on the borrowed labels goes with it:
	// set_over_cover() re-runs the deck's own colour scheme, whatever it was.
	set_over_cover(chrome_over_cover);
	cover_show(current_cover.pixels != NULL);
	return true;
}

// A new face or text size: the segments answer to neither, but the labels
// stand on cap tops measured from the face in force, so the page is placed
// again and the clocks drawn at the pair the new metrics give.
static void lcd_refit(void) {
	if (!layout_lcd_now || !lcd_up) {
		return;
	}
	lcd_clock_text[0][0] = '\0';
	lcd_clock_text[1][0] = '\0';
	lcd_clock_h[0] = 0;
	lcd_clock_h[1] = 0;
	lcd_clock_update();
	lcd_place();
}

static int compact_sleeve_top(void) {
	if (layout_sticker_now) return sticker_box().art_y;
	return layout_vinyl_now ? VINYL_TOP : layout_alt_now ? COMPACT_SLEEVE_TOP
						  : (back_btn_centre_y() - player_content_top()) - bp_header_button_size() / 2 + COMPACT_CHEVRON_INSET_TOP;
}

// As large as fits above the deck, with an even side for whole-pixel centring.
// Raising the standard sleeve gives it a modest size increase while reserving
// real breathing room above the names, rather than spending it all on artwork.
static int compact_sleeve_side(void) {
	if (layout_vinyl_now) return vinyl_box().art_side;
	if (layout_sticker_now) return sticker_box().art_side;
	int bottom = layout_alt_now ? COMPACT_SLEEVE_MARGIN : COMPACT_STANDARD_SLEEVE_MARGIN;
	int side = LV_MIN(cover_box_w - 2 * COMPACT_SLEEVE_SIDE_MARGIN, cover_box_h - compact_sleeve_top() - bottom);
	if (side < 64) {
		side = LV_MIN(cover_box_w, cover_box_h);
	}
	return side & ~1;
}

// Both arrangements keep the sleeve centred side to side. Poster keeps it at
// the top of the panel instead: the sleeve reaches the bezel there, and the
// deck stands in front of its foot.
static void compact_place_sleeve(void) {
	int top = layout_poster_now ? 0 : compact_sleeve_top();
	if (layout_vinyl_now) {
		vinyl_box_t b = vinyl_box();
		vinyl_place_sleeve(cover_panel, cover_art_group, &b, (int)lv_obj_get_width(player_screen));
		return;
	}
	if (layout_sticker_now) {
		sticker_box_t b = sticker_box();
		sticker_place_sleeve(cover_panel, cover_art_group, &b, (int)lv_obj_get_width(player_screen));
		return;
	}
	if (layout_alt_now) {
		int extra = cover_box_h - top - COMPACT_SLEEVE_MARGIN - cover_art_h;
		if (extra > 0) top += extra / 2;
	}
	lv_obj_align(cover_art_group, LV_ALIGN_TOP_MID, 0, top);
}

// The height of the V1's deck for the arrangement on show: its rows at the
// fonts in force, the gaps between them and the padding either end, added up
// rather than guessed. A deck this tall never has a row drawn over another,
// whatever size the faces come back at.
//
// The alternative arrangement leaves the names on the sleeve as pills and
// turns the bar into the shape of the track, so its deck holds neither the
// info row nor a bar of its own -- and is that much shorter, which is what
// makes the sleeve above it taller. The panel split follows the arrangement:
// see player_apply_geometry().
static int compact_deck_height(bool alternative) {
	int clock_h = LV_MAX(lv_font_get_line_height(bp_time_font()), lv_font_get_line_height(bp_queue_label_font()));
	int title_h = lv_font_get_line_height(bp_title_font());
	int artist_h = lv_font_get_line_height(bp_artist_font());
	int format_h = lv_font_get_line_height(bp_format_label_font());
	int info_h = LV_MAX(title_h + artist_h, COMPACT_FAV_BTN_H + format_h);
	return player_deck_compact_height(alternative, info_h, clock_h);
}

// The mark that stands in for artwork when a track has none is drawn at
// 128x128, which is most of a V1 sleeve and overflows it. It is scaled to a
// fixed share of the sleeve, and never past its native size: an upscaled mark
// is a blurry one, and on the wide panels 128 px is already the right size.
static void placeholder_scale(lv_obj_t *icon, int sleeve_size) {
	if (!icon) {
		return;
	}
	const lv_image_dsc_t *src = lv_image_get_src(icon);
	if (!src || src->header.w == 0) {
		return;
	}
	int native = (int)src->header.w;
	int target = sleeve_size * 40 / 100;
	int scale = 256;
	if (target < native) {
		scale = target * 256 / native;
		if (scale < 32) {
			scale = 32;
		}
	}
	lv_image_set_scale(icon, scale);
}

static void placeholder_rescale(void) { placeholder_scale(cover_placeholder_icon, cover_art_w); }

// Studio's empty square draws the same mark at the size its own sleeve is.
// Scaled with it now; never scaled before, the square clipped the mark to the
// middle of the glyph on any sleeve smaller than its native 128 px -- every
// V1 sleeve.
static void studio_empty_rescale(void) { placeholder_scale(studio_empty_icon, studio_cover_size); }

// Where the placeholder mark sits in the sleeve.
//
// The mark stands in for the sleeve, so it is centred on the sleeve. The wide
// panels' sleeve is the panel itself, so that is the panel's middle. On the
// V1 the sleeve is the square floating above the deck, not the whole panel,
// so the mark must follow the sleeve's position rather than the panel's middle.
//
// In the alternative arrangement the title and artist pills take the bottom
// of the sleeve: the mark is lifted out of their way, as it has always been.
static void placeholder_place(void) {
	if (!cover_placeholder_icon) {
		return;
	}
	int dy = 0;
	if (layout_alt_now) {
		int pills = lv_font_get_line_height(bp_title_font()) + lv_font_get_line_height(bp_artist_font()) +
				4 * alt_pill_pad_v + 6;
		dy = -(pills + alt_pad) / 2;
		if (bp_is_tempotec_v1()) {
			int top = compact_sleeve_top();
			int extra = cover_box_h - top - COMPACT_SLEEVE_MARGIN - cover_art_h;
			if (extra > 0) top += extra / 2;
			dy += top + cover_art_h / 2 - cover_box_h / 2;
		}
	} else if (layout_immersive_now) {
		// The panel spans the screen; centre the mark in the space above the deck.
		dy = -menu_height / 2;
	} else if (layout_poster_now) {
		// The sleeve is the panel's own width held at its top, so what can be
		// seen of it is the panel's own rectangle: the mark centres in that,
		// which is where the align already puts it.
		dy = 0;
	} else if (layout_aam_now) {
		// The frame IS the picture here -- the panel is placed at the sleeve's
		// own box -- so the panel's middle is the sleeve's middle.
		dy = 0;
	} else if (layout_lcd_now) {
		// The sleeve is the 88 px square at the page's left margin, inside a
		// panel that spans the page: the mark centres in that square, where
		// the picture will be.
		lcd_box_t b = lcd_box();
		dy = b.sleeve_y + cover_art_h / 2 - cover_box_h / 2;
	} else if (bp_is_tempotec_v1()) {
		dy = compact_sleeve_top() + cover_art_h / 2 - cover_box_h / 2;
	}
	lv_obj_align(cover_placeholder_icon, LV_ALIGN_CENTER, 0, dy);
}

// Recomputes the panel split and the sleeve size for the arrangement on show
// and applies them to the widgets. The V1's deck is only as tall as the
// arrangement needs (compact_deck_height), so switching to the alternative
// arrangement -- which leaves the names on the sleeve -- makes the deck
// shorter and the sleeve taller. The wide panels keep their fixed split.
// `force` recomputes even when the deck's height has not moved, which is what
// coming out of Immersive needs: there the deck is exactly the standard one's,
// and what has to be put back is the sleeve -- the panel and the picture inside
// it were the whole screen.
static void player_apply_geometry(bool force) {
	if (!player_menu || !cover_panel || !bp_is_tempotec_v1()) {
		return;
	}

	// Album Art Max is not a split of the screen at all: the sleeve takes
	// everything between the header row and the strip, the strip is the deck,
	// and the header is a row of its own above both. Its numbers come from
	// aam_box(), which is what the picture is asked for at, so this is not a
	// case of the usual geometry with other constants -- it is answered and
	// returned before the deck's height is worked out at all.
	if (layout_aam_now) {
		aam_box_t b = aam_box();
		int screen_w = b.art_x + b.art_w;
		int screen_h = (int)lv_obj_get_height(player_screen);
		menu_height = b.strip_h;
		cover_box_w = b.art_w;
		cover_box_h = b.art_h;
		cover_art_w = b.art_w;
		cover_art_h = b.art_h;
		// What the page keeps behind the sleeve: the header above it and the
		// strip below. The blur itself is asked for at the screen.
		backdrop_h = screen_h - b.art_h;

		lv_obj_set_size(player_menu, screen_w, menu_height);
		lv_obj_set_size(cover_panel, cover_box_w, cover_box_h);
		lv_obj_set_pos(cover_panel, b.art_x, b.art_y);
		lv_obj_set_size(cover_art_group, cover_art_w, cover_art_h);
		lv_obj_align(cover_art_group, LV_ALIGN_TOP_MID, 0, 0);
		placeholder_rescale();
		placeholder_place();
		aam_place();
		immersive_blur_apply();
		return;
	}

	// LCD is not a split of the screen either: the sleeve is its own 88 px
	// square at the left margin, and everything from the clock row down --
	// clocks, dot bar, rule, foot -- is the deck, on the theme's own flat
	// ground. Its numbers come from lcd_box(), so this is not a case of the
	// usual geometry with other constants; the page is flat, so the split
	// between the panel and the deck is an accounting one rather than a
	// visible one.
	if (layout_lcd_now) {
		lcd_box_t b = lcd_box();
		int screen_w = (int)lv_obj_get_width(player_screen);
		int screen_h = (int)lv_obj_get_height(player_screen);
		menu_height = screen_h - b.clock_y;
		cover_box_w = screen_w;
		cover_box_h = b.clock_y;
		cover_art_w = b.sleeve_side;
		cover_art_h = b.sleeve_side;
		backdrop_h = menu_height;

		lv_obj_set_size(player_menu, cover_box_w, menu_height);
		lv_obj_set_size(cover_panel, cover_box_w, cover_box_h);
		lv_obj_set_pos(cover_panel, 0, 0);
		// The sleeve stands at the page's left margin, not in the middle: the
		// frame is aligned to the top-left corner, and every other arrangement
		// re-establishes its own alignment when it lays the sleeve out again.
		lv_obj_set_size(cover_art_group, cover_art_w, cover_art_h);
		lv_obj_align(cover_art_group, LV_ALIGN_TOP_LEFT, b.sleeve_x, b.sleeve_y);
		placeholder_rescale();
		placeholder_place();
		lcd_place();
		immersive_blur_apply();
		return;
	}

	int want_menu = layout_sticker_now ? sticker_box().deck_h
									 : layout_vinyl_now ? (int)lv_obj_get_height(player_screen) - vinyl_box().deck_y
									 : compact_deck_height(layout_alt_now);
	if (want_menu == menu_height && !force && !layout_vinyl_now && !layout_sticker_now) {
		return; // the arrangement did not change the deck
	}
	menu_height = want_menu;
	int screen_h = (int)lv_obj_get_height(player_screen);
	int want_cover = screen_h - menu_height;
	if (want_cover < 64) {
		want_cover = 64;
		menu_height = screen_h - want_cover;
	}
	cover_box_h = want_cover;

	int side = compact_sleeve_side();
	if (layout_poster_now) {
		// The sleeve is the whole width of the screen and stays square: the
		// deck then stands in front of the foot of the picture rather than
		// beside a smaller square of it.
		side = cover_box_w;
	}
	cover_art_w = side;
	cover_art_h = side;
	backdrop_h = menu_height;

	lv_obj_set_size(player_menu, cover_box_w, menu_height);
	lv_obj_set_size(cover_panel, cover_box_w, cover_box_h);
	lv_obj_set_size(cover_art_group, cover_art_w, cover_art_h);
	compact_place_sleeve();
	lv_obj_center(cover_img);
	placeholder_rescale();
	placeholder_place();

	// Studio's panel is laid out over the cover panel and reaches into the
	// deck; its own height is the screen minus its controls, floored at the
	// cover panel's.
	studio_box_h = screen_h - bp_pick(96, STUDIO_CONTROLS_H);
	if (studio_box_h < cover_box_h) {
		studio_box_h = cover_box_h;
	}
	lv_obj_set_size(studio_box, studio_box_w, studio_box_h);
	if (layout_studio_now) {
		studio_place();
	}
	// The frost follows the deck it stands under, which has just been measured.
	immersive_blur_apply();
}

// Builds the player sheet: artwork, controls and the poll that drives them.
void player_init(gui_config_t *cfg) {
	// The artwork decodes on the shared worker; make sure it exists before
	// the first track can be started. Safe to call more than once.
	coverloader_start();

	lv_obj_add_style(player_screen, &theme_style_screen, 0);
	player_glass_ground_apply();

	// The player is a panel parked just off the right edge (see player.h).
	sheet_width = (int)cfg->screen_width;
	lv_obj_set_size(player_screen, cfg->screen_width, cfg->screen_height);
	lv_obj_set_style_pad_all(player_screen, 0, 0);
	lv_obj_set_style_border_width(player_screen, 0, 0);
	lv_obj_set_style_radius(player_screen, 0, 0);
	lv_obj_set_scrollable(player_screen, false);
	lv_obj_set_pos(player_screen, sheet_width, 0);
	lv_obj_set_hidden(player_screen, true);


	player_screen_height = cfg->screen_height;
	player_status_height = cfg->top_bar_height;
	player_status_bar = bp_is_tempotec_v1() && config_get_bool("screen", "player_status_bar", false);
	player_status_color = bp_is_tempotec_v1() && config_get_bool("screen", "player_status_color", false);
	// Match the existing theme default until the user chooses an explicit value.
	player_aam_blur = bp_is_tempotec_v1() &&
		config_get_bool("screen", "player_aam_blur", !theme_is_oled());
	// The LCD page follows the theme until the concept's paper or night is
	// chosen for it.
	int lcd_saved_colors = (int)config_get_int("screen", "player_lcd_colors", PLAYER_LCD_COLORS_THEME);
	lcd_colors = lcd_saved_colors >= PLAYER_LCD_COLORS_THEME && lcd_saved_colors <= PLAYER_LCD_COLORS_NIGHT
			     ? lcd_saved_colors : PLAYER_LCD_COLORS_THEME;

	// Geometry first, because everything else hangs off it. The V1 gets a
	// deck exactly as tall as its four rows need (compact_deck_height()), a
	// centred square sleeve in what is left above it, and the blurred artwork
	// behind the whole screen rather than behind the deck alone.
	const bool compact = bp_is_tempotec_v1();
	const bool mono_theme = theme_is_monochrome();
	lv_color_t progress_rest_color = lv_color_make(255, 255, 255);
	lv_color_t playback_color = theme()->accent;
	if (mono_theme) {
		progress_rest_color = theme_player_chrome_color(THEME_PLAYER_CHROME_PROGRESS_REST);
		playback_color = theme_player_chrome_color(THEME_PLAYER_CHROME_PLAYBACK);
	}
	backdrop_full = compact;
	// The frost Immersive puts under its deck keeps more of the photograph's
	// light than the blur a title is read on elsewhere: it is looked through.
	cover_set_backdrop_band_brightness(IMMERSIVE_FROST_PCT);
	// The side inset every row of the deck is laid out at, and the width of a
	// row that follows from it. Outside the V1 that is the panel's own padding,
	// and the bar takes the row whole.
	const int deck_side = compact ? COMPACT_DECK_SIDE : (int)cfg->padding;
	compact_progress_width = compact ? (int)cfg->screen_width - 2 * deck_side : 0;
	if (compact_progress_width < 1) {
		compact_progress_width = 0;
	}
	int cover_height = (int)cfg->screen_width;
	menu_height = (int)cfg->screen_height - cover_height;
	// The deck is as tall as the arrangement on show needs. At this point no
	// arrangement is up yet (apply_layout below puts the standard one up), so
	// this is the standard height; a saved alternative arrangement re-sizes
	// the panels when the first local track brings it up (player_apply_geometry).
	int min_menu_h = compact ? compact_deck_height(layout_alt_now) : PLAYER_MENU_MIN_HEIGHT;
	if (menu_height < min_menu_h) {
		menu_height = min_menu_h;
		cover_height = (int)cfg->screen_height - menu_height;
		if (cover_height < 64) {
			cover_height = 64;
			menu_height = (int)cfg->screen_height - cover_height;
		}
	}

	cover_box_w = (int)cfg->screen_width;
	cover_box_h = cover_height;
	cover_art_w = cover_box_w;
	cover_art_h = cover_box_h;
	sleeve_radius = compact ? 14 : 18;
	alt_pad = compact ? 6 : ALT_PAD;
	alt_fav_size = compact ? WAVEFORM_FAV_COMPACT_SIZE : ALT_FAV_SIZE;
	alt_pill_pad_h = compact ? 10 : ALT_PILL_PAD_H;
	alt_pill_pad_v = compact ? 5 : ALT_PILL_PAD_V;
	if (compact) {
		int side = compact_sleeve_side();
		cover_art_w = side;
		cover_art_h = side;
	}
	backdrop_w = (int)cfg->screen_width;
	backdrop_h = menu_height;
	backdrop_studio_h = (int)cfg->screen_height;

	// The two surfaces the V1's screen-sized blur shows through. A style
	// rather than local properties, so the words' look and Studio can set and
	// clear their own local ones over it without ever bringing the panel's
	// colour or the deck's own blurred block back.
	if (compact) {
		lv_style_init(&compact_clear_style);
		lv_style_set_bg_opa(&compact_clear_style, LV_OPA_TRANSP);
		lv_style_set_bg_image_opa(&compact_clear_style, LV_OPA_TRANSP);
	}

	// The controls block. Its background is the current track's artwork,
	// flipped and blurred (set per track in refresh_cover); the panel colour is
	// what shows through when there is no artwork.
	player_menu = lv_obj_create(player_screen);
	lv_obj_set_size(player_menu, cfg->screen_width, menu_height);
	lv_obj_align(player_menu, LV_ALIGN_BOTTOM_MID, 0, 0);
	lv_obj_add_style(player_menu, &theme_style_panel, 0);
	lv_obj_set_flex_flow(player_menu, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_flex_align(player_menu, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
	lv_obj_set_style_border_width(player_menu, 0, 0);
	if (theme_is_monochrome() || theme_is_liquid_glass()) {
		player_clear_footer_edge();
	}
	lv_obj_set_style_radius(player_menu, 0, 0);
	lv_obj_set_style_pad_hor(player_menu, deck_side, 0);
	if (compact) {
		// The rows start at the top of the deck rather than floating in the
		// middle of it: the deck is the height they add up to, and what the
		// slack leaves over belongs at the bottom, off the bezel.
		menu_pad_ver = COMPACT_DECK_PAD_TOP;
		menu_gap = COMPACT_DECK_GAP;
		lv_obj_set_flex_align(player_menu, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
		lv_obj_add_style(player_menu, &compact_clear_style, 0);
	}
	int spare = menu_height - PLAYER_MENU_REF_HEIGHT;
	if (!compact && spare > 0) {
		menu_pad_ver = PLAYER_MENU_PAD_VER + spare / 5;
		menu_gap = PLAYER_MENU_GAP + spare / 5;
	}
	lv_obj_set_style_pad_ver(player_menu, menu_pad_ver, 0);
	if (compact) {
		lv_obj_set_style_pad_bottom(player_menu, COMPACT_DECK_PAD_BOTTOM, 0);
	}
	lv_obj_set_style_pad_gap(player_menu, menu_gap, 0);
	lv_obj_set_scrollable(player_menu, false);

	// Track info: the text on the left, the star and the format on the right.
	lv_obj_t *song_info = lv_obj_create(player_menu);
	song_info_obj = song_info;
	lv_obj_set_size(song_info, lv_pct(100), LV_SIZE_CONTENT);
	lv_obj_set_style_bg_opa(song_info, 0, 0);
	lv_obj_set_style_border_width(song_info, 0, 0);
	lv_obj_set_style_radius(song_info, 0, 0);
	lv_obj_set_style_pad_all(song_info, 0, 0);
	// The gutter between the names and the star/format column is the panel's own
	// padding rather than the deck's wider side inset: half of it, so the two
	// halves of the line are held apart without the gap eating the row.
	lv_obj_set_style_pad_column(song_info, compact ? (int)cfg->padding : 10, 0);
	// Raise the complete row so the text stays aligned with the star and has
	// a little more breathing room above the progress bar on every track.
	lv_obj_set_style_translate_y(song_info, -PLAYER_TRACK_INFO_LIFT, 0);
	lv_obj_set_flex_flow(song_info, LV_FLEX_FLOW_ROW);
	lv_obj_set_flex_align(song_info, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
	lv_obj_set_scrollable(song_info, false);
	// Every time the row is laid out (a new text size, the star shown or
	// hidden, the row coming back from another arrangement) the title is lined
	// up with the star again.
	lv_obj_add_event_cb(song_info, song_info_layout_cb, LV_EVENT_LAYOUT_CHANGED, NULL);

	lv_obj_t *song_text = lv_obj_create(song_info);
	song_text_obj = song_text;
	lv_obj_set_height(song_text, LV_SIZE_CONTENT);
	lv_obj_set_flex_grow(song_text, 1);
	lv_obj_set_style_bg_opa(song_text, 0, 0);
	lv_obj_set_style_border_width(song_text, 0, 0);
	lv_obj_set_style_pad_all(song_text, 0, 0);
	if (compact) {
		// The theme's row gap is ten pixels, a third of a line on this panel.
		lv_obj_set_style_pad_row(song_text, 0, 0);
	}
	lv_obj_set_flex_flow(song_text, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_scrollable(song_text, false);

	// Long titles scroll rather than end in an ellipsis: on a 480 px panel a
	// good half of real album titles do not fit, and the tail is usually the
	// part that tells them apart.
	song_title_label = lv_label_create(song_text);
	lv_label_set_text(song_title_label, tr("player_no_track_loaded"));
	lv_obj_set_width(song_title_label, lv_pct(100));
	lv_obj_add_style(song_title_label, &theme_style_text, 0);
	lv_obj_set_style_text_font(song_title_label, bp_title_font(), 0);
	scrolltext_apply(song_title_label);

	// The artist line -- see refresh_now_playing().
	song_artist_label = lv_label_create(song_text);
	lv_label_set_text(song_artist_label, "");
	lv_obj_set_width(song_artist_label, lv_pct(100));
	lv_obj_add_style(song_artist_label, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(song_artist_label, bp_artist_font(), 0);
	scrolltext_apply(song_artist_label);

	// Right side: the favourite star over the stream format.
	lv_obj_t *song_side = lv_obj_create(song_info);
	song_side_obj = song_side;
	lv_obj_set_size(song_side, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
	lv_obj_set_style_bg_opa(song_side, 0, 0);
	lv_obj_set_style_border_width(song_side, 0, 0);
	lv_obj_set_style_pad_all(song_side, 0, 0);
	lv_obj_set_style_pad_gap(song_side, compact ? 0 : 2, 0);
	lv_obj_set_flex_flow(song_side, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_flex_align(song_side, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER);
	lv_obj_set_scrollable(song_side, false);
	// The star and the format make their column as wide as what they say, and
	// LVGL's flex has no shrink: a row asked for more than it holds does not hand
	// the two sides back a little each, it gives the fixed column everything and
	// leaves the names a column of nothing at all, with the line running off the
	// panel beside them. So the column is capped at half the row. Every string
	// this player writes fits well inside that at these faces -- "16/44.1 FLAC"
	// is seventy-odd pixels on the V1 against a hundred and fourteen -- and were
	// one ever longer, what is lost is the end of the format line, cut at its own
	// column's edge: the same price the row already charges for a title longer
	// than its half. Neither of the two is then ever drawn over the other, in
	// either direction, whatever the tags say.
	lv_obj_set_style_max_width(song_side, ((int)cfg->screen_width - 2 * deck_side) / 2, 0);

	lv_obj_t *fav_btn = lv_btn_create(song_side);
	fav_btn_obj = fav_btn;
	lv_obj_set_size(fav_btn, compact ? 34 : 48, compact ? COMPACT_FAV_BTN_H : 44);
	lv_obj_set_style_bg_opa(fav_btn, LV_OPA_TRANSP, 0);
	lv_obj_set_style_border_width(fav_btn, 0, 0);
	lv_obj_set_style_shadow_width(fav_btn, 0, 0);
	lv_obj_set_style_pad_all(fav_btn, 0, 0);
	lv_obj_add_event_cb(fav_btn, fav_btn_event_cb, LV_EVENT_CLICKED, NULL);

	fav_btn_icon = lv_image_create(fav_btn);
	lv_obj_center(fav_btn_icon);
	update_fav_button(); // which owns the marker's shape and size from here on

	format_label = lv_label_create(song_side);
	lv_label_set_text(format_label, "");
	lv_obj_add_style(format_label, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(format_label, bp_format_label_font(), 0);

	// The shape of the track, and the slider laid over it that still does the
	// seeking. Two things in the same place rather than one: drawing a
	// waveform is one job and reading a drag is another, and the slider
	// already knows how to do the second.
	wave_box = lv_obj_create(player_menu);
	lv_obj_remove_style_all(wave_box);
	wave_h = compact ? COMPACT_WAVE_HEIGHT : WAVE_HEIGHT;
	lv_obj_set_size(wave_box, lv_pct(100), wave_h);
	lv_obj_set_scrollable(wave_box, false);
	lv_obj_set_hidden(wave_box, true);

	{
		wave_w = (int)cfg->screen_width - 2 * deck_side;
		if (wave_w < WAVEFORM_BARS) {
			wave_w = WAVEFORM_BARS;
		}
		wave_buf = malloc((size_t)wave_w * wave_h * 3);
		if (wave_buf) {
			memset(wave_buf, 0, (size_t)wave_w * wave_h * 3);
			wave_canvas = lv_canvas_create(wave_box);
			lv_canvas_set_buffer(wave_canvas, wave_buf, wave_w, wave_h, LV_COLOR_FORMAT_RGB565A8);
			lv_obj_set_size(wave_canvas, wave_w, wave_h);
			lv_obj_align(wave_canvas, LV_ALIGN_CENTER, 0, 0);
			lv_obj_set_clickable(wave_canvas, false);
		} else {
			fprintf(stderr, "player: no room for the waveform; the alternative layout keeps the bar\n");
		}
	}

	// Playback progress, drawn as described at PROGRESS_TRACK_HEIGHT.
	progress_slider = lv_slider_create(player_menu);
	lv_obj_set_width(progress_slider, compact_progress_width > 0 ? compact_progress_width : lv_pct(100));
	lv_obj_set_height(progress_slider, PROGRESS_TRACK_HEIGHT);
	lv_slider_set_range(progress_slider, 0, 1000);

	lv_obj_set_style_radius(progress_slider, LV_RADIUS_CIRCLE, LV_PART_MAIN);
	lv_obj_set_style_bg_color(progress_slider, progress_rest_color, LV_PART_MAIN);
	lv_obj_set_style_bg_opa(progress_slider, mono_theme ? LV_OPA_COVER : LV_OPA_30, LV_PART_MAIN);

	lv_obj_set_style_radius(progress_slider, LV_RADIUS_CIRCLE, LV_PART_INDICATOR);
	lv_obj_set_style_bg_color(progress_slider, playback_color, LV_PART_INDICATOR);

	lv_obj_set_style_radius(progress_slider, LV_RADIUS_CIRCLE, LV_PART_KNOB);
	lv_obj_set_style_bg_color(progress_slider, playback_color, LV_PART_KNOB);
	lv_obj_set_style_border_color(progress_slider, lv_color_white(), LV_PART_KNOB);
	lv_obj_set_style_border_opa(progress_slider, LV_OPA_COVER, LV_PART_KNOB);
	lv_obj_set_style_border_width(progress_slider, compact ? 2 : PROGRESS_KNOB_RING, LV_PART_KNOB);
	lv_obj_set_style_pad_all(progress_slider, compact ? 4 : PROGRESS_KNOB_GROW, LV_PART_KNOB);
	lv_obj_set_style_shadow_width(progress_slider, 8, LV_PART_KNOB);
	lv_obj_set_style_shadow_opa(progress_slider, LV_OPA_40, LV_PART_KNOB);
	lv_obj_set_style_shadow_color(progress_slider, lv_color_black(), LV_PART_KNOB);
	lv_obj_set_style_shadow_offset_y(progress_slider, 1, LV_PART_KNOB);

	lv_obj_add_event_cb(progress_slider, progress_slider_event_cb, LV_EVENT_ALL, NULL);

	// The A-B loop points on the bar. Neither half is clickable and neither
	// has an event, so a finger over a tick still reaches the slider under
	// it; update_ab_markers() positions them from the slider's own rect.
	for (int i = 0; i < 2; i++) {
		// Pointers to the statics, so *line/​*label are lv_obj_t *: the
		// LVGL setters take the object pointer, and lv_obj_t itself is
		// only forward-declared here, so an object value could not be
		// passed or assigned through.
		lv_obj_t **line = i == 0 ? &ab_marker_a_line : &ab_marker_b_line;
		lv_obj_t **label = i == 0 ? &ab_marker_a_label : &ab_marker_b_label;
		const char *letter = i == 0 ? "A" : "B";

		*line = lv_obj_create(player_menu);
		lv_obj_remove_style_all(*line);
		// Ignore the parent's flex flow: these are drawn over the bar at
		// absolute positions (update_ab_markers), not laid out as rows.
		// Without this, un-hiding a marker when a point is marked would
		// add two rows to the column and push the controls off the panel.
		lv_obj_set_ignore_layout(*line, true);
		lv_obj_set_size(*line, 3, 1);
		lv_obj_set_style_bg_color(*line, chrome_accent(), 0);
		lv_obj_set_style_bg_opa(*line, LV_OPA_COVER, 0);
		lv_obj_set_style_radius(*line, LV_RADIUS_CIRCLE, 0);
		lv_obj_set_style_border_width(*line, 0, 0);
		lv_obj_set_style_shadow_width(*line, 0, 0);
		lv_obj_set_style_pad_all(*line, 0, 0);
		lv_obj_set_clickable(*line, false);
		lv_obj_set_scrollable(*line, false);
		lv_obj_set_hidden(*line, true);

		*label = lv_label_create(player_menu);
		lv_obj_set_ignore_layout(*label, true);
		lv_label_set_text(*label, letter);
		lv_obj_add_style(*label, &theme_style_text, 0);
		lv_obj_set_style_text_font(*label, bp_format_label_font(), 0);
		lv_obj_set_style_text_color(*label, chrome_accent(), 0);
		lv_obj_set_clickable(*label, false);
		lv_obj_set_hidden(*label, true);
	}

	// Polls playback to keep the slider, the clock and the play/pause icon in
	// sync. It runs from here on, slowing down rather than stopping when
	// nothing is playing (see apply_playback_status).
	smooth_timer = lv_timer_create(smooth_timer_cb, SMOOTH_PERIOD_MS, NULL);
	lv_timer_pause(smooth_timer); // the poll starts it when something is playing

	cover_poll_timer = NULL;
	progress_slider_timer = lv_timer_create(progress_slider_timer_cb, POLL_PERIOD_IDLE_MS, NULL);
	audio_set_completion_hook(track_end_hook);
	audio_set_crossfade_handoff_hook(xfade_handoff_hook_cb);
	// Slowed in standby, never stopped: this timer does more than paint --
	// update_progress() calls device_state_take_completion(), the engine that
	// advances the queue when a track ends on its own. Stopping it when the
	// screen goes off (on the grounds that nobody can see the slider) meant no
	// next track ever started with the screen dark, local files included,
	// until the screen came back on and consumed the completion left waiting.
	// The period is still apply_playback_status's to decide (fast while
	// playing, slow when stopped), in the dark too.
	power_slow_in_standby(progress_slider_timer, POLL_PERIOD_PLAYING_MS);

	// The sleep timer's own tick. Slowed in standby and not stopped, because
	// the screen being dark is the normal case for it -- and slowing it costs
	// nothing in accuracy: the countdown is against the clock, so a late tick
	// stops the music late by however late it was, not by a tick.
	sleep_timer = lv_timer_create(sleep_timer_cb, 1000, NULL);
	lv_timer_pause(sleep_timer); // apply_playback_status starts it when there is a stretch to count
	power_slow_in_standby(sleep_timer, 5000);

	lv_obj_t *below_slider_group = lv_obj_create(player_menu);
	below_slider_obj = below_slider_group;
	lv_obj_set_size(below_slider_group, compact_progress_width > 0 ? compact_progress_width : lv_pct(100),
				 LV_SIZE_CONTENT);
	lv_obj_set_style_bg_opa(below_slider_group, 0, 0);
	lv_obj_set_style_border_width(below_slider_group, 0, 0);
	lv_obj_set_style_radius(below_slider_group, 0, 0);
	lv_obj_set_style_pad_all(below_slider_group, 0, 0);
	lv_obj_set_scrollable(below_slider_group, false);

	// Elapsed and total time, tucked under the two ends of the bar.
	elapsed_label = lv_label_create(below_slider_group);
	lv_label_set_text(elapsed_label, "0:00");
	lv_obj_add_style(elapsed_label, &theme_style_text, 0);
	lv_obj_set_style_text_font(elapsed_label, bp_time_font(), 0);
	lv_obj_set_align(elapsed_label, LV_ALIGN_LEFT_MID);

	remaining_label = lv_label_create(below_slider_group);
	lv_label_set_text(remaining_label, "0:00");
	lv_obj_add_style(remaining_label, &theme_style_text, 0);
	lv_obj_set_style_text_font(remaining_label, bp_time_font(), 0);
	lv_obj_set_align(remaining_label, LV_ALIGN_RIGHT_MID);

	// Between them, in the middle the two clocks left empty. Dimmer than they
	// are: it is a bearing, not a reading.
	queue_position_label = lv_label_create(below_slider_group);
	lv_label_set_text(queue_position_label, "");
	lv_obj_add_style(queue_position_label, &theme_style_text_dim, 0);
	// A step below the clocks either side of it, as well as dimmer: it is a
	// bearing and they are the reading, and at the same size the three read as
	// one row of equals.
	lv_obj_set_style_text_font(queue_position_label, bp_queue_label_font(), 0);
	lv_obj_set_align(queue_position_label, LV_ALIGN_CENTER);

	// Transport: prev, play/pause, next -- with the repeat toggle parked on
	// the left, out of the way of the transport controls.
	lv_obj_t *player_controls_buttons = lv_obj_create(player_menu);
	controls_row = player_controls_buttons;
	int controls_width = (int)cfg->screen_width - 2 * deck_side;
	lv_obj_set_size(player_controls_buttons, compact ? controls_width : lv_pct(100), LV_SIZE_CONTENT);
	lv_obj_set_style_bg_opa(player_controls_buttons, 0, 0);
	lv_obj_set_style_border_width(player_controls_buttons, 0, 0);
	lv_obj_set_style_radius(player_controls_buttons, 0, 0);
	lv_obj_set_style_pad_all(player_controls_buttons, 0, 0);
	lv_obj_set_flex_flow(player_controls_buttons, LV_FLEX_FLOW_ROW);
	lv_obj_set_flex_align(player_controls_buttons, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
	// Lift the transport from the bottom bezel on the HiBy panels. Not on the
	// V1: its deck is laid out at exactly the height of its rows, and a row
	// moved up by hand from there lands on the clocks and the queue position
	// above it -- which is what used to happen -- rather than in empty space.
	if (compact) {
		lv_obj_set_style_pad_column(player_controls_buttons, 8, 0);
	} else {
		lv_obj_set_style_translate_y(player_controls_buttons, -8, 0);
	}

	// The repeat/shuffle button, kept out of the flex row so the transport
	// stays centred on the screen. The corner buttons are their own compact
	// size -- see COMPACT_CORNER_BTN -- and their glyphs still centre on the
	// row's axis with the transport's, so the row reads as one line.
	lv_obj_t *repeat_btn = lv_btn_create(player_controls_buttons);
	repeat_btn_obj = repeat_btn;
	lv_obj_set_ignore_layout(repeat_btn, true);
	lv_obj_set_size(repeat_btn, compact ? COMPACT_CORNER_BTN : 76, compact ? COMPACT_CORNER_BTN : 76);
	lv_obj_set_style_bg_opa(repeat_btn, 0, 0);
	lv_obj_set_style_border_width(repeat_btn, 0, 0);
	lv_obj_set_style_shadow_width(repeat_btn, 0, 0);
	lv_obj_add_event_cb(repeat_btn, repeat_btn_event_cb, LV_EVENT_CLICKED, NULL);
	// Flush at the row's end: the narrower button is what keeps it clear of
	// the centred transport group (prev/play/next), so no inset is needed on
	// top of that -- and one would push it back towards the skip button.
	lv_obj_align(repeat_btn, LV_ALIGN_LEFT_MID, 0, 0);
	// The side controls grow their hit targets without stealing the adjacent
	// skip button's tap, even in the tighter V1 layout.
	lv_obj_set_ext_click_area(repeat_btn, compact ? COMPACT_CORNER_BTN_EXT_CLICK : CORNER_BTN_EXT_CLICK);

	repeat_btn_icon = lv_image_create(repeat_btn);
	lv_obj_center(repeat_btn_icon);
	update_repeat_button(); // the icon for the mode already in force

	// The playback-speed gauge, in exactly the same corner: on a book the
	// repeat mode is meaningless and the speed is the thing worth reaching,
	// so one hides and the other appears in its place. Same compact size as
	// the repeat button, for the same reason.
	lv_obj_t *speed_btn = lv_btn_create(player_controls_buttons);
	speed_btn_obj = speed_btn;
	lv_obj_set_ignore_layout(speed_btn, true);
	lv_obj_set_size(speed_btn, compact ? COMPACT_CORNER_BTN : 76, compact ? COMPACT_CORNER_BTN : 76);
	lv_obj_set_style_bg_opa(speed_btn, 0, 0);
	lv_obj_set_style_border_width(speed_btn, 0, 0);
	lv_obj_set_style_shadow_width(speed_btn, 0, 0);
	lv_obj_add_event_cb(speed_btn, speed_btn_event_cb, LV_EVENT_CLICKED, NULL);
	// Flush at the row's end (same as repeat button), so it stays clear of
	// the centred transport group.
	lv_obj_align(speed_btn, LV_ALIGN_LEFT_MID, 0, 0);
	lv_obj_set_ext_click_area(speed_btn, compact ? COMPACT_CORNER_BTN_EXT_CLICK : CORNER_BTN_EXT_CLICK);
	lv_obj_set_hidden(speed_btn, true);

	// Speed label shows the current rate (e.g. "1x", "1.5x") instead of an
	// icon. This is clearer than a glyph and matches the popover choices.
	speed_btn_label = lv_label_create(speed_btn);
	lv_obj_center(speed_btn_label);
	lv_obj_set_style_text_font(speed_btn_label, compact ? &font_ui_14 : &font_ui_20, 0);
	update_speed_button();

	// The overflow menu, mirroring the repeat button on the right: queue and
	// details in an iOS-style popover next to the button. Same compact size
	// as the repeat button, for the same reason.
	lv_obj_t *more_btn = lv_btn_create(player_controls_buttons);
	more_btn_obj = more_btn;
	lv_obj_set_ignore_layout(more_btn, true);
	lv_obj_set_size(more_btn, compact ? COMPACT_CORNER_BTN : 76, compact ? COMPACT_CORNER_BTN : 76);
	lv_obj_set_style_bg_opa(more_btn, 0, 0);
	lv_obj_set_style_border_width(more_btn, 0, 0);
	lv_obj_set_style_shadow_width(more_btn, 0, 0);
	lv_obj_add_event_cb(more_btn, more_btn_event_cb, LV_EVENT_CLICKED, NULL);
	// Flush at the row's end (mirroring the repeat button), so it stays
	// clear of the centred transport group.
	lv_obj_align(more_btn, LV_ALIGN_RIGHT_MID, 0, 0);
	lv_obj_set_ext_click_area(more_btn, compact ? COMPACT_CORNER_BTN_EXT_CLICK : CORNER_BTN_EXT_CLICK);

	lv_obj_t *more_icon = lv_image_create(more_btn);
	more_btn_icon = more_icon;
	lv_image_set_src(more_icon, &icon_ellipsis_vertical);
	lv_obj_add_style(more_icon, &theme_style_icon, 0);
	paint_overflow_tint(); // the muted menu grey, or the sleeve's with the tint on
	lv_obj_center(more_icon);
	theme_icon_fit_scale(more_icon, &icon_ellipsis_vertical, 22);

	// No button chrome on prev/next: they sit on top of the blurred artwork,
	// and plain glyphs read better there than filled boxes.
	lv_obj_t *prev_btn = lv_btn_create(player_controls_buttons);
	prev_btn_obj = prev_btn;
	lv_obj_set_size(prev_btn, compact ? COMPACT_SKIP_BTN : 76, compact ? COMPACT_SKIP_BTN : 76);
	lv_obj_set_style_bg_opa(prev_btn, 0, 0);
	lv_obj_set_style_border_width(prev_btn, 0, 0);
	lv_obj_set_style_shadow_width(prev_btn, 0, 0);
	prev_icon = lv_image_create(prev_btn);
	lv_image_set_src(prev_icon, &icon_skip_back);
	lv_obj_add_style(prev_icon, &theme_style_icon, 0);
	lv_obj_center(prev_icon);

	lv_obj_add_event_cb(prev_btn, prev_btn_event_cb, LV_EVENT_CLICKED, NULL);
	lv_obj_set_style_opa(prev_btn, LV_OPA_40, LV_STATE_DISABLED); // see apply_connecting()

	// Play/pause: a plain glyph like prev/next, with the same generous hit target
	// -- or, with the legacy look on, the glyph on a disc as wide as the button
	// (paint_play_button()).
	play_btn = lv_btn_create(player_controls_buttons);
	lv_obj_set_size(play_btn, compact ? COMPACT_PLAY_BTN : 84, compact ? COMPACT_PLAY_BTN : 84);
	lv_obj_set_style_bg_opa(play_btn, LV_OPA_TRANSP, 0);
	lv_obj_set_style_border_width(play_btn, 0, 0);
	lv_obj_set_style_shadow_width(play_btn, 0, 0);
	lv_obj_add_event_cb(play_btn, play_btn_event_cb, LV_EVENT_CLICKED, NULL);
	lv_obj_set_style_opa(play_btn, LV_OPA_40, LV_STATE_DISABLED);

	play_btn_icon = lv_image_create(play_btn);
	lv_obj_center(play_btn_icon);
	apply_playback_status(AUDIO_STATUS_STOPPED); // start on the play glyph

	lv_obj_t *next_btn = lv_btn_create(player_controls_buttons);
	next_btn_obj = next_btn;
	lv_obj_set_size(next_btn, compact ? COMPACT_SKIP_BTN : 76, compact ? COMPACT_SKIP_BTN : 76);
	lv_obj_set_style_bg_opa(next_btn, 0, 0);
	lv_obj_set_style_border_width(next_btn, 0, 0);
	lv_obj_set_style_shadow_width(next_btn, 0, 0);
	next_icon = lv_image_create(next_btn);
	lv_image_set_src(next_icon, &icon_skip_forward);
	lv_obj_add_style(next_icon, &theme_style_icon, 0);
	lv_obj_center(next_icon);

	lv_obj_add_event_cb(next_btn, next_btn_event_cb, LV_EVENT_CLICKED, NULL);
	lv_obj_set_style_opa(next_btn, LV_OPA_40, LV_STATE_DISABLED);

	// Album art panel, flush against the top edge (this page hides the status
	// bar, see switch_screen). On the V1 the square sleeve is smaller and
	// centred inside this wider panel; the other players keep their original
	// full-width sleeve. Sizes were worked out before laying out the controls.
	cover_panel = lv_obj_create(player_screen);
	// Dragging the artwork to the right pushes the player back off screen.
	player_sheet_attach_drag(cover_panel, false);
	// And the two taps that stand in for the transport in Album Art Max. On the
	// panel rather than on the sleeve so that the drag above keeps seeing its
	// presses; the callback decides for itself whether the pair landed on the
	// picture.
	lv_obj_add_event_cb(cover_panel, aam_sleeve_tap_cb, LV_EVENT_DOUBLE_CLICKED, NULL);
	// A press held still on the picture opens the queue (issue #379), on the
	// panel for the same reason and with the same question asked of the sleeve.
	sleeve_hold_attach(cover_panel);
	// Studio stretches the panel down over the top of the controls, where the
	// taller shape of the track can reach: presses there go to the slider.
	lv_obj_set_adv_hittest(cover_panel, true);
	lv_obj_add_event_cb(cover_panel, cover_panel_hit_test_cb, LV_EVENT_HIT_TEST, NULL);
	lv_obj_set_size(cover_panel, cover_box_w, cover_box_h);
	lv_obj_align(cover_panel, LV_ALIGN_TOP_MID, 0, 0);
	lv_obj_set_style_bg_color(cover_panel, theme()->cover_bg, 0);
	lv_obj_set_style_border_width(cover_panel, 0, 0);
	lv_obj_set_style_radius(cover_panel, 0, 0);
	lv_obj_set_style_pad_all(cover_panel, 0, 0);
	lv_obj_set_scrollable(cover_panel, false);
	if (compact) {
		// Clear, like the deck: the page's background, and the blur over it
		// once a cover is up, run from the top of the screen to the bottom
		// with no edge where the panel used to end.
		lv_obj_add_style(cover_panel, &compact_clear_style, 0);
	}

	vinyl_record_build(&vinyl_record, player_screen);
	lv_obj_set_hidden(vinyl_record.disc, true);

	// A transparent frame exactly the size of the sleeve. Its rounded clip
	// keeps both the artwork and its overlays inside the same soft corners; the
	// full panel remains the hit target for swipes and the lyrics gesture.
	cover_art_group = lv_obj_create(cover_panel);
	lv_obj_remove_style_all(cover_art_group);
	lv_obj_set_size(cover_art_group, cover_art_w, cover_art_h);
	if (compact) {
		compact_place_sleeve();
	} else {
		lv_obj_center(cover_art_group);
	}
	lv_obj_set_style_bg_opa(cover_art_group, LV_OPA_TRANSP, 0);
	lv_obj_set_style_border_width(cover_art_group, 0, 0);
	lv_obj_set_style_pad_all(cover_art_group, 0, 0);
	lv_obj_set_style_radius(cover_art_group, sleeve_radius, 0);
	lv_obj_set_style_clip_corner(cover_art_group, true, 0);
	lv_obj_set_scrollable(cover_art_group, false);
	lv_obj_set_clickable(cover_art_group, false);
	if (compact) {
		// The empty sleeve's colour, switched on by cover_show() while there
		// is no picture to cover it.
		lv_obj_set_style_bg_color(cover_art_group, theme()->cover_bg, 0);
		lv_obj_set_style_bg_opa(cover_art_group, LV_OPA_COVER, 0);
	}

	// The live badge, top right over the artwork: the one thing that has to be
	// legible at a glance is that this is not a file being played but a
	// broadcast going past. Red because that is what a live indicator is, and
	// deliberately not the accent colour -- it says something about the
	// stream, not about the theme.
	live_badge = lv_label_create(cover_art_group);
	lv_label_set_text(live_badge, tr("player_live"));
	lv_obj_set_style_text_font(live_badge, &font_ui_18, 0);
	lv_obj_set_style_text_color(live_badge, lv_color_white(), 0);
	lv_obj_set_style_bg_color(live_badge, lv_color_make(224, 27, 36), 0); // Adwaita red
	lv_obj_set_style_bg_opa(live_badge, LV_OPA_COVER, 0);
	lv_obj_set_style_radius(live_badge, 6, 0);
	lv_obj_set_style_pad_hor(live_badge, 10, 0);
	lv_obj_set_style_pad_ver(live_badge, 5, 0);
	lv_obj_align(live_badge, LV_ALIGN_TOP_RIGHT, -BADGE_INSET, BADGE_INSET);
	lv_obj_set_hidden(live_badge, true);

	// The Qobuz mark, in the same corner and for the same reason: say where
	// what is playing comes from. It is the white-outlined image, legible even
	// over a black cover, and is not recoloured (theme_style_icon would turn
	// it into a solid square).
	qobuz_badge = lv_image_create(cover_art_group);
	lv_image_set_src(qobuz_badge, &icon_qobuz_badge);
	lv_obj_align(qobuz_badge, LV_ALIGN_TOP_RIGHT, -BADGE_INSET, BADGE_INSET);
	lv_obj_set_hidden(qobuz_badge, true);

	// Same corner, same size: the marks replace each other instead of sitting
	// side by side, and update_qobuz_badge() decides which.
	tidal_badge = lv_image_create(cover_art_group);
	lv_image_set_src(tidal_badge, &icon_tidal_badge);
	lv_obj_align(tidal_badge, LV_ALIGN_TOP_RIGHT, -BADGE_INSET, BADGE_INSET);
	lv_obj_set_hidden(tidal_badge, true);

	// And the third, same corner and same size as the other two.
	podcast_badge = lv_image_create(cover_art_group);
	lv_image_set_src(podcast_badge, &icon_podcast_badge);
	lv_obj_align(podcast_badge, LV_ALIGN_TOP_RIGHT, -BADGE_INSET, BADGE_INSET);
	lv_obj_set_hidden(podcast_badge, true);

	soundcloud_badge = lv_image_create(cover_art_group);
	lv_image_set_src(soundcloud_badge, &icon_soundcloud_badge);
	lv_obj_align(soundcloud_badge, LV_ALIGN_TOP_RIGHT, -BADGE_INSET, BADGE_INSET);
	lv_obj_set_hidden(soundcloud_badge, true);

	jellyfin_badge = lv_image_create(cover_art_group);
	lv_image_set_src(jellyfin_badge, &icon_jellyfin_badge);
	lv_obj_align(jellyfin_badge, LV_ALIGN_TOP_RIGHT, -BADGE_INSET, BADGE_INSET);
	lv_obj_set_hidden(jellyfin_badge, true);

	// Shown while there is no artwork for the current track. The mark is drawn
	// at 128x128 natively, which overflows a V1 sleeve, so it is scaled to a
	// share of the sleeve (placeholder_rescale, also on a change of layout).
	cover_placeholder_icon = lv_image_create(cover_panel);
	lv_image_set_src(cover_placeholder_icon, &icon_music_note);
	lv_obj_add_style(cover_placeholder_icon, &theme_style_text_dim, 0);
	lv_obj_set_style_image_recolor(cover_placeholder_icon, theme()->text_secondary, 0);
	lv_obj_set_style_image_recolor_opa(cover_placeholder_icon, LV_OPA_COVER, 0);
	lv_obj_center(cover_placeholder_icon);
	placeholder_rescale();

	// Where the title and the star go in the alternative layout: two pills in
	// one bottom corner of the sleeve and a disc in the other. Built empty and
	// hidden; apply_layout() moves the real labels into them.
	//
	// Children of the clipped artwork frame so they sit on the sleeve and
	// travel with it. The column keeps the two pills stacked and left-aligned
	// while each is only as wide as its own words.
	alt_text_col = lv_obj_create(cover_art_group);
	lv_obj_remove_style_all(alt_text_col);
	lv_obj_set_size(alt_text_col, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
	lv_obj_align(alt_text_col, LV_ALIGN_BOTTOM_LEFT, alt_pad, -alt_pad);
	lv_obj_set_flex_flow(alt_text_col, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_flex_align(alt_text_col, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
	lv_obj_set_style_pad_row(alt_text_col, 6, 0);
	lv_obj_set_scrollable(alt_text_col, false);
	lv_obj_set_hidden(alt_text_col, true);
	// None of this takes presses. A plain object is clickable the moment it is
	// made, and these lie on the artwork -- which is the surface the player is
	// dragged shut by. Left clickable they swallowed every gesture that began
	// on the title, so putting the player away by pushing it off the right of
	// the screen worked everywhere except on the words naming the track.
	lv_obj_set_clickable(alt_text_col, false);

	for (int i = 0; i < 2; i++) {
		lv_obj_t *pill = lv_obj_create(alt_text_col);
		lv_obj_remove_style_all(pill);
		lv_obj_set_style_radius(pill, LV_RADIUS_CIRCLE, 0);
		lv_obj_set_style_bg_opa(pill, LV_OPA_COVER, 0);
		lv_obj_set_style_pad_hor(pill, alt_pill_pad_h, 0);
		lv_obj_set_style_pad_ver(pill, alt_pill_pad_v, 0);
		lv_obj_set_size(pill, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
		// No shadow. There was one, to keep a pill from disappearing into a
		// patch of sleeve the same colour as itself -- but that was when the
		// fill was the sleeve's colour at full strength. It is now a dark
		// surface of fixed weight, which separates from artwork on its own, and
		// the shadow under it only made the pill look pasted on.
		lv_obj_set_scrollable(pill, false);
		lv_obj_set_clickable(pill, false);
		if (i == 0) {
			alt_title_pill = pill;
		} else {
			alt_artist_pill = pill;
		}
	}

	alt_fav_circle = lv_obj_create(cover_art_group);
	lv_obj_remove_style_all(alt_fav_circle);
	lv_obj_set_size(alt_fav_circle, alt_fav_size, alt_fav_size);
	lv_obj_set_style_radius(alt_fav_circle, LV_RADIUS_CIRCLE, 0);
	lv_obj_set_style_bg_opa(alt_fav_circle, LV_OPA_COVER, 0);
	lv_obj_align(alt_fav_circle, LV_ALIGN_BOTTOM_RIGHT, -alt_pad, -alt_pad);
	lv_obj_set_scrollable(alt_fav_circle, false);
	// Likewise: the star's own button is a child of this and takes its own
	// presses, so the disc around it has no reason to take any.
	lv_obj_set_clickable(alt_fav_circle, false);
	lv_obj_set_hidden(alt_fav_circle, true);

	cover_img = lv_image_create(cover_art_group);
	lv_obj_set_style_radius(cover_img, sleeve_radius, 0);
	lv_obj_set_style_clip_corner(cover_img, true, 0);
	lv_obj_center(cover_img);
	lv_obj_set_hidden(cover_img, true);

	// Poster's fade: a gradient from nothing to the deck's own colour over the
	// foot of the sleeve, so the photograph melts into the controls instead of
	// meeting them at a line. Over the artwork's frame and under the words'
	// page built below; hidden except when Poster has a sleeve to melt
	// (poster_fade_apply, from cover_show).
	poster_fade = lv_obj_create(cover_panel);
	lv_obj_set_size(poster_fade, cover_box_w, POSTER_FADE_HEIGHT);
	lv_obj_align(poster_fade, LV_ALIGN_BOTTOM_MID, 0, 0);
	lv_obj_set_style_radius(poster_fade, 0, 0);
	lv_obj_set_style_border_width(poster_fade, 0, 0);
	lv_obj_set_style_pad_all(poster_fade, 0, 0);
	lv_obj_set_scrollable(poster_fade, false);
	lv_obj_set_clickable(poster_fade, false);
	lv_style_init(&poster_fade_style);
	lv_style_set_bg_opa(&poster_fade_style, LV_OPA_COVER);
	poster_fade_grad.stops_count = 2;
	poster_fade_grad.dir = LV_GRAD_DIR_VER;
	poster_fade_grad.stops[0].opa = LV_OPA_TRANSP;
	poster_fade_grad.stops[0].frac = 0;
	poster_fade_grad.stops[1].opa = LV_OPA_COVER;
	poster_fade_grad.stops[1].frac = 255;
	lv_style_set_bg_grad(&poster_fade_style, &poster_fade_grad);
	lv_obj_add_style(poster_fade, &poster_fade_style, 0);
	poster_fade_paint(); // the stops take the deck's colour
	lv_obj_set_hidden(poster_fade, true);

	// Immersive's frosted foot: the image object the blurred band lands in,
	// parked at the foot of the full panel, reaching over the sleeve's foot
	// by IMMERSIVE_FROST_OVERHEAD above the deck it stands under, below the
	// words' page. COVER and not STRETCH: between the change of arrangement
	// and the band that follows it, the picture on hand is still the old
	// shape, and stretching that is a visibly squashed sleeve.
	immersive_blur = lv_image_create(cover_panel);
	lv_obj_set_size(immersive_blur, cover_box_w, immersive_frost_height());
	lv_obj_align(immersive_blur, LV_ALIGN_BOTTOM_MID, 0, 0);
	lv_image_set_inner_align(immersive_blur, LV_IMAGE_ALIGN_COVER);
	lv_obj_set_clickable(immersive_blur, false);
	lv_obj_set_hidden(immersive_blur, true);

	// ---------------------------------------------------------------------
	// Studio: the blurred sleeve behind the whole screen, and everything else
	// laid out over it.
	//
	// The background is a child of the page rather than of the artwork, so it
	// reaches under the controls as well; the panel that carries the rest is a
	// child of the artwork, so it travels with the sheet. Nothing on either
	// takes a press: the surface under them is what the player is pushed shut
	// by, and the buttons that do take presses are moved here from elsewhere.
	// ---------------------------------------------------------------------
	studio_bg = lv_image_create(player_screen);
	lv_obj_set_ignore_layout(studio_bg, true);
	lv_obj_set_size(studio_bg, cfg->screen_width, cfg->screen_height);
	lv_obj_set_pos(studio_bg, 0, 0);
	// COVER and not STRETCH: the blurred copy is asked for at the shape of the
	// screen, but between a change of arrangement and the picture that follows
	// it the one on hand is still the old shape, and stretching that is a
	// visibly squashed sleeve.
	lv_image_set_inner_align(studio_bg, LV_IMAGE_ALIGN_COVER);
	lv_obj_set_clickable(studio_bg, false);
	lv_obj_set_hidden(studio_bg, true);
	lv_obj_move_background(studio_bg);

	studio_box_w = cover_box_w;
	int studio_controls_h = compact ? 96 : STUDIO_CONTROLS_H;
	studio_box_h = (int)cfg->screen_height - studio_controls_h -
					(compact ? 0 : 2 * (menu_gap - PLAYER_MENU_GAP));
	if (studio_box_h < cover_box_h) {
		studio_box_h = cover_box_h;
	}
	studio_box = lv_obj_create(cover_panel);
	lv_obj_remove_style_all(studio_box);
	lv_obj_set_size(studio_box, studio_box_w, studio_box_h);
	lv_obj_set_pos(studio_box, 0, 0);
	lv_obj_set_scrollable(studio_box, false);
	lv_obj_set_clickable(studio_box, false);
	lv_obj_set_hidden(studio_box, true);

	studio_head = lv_obj_create(studio_box);
	lv_obj_remove_style_all(studio_head);
	lv_obj_set_size(studio_head, cover_box_w - 2 * STUDIO_INFO_MARGIN, STUDIO_HEAD_H);
	lv_obj_set_scrollable(studio_head, false);
	lv_obj_set_clickable(studio_head, false);

	// Centred in the head and not filling it: the ellipsis sits at the right
	// edge and the chevron at the left, and the two names have to stop before
	// they reach either -- on both sides, or a long title would be centred
	// against one of them.
	studio_text_col = lv_obj_create(studio_head);
	lv_obj_remove_style_all(studio_text_col);
	lv_obj_set_size(studio_text_col, cover_box_w - 2 * STUDIO_INFO_MARGIN - 2 * STUDIO_HEAD_SIDE_ROOM, LV_SIZE_CONTENT);
	lv_obj_align(studio_text_col, LV_ALIGN_CENTER, 0, 0);
	lv_obj_set_flex_flow(studio_text_col, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_flex_align(studio_text_col, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
	lv_obj_set_style_pad_row(studio_text_col, 4, 0);
	lv_obj_set_style_text_align(studio_text_col, LV_TEXT_ALIGN_CENTER, 0);
	lv_obj_set_scrollable(studio_text_col, false);
	lv_obj_set_clickable(studio_text_col, false);

	// The sleeve at whatever size studio_place() settles on. The picture is
	// decoded at the width of the screen for the standard arrangement, so it is
	// scaled down here rather than decoded twice.
	studio_cover = lv_image_create(studio_box);
	lv_obj_set_ignore_layout(studio_cover, true);
	lv_image_set_inner_align(studio_cover, LV_IMAGE_ALIGN_STRETCH);
	lv_obj_set_style_radius(studio_cover, compact ? 14 : 18, 0);
	lv_obj_set_style_clip_corner(studio_cover, true, 0);
	lv_obj_set_clickable(studio_cover, false);

	// What stands in the sleeve's place when the track has no artwork: the same
	// surface and the same mark the full-width cover panel uses, at the size
	// this arrangement gives the sleeve, and the sleeve's own corners -- a track
	// with no artwork must not leave a square that looks different from the one
	// a track with artwork leaves.
	studio_empty = lv_obj_create(studio_box);
	lv_obj_set_ignore_layout(studio_empty, true);
	lv_obj_add_style(studio_empty, &theme_style_panel, 0);
	lv_obj_set_style_border_width(studio_empty, 0, 0);
	lv_obj_set_style_radius(studio_empty, compact ? 14 : 18, 0);
	lv_obj_set_scrollable(studio_empty, false);
	lv_obj_set_clickable(studio_empty, false);
	lv_obj_set_hidden(studio_empty, true);

	studio_empty_icon = lv_image_create(studio_empty);
	lv_obj_set_style_image_recolor_opa(studio_empty_icon, LV_OPA_COVER, 0);
	lv_obj_center(studio_empty_icon);
	lv_obj_set_clickable(studio_empty_icon, false);

	studio_quality = lv_obj_create(studio_box);
	lv_obj_remove_style_all(studio_quality);
	lv_obj_set_flex_flow(studio_quality, LV_FLEX_FLOW_ROW);
	lv_obj_set_flex_align(studio_quality, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
	lv_obj_set_style_pad_column(studio_quality, 8, 0);
	lv_obj_set_scrollable(studio_quality, false);
	lv_obj_set_clickable(studio_quality, false);

	// No theme_style_icon here: the four quality marks carry their own colours,
	// which is how the track lists draw them, and a recolour to the text colour
	// flattens all four into the same grey glyph.
	studio_quality_icon = lv_image_create(studio_quality);

	hiresbadge_build(&hires_badge, cover_art_group);
	lv_obj_add_event_cb(hires_badge.box, hires_size_changed_cb, LV_EVENT_SIZE_CHANGED, NULL);
	hires_style = player_hires_style_get();
	hiresbadge_apply(&hires_badge, hires_style);

	lyrics_build();

	// Album Art Max's own pieces: the header row, the block the band stands
	// in, the veil and the clocks, the two corners of the sleeve, and the
	// three lines that stand in for the ellipsis. Built in every arrangement
	// and hidden in all but one, as Poster's are: they are moved into place by
	// apply_layout(), so they have to exist before it can run.
	aam_status_h = compact ? cfg->top_bar_height : 0;
	aam_build();
	sticker_view_build(&sticker_view, player_screen, cover_panel, play_btn);
	// LCD's pieces: the hairline, the two segment clocks, the dot bar, the
	// rule and the foot's labels. Built in every arrangement and hidden in all
	// but one, so apply_layout() can move into it like into the others.
	lcd_build();

	// Last, so it is above the artwork: an invisible strip exactly where the
	// status bar would be, owning the pull-down that brings the sheet in.
	lv_obj_t *top_edge = lv_obj_create(player_screen);
	lv_obj_remove_style_all(top_edge);
	// With the status bar hidden, this strip is the only place to start the
	// pull. Extend it below the glass edge area so a case lip does not make the
	// gesture needlessly finicky.
	lv_obj_set_size(top_edge, cfg->screen_width, bp_pick(cfg->top_bar_height + 20, cfg->top_bar_height + 12));
	lv_obj_set_pos(top_edge, 0, 0);
	lv_obj_set_scrollable(top_edge, false);
	lv_obj_set_clickable(top_edge, true);
	lv_obj_add_event_cb(top_edge, player_top_sheet_pull_cb, LV_EVENT_PRESSED, NULL);
	lv_obj_add_event_cb(top_edge, player_top_sheet_pull_cb, LV_EVENT_PRESSING, NULL);
	lv_obj_add_event_cb(top_edge, player_top_sheet_pull_cb, LV_EVENT_RELEASED, NULL);
	lv_obj_add_event_cb(top_edge, player_top_sheet_pull_cb, LV_EVENT_PRESS_LOST, NULL);
	lv_obj_move_foreground(top_edge);

	// The backdrop over a loaded cover is always the dark treatment -- same
	// look in both themes; only the no-cover panel follows the theme.
	cover_set_backdrop_light(false);

	// Whichever arrangement was left selected, now that every widget it moves
	// exists -- and whether the controls follow the sleeve's colour, which is
	// off unless it was switched on.
	int saved_shape = (int)config_get_int("screen", "player_art_shape", PLAYER_ART_ROUNDED);
	art_shape = saved_shape >= PLAYER_ART_ROUNDED && saved_shape <= PLAYER_ART_VINYL
		? (player_art_shape_t)saved_shape : PLAYER_ART_ROUNDED;
	cover_tint = config_get_bool("screen", "player_cover_tint", false);
	play_legacy = config_get_bool("screen", "player_legacy_play", false);
	paint_play_button(); // the button was built before the setting was read
	aam_leftie = config_get_bool("screen", "player_aam_leftie", false);
	show_recording_year = config_get_bool("screen", "player_recording_year", false);
	int saved = (int)config_get_int("screen", "player_layout_alt", 0);
	layout_choice = (saved == (int)PLAYER_LAYOUT_ALTERNATIVE)  ? PLAYER_LAYOUT_ALTERNATIVE
						: (saved == (int)PLAYER_LAYOUT_STUDIO)	   ? PLAYER_LAYOUT_STUDIO
						: (saved == (int)PLAYER_LAYOUT_IMMERSIVE) ? PLAYER_LAYOUT_IMMERSIVE
						: (saved == (int)PLAYER_LAYOUT_POSTER)	   ? PLAYER_LAYOUT_POSTER
						: (saved == (int)PLAYER_LAYOUT_ALBUM_ART_MAX) ? PLAYER_LAYOUT_ALBUM_ART_MAX
						: (saved == (int)PLAYER_LAYOUT_VINYL) ? PLAYER_LAYOUT_VINYL
						: (saved == (int)PLAYER_LAYOUT_STICKER) ? PLAYER_LAYOUT_STICKER
						: (saved == (int)PLAYER_LAYOUT_LCD) ? PLAYER_LAYOUT_LCD
														  : PLAYER_LAYOUT_STANDARD;
	// apply_layout() below puts the standard one up first: none of the others
	// is in force until it says so.
	layout_alt_now = false;
	layout_studio_now = false;
	layout_immersive_now = false;
	layout_poster_now = false;
	layout_aam_now = false;
	layout_vinyl_now = false;
	layout_sticker_now = false;
	layout_lcd_now = false;
	apply_layout();

	fonts_register_change(vinyl_hires_fit);
	fonts_register_change(lcd_refit);
	theme_register_refresh(player_refresh_theme);
}


