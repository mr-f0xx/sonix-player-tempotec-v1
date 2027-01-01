# Features

---

## Supported audio formats



`.wav` `.flac` `.mp3` `.ogg` `.opus` `.m4a` `.m4b` `.mp4` `.aac` `.wv` `.wvc` `.ape` `.dsf` `.dff` `.aif` `.aiff` `.aifc` `.caf`

**CUE sheets** split a single ripped disc into up to 99 tracks, taking the format from the file the sheet points at (and finding the audio file by stem when its extension differs from the `FILE` line). WAVs carrying their own RIFF markers work the same way.

**Format & tag tolerance** - Containers and codecs are identified from file contents rather than extensions, so misnamed files scan and play cleanly. FLAC files carrying leading ID3v2 headers, broken or non-standard ID3v2 tags (v2.4 non-syncsafe sizes, unsynchronised UTF-16 frames, zlib-compressed frames, BOM-less UTF-16, chained tags), multi-page Ogg Vorbis/Opus comment headers, and APEv2/ASF/MP4/RIFF/AIFF/CAF metadata are all read reliably. Tag text written in Shift-JIS or EUC-JP under the Latin-1 encoding byte — which is what a tagger on a Japanese machine left there, and what made a whole library read as `© ä Þ Ý - é` — is decoded to the characters it was written as, in ID3v2 frames, ID3v1 fields and audiobook chapter titles, alongside Latin-1, UTF-8 and Windows-1251 text.

**WAV and AIFF tags** are read from the ID3 chunk taggers add to them, so titles in any script and the cover come through; a WAV's own INFO list fills in whatever that leaves empty.

## Audio

- **Volume** - The same volume curve as the stock player is used.
- **Remember Volume** Four levels remembered separately, one per output: 3.5 mm, 4.4 mm, USB-C, Bluetooth.
- **Graphic EQ** - 10 bands at 31 Hz to 16 kHz, ±12 dB. Ten built-in presets and
  as many of your own as you like.
- **Parametric EQ** - 10 bands, each with frequency 20 Hz to 20 kHz, gain
  ±15 dB in tenths, Q from 0.10 to 10.00, and five shapes: peak, low shelf,
  high shelf, low-pass, high-pass. Preamp −15 to +6 dB. The page draws the real
  response, computed from the coefficients that are running. In a band, tap
  the frequency, gain or Q above its slider to type the exact value on a
  keypad: the sliders move in steps, and a published correction rarely lands
  on one. The frequency is typed in Hz or kHz (the key beside OK switches
  unit) and is kept to the whole Hz; anything out of range is brought back to
  the nearest limit. Presets are
  Equalizer APO files in the `PEQ` folder of the card: the `ParametricEQ.txt`
  that AutoEq publishes for your headphones loads as it is, and a preset saved
  on the player opens in APO. Two persistent PEQ profiles keep separate bands,
  preamp and on/off states for two pairs of headphones. Select Profile 1 or 2
  on the PEQ page; importing, saving or resetting affects only that profile.
  The numbered **PEQ profile** button in Control Centre switches between them
  without leaving playback. It is added after the existing buttons: swipe
  to the control centre's second page if it is below the first eight, or use
  Settings → More → Control centre to make room for it on a full panel. A long press opens the PEQ page.
  Existing PEQ settings become Profile 1; Profile 2 starts flat and off. Switching is manual and
  preserves each profile's on/off state, rather than enabling EQ automatically.
  The PEQ page's **Automatic level** switch can disable automatic EQ headroom and
  MSEB level compensation; with it off, the preamp is manual and loading a preset
  keeps the current preamp while replacing its filters.
- **MSEB** - HiBy's MageSound tuning, matched to the stock player: 10
  characteristics driven by 13 filters, with the slider travel selectable
  between 20, 40 and 100.
- The graphic EQ, PEQ and MSEB run on **radio stations** too: the same chain a
  track from the card goes through, applied to the stereo PCM about to be
  written. A station is not a file, but what is tuned is for the headphones.
- **Soundfield** - mid/side width from mono to twice natural, starting at 1.50
  for an audible widening when switched on (1.00 is neutral).
- **Channel balance** - ±20 dB in half-decibel steps.
- **Crossfeed** - level, cutoff and delay, all adjustable.
- **ReplayGain** - off, track or album, read from the tags. The correction is
  held back from the file's peak so it cannot clip, using the true
  (inter-sample) peak tag when the tagger wrote one and the sample peak when
  it did not.
- **Fade** - one to twelve seconds at the track boundary.
- **Gapless** - on by default; the PCM device stays open between tracks of the same shape. A track that ends on its own hands over its queue. A manual skip (next, previous, or a track picked from a list) drops the old queue and keeps the device open, so the next track skips the device open and the DAC mute. A saved `audio.gapless = 0` turns it off.
- **DSD** - DoP by default, with nothing in the chain allowed to touch the
  samples; or converted here to 176.4 kHz PCM. DoP falls back to conversion by
  itself when the device refuses the rate.
- **DAC controls** - four digital filters, DRE, NOS, high gain, and DSD gain
  compensation from 0 to 6 dB.
- **Line out** - drives the jack at a fixed level for an amplifier, refuses
  volume changes while on, and puts your level back on the way out.
