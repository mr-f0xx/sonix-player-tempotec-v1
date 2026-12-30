#ifndef AUDIOBOOKSHELF_PAGE_H
#define AUDIOBOOKSHELF_PAGE_H

#include "src/gui/shell/gui.h"

// The Audiobookshelf page: Continue Listening, Libraries, Search and Saved
// tiles over a browse list, a book detail page (metadata, chapters, Play /
// Resume, Download) and the server settings. Built only while the
// "audiobookshelf" Plugins switch is on.

extern lv_obj_t *audiobookshelf_screen;

void audiobookshelfpage_init(gui_config_t *cfg);

#endif /* AUDIOBOOKSHELF_PAGE_H */
