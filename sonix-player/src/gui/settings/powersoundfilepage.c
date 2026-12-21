#include "powersoundfilepage.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include "src/gui/board_profile.h"
#include "src/gui/fonts/fonts.h"
#include "src/gui/settings/powersettings.h"
#include "src/gui/shell/settingsrow.h"
#include "src/gui/shell/switcher.h"
#include "src/gui/shell/theme.h"
#include "src/gui/shell/toast.h"
#include "src/system/core/config.h"
#include "src/system/core/lang.h"

lv_obj_t *powersoundfilepage_screen;

#define PAGE_ROWS 24
#define MAX_ENTRIES 2000

typedef struct { char name[256]; bool directory; } entry_t;
static entry_t *entries;
static int entry_count, entry_capacity, entry_built;
static char current[POWERSOUND_PATH_SIZE];
static powersound_event_t event;
static lv_obj_t *list, *path_label, *empty_label, *more_row;

static bool dir_exists(const char *path) {
	int fd = powersound_card_open(path, true);
	if (fd < 0) return false;
	close(fd); return true;
}

static int entry_cmp(const void *a, const void *b) {
	const entry_t *x = a, *y = b;
	if (x->directory != y->directory) return x->directory ? -1 : 1;
	int cmp = strcasecmp(x->name, y->name);
	return cmp ? cmp : strcmp(x->name, y->name);
}

static bool child_path(const char *name, char *out, size_t size) {
	int n = current[0] ? snprintf(out, size, "%s/%s", current, name) : snprintf(out, size, "%s", name);
	if (n < 0 || (size_t)n >= size) { out[0] = '\0'; return false; }
	return true;
}

static void rebuild(void);
static void row_cb(lv_event_t *e) {
	if (switcher_back_drag_active()) return;
	int index = (int)(intptr_t)lv_event_get_user_data(e);
	if (index < 0 || index >= entry_count) return;
	char next[POWERSOUND_PATH_SIZE];
	if (!child_path(entries[index].name, next, sizeof(next))) return;
	if (entries[index].directory) { snprintf(current, sizeof(current), "%s", next); rebuild(); return; }
	if (!powersound_custom_valid(next)) { toast_error("power_sound_invalid"); return; }
	powersound_set_choice(event, POWERSOUND_CUSTOM);
	powersound_set_custom(event, next);
	config_save();
	switch_screen(powersettings_screen);
}

static void more_cb(lv_event_t *e) {
	(void)e;
	if (more_row) { lv_obj_delete(more_row); more_row = NULL; }
	int end = entry_built + PAGE_ROWS;
	if (end > entry_count) end = entry_count;
	for (int i = entry_built; i < end; i++) {
		lv_obj_t *row = settingsrow_action(list, entries[i].name, row_cb, (void *)(intptr_t)i);
		settingsrow_name_lines(row, 2);
		lv_label_set_text(settingsrow_name_label(row), entries[i].name); // a filename, not a translation key
		if (entries[i].directory) lv_obj_set_style_text_color(settingsrow_name_label(row), theme()->accent, 0);
	}
	entry_built = end;
	if (entry_built < entry_count) more_row = settingsrow_action(list, "power_sound_more", more_cb, NULL);
}