- **USB DAC** - the player becomes a USB sound card, 32 kHz to 384 kHz. The
  Control Centre remains available for EQ, PEQ, MSEB, gain and output controls;
  the graphic EQ, PEQ and MSEB process incoming PCM, while DSD passes through
  untouched. An optional **Low latency** switch on the DAC page is off by
  default; it requests a 46 ms ALSA output buffer instead of the standard
  80 ms and requests real-time priority for the USB audio worker. If the
  smaller buffer is refused, playback retries at the standard depth and the
  page says so.
  The buffer is not smaller than 46 ms on purpose: audio.c splits it into four
  periods, and the ~5 ms periods a 20 ms request produced stalled the output and
  froze the player on a real V1 (issue #545). 46 ms keeps periods in the range
  the hardware is proven to run while still cutting the standard delay nearly in
  half. The end-to-end delay still needs measuring on the V1.
- **USB audio out** - a DAC or USB-C headphones driven with the player as host,
  announced with the card's own name when it is plugged in and again when it
  goes. A desktop DAC on a Type-C adapter that accepts only one format is
  handled by **48 kHz compatibility** (Developer options, or switched on by
  itself when a card refuses the track's own format): every track is converted
  to 48 kHz / 16 bit before it leaves the port, DSD included -- through a
  conversion rather than as DoP, because a resampled DoP bitstream is noise.
  Off by default, and only in force while a card is really the output.
- **External USB DAC** - a switch under Developer options that keeps the
  USB-C port supplying power and acting as host, for a dongle that the
  default dual-role setting never brings up. It is what made a JCally and
  an ESR dongle work on a TempoTec V1; it stays on across reboots until it
  is switched off. **A computer or a charger must not be connected while
  it is on.** ADB, DAC mode and card sharing take the port over from it and
  give it back afterwards, and it is given back automatically before a
  suspend. The port's role is also read back every second while it is held
  and written again if the controller has returned to its own default, which
  it does on its own after an attach or a detach. A dongle that goes quiet is
  never routed around: the track waits for it rather than being played to the
  built-in DAC, and switching the Bluetooth radio off does not take the route
  back either. The dongle's own volume control does most of the attenuation
  rather than being left at full gain with the samples turned down, which is
  what keeps a sensitive pair of IEMs free of background hiss -- and how far
  down that control really works is measured as the dongle is picked up, so the
  knob stays smooth and audible all the way to zero instead of going dead where
  the dongle's output stops following. The older twenty-second **Try external
  USB DAC** trial is still there, underneath it, for a one-off test that leaves
  no setting behind.
- **In-line remote** - the three-button cable remote: one click play/pause, two
  next, three previous.

## Library

- **Sorting across alphabets** - a collation that groups by script, folds case and accents, and skips leading articles unless you turn that off.
- **A–Z strip** - shown when scrolling a list.
- **Search** across tracks, albums and artists.
- **Albums with the same name stay apart** - an album is its name and whose it is: the album artist, the artist when there is none, and the folder when there is neither.
- **Quality badges** under a title: lossy, CD, Hi-Fi, DSD.
- **Explicit tracks are marked** with 🅴 in lists and on the now-playing title. The flag comes from the file's own iTunes advisory tag on M4A/AAC and M4A/ALAC (`rtng`, or a `----:ITUNESADVISORY` freeform tag): `1` (and the older `4`) marks it, `0` and `2` do not. A track marks its album as well, so a record with one explicit song is marked wherever its name appears. The name itself is never changed -- sorting, searching and opening the record still use the tag text.
- **Remembered file browser** - Browse returns to the last folder and scroll position after a restart, regardless of which track is playing. If no saved folder is available, it falls back to the remembered local track’s folder (when Remember track is on), then Music or the card root.
- **Browse covers** - under **Music → Settings → Library**, enable **Browse folder covers** to replace folder icons with cover art in the list, or **Browse cover grid** for a 2×2 cover grid on the V1. The grid includes both folders and tracks and shows covers even if the list option is off. Folders use their cover file or the first track’s embedded art; entries without art get a neutral placeholder. Both options apply only inside the card’s Music folder and its subfolders, and are off by default. The grid distinguishes loading from missing art, keeps recently viewed covers in memory, and prepares nearby covers after the visible ones.
- **Years, Playlists and Favourites** - tiles on the Music page alongside All tracks, Albums, Artists, Album artists, Genres and Browse. Favourites can be moved into the order you prefer or hidden like the other tiles. Every local track play is counted in the library database, and the most-listened tracks are listed, with their play counts, in **Music → Stats → Top tracks** -- so the page no longer carries a tile of its own for them. The Music page tiles can be reordered or hidden via **Music → Settings → Library → Rearrange main page**.
- **Top tracks, artists and albums in Stats** - the listening statistics page carries three "Top" cards, each with the play count beside every row and a **See all** page holding the whole list: tapping a track plays it, tapping an album opens its tracks and tapping an artist opens their page. A Music page arranged by an earlier build, with a Most played tile on it, keeps that tile's place among the ones not in use.
- **Picture viewer** - JPEG (`.jpg`, `.jpeg`) and PNG (`.png`) images can be opened directly from the File Manager.
- **Video player** - `.mpg`, `.mpeg`, `.mpe`, `.mpv` and `.m1v` files open from the File Manager and play on the panel. MPEG-1 video with MP2 audio in an MPEG-PS container is decoded in software and blitted straight to the framebuffer, bypassing LVGL while it runs. Frames are rotated 90° clockwise into the 240×320 portrait panel and cropped to fill it, and a double-tap switches between landscape and portrait. A tap brings up a control strip along the panel edge with elapsed and remaining time, play/pause and a progress bar; it hides after three seconds, and a tap on a hidden one only brings it back. With it showing, a tap on the picture pauses or resumes, a tap on the bar jumps there, and pressing and sliding on the picture scrubs. Next and Previous seek ±30 seconds and Play/Pause pauses, while the volume keys keep their usual job. Audio is the master clock: the position comes from the samples written to ALSA less what the card reports as still queued, frames more than 100 ms behind are dropped rather than queued, and ALSA write backpressure paces the decode, so a file too heavy for the CPU loses frames instead of drifting out of sync. Starting a video stops local music and waits for the audio device. Letting the screen go dark pauses the video and hands the panel back; waking resumes it, waiting for the screensaver to be dismissed when one is up. The picture needs the real framebuffer, so this is a V1 feature and not an emulator or desktop one.
- **Playlists** - create, rename, reorder, delete. A long press on a row of All tracks, Albums, Artists or Album artists starts a selection, and the chosen tracks, albums or artists go into the queue, the favourites or a playlist together. Inside a playlist or the favourites the selection also takes the chosen tracks out, after asking. In the file browser the same works on tracks and folders, a folder bringing everything under it. A backup writes an extended M3U to the card that other players can read; import reads one back, resolves missing entries by file name, and reports what it found.
- **Deleting tracks from the card** - with **Music → Settings → Library → Allow deleting tracks** on, a selection on a track list offers a trash button, and the chosen files are deleted from the microSD card after a confirmation that names how many there are. The index, the favourites and the play counts let go of them at once instead of waiting for the next scan.
- **Playback modes** - normal, repeat all, repeat one, shuffle, and a continuous shuffle that deals a fresh order each round.
- **Album and folder chaining** - the next album starts when one ends, or the next folder in a depth-first walk when you came in through the browser. With **Play albums back to back** on, the circle-play menu of an album list also offers **Play albums in random order**: one record is drawn and played through, and the ones that follow are drawn at random too.
- **The queue is editable** - a long press on a row starts a selection and the trash button takes the chosen tracks out of the queue (the next one starts if the playing track went). Dragging a row by the grip at its right moves it; the queue on disk follows at once.
- **The local queue survives a reboot**, with positions, and so does the volume. Ephemeral Subsonic queues do not.

## Smart Mix

- **Start from a track** - choose **Start Smart Mix** in a track's menu, its details card, a search result or a one-track list's play menu, then choose **10, 15, 20, 25 or 30 tracks** in the popup (including the starting track). The player builds a mix up to that size in the background, with a progress page and a cancel button. Episodes and streamed cache tracks are not offered as seeds.
- **Saved as a playlist** - on the Playlist page, **Create Smart Mix** walks the library's own album and track lists to choose the starting track, or takes the single track being added to a playlist. After choosing the starting track, the same track-count popup lets you choose 10–30 tracks or cancel without creating anything. Fewer tracks may be returned when similar tracks run out. The mix is written to the card as an ordinary playlist named after the seed (`Smart Mix - <track>`, with a ` (2)` tail when the name is taken), opens as its own track list, and leaves whatever is playing alone. The same action is reachable from selection mode's **Add to playlist**.
- **Built entirely on the player** - after a scan or change check, the same library worker builds missing or outdated Smart Mix data from the scanned tags, as its own phase after the music scan. Disabling Detect changes also suppresses this automatic work when the card returns; a manual library scan still builds it. No computer or network is required; the graph lives beside the index in `.local/genius.db`.
- **Genre-based candidates** - one genre per cluster, ranked by shared album, artist and year. Each track keeps up to 32 candidates, with at most two per artist and three per album; a large library keeps fewer per track (never under four) so the whole neighbour list stays inside a fixed memory budget. Empty tags are treated as ordinary values rather than dropping the track.
- **Progress and background work** - the scan page keeps its tracks-written count and shows Smart Mix indexing separately, with its own completed/total percentage and a time estimate. **Continue in background** leaves the job running and returns to the same page later; the display may turn off while the device stays awake. Cancel stops the active phase and prevents the later phases.
- **Complete generations** - a bounded staging database is synced and then published by a same-directory rename, so a half-written graph never replaces the working one. Cancellation, a changed input, a reached limit or a write error leaves the previous graph in place. Removing the card stops and waits for the worker before unmount, and abandoned staging is discarded on the next build. The generation records the producer, the algorithm and the SHA-256 of the exact normalized input paths and tags, plus the static graph digest, so a graph built from the same inputs elsewhere is recognized without rebuilding.
- **Large libraries** - the graph is built in two streaming walks of the index rather than from a whole-library copy: the first counts the rows and keeps each distinct artist, album and genre once, the second writes one path and one fixed-width record per track. Tags are reduced to their sorted ranks, and the graph is encoded straight into the staging database in 16 KiB pieces. A 25,000-track library therefore builds in a few megabytes of memory and mounts a graph of about five, and a 50,000-track library is supported the same way.
- **Bounded indexing** - up to 65,535 library rows (including ignored empty paths), 6 MiB of path and tag text, 4,096 bytes per field, 12 MiB of builder allocations, a 12 MiB decoded snapshot and a 2 MiB neighbour array. Ranking scores at most 4,096 tracks of a genre per seed, sampling a larger genre with a fixed stride instead of scanning all of it, and keeps the reference producer's order. Reaching a limit preserves the old graph and leaves the library usable; a Smart Mix failure never fails an otherwise successful scan.
- **An ordered queue** - spacing and selection decide the sequence, so shuffle and repeat do not alter a playing mix, and the fixed order survives a reboot.
- Missing data, too few similar tracks and a resource limit each raise their own message, and snapshot memory and graph traversal have explicit limits.

## Now playing

- **Show artist** in the player menu opens the current track’s library artist page; tracks filed under multiple artists offer a choice. Tidal tracks retain their artist search.

- Artwork edge to edge across the top, and the same picture flipped, blurred and dimmed behind the controls. Embedded or folder covers up to 32 MB are memory-mapped directly from the card, pre-fetched for the upcoming track, and cached as JPEGs (up to 1,000 Now Playing sleeves alongside list thumbnails) with a dedicated cache-lookup worker for near-instant skips.
- **Alternative layout** - the progress bar becomes a **waveform**
- **Immersive layout** - the artwork is centre-cropped to fill the space above the controls, while a dimmed, blurred vertical reflection of its lower edge forms the background beneath them. Works with any source that has artwork; without it the player falls back to the theme.
- **Album art shape** - choose Rounded, Square or Vinyl (a circle) in Settings → Music → Display options. Applies to the inset sleeves in Standard, Waveform and Alternative; edge-to-edge layouts retain their own shape.
- **Poster layout** - the sleeve scaled to the edges of the screen without the crop Immersive takes: the whole picture from side to side at the width of the panel, held at the top with square corners and nothing stretched, and the deck below it on its own opaque ground rather than over the artwork - as much of the sleeve as the deck leaves room for, at the largest size the screen allows. Anything holding artwork gets one, and without a picture the empty sleeve stands edge to edge in the cover's colour with the controls in the theme's ink; the favourite marker is a heart on this deck, kept a step smaller than the star it stands in for; and the foot of the sleeve fades into the deck over its last pixels instead of meeting the controls at a line.
- **Album Art Max layout** - the sleeve instead of the controls: the picture at the width of the panel with the status bar kept above it, the format, the shuffle mode, the menu and the heart in one row under that bar, and a minimal scrub bar along the foot of the artwork, with the artist, the track name and the place in the queue on a black strip below. There is no transport on the page - the physical keys are the transport, which the status bar's play/pause mark confirms - and double-tapping the left or right side of the picture is the previous or next track. Nothing is written over the photograph and the strip carries everything that names the track: the artist first, in the record's colour, then the title in the theme's ink, each given the width of its own words so that neither scrolls unless it has to. The scrub bar, the heart, the format line and the queue count are all drawn in the colour of the album art, so the page belongs to the record rather than to the theme. The bar is a thin band of colour that deepens towards the playhead, which is a tab rather than a knob. The two clocks appear in the middle of the picture, large, only while a track is being scrubbed (a finger on the bar or a held skip key), with the artwork dimmed behind them. *Scrub bar on the left* moves the bar up the left edge instead, where the thumb travels vertically. The V1's panel only, where every number in it is measured; the other boards keep the standard arrangement.
- **Vinyl layout** - a thin white rounded border around the sleeve, with a static black record peeking out below it and a compact deck (names, seek bar and transport) underneath. The record's exposed lower arc has clean 2 px concentric grooves in lifted greys and a slightly larger centre label peeking below the sleeve; its small pressing mark matches the reference: a thin rounded stroke leaning down to the right in the exposed lower arc. The exposed record ends above the deck with a clear gap, so it never overlaps the text, seek bar or buttons. The record is drawn once per layout/theme change rather than animated, to keep redraws and battery use down. The V1's 240×320 panel only.
- **Sticker layout** - a pop-art neon arrangement on a deep violet-black ground (`#080510`): the rounded sleeve wears a straight hot-pink border (`#ff2b93`) and a outer cyan border (`#18e0f8`) over a counter-tilted (`-6°`) double neon frame, with four corner stickers (tilted yellow queue badge at top-left, tilted cyan format badge at top-right, pink shuffle/repeat disc at bottom-left, and golden-yellow favourite heart disc at bottom-right). Below the sleeve, the track title sits on a tilted hot-pink tape strip (`-2.5°`), the artist on a counter-tilted bright-yellow tape strip (`+2.0°`), the album title on a cyan line underneath, and the seek bar inline between the two cyan clocks (hot-pink played fill, yellow knob, dark-purple track) above the ringed hot-pink/yellow play button. The V1's 240×320 panel only.
- **Player layout** - Standard, Waveform, Alternative, Immersive, Poster, Album Art Max, Vinyl or Sticker, in Settings → Music → Display options; the choice is remembered across restarts.
- **Album Art Max background blur** - independently toggle the blurred artwork behind the uncovered header and footer bands in the same Display options page. It defaults to the existing theme behavior (on except in OLED) and can be enabled or disabled on any theme.
- **Tint controls from album art** - optional, off by default, in the same Display options: the play/pause button and the played part of the progress bar take the main colour of the playing track's artwork, in every layout, while previous and next keep their colour. The colour is the one already worked out from the decoded artwork, so nothing extra is decoded and playback is untouched; a track with no artwork keeps the theme's colours.
- **Legacy play button** - optional, off by default, in the same Display options: the play/pause button sits on a filled circle as big as the button, as it did in the original player, instead of standing as a bare glyph. The circle is white over artwork and in the dark palettes and the palette's grey on the light page, with the glyph in the accent. Where the accent would wash out on it - a yellow, lime or green accent, Tokyo Night's violet, OLED's white - the circle takes the accent and the glyph turns black (or white where that reads better), and Amber on Black and OLED always fill it with their colour. With album-derived tint (including Waveform), the circle stays white and the glyph takes the album colour, even if the tint is pale. A finger on it darkens it.
- **The control centre** - pulled down from the status bar, or up from the bottom edge with **Appearance → Stock gestures** on: the round quick controls, the brightness bar under them -- or the volume or Soundfield width, with **Screen → Control centre slider** -- and the playing track over its transport. **Tap the title or the artist to open Now Playing** for what is playing, and the control centre closes on the way: the player comes up over the page, or is simply revealed when it was already open behind the panel. The two lines do nothing while the card says there is nothing playing.
  **A second page of round buttons** is a swipe away -- a pair of dots under the brightness bar shows which page you are on, and tapping them turns the page too. A fresh install ships the second page filled in with ten toggles for things that used to be several taps deep in Settings: **Airplane mode** (Wi-Fi and Bluetooth off together; the next tap puts back only the radios that were on), **Crossfeed**, **Soundfield**, **ReplayGain** (off, or back to the mode you used last), **Mono**, **Key lock** (lock the keys when the screen is off), **LED**, **Rotate screen**, **Screen off** and the **Power menu**. A long press opens the Settings page behind a toggle that has one. Screen off and the Power menu are actions rather than switches and are never lit. Which buttons are on which page is set in **Settings → More → Control centre**: the first eight in use are page one, the next eight page two. Players that already have a saved layout keep it exactly as it is; the new buttons wait in that page's "not in use" list until you add them. **Edit mode** rearranges the tiles in place: long-press the card where there is no button (the margins, the gaps between buttons, the dots) and every tile gets a ring and the slider turns into a **Done** button. Tap a tile to pick it up and tap another to swap the two -- across pages too, swiping or tapping the dots to reach the other page; tap the picked-up tile again, or empty space, to put it down. Each swap is saved at once, and the panel never opens in edit mode. Adding and removing tiles stays in Settings → More → Control centre. A button for a module switched off in Plugins is not drawn, and the ones after it close up the gap.
- **Cover Flow** - an album carousel: pull up from the bottom of the main menu and it follows the finger up over the page; drag it back down -- from anywhere on the sheet, or from the grip under the status bar -- and it goes away. With **Appearance → Stock gestures** on it comes down from the top edge of any page instead, and goes back up, as on the original firmware. Off by default in Settings → Music → Display options.
- **Lyrics and LRCLIB** - swipe left on the artwork to show the playing track's lyrics in a full-height overlay, with the search button above the words and the status bar above them only when Music > Display options asks for it over the player; swipe right or tap the back chevron to return to the unchanged player layout. Lyrics are read from a sidecar `.lrc` or `.txt` file beside the track or from its embedded tags; synced lyrics follow the song line by line, tapping a line seeks there, and the screen stays lit while reading. Tap **Aa** beside lyrics search to choose Small, Normal, or Large. The choice is remembered and changes only the lyrics, not the rest of the interface. For synced lyrics, tap the clock beside **Aa** to show the words earlier (`+0.1s`) or later (`-0.1s`). Each tap previews the timing immediately. Closing the menu saves the final correction for that track only if it changed; **Reset** returns to the original timing without editing the lyrics file. On a local track with no lyrics, the same swipe offers to look them up on **LRCLIB** (and offers to turn Wi-Fi on first when Wi-Fi is off, starting the search automatically once connected), lists the ranked synced and plain matches with a full-text preview, and saves the chosen lyrics atomically as `<track>.lrc` beside the file; while lyrics are open, the corner search button looks up alternatives on LRCLIB to replace them. If the lookup finds no match, or the track has a title but no artist, the player asks **Search by title only?** This lets you find the original lyrics for a cover without changing its tags.
- **Queue**, **Details** and, while an audiobook is loaded, **Chapters**.
- **Hold the sleeve for the queue** - a finger held still on the album artwork for half a second opens the playback queue directly, without the menu on the way, and the player stays away until it is asked for again: the lift that ends the hold does nothing more, so no row is tapped, no track starts and the player does not slide back over the queue. The gesture is the picture's own: a finger that moves is a swipe, and a press over the words, the scrub bar, Album Art Max's picture, Studio's square covering the sleeve, or while the menu sheet is up is left alone. It asks the same question the menu's **Queue** row does, so it does not fire on a single track, in a book, or while the queue is the phone's.
- **A-B loop** - set two points on any track and play just the stretch between them, over and over. Tap **A-B loop** in the now-playing menu and pick **Set point A** and **Set point B**: each marks the position the player is at, and the moment playback reaches B the file winds back to A and the stretch plays again. The two points are drawn as ticks on the progress bar, labelled A and B, so the region is visible at a glance; marking the points arms the loop, clearing them (or scrubbing past B) takes it apart, and the points belong to the track and go when another one starts. As with every position on the player, the points are marked in the file's own time, so what the bar shows is what the loop plays, whatever the playback speed. The menu row is toggled in **Settings → Music → Playback options**: off, it is not built for a listener who never marks points.

## Streaming

- **Jellyfin** - native Jellyfin music streaming destination with **Quick Connect** (6-digit code + QR) and username/password sign-in (token-only `0600` persistence, passwords never written to disk, optional self-signed TLS, strict origin-isolated `MediaBrowser` auth headers). Browse Folders, Playlists, Artists, Albums (with A–Z / Recently added toggle), Genres, Favourites, Search, and offline Saved tracks (`Music/Jellyfin`). Streams **Original (Direct Play)** or server-transcoded **MP3 320**, **MP3 192**, and **Opus 128** through a bounded microSD cache (`.local/jellyfin-cache/`, **512 MB** default up to **Unlimited**, 256 MB free-space floor) with `growfile` progressive start, 80% lookahead prefetch, single and bulk offline **Keep on card**, Now Playing / Quick Panel favourite sync, and asynchronous Jellyfin playback reporting (`/Sessions/Playing`, `/Progress`, `/Stopped`). See [setup and design notes](docs/jellyfin.md).
- **Audiobookshelf** - a Streaming destination for your own audiobook server. Sign in with the server address and your account; the password is exchanged once for a revocable token, stored `0600` and isolated to that server's origin. Browse **Continue listening**, the libraries (a page of 50 at a time) and search inside a library; a book page carries narrator, series, duration, description and the resume point. Books stream direct-play through two fixed 1 MiB RAM rings with a 512 KiB pre-cache of the next part (**MP3**, **FLAC**, **Opus**, **DSF**, **DFF**; M4B/M4A and WAV are downloaded instead). The listening position is synced every 30 seconds and closed with a final sync when playback stops, so the server's resume point follows you between devices. **Download book** saves the whole book to `Music/Audiobookshelf/<Author>/<Title>/` with the artwork and tag sidecars, listed on the **Saved** page with delete, and played afterwards as ordinary local files. See [setup and design notes](docs/audiobookshelf.md).
- **Subsonic / Gonic** - a new Streaming destination for your own server. Test the connection, browse all songs, albums (A–Z), artists, playlists or music folders in pages of 200, and play the page as a queue. MP3 256/320, Opus, or original FLAC/MP3/Opus; transcoding runs on the server. Two fixed 1 MiB RAM rings isolate HTTP/TLS from decoding, refill near 50%, and pre-cache 512 KiB of the upcoming track near 90%. No growing disk cache or playback seeking; compatible-format gapless uses the existing ALSA handoff. Remembering credentials is optional and stores an unencrypted private file. Long-press a track, or the first track of an album, to **save it to the SD card** as ordinary files under `Music/Subsonic Downloads` in the current Quality's format, one background download at a time, with a progress card, an on-card list that plays and deletes, and artwork saved per album. See [setup and limitations](docs/subsonic.md).
- **Tidal** - sign in with the code on screen or with the QR-Code; Low, High, CD and Hi-res quality. Search, albums, artists, playlists, favourites, favourite artists, favourite playlists (the ones somebody else made that the account keeps) and the featured lists. Favourites and playlists can be managed from the player; the V1-sized page keeps the last eight searches, lets home rows be hidden and reordered, removes playlist tracks by position, and selects several rows for one action. First pages of lists are cached on the card for half a day, API and sync requests are serialized, and playback downloads can be queued, cancelled or saved permanently under `Music/Tidal/<artist>/<album>`. The playback cache lives on the card with free-space checks and a configurable SD ceiling (512 MB, 1/2/4/8 GB, or unlimited, set from the Tidal settings page).
- **Qobuz** - sign in with the account; MP3 320, FLAC 16/44.1, 24/96 and 24/192. Search, albums, artists, playlists, favourites and new releases by genre. Favourites and playlists can be managed from the player. Track and album row menus can download MP3 320, FLAC 16/44.1 or hi-res FLAC (up to 24/192) for offline listening; Qobuz may supply a lower quality depending on the release and subscription. The download arrow opens live progress and groups the latest 100 saved tracks by album for offline browsing. New downloads are stored under `Music/Qobuz Downloads` in album folders named for the artist, album and year; metadata is stored in Sonix `.tags` sidecars and artwork as `cover.jpg` or `cover.png` when available. Album progress is estimated by track count. Downloads require a writable card and an eligible Qobuz subscription; unavailable tracks are skipped and reported.
- **Podcasts** - the Podcast Index catalogue: search, trending, follow up to 100
shows kept on the device. A show whose publisher withholds its feed address
from Apple's catalogue (Radio France does) is read from the feed its page on
radiofrance.fr declares, so its episodes list like any other's. Downloaded episodes land in the card's `Podcast`
folder, which also takes podcasts copied there by hand — see
[Podcasts on the card](#podcasts-on-the-card). The followed list is ordered by
how much of each podcast has been listened to on this device, most first, with
A–Z and Z–A beside it under Podcast settings → Order; the chart and a podcast's
episodes are kept on the card, so a tab opens on the names it showed last time.
A row's menu has **Select**: tick several podcasts and follow or unfollow them
as a group from the corner.
- **Offline podcast catcher (opt-in)** - a `feeds.txt` in the root of the
card, one feed address a line, read whenever Wi-Fi joins a network and once at
start-up if the radio is already up. New episodes are downloaded into the same
`Podcast` folder as the Podcasts page uses, so they appear under Saved
podcasts and play with the podcast controls. Each episode is bookmarked as it
plays, per file, so opening it again carries on where it was left; hearing it
to the end clears the mark and ticks it heard like any other episode. The
first check of a feed takes its newest `max_episodes` (default 3) and records
the rest as seen, so a feed with years of back catalogue cannot fill the card;
a failed download is retried on the next connection, up to three times. Under
**Settings → Plugins**, and never switched on by an update. See
[docs/ADDONS.md](docs/ADDONS.md).
- **Episodes heard and unheard** - an episode played to its end wears a ticked
badge on its cover in the list and its text steps back, kept in `podcast.db` by
episode id, so it reads the same whether it was streamed or downloaded. A long press marks one heard (or heard
and-not) by hand, for what was finished somewhere else or marked by mistake.
The order button in the heading turns an episode list round: newest first, or
oldest first, remembered in the config and shared with the card's list.
- **The chart follows a region** - the catalogue filters its trending chart by
language and offers no country filter, so the language chosen under Podcast
settings → Trending region is what "trending where I am" means here: the
interface's own language unless another is picked, for a listener who wants the
podcasts of a place they are not. The choice is the one shared list the radio
and the other services write, and a chart with nothing in it falls back to
English rather than emptying the page.
- **Radio** - the radio-browser.info directory by language, country or genre,
plus search, favourites, recently played, and **My stations** read from a
`radio.txt` you write yourself in the card root. MP3, AAC and FLAC (native,
mid-stream join, and chained Ogg FLAC with song titles, up to 24-bit), HTTPS with real
certificate checking (plus an opt-in relaxed mode for a server of your own with
a self-signed certificate), and HLS.


## Wireless

- **Bluetooth out** - the whole stack is brought up by the player rather than by
  the firmware's scripts. Pair, connect, forget; the codec list comes from what
  the connected device announces and the best is chosen at each connection.
  When LDAC is offered, **LDAC Auto** selects adaptive bitrate (rather than the
  fixed 990 or 660); the encoder adjusts to the link, which is also the mode to
  try first if LDAC sounds noisy. Changing the LDAC mode restarts the Bluetooth
  audio service and briefly interrupts playback.
  Paired devices can be renamed locally or restored to their original name; the
  remote device itself is not changed. Search runs for up to 30 seconds using
  classic Bluetooth inquiry, without hiding devices that have not announced
  their audio services yet. During the search the player is also discoverable,
  so a car head unit can initiate pairing; stopping the search restores the
  previous visibility setting. For Tesla, start Search on the player, then use
  **Bluetooth → Add New Device → Start Search** in the car. Car interoperability
  still needs validation on the actual vehicle.
- **AirPods** - battery per earbud and for the case, model detection, and noise
  control: off, cancellation, transparency, adaptive.
- **Bluetooth in** - a phone or laptop connects and the player becomes its
  speaker, decoding through its own DAC. The incoming codec, rate and depth are
  shown. The receiving stream's software volume is switched on every
  time a stream appears, so the phone's volume keys scale the sound on the player
  instead of only muting it at zero. aptX gets deeper buffers than the other
  codecs because it is the one that ran dry in the logs
  (`receiver_aptx_capture_ms`, `receiver_aptx_output_ms` in `[bluetooth]`; 0
  turns each off). The graphic EQ, MSEB and PEQ process the incoming audio.
  **It keeps playing when you leave the page**: the **Keep playing off this
  page** switch is on by default, so a swipe home, a notification or a jump to
  another section leaves the A2DP sink and the stream alive, and a phone can
  connect while you are elsewhere. The receiver LED and the Bluetooth status
  glyph stay on for as long as it lasts. Pull down the control centre to see
  the sender's track: tap the card to go back to the receiver page, hold it to
  stop, and stop it there before switching Bluetooth or airplane mode off.
  Turn the switch off (or set `receiver_background = 0` in `[bluetooth]`) for
  the page-only behaviour: leaving asks first and stops the audio, except that
  a long press on **EQ**, **MSEB** or **PEQ** in the control centre parks the
  stream behind that page until you back out or lose the way back. Cover Flow
  stays shut either way.
  **The control centre works over the receiver**: pull it down from the status
  bar (or up from the bottom edge, if Appearance has the stock gestures on) as
  anywhere else for volume, brightness, EQ, MSEB and PEQ on/off, and the other
  toggles. Its card shows the phone's track and the codec in place of the local
  transport; the side keys still go to the phone.
- **AirPlay** - the player appears as an AirPlay target.
- **DLNA** - the player appears as a renderer, and casts the current track the
  other way: **Wireless → DLNA → Cast to a DLNA renderer** finds the televisions
  and speakers on the same Wi-Fi and plays the track on the one picked. The
  file itself is served from the card, so the renderer seeks within it rather
  than the phone or the player re-sending it.
- **Wi-Fi** - scan and join the networks in the air, and hidden ones too:
  "Add hidden network" at the foot of the Wi-Fi page takes a name and
  passphrase typed by hand (blank for an open network) and probes for the
  network by name, since it never appears in the scan list.
- **Wi-Fi file transfer** - open **Wireless → Transfer**, then scan the on-screen
  QR code or enter the displayed address and session code in a browser on the
  same Wi-Fi. Drag albums or individual FLACs onto the page to copy them directly
  to microSD. The browser also lists, downloads, renames, moves and deletes files.
  The embedded server closes when you leave the transfer page. See [Wi-Fi transfer](docs/wi-fi-transfer.md).
- **Network folders** - under **Streaming**, browse a remote WebDAV or FTP
  server and save individual tracks or all tracks in an album folder directly
  to microSD. Save and play opens the completed local file for offline playback.
  An optional **Remember password** toggle keeps the password across reboots
  in a private, unencrypted, device-local file — off by default, with the
  warning shown on the page. See [Network folders](docs/network-folders.md).
- **SonixLink** - a control protocol for a phone: the phone fetches the index
  once and queries it locally instead of paging over the wire. Playback state,
  queue, favourites, artwork and commands.
- **USB mass storage** - connect the device to a PC or a Smartphone to manage the files on the SD Card.

## Podcasts on the card

> Podcasts kept on the card live in the `Podcast` folder, one folder per
> podcast. A folder can be filled by downloading episodes in the Podcasts
> section, or by copying files onto the card from a computer — both are listed
> together behind the section's corner button, and neither needs a network.

- **Title and date from the tags** - a copied episode is listed under its
  title tag and dated by its date tag, at whatever precision the tagger wrote
  it ("2026", "March 2026" or "12 March 2026"), the podcast's episodes newest
  first. What the tags leave out falls back to the file's name and its date on
  the card. A downloaded episode keeps the downloader's word instead: the
  title the catalogue gave it and the publication date stamped on the file.
- **Cover from the folder, else from the tags** - a podcast shows its
  `cover.jpg` (or `cover.png`) beside the episodes, and with no picture there,
  the artwork embedded in the episode files' own tags.
- **Played as podcasts** - the now-playing page marks an episode from this
  folder as a podcast, with its own skip buttons and sleep timer.
- **Heard marks and order here too** - a downloaded episode carries the same
  tick and the same dimming as the streamed one, and the long press marks it
  heard or unheard. A file copied onto the card by hand has no catalogue id, so
  it offers only Delete. The heading's order button turns this list round, and
  the setting is the one the online episode list uses.

## Audiobooks

> Audiobooks go in the `Audiobooks` folder, in any subfolder: `Audiobooks/Author/Series/...` is read as the author and the series when the tags do not say.

- **Library, Series, Authors and Continue** - four sections, each sorted A-Z, Z-A or by date; the library also by recently listened, a series by the number of each book in it. Continue holds the books started and not finished, last listened first; the finished ones are behind the button beside the options.
- **A book is a file or a folder** - an `.m4b`, an `.mp3`, `.opus`, `.ogg` or `.flac` with chapters, or a single audio file is a book; audio files of one folder with the same album tag are one book whose files are its chapters, `CD 1` / `Disc 2` subfolders included, so several books side by side in a folder stay apart.
- **Author and series from the tags** - album artist or artist, `SERIES` / `SERIES-PART` and the movement name and number, in MP4, ID3v2 and Vorbis tags.
- The position is remembered per book, and survives a rescan.
- Chapters from the MP4 container, from ID3 frames, or from the `CHAPTERxxx` comments of Opus, Ogg Vorbis and FLAC.
- The two transport buttons are set independently to 10, 30 or 60 seconds.
- Speed 0.5x to 2.0x with the pitch preserved.
- Stop at the end of a chapter, and rewind a few seconds after a pause.
- **Sleep timer** - set a timer with the desired duration and the playback is paused automatically after it elapses.

## EPUB reader

> `.epub` files need to be inside the `Ebook` folder.

- Support for EPUB 2 and 3.
- Headings, emphasis, lists, quotes, rules, images, alignment and the table of
  contents.
- Text size from 14 to 50, line spacing, word spacing, margins, three reading themes (Paper,
  Sepia, Night) and three page-turn animations. Display backlight brightness can
  be adjusted from the reader menu without leaving the book.
- **Bookmarks** - double-tap the top of a page; up to 64 per book.
- A **reading bar** along the bottom with chapter, page, progress, battery and
  clock, each one optional.
- **Hardware page keys** - Previous and Next turn pages while a book is open;
  in vertical mode they move one screen at a time and cross chapter boundaries
  at the ends. Play/Pause and volume remain available for background audio.

## Tools

> **Calculator**, **Notes**, **Vault** and **Pet** are in the
> **More** menu, under the file manager. All of them are drawn for the panel
> they are on: on the 240x320 V1 the calculator's twenty keys and the vault's
> twelve stay a finger's width, and each page -- display, keypad and labels --
> fits without scrolling.

- **Calculator** - a display and the twenty keys of an ordinary pocket
  calculator: the four operations, sign, percent, backspace and clear. The sum
  in progress is kept while you leave the page and come back. The display's
  keyline wears the accent -- the only edge on the page -- so the sum is framed
  in the colour the rest of the interface marks its own with, and it follows a
  change of accent or theme without a restart. The keys are
  laid out from the panel's own measurements, so the page fills the V1's 240×320
  screen. The operator keys are drawn a size up and in bold: a
  face sets a multiplication sign a little over half the height of the digits
  it sits beside and a hyphen a tenth of it, so at the digits' own size the
  operator column reads as specks next to the numbers it works on.
- **Notes** - the `Notes` folder of the card, listed: every text file in it,
  one row per note, newest names where the sort puts them, and a row at the
  top that makes a new one. A note opens **to be read**: the text fills the
  page, there is no keyboard, and a tap on the text scrolls it rather than
  placing a caret. The pencil in the corner is what turns the page into an
  editor -- the keyboard comes up, the note makes room for it, and the pencil
  becomes the check that puts the writing away again. While a note is being
  written the file goes back to the card when you press the check, when you
  leave the page, and a couple of seconds after you stop typing, so a note
  survives a flat battery; a note that was only read is left exactly as it is.
  The folder is read every time the page is opened, so a note written on a
  computer turns up without a restart.
  > A note longer than the editor holds (16,384 characters, which is far
  > past anything typed on the glass keyboard) is shown by the file manager's
  > text viewer when it is tapped, with a line at the end saying so, rather
  > than opened in the editor -- writing it there would stop at the limit and
  > cut the rest of the file off. Notes are read without a wait: the editor
  > is filled in one assignment rather than a character at a time.
  > Notes live in `Notes` on the card, beside `Ebook`, `Audiobooks`, `Games`
  > and `PEQ`. `.txt`, `.md`, `.lrc`, `.nfo` and `.ini` files are notes,
  > written as UTF-8; a file saved as UTF-16 or Windows-1252 is read and shown
  > correctly too, and a note longer than the editor holds is offered to the
  > file manager's viewer instead of being cut short here.
- **Vault** - a small password manager on the card, in `Vault/vault.kbx`:
  every entry has a **title** and the **password** underneath it, up to **200
  entries** and **64 KB** together. A row at the top makes a new one; tapping
  a row reopens it for editing, the eye masks a password in the list, and the
  trash deletes the open entry after asking. The vault is locked behind a
  **4- to 12-digit PIN** and encrypted with **AES-256** before anything
  reaches the card. PBKDF2-HMAC-SHA256 turns the PIN into a separate encryption
  and authentication key; the entry table is encrypted in counter mode and the
  whole file is signed, so a wrong PIN, a damaged card and a file edited in a
  computer all leave the vault shut rather than opening it onto the wrong
  bytes. The PIN is never stored and cannot be recovered. The page shows dots,
  not digits, locks itself after two minutes without typing and again when you
  leave it, and offers **Change PIN**, **Lock now** and **Erase vault** from the
  corner menu. There is no account, no sync and no network: the card is the only
  copy. See the [vault guide](docs/vault.md) for the format and what it does and
  does not protect.

- **Tape Deck** - an optional More tool with a peak input meter, clipping
  indicator and voice memos saved as mono WAVs in `Recordings/` on the microSD.
  A capture-capable ALSA input is required; the headset remote ADC is not a
  microphone. The 16-pad sampler can play the factory drums without a mic or
  card, import drums and long vocal WAVs, and overdub a 16-step loop. Trim or
  slice WAVs across pads, play one sample chromatically in 16 Levels with
  linear/cubic resampling, and use one-way choke groups for open/closed hats.
  Save and reopen editable sequences, toggle filter/echo/drive during playback,
  and record the wet stereo mix directly to microSD. See the
  [Tape Deck guide](docs/tape-deck.md) for setup.

- **Pet** - a small creature fed by the music it can actually be heard by: a
  local track, a stream, internet radio or a phone over Bluetooth, at a volume
  at or above 10 percent. The pet is a **Pikachu**, drawn as pixel art in the
  six colours of the picture it was taken from, and it answers to a name you
  give it (it starts as Pikachu); the name can be changed whenever you like from
  the pencil in the corner. There is no egg: it is there from the first minute,
  and it grows through four stages (hatchling, child, teen, adult) -- the
  hatchling is drawn at two pixels a cell and the rest at three, so the same
  picture starts small and round and has room to stand up in later.
  It keeps a daily streak, earns **Musical Notes** for the minutes it heard and
  spends them in a wardrobe on hats, headphones, a scarf, a crown, two room
  themes and streak freezes. A **15-minute daily goal** builds the streak and a
  bought freeze covers one missed day. Achievements for listening late, hearing
  an album through, five genres in a day and half an hour without a pause are
  worth extra notes. **The last thirty days give it a character**: a month of
  pop and dance makes an **Upbeat** pet whose energy fills faster and who turns
  up a note or two on the floor as the music goes by, a month of jazz and
  classical makes a **Calm** one with a drifting soundscape on its card, and a
  month of indie, alternative and metal makes a **Curious** one that finds
  something -- notes, and now and then a streak freeze -- after forty-five
  minutes of listening without a break, once a day. Under three days of
  listening it has no character yet, and the page says nothing. A genre tag also
  nudges how it moves: a slow sway for jazz, ambient or lo-fi, a faster bob for
  rock, metal and electronic, and a breath no faster than two seconds even
  then. **Once a day it offers a tap-along**: sixteen beats at 100 BPM,
  tapped on the glass, worth up to a dozen notes and a freeze for a clean
  run. And it has a limit on flicking through a library: **more than five
  skipped tracks in ten minutes** and it is dizzy for fifteen -- still fed by
  whatever is playing, but earning nothing until it clears. It never dies, and nothing it does
  punishes a player for not listening: forty-eight hours without music is only
  "sleepy", and the first track wakes it. The page is one borderless card: the
  name and stage top left, **hearts and energy top right**, the animal in the
  middle -- **pat it by touching it** -- the track it is feeding on along the
  bottom, a close corner bottom right, and the day's minutes and the streak in
  two lines under the card. A pencil opens the name, a star the
  wardrobe; both are sheets over the page, and the chevron closes them in turn.
  Its state lives in the settings file and survives a reboot; the only cost is
  one callback a second in the interface loop that is already running, and
  nothing at all when the page is not open. The creature is one picture, in two
  sizes -- 75 KB of read-only data in all -- drawn pixel for pixel and never
  scaled; what it feels and what it wears are a few cells drawn over it on the
  same grid, and the route behind it is one more object drawn from stamps.
  It moves in two frames rather than in an interpolation, and the page redraws
  only what changed: a meter that has not moved is not touched between one
  second and the next. While music plays, the line at the foot of the card says
  what it is feeding on beside a three-bar equalizer. It stands on a route --
  a sky that comes up out of the card, hills, a round tree and a pine, tall
  grass and flowers, a platform under its feet -- and its face is the
  picture's own, except when it is fed. **While music plays it smiles**:
  its eyes go round and bright, its mouth opens on a pink tongue, it steps from
  side to side and sparks fly off its cheeks. (A scarf or collar is over its
  chin, so there the smile stays small.)
  The rest of the time the mood is something added beside the picture: eyes
  shut and a little "z z" when it is asleep, a blue sweat drop when it is sad,
  three gold stars when it is dizzy, hearts over it when it is blissful, and,
  while music is playing, a pair of notes in the air beside it. **It is alive
  between its breaths as well**: it blinks every few seconds, and when nobody
  is touching it, it hops, leans or shakes of its own accord every ten seconds
  or so. On a dark card the black tip of its far ear, which stands above the
  sky, is drawn in true black, a shade darker than the card, because the
  picture's own black is as light as the card there. **It
  answers the keys as well as the glass**: a step up on
  the volume and it jumps, a step down and it ducks, Previous and Next and it
  leans the way they go, and a tap makes it hop with a bobbing heart, even
  during the pat's reward cooldown. **Hold a finger on it for two
  seconds** and three hearts fill under it; the third pays the day's groom,
  once a day. A genre tag dresses it for the track it is hearing -- mirror
  shades for the electronic family, a gold chain for hip hop, a studded collar
  for rock, a cup on the floor for the calm ones. What the wardrobe has put on it -- a party
  hat, a crown, headphones or a scarf -- is drawn over the picture the same way,
  one thing at a time.
  **A Poké Ball sits in the corner**: in it are the day's fortune, one of
  six drawn from the date and worth fifty notes once it has been carried out; an
  hourly note game -- one note crossing one line, six times, five notes for
  turning up and one for each note caught; and the shelf, where what the
  listening turns up goes: every half hour of audible music finds a gold note,
  a cassette, a sticker or a record on the floor, and a tap puts it on the
  shelf, three at most; the ball's button is gold, with a sparkle, while
  something is waiting in it. The card also knows what time it is: a sun in its
  sky by day, and after eight in the evening a night sky with a moon, stars and
  a small lamp, with the month deciding what falls through the air -- rain in
  spring, under a grey sky, leaves in autumn, snow in winter, nothing in
  summer. The two room themes are skies of their own, a sunset and a night.

## Games

> All four are in the **More** menu. They are played on the glass, they leave the
> music alone, and each one keeps its best score in the config file, so a record
> survives a reboot.

- **Flappy Bird** - the original art and physics: a tap is a flap, day and night
  trade places every ten points, and the medals are the real ones. The pictures
  live in the resource tree, so they travel inside the image.
- **2048** - the rules everyone knows, on a board sized to the screen instead of
  to a phone. A swipe sends every tile to that wall, two of a kind make the next
  number, and a new tile turns up after each move. Tiles are drawn with steps of
  the accent's own colour, so the board goes with the theme you picked. The board
  and the score are stored when you leave the page: a puzzle left half-finished is
  still there when you come back. One move can be taken back, because a swipe on
  glass is easily read wrongly, and the game lets you keep going past 2048.
- **Snake** - nineteen cells across, one apple at a time, and a snake that crawls
  along the path it has taken instead of jumping from cell to cell. A tap on either
  half of the board turns a quarter; a swipe says which way you mean. The card it
  opens with offers the walls too: with them the wall ends the run, without them
  the far side of the board is the near side.
- **Dino** - one control. A tap jumps, a finger held down ducks, and a press in the
  air brings the runner down sooner. Cacti come in ones, twos and threes, the birds
  at four heights, and every hundred points it turns to night, with a moon in it.
  The gap between obstacles is always the same distance, so what speeds up is the
  time you get to see them coming.
- 2048, Snake and Dino are drawn with the interface's own pieces: they add no art
  to the image and no space on the card. Each has a glyph of its own in the icon
  set, so the More menu shows the animal the dino game draws, the body of the
  snake, and a board with one merge in it - cut on the same 24 grid, with the same
  line and the same single colour as everything else there, which is what lets the
  theme tint them the way it tints the gamepad they replaced.

## Game Boy

> The `.gb` and `.gbc` ROMs need to be inside the `Games` folder, each in a separate folder: `GB` for Game Boy and `GBC` for Game Boy Color.
> The boot ROMS need to be inside the `Games/Bios` folder, dmg_boot.bin for Game Boy cgb_boot.bin for Game Boy Color. (This step is optional).

- Games show two at a time in large cover-art cards, with the real cartridge
  names matched by CRC32 against the libretro databases. Optional local art goes in
  `Games/GB/Cover Art` or `Games/GBC/Cover Art`, named after the game (for
  example `Tetris.png`); PNG and JPEG are supported. Artwork is loaded only
  for games near the visible part of the shelf.
- Save states, battery RAM, five palettes, shaders and GBC color
  correction. Mute game sound in Gearboy settings (also accessible from the
  in-game pause menu) to keep listening to music started before the game. The
  setting is remembered; enabling game sound pauses the current track, and
  muting it again or quitting resumes a track that was playing.
- On the V1 the picture fills the panel width at 240x216 with crisp
  nearest-neighbour scaling, leaving a compact touch D-pad and A/B buttons
  below. The physical Play/Pause button acts as Game Boy Start, and the skip
  buttons act as Select, so neither needs an on-screen button. The shader
  overlays (the pixel grid of the real LCD panels) live inside a 3x upscale
  sized for a 480-pixel panel and are not offered on the V1; palettes and GBC
  color correction do apply.

## Settings

- **Appearance** - dark and light, plus the V1 palettes Tokyo Night, Amber on Black and OLED (true black with no grey cards, white as its accent, and a main menu without the title and tagline); twelve accent colors, clock position, a dynamic tint that borrows the accent's hue for backgrounds and cards, a toggle to show/hide the battery percentage, and **rounded screen corners** (off by default). While they are on, a slider under the switch sets how round: 2 to 20 px in steps of 2, so the shell can read as boxy as the V1 does in the hand. It starts at 16 px, sized to the 2" 240×320 panel's glass, which is what the corners always were; the choice is kept while the corners are off.
- **Appearance → Browse on home screen** - replaces the Music tile with Browse, opening the card’s file browser at its last browsed folder and scroll position. On first use it opens the remembered local track’s folder when **Remember track** is enabled, otherwise `Music` (or the card root if it is absent). Missing folders fall back safely. The chevron and the root button still walk up to the rest of the card. Off by default; Music remains available when switched off.
- **Appearance → Show Books on home screen** - replaces the Audiobooks tile with Books, opening the EPUB shelf directly from home. Off by default; Audiobooks remain available when switched off. Switched on, the two swap places in **More** as well: its Books row becomes Audiobooks, so both libraries stay one tap away and neither is listed twice.
- **Appearance → Main menu icons only** - optionally hide the six main-menu tile labels and show larger, centered icons. Dedicated native-pixel art avoids stretching small toolbar glyphs or repeatedly filtering the colored illustrations. Applies immediately in every theme and is saved across restarts; other menus, the status bar and the now-playing strip are unchanged. Off by default.
- **Appearance → Stock gestures** - moves the two sheets to the edges the original firmware pulls them from: Cover Flow down from the top edge of any page, and the control centre up from the bottom of the screen. Off by default, which keeps this player's own arrangement — the control centre pulled down from the status bar, Cover Flow pulled up from the bottom of the main menu — so an update never moves a gesture that is already in the fingers. Both sheets pick the new edges up at the next pull, with no restart; the grip each one is dragged out by moves with them, and the second page of control-centre buttons is turned to the same way in both arrangements, by a swipe or a tap on the dots under the slider.
- **Appearance → Swipe up to go home** - enables or disables the upward swipe on non-scrolling screens that returns straight to the home screen. On by default, and saved across restarts.
- **Appearance → Boot screen** - the picture the next power-on opens with: Retrospace (the default), Space, Travelling in space, Stock, the firmware's own light and dark pictures, or **Custom**, one of your own. The choice is written to the flash marker the boot script reads, so it takes effect at the next boot.
  > **Custom** is a JPEG or PNG from the `Bootlogo` folder in the root of the card, picked from the list under **Custom bootlogo** on the same page. Any size will do: it is scaled to fill the panel and cropped where it overflows, so a landscape photograph boots as a full-screen picture rather than a band between two black bars. The chosen picture is copied into the player, which is why it still boots with the card out — and why a change to the file on the card means choosing it again.
- **Appearance → Boot brightness** - how bright the panel is while that picture is on it, 5% to 100% in five-percent steps. 60% is the stock level and the default, so an update looks exactly as it did before. The choice joins the boot picture in the flash marker the boot script reads: the splash is drawn before the config file is mounted, and the script applies this level after its own backlight write, on the way out. It takes effect at the next power-on; the brightness sliders in the control centre and Screen take over as soon as the player starts.
- **Appearance → Font** - the face the whole interface is drawn with: MiSans (the default) and Neon 80s. Text can also be sized Normal or Large. Any `.ttf` or `.otf` file put in the `Fonts` folder on the card is offered beside those, so people can install their own; a face without Cyrillic, Hangul, kanji or Greek still draws the whole interface, because MiSans stays behind it for the letters it does not have.
- **Screen** - brightness (5% to 100%), screen-off timeout, screensaver, and 180° rotation with the touch rotated with it. Double-tap-to-wake is intentionally unavailable on the V1: blanking the panel powers down its GT9xx touch controller, and its driver has no low-power gesture mode or wake interrupt to leave armed. Pretending otherwise would either never wake or keep the whole touch/panel rail awake; the power button remains the reliable wake path.
- **Screen → Control centre slider** - what the single slider under the control centre's round buttons does, chosen with three pills: **Brightness** (the default, exactly where the stock firmware has it), **Volume** (the sun becomes a speaker that changes with the level, silent, quiet or loud, and the bar turns red past 55%, the warning colour the volume pill over the player uses), or **Soundfield** (the sun becomes the Soundfield glyph and the bar sets its stereo width from mono to 2.00 on the same 0.05 steps as the full page; moving it switches Soundfield on the first time). With **Both sliders** on, the same pills choose a pair instead: **Bright + vol**, **Bright + SF** or **Vol + SF**. A player that only ever used the old **Volume in control centre** switch comes back with Volume selected. Soundfield options are greyed out when its module is switched off in Plugins. The choice takes effect at the next pull, with no restart.
- **Screen → Volume as voltage** - shows the volume as what the headphone socket puts out instead of its place on the 0–100 scale: `502mV` where the status bar and the volume pill over the player read `88` (3.5 mm jack, low gain). Off by default, and off, nothing changes. On, the reading is in volts RMS to three figures, in `V`, `mV` or `µV` as the level calls for: on the 3.5 mm jack in low gain it runs from `39.9µV` at 1 to `1.00V` at 100, and in high gain to `2.00V`. It follows the gain switch and, while a DSD track plays as DoP, the DSD gain compensation, so one figure means one level whichever of them is in force. The player cannot tell its two sockets apart, so the socket the figure is for is picked with two pills under the switch: **3.5 mm**, the default, or **4.4 mm**, which reads twice as high. Bluetooth headphones and a USB-C DAC set the level themselves and keep the 0–100; the reading goes back to volts when the sound comes back to a socket. Everything else still goes by the scale: the keys and the slider move it one step at a time, the speaker glyph changes at the same levels, the pill's reading turns red past 55, and the volume limit is still set on the scale. A voltage is about twice as wide as the number, so the pill's scale is about a quarter shorter, and a centred clock steps aside for it in the status bar. Both settings take effect at once, with no restart.
  > The figure is **nominal: worked out, not measured**. It is the most TempoTec publishes for each socket (2 Vrms on 3.5 mm, 4 Vrms on 4.4 mm), taken to be the top of the high-gain scale, less the attenuation the DAC has been given: the level of a full-scale sine with nothing plugged in. Music sits below it by however far the recording does, and so does anything done to the samples on the way (ReplayGain, the equaliser's preamp, channel balance). A low-impedance load pulls the top of the balanced scale down as well: the 215 mW published for 32 Ω is 2.6 V across it, not 4. It has not been checked against a meter, so read it as a guide to how levels compare rather than as a measurement.
- **Screensaver visualizer** - in **Settings → Screen**, enable **Screensaver**, select **Album** or **Visualizer + Picture**, and turn on **Screensaver visualizer**. **Neon** keeps the eight segmented bars in the theme’s accent colour. **LED** keeps the sixteen-bar bench analyzer with its warm glow and falling peak caps. **iTunes** and **Pulse Lines**, both adapted from [Joseph Malam’s Sonix Visualiser fork](https://github.com/josephmalam/sonix-visualiser/tree/052863c6ef4f549bc21d2a12354739aa179ccb6f), add music-reactive sharp ribbons, soft ribbons, sparks and a tunnel, and 42 ridges of rolling monochrome contour that swell with the bass at the bottom of the stack. The iTunes layers can be mixed or used individually.
  > **Full screen** works with all four styles. It hides the track details and clock; leave it off to keep them visible. Swipe up to dismiss the screensaver as before. The option is saved and does not change the screen-off timeout or the **Pictures** source. In **Album** mode, while paused or stopped, the visualizer shows a centered music note; in **Visualizer + Picture** mode the folder's picture takes over instead, and the visualizer comes back with the music. On the V1 the iTunes effect draws at up to 20 fps into one 120×160 RGB565 buffer in full screen and stops rendering when the display goes dark; Pulse Lines draws at its own 20 fps cadence into one buffer at the panel's own 240×320.
- **Screensaver** - choose to show the cover of the current playing track, pictures from the `Screensaver` folder, or both at once with **Visualizer + Picture**: the selected visualizer while music plays, a picture from the `Screensaver` folder when it does not. On the V1's Tokyo Night, Amber on Black and OLED themes the artwork fills the whole panel and the title, artist and clock are read on a translucent field of the palette's own colour over its foot; Dark and Light keep the blurred strip. Under **Album art**, **Fill** keeps that full-bleed look (the default). **Framed** shows the whole cover instead, at its own resolution, in a rounded frame with margins round it, above the title, artist and clock. That frame is 160 px on the V1. The cover is decoded for exactly that size and never enlarged, so it never turns into blocks. **Visualizer + Picture** needs the same `Screensaver` folder as the **Pictures** source and is refused for the same reason when it has nothing to show; the **Album art** choice under the pills applies to the **Album** source only.
  > Turn off **Show swipe-up arrow** in **Settings → Screen** to hide the bottom chevron in any screensaver mode, including full-screen visualizers. Swipe up still dismisses the screensaver. The arrow is shown by default.
  >
  > Pictures must be baseline (not progressive) JPEGs, portrait, and no larger than 480x800. The V1 crops and scales them to fill its 240x320 screen. For the sharpest result with nothing cropped, make them 240x320 or 480x640, the screen's own 3:4 shape.

- **Power** - standby, LED behaviour, automatic power-off from thirty seconds to
  six hours, and a charge limit from 80 to 100 %.
- **The screen, while music plays over Bluetooth** - the screen comes back
  instantly and silently in that one case. Powering the panel up is what the
  board notices: the unblank resets the glass, brings its rails back up and
  re-initialises it, and a stream that is being encoded for a pair of headphones,
  or decoded from a phone, is heard to stutter over it. So with a Bluetooth
  stream playing, the screen going dark takes the backlight to zero and leaves
  the panel powered, holding its last frame, and the wake is only the light
  coming back. Nothing playing, nothing held: the panel goes down for real a few
  seconds after the music stops, and before any standby. It costs a few tens of
  milliwatts while a stream lasts, and `[screen] panel_hold = 0` in
  `device_config.ini` turns it off for a card that would rather have them.
- **Battery** - the last few percent are managed rather than run out. At **5 %**
  the player warns: a red card, held for eight seconds, and the panel is brought
  back up first if it was dark, because a warning nobody sees is not one. That
  wake is brief: ten seconds later the panel goes dark again, unless the screen
  has been touched in the meantime. At **1 %** it switches itself off the
  ordinary way - position written, databases closed, card unmounted - instead of
  letting the cell drop out from under it. Both work with the screen off and in
  standby, and neither happens while the charger is in, whether the cell is
  taking a charge or is held at the limit. Below 10 % the player also refuses to
  suspend to RAM: a sleeping player cannot watch its own gauge, and the clean
  shutdown at one percent is worth more than the sleep. The warning is given
  once per discharge; it comes back after the battery has been charged past
  7 %.
- **System → About** - scroll to **Forked by** and scan the QR code with your phone to open the [TempoTec V1 fork on GitHub](https://github.com/mr-f0xx/sonix-player-tempotec-v1). The code uses dark accent-colored squares on a light background tinted by the theme and accent, including the clear border needed for scanning. The player displays it without Wi-Fi.
- **Battery history (Settings → System → Battery profiler)** - below the live battery readings, the profiler shows the last charge point, the player-on time since it, and the active time since it. A charge point is either the moment a connected battery first reaches the configured target (100 %, or 80 % when the cap is on) or when the cable is unplugged; the page says which one. The timestamp and accumulated durations are checkpointed every five minutes and on a clean shutdown. Both durations use the boot-time clock and exclude all time while the player is switched off, so they can be used to compare screen, radio, gain and output choices without an overnight power-off inflating the figure. The total on-time includes standby and suspend; the active time counts only while the screen is on or audio is playing (local, radio, Bluetooth receiver or tape), so a night spent suspended stays in the total but never in the active figure, and two runs can be compared by how much was actually used. A newly updated player deliberately shows “Not recorded yet” until it sees a real cable/target transition rather than inventing a historical date.
- **Battery profiler (Settings → System)** - live AXP2101 voltage and its programmed charge-current limit, plus estimated runtime and draw. Save an unplugged baseline, change the output, gain, PEQ or Wi-Fi, and compare estimated draw in mA and percent. The V1 does not report live charge current or battery wear. See [Battery profiler](docs/battery-profiler.md) for a repeatable A/B test.
- **SD card health (Settings → System → SD card health)** - a five-second, read-only benchmark that splits 4K reads equally between sequential and pseudo-random blocks spread across the whole card, with sparse probes near its beginning, middle and last block. It reports sequential MB/s, random MB/s and IOPS, the slowest read, the first read-error/250 ms stall/repeated-data byte offsets, and a verdict against explicit *diagnostic references* of 10 MB/s sequential and 1500 random 4K IOPS — not a speed-class certification (Class 10/U1/V10 rates and A1 application-class requirements involve writes, and this test never writes). `O_DIRECT` bypasses the page cache where available; a full or read-only card can still be checked. The job runs on a background `SCHED_IDLE` thread with a progress bar, cancellation, USB/card guards and a 15-second watchdog for a read that never returns, so a failing card cannot freeze the interface being used to measure it. Read errors and repeated data at distant offsets are called out before they turn into corrupted music; the page says plainly that a short sample is not a full surface scan, a write test or a remaining-life measurement. See [SD card health](docs/sd-card-health.md).
- **Charging with the player off** - a player that was switched off and is then
  put on a charger comes up on a battery screen rather than the library: the
  level as a filling battery, the percentage, and whether the charger is still
  charging, finished, or gone. It darkens itself after ten seconds
  (`[power] charge_screen_seconds` in `device_config.ini`, minimum five);
  **press power** to bring it back, **hold power** to start the player after
  all. The screen is told apart from an ordinary boot by a marker the player
  keeps on the writable partition while it is running -- and drops as it
  switches itself off -- so a reboot, a crash or a firmware update still starts
  the player as usual. `[power] charge_screen = 0` in `device_config.ini` turns
  the screen off entirely.
- **Power → Hold power for the menu** - what a held power button does. On, the
  default, the hold brings up the power menu and switching off or rebooting
  takes a slide to confirm. Off, the same hold switches the player off where it
  stands, with nothing on the screen to read or to confirm - for a player that
  lives in a pocket, where the hand holding it wants to know the music has
  stopped without looking at it. The menu is the only place the interface offers
  a reboot, so that comes back with the option.
- **Power → Lock previous/next with screen off** (off by default) - with the
  screen off, the buttons that mean previous and next do nothing, tapped or
  held, so taking the player out of a pocket does not change the track. Volume,
  play and power keep working, and so does a headphone remote. It needs no
  gesture, and it follows **Remap buttons**: what is locked is the action, not
  the button.
- **LED effects** - the status light is driven
  directly rather than through the firmware's preset patterns: it fades in on
  power-on, cross-fades between colours, breathes red while charging, turns
  green when the charge is done and fades out on the way down. Brightness (1-10,
  one step for every lit level of the controller's current ladder) and transition
  speed (20 ms to 2 s) are set under Power. A player that already had a saved
  level keeps it: the five steps it knew are the lower half of the new slider.
- **Power → Smart LED** (off by default) adds a choice of playback effects.
  **Bass Pulse** (default) briefly reaches the selected brightness on bass
  attacks. **Energy Glow** rises and falls smoothly with overall PCM level.
  **Rainbow Breath** sweeps through the RGB colour wheel while brightening and
  dimming automatically. All three respect the brightness limit and the
  chosen style is remembered. Bass Pulse and Energy Glow keep the sample-rate
  colour: warm yellow through 48 kHz, aqua above 48 through 192 kHz, and
  orange above 192 kHz. DSD remains steady white. Three red blinks accompany the
  usual 5% battery warning, and two green blinks confirm successful Wi-Fi
  Transfer uploads once the browser's uploads settle. Charging still gets
  its normal indication.
- **Power → Stealth mode** (off by default) turns the status light off
  immediately, including while charging. The setting survives reboot; turning
  it back off restores the previous LED settings. It does not silence the
  on-screen battery warning or change the automatic low-battery shutdown.
- **Date and time** - first-run setup guides you to connect to Wi-Fi, then sets
  the clock automatically (including the time zone, estimated from the internet
  connection, and daylight-saving rules) or lets you set it by hand; the clock
  is written through to the RTC, with a 24-hour clock option.
- **Language** - English, Italiano, Deutsch, Español, Français, Nederlands,
  Polski, Português BR, Українська, Русский, 日本語, 한국어, Tiếng Việt. The thirteen language files are read from the
  resource folder, so dropping another `.ini` in beside them adds a language.
  In Japanese the interface draws its kana, kanji and CJK punctuation from the
  bundled Rodin face rather than MiSans, whose kanji are the Chinese shapes.
  Titles and tags come out in whatever script the interface font covers too -
  Cyrillic, Greek, kana, kanji, Hangul, Thai and Arabic, Arabic right to left -
  so a Russian, Ukrainian or Japanese album title still reads.
- **Remap buttons** - the three media buttons and the two volume buttons, each
  assignable to nothing, play/pause, previous, next, volume up or volume down.
- **Keyboard layout** - ten layouts: English, Italian, German, Spanish, French,
  Russian, Dutch, Polish, Portuguese and Ukrainian.
- **Screenshots** - under More: volume up and the power key save the screen to
  the card.
- **System** - device, DAC, serial number, card space, OS version, firmware
  update from a `.upt` on the card, factory reset, battery profiler and the
  read-only SD card health benchmark.
- **Developer options** - toggled under **System → Developer mode** (or
  unlocked by tapping the build number): ADB, **External
  USB DAC** (see *USB audio out* above) with the timed trial under it, log to
  the card, database log, disabling the software volume attenuation, and a
  page of running processes and memory.

### Player status bar

On the TempoTec V1, Music > Display options can show a status bar above the
player. The player fits in the remaining space; Album Art Max already includes
the status bar. The option is off by default, and the lyrics view follows the
same setting: with it off the bar stays hidden over the words too, and with it
on it stands above them. The bar automatically follows the
layout’s background: its blurred backdrop where used, the theme panel for
Poster, or black for Vinyl. If a blurred layout has no artwork, it falls back
to the theme.

The independent Album-colored status bar switch tints the volume, playback,
Wi-Fi, Bluetooth and battery icons with the cover’s dominant color. The battery
fill and charging bolt follow the album color too; turn the option off to
restore the normal battery status colors.

### Hi-res artwork badge

Music > Display options offers an optional HI-RES badge on the now-playing
screen. Choose Off, Top right or Top left separately for each player layout;
it is off by default. A shared Badge design choice offers the original
two-line HI-RES text (the default), one-line HI-RES, HR, or the official
gold-and-black Hi-Res Audio logo. Changing the design does not change which
layouts show the badge or where they put it. It appears for lossless audio
above 16-bit or 48 kHz, and for DSD, once the stream's format is known. Lossy
audio and podcasts do not show it. When a source badge occupies the right
corner of the artwork, the hi-res badge uses the left corner instead. With the
Vinyl art shape selected, the badge uses the chosen corner of the player
header in Standard, Waveform, Alternative and Vinyl. The back chevron takes
the opposite corner, and the two have matching edge insets and vertical
centers. The logo measures 27 × 27 pixels in the V1 header. Album Art Max
reserves its corners for text and has no badge. Waveform's Standard fallback
uses the Standard setting.

### Both control-centre sliders

Settings > Screen > Both sliders shows two rails in the control centre, and the
Control centre slider pills change to choose which two of brightness, volume
and Soundfield width they carry: Bright + vol (the default), Bright + SF, or
Vol + SF. The two choices are remembered separately, so turning the switch off
restores the previous single slider. Soundfield pairs are unavailable while the
module is off in Plugins, and the light falls back to the remaining control.
Whichever glyph a rail shows, it draws in the same square cell with the same
padding, and the sliders start at the same x position. On the V1, the quick
buttons and playback controls remain accessible while the track text is hidden
to make room for two full-width, finger-sized targets. USB DAC status remains
visible.
