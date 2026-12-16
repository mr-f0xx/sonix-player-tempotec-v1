#ifndef FONTDOWNLOAD_H
#define FONTDOWNLOAD_H

#include <stdbool.h>

// True when a bold.otf is already present in <sd_root>/Fonts. Existing user
// fonts are retained; the downloader never replaces one.
bool fontdownload_present(const char *sd_root);

// Fetches the optional MiSans bold face over verified HTTPS and installs it
// atomically in <sd_root>/Fonts/bold.otf. Intended for a background worker;
// this function blocks.
bool fontdownload_install(const char *sd_root);

#endif /* FONTDOWNLOAD_H */