static void read_folder(void) {
	free(entries); entries = NULL; entry_count = entry_capacity = entry_built = 0;
	int fd = powersound_card_open(current, true);
	if (fd < 0) return;
	DIR *dir = fdopendir(fd);
	if (!dir) { close(fd); return; }
	for (;;) {
		errno = 0;
		struct dirent *de = readdir(dir);
		if (!de) break;
		if (de->d_name[0] == '.' || strlen(de->d_name) >= sizeof(entries[0].name)) continue;
		struct stat st;
		if (fstatat(dirfd(dir), de->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0) continue;
		bool directory = S_ISDIR(st.st_mode);
		if (!directory && (!S_ISREG(st.st_mode) || !powersound_supported_name(de->d_name))) continue;
		if (entry_count >= MAX_ENTRIES) break;
		if (entry_count == entry_capacity) {
			int cap = entry_capacity ? entry_capacity * 2 : 32;
			if (cap > MAX_ENTRIES) cap = MAX_ENTRIES;
			entry_t *grown = realloc(entries, (size_t)cap * sizeof(*entries));
			if (!grown) break;
			entries = grown; entry_capacity = cap;
		}
		snprintf(entries[entry_count].name, sizeof(entries[entry_count].name), "%s", de->d_name);
		entries[entry_count++].directory = directory;
	}
	closedir(dir);
	if (entry_count > 1) qsort(entries, (size_t)entry_count, sizeof(*entries), entry_cmp);
}

static void rebuild(void) {
	if (!list) return;
	lv_obj_clean(list); more_row = NULL;
	read_folder();
	lv_label_set_text(path_label, current[0] ? current : "/");
	lv_obj_set_hidden(empty_label, entry_count > 0);
	more_cb(NULL);
}

static bool go_up(void) {
	if (!current[0]) return false;
	char *slash = strrchr(current, '/');
	if (slash) *slash = '\0'; else current[0] = '\0';
	rebuild();
	return true;
}

static bool can_go_up(void) { return current[0] != '\0'; }

static void default_cb(lv_event_t *e) {
	(void)e;
	powersound_set_choice(event, POWERSOUND_CUSTOM);
	powersound_set_custom(event, "");
	config_save();
	switch_screen(powersettings_screen);
}

static void loaded_cb(lv_event_t *e) { (void)e; rebuild(); }

void powersoundfilepage_open(powersound_event_t selected) {
	if (selected != POWERSOUND_ON && selected != POWERSOUND_OFF) return;
	event = selected;
	current[0] = '\0';
	char saved[POWERSOUND_PATH_SIZE];
	if (powersound_custom_path(event, saved, sizeof(saved)) && saved[0]) {
		char *slash = strrchr(saved, '/');
		if (slash) { *slash = '\0'; if (dir_exists(saved)) snprintf(current, sizeof(current), "%s", saved); }
	}
	if (!current[0] && dir_exists("Sounds/Power")) snprintf(current, sizeof(current), "%s", "Sounds/Power");
	switch_screen(powersoundfilepage_screen);
}

void powersoundfilepage_init(gui_config_t *cfg) {
	lv_obj_t *container = settingsrow_page(powersoundfilepage_screen, cfg, "power_sound_choose");
	settingsrow_action(container, "power_sound_use_default", default_cb, NULL);
	path_label = lv_label_create(container);
	lv_obj_set_width(path_label, lv_pct(100));
	lv_label_set_long_mode(path_label, LV_LABEL_LONG_DOT);
	lv_obj_add_style(path_label, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(path_label, &font_ui_14, 0);
	lv_label_set_text(path_label, "/");
	empty_label = lv_label_create(container);
	lv_obj_set_width(empty_label, lv_pct(100));
	lv_label_set_long_mode(empty_label, LV_LABEL_LONG_WRAP);
	lv_obj_add_style(empty_label, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(empty_label, &font_ui_14, 0);
	lv_label_set_text(empty_label, tr("power_sound_empty"));
	list = lv_obj_create(container);
	lv_obj_set_width(list, lv_pct(100));
	lv_obj_set_height(list, LV_SIZE_CONTENT);
	lv_obj_set_style_bg_opa(list, 0, 0);
	lv_obj_set_style_border_width(list, 0, 0);
	lv_obj_set_style_pad_all(list, 0, 0);
	lv_obj_set_style_pad_row(list, bp_is_tempotec_v1() ? 6 : 12, 0);
	lv_obj_set_scrollable(list, false);
	lv_obj_set_scrollbar_mode(list, LV_SCROLLBAR_MODE_OFF);
	lv_obj_set_flex_flow(list, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_flex_align(list, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
	lv_obj_add_event_cb(powersoundfilepage_screen, loaded_cb, LV_EVENT_SCREEN_LOADED, NULL);
	switcher_set_back_guard(powersoundfilepage_screen, go_up);
	switcher_set_back_guard_peek(powersoundfilepage_screen, can_go_up);
}
