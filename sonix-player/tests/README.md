# Subsonic / stream-bridge integration tests

Run from the repository root on a Linux host:

```sh
make -C sonix-player/tests test
make -C sonix-player/tests sanitize
make -C sonix-player/tests swvolume
make -C sonix-player/tests volumereadout
make -C sonix-player/tests eq
make -C sonix-player/tests usbdac-eq
make -C sonix-player/tests usbdac-latency
make -C sonix-player/tests usbhost
make -C sonix-player/tests readfile
make -C sonix-player/tests bluetooth
make -C sonix-player/tests btafh
make -C sonix-player/tests wifi
make -C sonix-player/tests dlnacast
make -C sonix-player/tests basebuild
make -C sonix-player/tests stock-prepare
make -C sonix-player/tests peq-ui
make -C sonix-player/tests quickpanel-layout
make -C sonix-player/tests btreceiver-session
make -C sonix-player/tests power-display
make -C sonix-player/tests powersound powersound-ui
make -C sonix-player/tests chargerattached
make -C sonix-player/tests batteryprofile batteryprofile-ui
make -C sonix-player/tests sdhealth
make -C sonix-player/tests corners
make -C sonix-player/tests playbutton
make -C sonix-player/tests musicsettings-rows
make -C sonix-player/tests volume-overlay
make -C sonix-player/tests playerdeck lyrics-size-ui
make -C sonix-player/tests sleeve-hold-ui
make -C sonix-player/tests vinylayout
make -C sonix-player/tests waveform-overlay
make -C sonix-player/tests edge-lock
make -C sonix-player/tests home-swipe
make -C sonix-player/tests switcher-scroll
make -C sonix-player/tests calculator
make -C sonix-player/tests notes
make -C sonix-player/tests tapedeck tools-ui
make -C sonix-player/tests tagwrite
make -C sonix-player/tests artsearch
make -C sonix-player/tests tagdate
make -C sonix-player/tests genius
make -C sonix-player/tests mostplayed
make -C sonix-player/tests playback-state
make -C sonix-player/tests input-hold
make -C sonix-player/tests podcastplayed
make -C sonix-player/tests podcastdir
make -C sonix-player/tests podcastrss
make -C sonix-player/tests http-redirects
make -C sonix-player/tests radio-store
make -C sonix-player/tests led-rate
make -C sonix-player/tests aamlayout
make -C sonix-player/tests statusbar-ui
make -C sonix-player/tests extractkeys
make -C sonix-player/tests tidal
make -C sonix-player/tests tidal-ui
make -C sonix-player/tests subsonicdl
make -C sonix-player/tests subsonic-all
make -C sonix-player/tests audiobookshelf-all
```

The non-UI suites require only a C compiler, Make and Python 3 (plus standard pthread/dl/math libraries). The `hiresbadge-ui`, `peq-ui`, `quickpanel-layout`, `btreceiver-session`, `power-display`, `powersound-ui`, `batteryprofile-ui`, `sdhealth-ui`, `corners`, `playbutton`, `musicsettings-rows`, `volume-overlay`, `playerdeck`, `vinylayout`, `waveform-overlay`, `edge-lock`, `home-swipe`, `switcher-scroll`, `tidal-ui` and aggregate `ui` targets also need the LVGL 9.6.0 checkout described below. None requires ALSA, SDL, a MIPS toolchain, a music server, a real account, or downloaded audio.

`run_subsonic_tests.py` starts a temporary threaded localhost HTTP server plus three HTTPS servers carrying the certificates in `tls_fixtures.py`, runs the C binary with a private temporary config directory, verifies its requests, then shuts down. All account values are synthetic. Build products live in ignored `.build/`; response/PCM fixtures are generated in memory rather than added to Git, and the three test certificates are pasted into that Python file rather than downloaded.

The `subsonicdl` test is the SD-card download worker on its own: a real
temporary directory stands in for the card and a fake transport serves the
bytes, so it checks the file names (FAT-forbidden characters, UTF-8-safe
shortening), that an album shares one folder and one cover, that a truncated
transfer leaves neither a file nor a `.part`, that a cancel deletes what it had
written, and that deleting a track removes an emptied album and artist folder
and nothing else. Link it against `subsonicdl.c` and stubs only — it needs no
LVGL and no `support.c`. `subsonic-all` runs it together with the bridge
integration suite and the Subsonic page UI suite, which links the real
downloads page and opens it from the home page's corner arrow.

The `audiobookshelf` suites cover the Audiobookshelf client and the page built
on it. `test_audiobookshelf` replaces `http_request()` and
`http_stream_open_ex()` with a table of canned responses, so no server and no
socket are involved: it checks the server-URL rules, that a password buys a
token and only the token reaches a `0600` file that survives a restart, that
the auth header stays on the configured origin, the library/continue/search
parsing, the book page, the playback session's tracks and chapters, the numbers
a sync and a close actually send, a whole book downloaded to a real temporary
card (files, cover, sidecars, marker, history, delete) and a queue entry read
back out of the RAM ring. It also asserts, against
`sonix-packer/assets/V1/usr/resource/sonix/language`, that every key the pages
ask for exists and is not empty in all twelve languages. `audiobookshelf-ui`
links the real page into LVGL and sweeps twelve languages times five themes for
raw keys and overlapping cards. `audiobookshelf-all` runs both.

The `tapedeck` tests run the recording worker against a fake ALSA capture PCM
and a temporary card: playback-only hardware is rejected, metering does not
save, recordings have valid WAV headers and sample data, and stop, unplug, card
handover and failed saves close the input without publishing an incomplete WAV.
The sampler test checks 16 distinct factory sounds, manual taps, exact bar
boundaries, step-quantized overdubs, numbered and unnumbered kit loading,
resampled stereo WAV streaming, long-clip controls and release of card-backed
voices before unmount. It round-trips tempo, pattern and sample assignments
through a real sequence file, rejects missing samples and invalid saves,
checks the three effects, and compares recorded stereo PCM with the live
post-FX output. It also covers bounded capture, slow/failed card writes and
finalizing a factory-only take before card export. `tools-ui` drives Tape Deck
on the real LVGL renderer, including all 16 touch targets at 240×320, live FX,
sequence save/reload, and recording and playing back a take. Physical checks
are described in the [Tape Deck guide](../../docs/tape-deck.md).

The `statusbar-ui` test checks LVGL rendering of the frosted player status bar,
icon recoloring, layout-background choices, and restoration of status colors.

The `waveform-overlay` UI test checks that both scrolling text pills stay clear of the smaller favourite button, across artwork shapes, font sizes and missing-artist metadata.

The `vinylayout` UI test checks the Vinyl sleeve/record arithmetic at 240×320 across text sizes, the reference-slanted pressing mark in the exposed lower-right arc, the visible even-diameter 2 px grooves, the larger centre label peeking below the sleeve, the tiny-screen fallback, a no-overlap guarantee against the whole deck (including transparent info/seek rows), repeated apply/take-back and sleeve-over-record layering on the real LVGL renderer. It does not link the player's audio/network shell.

The `switcher-scroll` test runs the real `switcher.c` history and chevron against LVGL screens whose list bodies are marked the way `settingsrow_page()`, the ebook reading-bar settings and the GearBoy list mark theirs (issue #398). It checks that a page entered forward -- from a parent, after going home, or after `switch_screen_return_to()` skipped it -- opens at the top, that the page it was entered from keeps its offset meanwhile, that the chevron, the accordion case of `switch_screen()` and `switch_screen_return_to()` all land on the row that was left two levels deep, that a body nested below the screen is found, that a page scrolling to its selected row on `LV_EVENT_SCREEN_LOADED` still wins, and that an unmarked body is left alone.

The `playerdeck` UI test exercises the V1 deck's real LVGL flex layout while switching between Standard and Waveform, including large font metrics and the fallback when waveform allocation fails. It checks row spacing and that every playback button stays clear of the bottom edge.

The `sleeve-hold-ui` test holds a finger still on the album artwork with the real `player.c` compiled in, driving LVGL's own pointer and timer dispatch rather than hand-sent events. It checks the 500 ms hold opening the queue, and that a hold is not armed on a queue of one, while the menu sheet is up, over the words, in a book, while casting, in Album Art Max or under Studio's square. It checks that a finger that wanders, or a press that never reports its end, drops the hold, and that the lift ending a fired hold is neither a tap on the row the queue puts under it nor a swipe that puts the player back over the queue: the real `player_sheet_attach_drag()` is attached alongside the hold, so the two share a press as they do on the device.

The `lyrics-size-ui` test exercises the lyrics text-size and timing popovers on the 240×320 LVGL display. It checks that the three header buttons stay clear of each other, the active size is marked, synced lines stay centred, untimed lyrics retain their scroll position, and the saved lyrics size leaves the UI setting unchanged. It also checks live timing nudges with one save on dismissal (none for a net-zero edit), highlighting and seek targets, reset, and a track change with the menu open. The `mostplayed` database fixture verifies per-track offset persistence across a reopen.

The `batteryprofile` test uses temporary sysfs files and a wrapped I²C adapter to check stock V1 units, missing or invalid readings, read-only charge-limit access, discharge estimates, and same-source deltas. `batteryprofile-ui` drives the production page at 240×320 with fake battery samples. It covers USB and screen-off behavior, charge history, baseline and resample actions, polling off-page, and translated metric layouts. To validate a real cell's load response, follow the [on-device A/B procedure](../../docs/battery-profiler.md).

The `sdhealth` aggregate runs three checks for the [SD card health page](../../docs/sd-card-health.md). `sdbench` injects a fake 4K card and clock to cover rate formatting, healthy and slow cards, bad blocks, 250 ms stalls, identical distant probes as a fake-capacity hint, cancellation, verdict priority and the real `O_DIRECT`/buffered path against a temporary sparse file. `sdhealth-ui` drives the production 240×320 page with a synchronous wrapped worker and covers running/progress, every verdict, USB and missing-card guards before and during a run, cancel, stale-worker isolation, thread-start failure, the 15-second stalled-read watchdog, theme refresh and larger text across all 13 languages. `sdhealth-keys` checks that every `sd_health_*` literal used by the page has a non-empty value in every shipped INI, that there are no stale or duplicate keys, and that the files stay below `lang.c`'s table cap. None needs a real card; physical interpretation of the numbers is described in the guide.

The `musicsettings-rows` UI test checks that NOS does not reuse Filters' waveform bitmap and that the expandable DSD gain card shares the icon/title columns and collapsed midline of ordinary Music settings rows across all 13 shipped languages, all five themes, both switch states and larger text.

The `tagwrite` suite checks FLAC and ID3 rewrites, artwork/audio preservation, validation and refusal of unsafe layouts. The `artsearch` suite uses a mocked network to test catalog parsing, URL validation and download limits. The aggregate `ui` suite exercises the Tag Manager browser, editor and cover selection at the V1 resolution with a mocked service.

## Coverage

The C binary links the **real** HTTP/TLS helpers, REST client, MD5, JSON, configuration, playlist, RAM producer/reader and two-slot manager. `support.c` replaces only unrelated platform scheduling/signal helpers, translations and local-library indexes; it does not replace networking, buffers or decoding.

Checks include:

- correct salted MD5 authentication with encoded UTF-8/special characters, fresh salts, and no password/token query in diagnostic output;
- TLS against real self-signed certificates: `strict` (the default) refuses one, `relaxed` accepts it, a certificate naming another server and an expired one are refused either way, a connection opened under the old mode survives the setting changing under it, and the mode round-trips through `device_config.ini`;
- server URL/port rejection, exact opaque/numeric IDs (including >64-bit IDs), bounded JSON/token parsing, and malformed/oversized/auth-failed responses;
- music folders → indexes → directory and artists → artist → album, and 200-entry pagination;
- optional atomic 0600 credential persistence/round-trip, clearing remembered credentials, reporting a failed Forget instead of false success, rejecting symlinks/truncated identities/embedded NUL;
- fixed RAM capacity, millions of bytes across ring wrap, 50% refill hysteresis, protected initial header read/rewind vs a racing producer, retained-header rewind vs overwritten history, and 512 KiB pre-cache promotion;
- chunk extensions/trailers, transfer framing never reaching the reader, truncation/empty bodies/error pages, and retry after timeouts inside a chunk size, CRLF and trailer;
- cancellation during HTTP header setup, a stalled body, and reader starvation, followed by generation-safe reuse;
- nonmutating playlist next-track look-ahead across repeat/shuffle/ordered modes;
- exclusive decoder leases, both handoff/teardown orders, failed pre-cache retry suppression, repeat-one starting at byte zero, account-change invalidation with an outstanding lease, metadata lookup, and queueing DSF/DFF as original raw streams.

`make -C sonix-player/tests dsd-stream` also verifies forward-readable DSF and DFF headers and confirms the decoder emits the original DSD bits in alternating DoP frames without requiring a seek back into consumed audio.

## Bluetooth startup, receive links and coexistence

`make -C sonix-player/tests bluetooth btafh wifi basebuild` needs no Bluetooth
hardware. The Bluetooth test compiles the production decisions with fake
process/controller state: it checks both A2DP directions, stock-init wait and
cancellation, shell-invoked init detection, refusal to duplicate a live UART
transport, and the serialized cleanup/switch-on queue. It also checks that a
missing ALSA template is created without replacing an existing one, and the
per-device rewrite's LDAC half (issue #623): a stock-written fixed
`ldac_eqmid` is corrected to LDAC_ABR while the saved quality is adaptive and
left alone under a fixed choice or when already in step, with UAT preserved
and a save of a new quality queueing exactly one daemon restart. The encoder's
quality itself, and whether the correction reaches it, is firmware's and
hardware's to answer. The real
D-Bus signal cache is driven with a late simulated signal to check that a close
clears incoming and outgoing PCMs, transport state and media state.

The discovery fixture marshals the real `SetDiscoveryFilter` D-Bus body and
checks `Transport="bredr"` with no UUID/RSSI restriction, the order before
`StartDiscovery`, compatibility fallback for an unsupported filter, and refusal
of a real start failure. Lifecycle checks cover the temporary pairing window,
restoration of SonixLink/RX visibility, failed starts, queued user work and stale
stop requests. These host tests do not establish Tesla interoperability; verify
both discovery directions and audio on the vehicle after installing the build.

The AFH tests check channel maps and timing for link/frequency changes, retry of
failed sends and clears, radio parks, refreshes and timer wrap. Fake HCI syscalls check the
actual command packet, its hci0 binding and socket/bind/short-write failures.
The Bluetooth test also finds the radio's rfkill switch by name in a fake
sysfs tree, the way the V1 1.3 firmware's `bt_init` does, falling back to
`rfkill0`. The Wi-Fi test covers the associated Wi-Fi worker, and `basebuild`
uses the packer's tar-merge method against a fake stock init hook.
`stock-prepare` wraps a stand-in update the way the bundled 1.3 OTA is
committed (byte-split zip pieces, numbered volumes, a folder) and checks that
`prepare_v1_stock.sh` hands back exactly that file and refuses a set with a
piece missing; it needs 7z and is skipped without it. The tests cannot prove
that the radio accepts or uses the classification, that a stock script behaves
the same on every firmware revision, or that receiver packet loss is fixed.

### Bluetooth receiver: buffers, equaliser, watchdog and volume

The same `bluetooth` target also holds the receiver's own fixtures, none of which
touches a radio. `test_btreceiver` runs the real capture thread over a fake ALSA
and checks the deeper aptX buffers (and that SBC, AAC and LDAC keep the ordinary
ones, that a larger plain setting still wins, and that `0` turns the extra room
off), that the equaliser runs on 32-bit frames and, when the output will not
take 32-bit words, on the 16-bit fallback, that a full capture ring is recovered
from and the session goes on, and that a
phone left paused for longer than the first-frame window and then played is not
taken for a dead stream: the DAC is not closed and opened again, and a stream
that really never delivers still is. `test_bluetooth` drives the phone's-volume
logic over fakes for bluealsa's PCM properties: a new receiving PCM gets the
software volume switched on (and the level and codec-change cases around it,
including a daemon that does not answer or refuses). `test_btpcmvolume` marshals the real `SoftVolume`
property read and write on the receive PCM and checks the counter that tells a
new PCM object from the one already dealt with.

`make -C sonix-player/tests btreceiver-session` runs the receiver's session
(parking behind the equaliser, coming back, ending when the way back is gone)
on real LVGL screens, so the order LVGL sends its screen-load and unload events
in is the real one; only the receiver, the A2DP sink and the back-stack are
stand-ins. It needs the LVGL checkout, like the other UI targets.

What none of these can show: that the V1's DAC survives a close and reopen at
any particular moment, that the volume mode really was the cause of the
on/off feel, that the deeper aptX buffers stop the stutter, what the equaliser
costs on the single core while a 96 kHz LDAC stream plays, or that nothing else
on the device reacts badly to a page opened over a live receiver.

## USB host arbitration and storage safety

`make -C sonix-player/tests usbhost` exercises the production host-trial state
machine against private fake sysfs files. It checks unsupported/ambiguous PHYs,
manual start and cancel, timeout, slow ALSA probing, audio disappearance,
failed PHY/Type-C restoration and retry, directory-sync failures, a stale or
corrupt journal, and crash recovery. A separate fixture confirms that the
first-start stock-data cleanup preserves the journal. The USB ownership fixture
checks unknown or connected UDCs, idle unknown gadgets, ADB/DAC/storage
conflicts and parking/rebinding the one known storage gadget. The arbitration
fixture checks missing OTG-ID plus ambiguous VBUS, a live USB card, a pending
audio interface and the active trial.

The storage fixtures mock normal unmounts, mount tables, block claims, a FUSE
process holding a raw fd, LUN writes and service restoration. They verify that
failed handover is rolled back and an unverified LUN is never remounted. The
fixtures do not power a real port, exercise a kernel gadget or prove safety on a
real V1: test the full connection and card-export workflow on hardware.

`make -C sonix-player/tests readfile` tests the shared file reader with empty
and larger regular files, real procfs, a non-seekable pipe and a read error.
The USB sysfs/configfs consumers rely on this reader; actual V1 attributes are
not modeled by this test.

## Album Art Max's rows

`make -C sonix-player/tests aamlayout` checks the arithmetic of the now-playing
arrangement that trades the media controls for the artwork. The sleeve is
decoded at the size the layout gives it *before* anything has been laid out, so
the box cannot be read back off the widgets: it is its own module
(`src/gui/nowplaying/aamlayout.c`), handed the heights the board and the face in
force measured. The suite drives that module at the V1's numbers: the status
bar, the header row, the sleeve and the strip have to add up to the panel with
nothing lost or overlapped; Leftie has to cost exactly its rail of width and
move nothing else; and a panel too short or too narrow for its own rows still
has to answer with something drawable rather than a negative size. Plain C, no
LVGL and no display.

## Software volume

`make -C sonix-player/tests swvolume` checks the arithmetic of the software
volume -- the whole level law for a USB DAC with no control of its own. The
gain must mean exactly the decibels the USB route asked for, mute must be
exact, a deeply attenuated stream must stay quiet, clean and in range (rounded
and dithered, not truncated into grit), and the scaling must apply only while
the sound is leaving over the USB-C port. The three routing answers (Bluetooth,
a card on the port, that card's volume control) are stubbed; the curve, the
coefficients and the scaling are the real ones. The external PCM preparation
check also verifies that USB software attenuation is applied to a private copy
(including mute and packed 24-bit/unsigned 8-bit formats), while Bluetooth
output, the internal DAC and unity gain leave the input unchanged.

## Equaliser on PCM, including radio

`make -C sonix-player/tests eq` checks the chain radio stations share with a
track from the card. Internet radio does not go through `audio.c`: it decodes
on its own thread and writes through `audio_external_write()`, and
`radio_push_pcm()` runs `eq_process()` on the stereo 16-bit frames about to
be written. The suite links the real `eq.c` and drives that function: with
EQ, PEQ and MSEB all off it is a no-op; with each one on in turn a sine
changes; and every rate a station can arrive at runs -- 22.05, 24 and 32 kHz
for low-bitrate HE-AAC and speech streams as well as the usual 44.1 and
48 kHz, each with the all-off no-op checked alongside it. A mono station is
widened to an identical stereo pair before the chain, exactly as
`radio_push_pcm()` does, and the tuned output has to stay identical on both
channels. It also checks both PEQ profiles across restarts from either slot,
including their enable states and preamps; scoped preset import/export/reset;
legacy `[peq]` migration; and unchanged graphic EQ/MSEB when PEQ changes.
The config store is a temporary file; nothing else is stubbed.

`make -C sonix-player/tests usbdac-eq` includes the production USB DAC input
handler and links the real DSP engine. It checks that signed 32-bit PCM changes
with GEQ, PEQ or MSEB enabled, off-state PCM is unchanged, native DSD remains
bit-for-bit intact, and alternating DoP markers in both channels are detected.
Right-aligned DoP is normalized to the left-aligned S32 layout expected by the
onboard DAC before the bit-perfect external-write path bypasses software volume,
visualization and DSP. It builds no gadget and opens no ALSA device.

`make -C sonix-player/tests usbdac-latency` checks the saved profile is off by
default, selects the 46 ms request when enabled, survives a simulated restart,
falls back to 80 ms when the smaller buffer is refused, and leaves the existing
`dac_output_ms` override and its bounds intact. It also guards the issue #545
floor: the low-latency buffer and the override floor must keep audio.c's four
periods at or above the ~350-frame size the AIC is proven to run, even at
32 kHz (the 20 ms request that stalled a real V1 fails this). It also
checks the new DAC-page strings in all thirteen language files. It does not open
ALSA or claim a measured end-to-end latency; that still needs a physical V1.

`make -C sonix-player/tests peq-ui` links the real PEQ page and DSP engine to
LVGL's headless renderer. It checks the profile pills at 240×320 in all thirteen
languages and five themes, the translated Automatic Level switch and its
independence from PEQ enable/profile state, list-offset retention when leaving
and returning from a child screen, selection and back-drag guarding, refresh of
an open band editor after a quick switch, and profile-scoped reset. It then
types a band's frequency (in Hz and in kHz, switching unit both ways), gain and
Q on the band editor's keypad: whole-Hz values between slider steps, rounding,
clamping at both limits, the sign key, cancel, an emptied display and leaving
the page, plus the fit of every key and of the tappable values over the sliders.
The shell and network AutoEq browser are stubbed.

`make -C sonix-player/tests quickpanel-layout` uses the production Control
Centre list parser, accessors and move operations with headless LVGL. It checks
that neither DAC mode nor Bluetooth receiver mode blocks the sheet while a Wi-Fi
transfer still does; what the card says in receiver mode (the phone's track, the
codec and rate, an error in place of them) and that the local transport is
neither shown nor answers; that the Bluetooth and airplane tiles say why they
refuse while a receiver is playing, waiting for a phone or parked; that EQ, MSEB
and PEQ open without ending the receiver and ask nothing, that every other page
asks first and opens only on yes, and that a refused question leaves nothing
behind; and that the PEQ profile control does not displace
existing defaults, fills an empty place in a saved v4 layout, waits in Settings
when the grid is full, and survives a move into the first eight and a reload;
the profile glyph stays centered inside its circle in compact and normal layouts.
Unrelated playback/radio handlers are removed by linker section GC; no sheet is
built, and the radio, player and DAC answers are stand-ins. The full `ui` target
includes both PEQ-related suites and the receiver session. (On GCC 12 the `ui`
aggregate stops at three files this suite does not touch --
`tests/ui/test_main_menu.c`, `src/gui/library/music.c` and
`src/gui/wireless/wifisettings.c` fail `-Werror` -- so run the targets above one
at a time.)

## Wi-Fi hidden networks

`make -C sonix-player/tests wifi` checks the one command that makes a hidden
network joinable. It links the real `wifi.c` and drives it against a fake
`wpa_cli` shell script placed first on `PATH` (the worker reaches it through
`execvp`, exactly as on the device): joining a hidden network has to write
`set_network <id> scan_ssid 1` -- before the passphrase, before the network is
selected -- for a network created on the spot and for one wpa_supplicant
already knows, and never for an ordinary visible network. A passphrase too
short to store has to be refused as a wrong passphrase without the supplicant
being told anything. The config store, sys_server and the power/clock helpers
are stubbed; `tests/stubs/` carries the two LVGL typedefs `power.h` needs so
this stays a plain-C suite. The Wi-Fi page itself -- the "Add hidden network"
row and the manual-entry page behind it -- is covered by `test_wifi_pages`
in the headless UI suite below.

## Wi-Fi file transfer

`make -C sonix-player/tests wifitransfer` runs the embedded HTTP server over
loopback against a temporary card. It checks pairing and code rotation, nested
folder uploads and byte-for-byte downloads, refusal to overwrite existing files,
card-only path resolution, and removal of unfinished uploads on disconnect or
server stop. The V1's mount and radio are stubbed; stop uses the real function
called by USB export and hotplug.

`make -C sonix-player/tests wifitransfer-ui` (with the LVGL checkout) runs the
real 240×320 page with a fake network. It checks that the QR and manual pairing
code fit on the screen and that link loss, address changes, and screen exit end
the session. See the [on-device checklist](../../docs/wi-fi-transfer.md#device-check-after-flashing)
for camera scanning, real Wi-Fi and microSD validation.

## Tidal's favourite playlists

`make -C sonix-player/tests tidal` runs the real Tidal client (`tidal.c`)
against canned replies; the HTTP layer is the part the test supplies. Beside
the device-code sign-in (`test_tidal_login`), `test_tidal_favplaylists` signs
in through those replies and checks the list of playlists an account keeps as
favourites: that nothing is sent while signed out; the request itself
(`/users/<id>/favorites/playlists` with the country, paging and ordering
parameters and the bearer token); the wrapped entries; the three kinds of
creator -- Tidal's editors, shown as `TIDAL`, an artist by name, and another
listener with no name at all; square and wide pictures; paging; that the
account's own playlists are still asked for at `/users/<id>/playlists`; an
error reported in Tidal's words; and the removal, a `DELETE` on the favourites
collection and not the deletion of a playlist, including its refusal for want
of the write scope. Plain C, no LVGL.

`make -C sonix-player/tests tidal-ui`, which the `ui` target also runs, puts
the page on the real renderer at 240×320. Here the client is what is
substituted -- an account with one playlist of its own and four favourites,
which answers at once and writes down what it is asked -- and everything above
it is real: `tidalpage.c` with its worker thread and its list history,
`tidalsync.c` writing to the account on a thread of its own, the list cache on
a scratch card, the shared rows, the popover and the configuration store.
`test_tidal_pages` runs three times, because the arrangement of the main page
is read once per process.

With nothing saved, it checks that the main page has the row under "My
playlists" and that "My playlists" is still the fourth; that the row asks for
the favourites and not for the account's own playlists; the heading and the
rows (`TIDAL · 50 tracks`, and `12 tracks` where nobody is named); that a
second visit is read back from the card; that a favourite opens by its UUID
and that its tracks, one at a time and as a selection, can be favourited and
kept on the card but not taken out of it; that back returns to the favourites;
that the three dots on a favourite offer **Remove from favourites** and
nothing else, ask by name, send nothing on "no", and on "yes" un-favourite
that playlist -- never delete it -- then read the list again from Tidal and
drop the playlist's own rows from the card; that a refusal is shown in Tidal's
words, as a popup from one row and as a toast from a selection, with the list
left as it was; that a selection asks too and is sent in the order of the
page, one at a time; that an emptied list says so; that "My playlists" still
offers the deletion and its tracks the removal; and that signing out takes the
account's five lists off the card, so the next account is shown its own.

The `saved` run starts from an arrangement written by a build that did not
have the row (seven numbers, rearranged, one row hidden): the row appears
straight under "My playlists", the hidden row stays hidden, the reorder page
lists all eight, and moving the new row and switching it off are written to
the configuration under its own number. The `arranged` run reads such an
arrangement back.

Every language file is required to carry the strings involved, and the three
that are handed to `snprintf()` as formats to take exactly the one argument
they are given.

To look at the pages, set `SONIX_PAGE_SNAPSHOTS` to an output prefix:

```sh
SONIX_PAGE_SNAPSHOTS=.build/page make -C sonix-player/tests tidal-ui
```

This writes ignored `.build/page-v1-tidal-home.ppm`,
`-favourite-playlists.ppm`, `-favourite-playlists-menu.ppm` and
`-home-reorder.ppm`.

Neither suite talks to Tidal, and whether Tidal still answers these requests
as the canned replies assume is not something they can say. The headless fonts
are Montserrat, which has no middle dot and none of the player's metrics, so
no label width is checked. The confirmation card is recorded rather than
drawn, and taps are sent as events, not through the touch driver.

## Real codec integration

Install the normal host development libraries (Debian/Ubuntu example):

```sh
sudo apt-get install build-essential python3 pkg-config libopusfile-dev libwavpack-dev
make -C sonix-player/tests codecs
make -C sonix-player/tests sanitize-codecs
```

The codec suite links the actual player decoder dispatcher and bundled `dr_mp3`/`dr_flac`, plus **real libopusfile/libopus/libogg**. Other player codecs are also compiled/linked normally, not replaced with fake decoders. `PKG_CONFIG`, `CPPFLAGS`, `CFLAGS`, `LDFLAGS` and `BUILD` can be overridden for a custom dependency installation.

`media_fixtures.py` creates deterministic silent MP3 frames, lossless FLAC verbatim frames with real CRCs, and Ogg Opus silence packets with valid page CRCs and preskip/end trimming. No ffmpeg/encoder command or binary media fixture is needed. Tests check exact PCM frame counts (including MP3 Xing/LAME delay/padding and Opus preskip/end trim), buffered-source identity, seek/source-span exclusions, codec mismatch rejection and canceled-source opens. Large ID3/FLAC headers and >1 MiB FLAC transfers exercise forward header skipping and ring wrap without a file cache.

A no-ID3 MP3 fixture is intentional: the bundled `dr_mp3` discards its first ten bytes when given a NULL seek callback, losing the first audio frame. The production bridge supplies **limited retained-header seeks** and refuses an unknown-length whole-stream count; this test detects both regressions.

Both sanitizer targets use AddressSanitizer and UndefinedBehaviorSanitizer. At `-O1`, GCC reports pre-existing intentionally bounded/truncating MP4 tag copies; `sanitize-codecs` leaves that warning category nonfatal, while other warnings remain fatal. The core suite keeps all warnings fatal.

## Limits

The fixture proves transport, byte/sample counts and ownership behavior on the host. Scheduling helpers are stubs and there is **no ALSA/device loop** here, so these tests do not certify real-time scheduling, gapless analog output, Wi-Fi performance, target CPU use or battery life. The TLS cases run against the OpenSSL the host has (the player's own client code, `dlopen`ed exactly as on the device, sees the host's libssl 1.1/3.x); with no loadable OpenSSL they print `SKIP TLS` and the rest of the suite still runs. Real-network trust, redirects and certificate cancellation, plus UI interaction, should also be checked on hardware. See [the V1 checklist](../../docs/subsonic.md#validation).

## Headless main-menu appearance tests

```sh
# Only needed if the player build has not already fetched LVGL:
git clone --depth 1 -b v9.6.0 https://github.com/lvgl/lvgl.git sonix-player/lvgl
make -C sonix-player/tests ui -j"$(nproc)"
```

This optional suite links the real LVGL layout engine, main menu, shared grid,
Appearance controls, themes, language loader and configuration store. It uses
`tests/ui/lv_conf.h` to disable SDL, FreeType and device drivers, so a compiler
and the LVGL checkout are sufficient; no audio libraries or display are needed.
Deterministic built-in font metrics and unrelated navigation/playback services
are substituted, rather than running the player or touching device hardware.

It checks the default and saved **Main menu icons only** setting on both panel
sizes, all five themes, exact icon sizes and centering, glow-free icon-only
tiles, unchanged secondary-menu tiles, restoration of the labeled layout and
its decorative glows, real switch callbacks and config save/reload,
the rounded-corners switch and its radius slider (hidden while the corners are
off, one stop per step, the value beside it, the choice kept across off and
on), theme/accent/tint/font changes, hidden-label translation, and the six tile
destinations. The V1 language tree is used. Icon-only images must have
native-size sources and no scaling transform, including after font-metric
reflows. Actual LVGL snapshots verify pixel-for-pixel alpha edges, theme tints
and opaque pixels in ARGB8888 and the panel's RGB565 format; geometry alone
cannot catch a small bitmap being enlarged into a blurry icon.

To inspect rendered screens, optionally set `SONIX_MENU_SNAPSHOTS` to an output
prefix (its parent directory must exist), for example:

```sh
SONIX_MENU_SNAPSHOTS=.build/menu make -C sonix-player/tests ui
```

This writes ignored `.build/menu-<width>-theme<kind>.ppm` files using LVGL's
software renderer. To regenerate the main-menu-only native art, see
`tools/main_menu_icons.py`; Python image tools are not required to build or
run the player/tests. The host-build workflow runs this suite as well. These
checks do not replace visual and touch testing on a physical V1.

## Rounded screen corners and their radius

`make -C sonix-player/tests corners` links the real corner masks
(`src/gui/shell/corners.c`), the board profile and the configuration store to
LVGL's software renderer. The display is a plain framebuffer in DIRECT mode,
which redraws only what was invalidated -- the way the panel is driven -- so a
corner that was not repainted after the arc moved is still there to be found.
It checks:

- the arc starts at the board's own 16 px, the corners are off by default, and a
  radius written into `device_config.ini` by hand is pulled into the slider's
  2..20 px range rather than refused;
- at every stop of the Appearance slider (2, 4 ... 20 px) the four corners are
  one arc mirrored: black outside it, white inside, a blend only in the pixels
  the edge crosses, and not a pixel touched anywhere else on the panel;
- moving the arc while the corners are on screen -- smaller, larger, through
  every stop, or while they were switched off -- leaves nothing of the old one
  behind: the framebuffer after the update is identical to a full redraw;
- the radius is kept in the config, read back after a restart, and a config that
  never had one gives the board's arc.

The slider on the Appearance page itself (hidden while the corners are off, the
number beside it, the choice written down) is part of the main-menu suite above.

## The play/pause button's two looks

`make -C sonix-player/tests playbutton` runs the real `playbutton_paint()`
(`src/gui/nowplaying/playbutton.c`) on a button built the way `player_init()`
builds it, with the real themes, accents and glyph bitmaps, and reads the result
back pixel by pixel from an LVGL snapshot. `player.c` itself is far too large to
build off the device; what it hands the button is stood in for -- a page of one
colour for the sleeve, and the accent as `chrome_accent()` chooses it. The
**Legacy play button** switch under Music > Display options chooses the look.

- Plain, the default, is the glyph alone at its own size on a button with no
  body, at both the 44 px compact size and the 84 px one.
- Legacy is a solid circle as big as the button and nothing past its rim, with
  the glyph (play, pause and stop alike) scaled to come in from the rim at 44 px
  and kept at its own size on a larger button, and centred: to within a pixel
  once scaled, two at full size, where the play triangle's own bitmap sits a
  pixel and a half off its box's middle.
- A finger on either look darkens the glyph, and on the legacy one the disc as
  well; letting go restores exactly what was there. Switching the look off and
  on again, with the glyph changing in between, leaves no disc behind and brings
  the same button back.
- The glyph can be told from the disc under all five palettes, all twelve
  accents and both discs the original player used (white over artwork or in a
  dark palette, the palette's pressed surface on the light page): measured with
  WCAG's contrast ratio on sRGB's own curve, never under 2.4:1, where the module
  decides on a cheaper approximation of it. The accent keeps the original look
  wherever it reads on the disc -- the default blue does, in the Light theme
  with or without a sleeve -- and where it would wash out (a yellow, lime or
  green accent, Tokyo Night's violet, OLED's white on white) the disc takes the
  accent and the glyph turns black. Amber on Black and OLED always fill the disc
  with their colour. A table of the looks anyone will see is checked as pixels,
  and 600 arbitrary colours (custom palettes, a sleeve's tint) are held to the
  same floor.
- Both new texts exist in all thirteen language files.

Set `SONIX_PLAYBUTTON_SNAPSHOTS` to an output prefix to also write
`<prefix>sheet.ppm`, the button in both looks under every palette and a spread of
accents, for example:

```sh
SONIX_PLAYBUTTON_SNAPSHOTS=.build/playbutton- make -C sonix-player/tests playbutton
```

## Headless screensaver artwork and visualizer tests

The same `ui` target also builds `test_screensaver`, which links the real
screensaver, scrolling labels, themes, settings card helpers, language loader
and configuration store. The player that lends the artwork, the cover loader
and the device services are substituted. The test drives the loader by hand,
so it decides when a decode lands, what size it is, or that it found nothing.

The visualizer checks cover Neon and LED’s response to PCM, full-screen
geometry for all four styles, both RGB565 buffers (iTunes at 120×160 and
Pulse Lines at the panel’s 240×320) and iTunes’ spark response,
swipe dismissal, saved settings, and capture/rendering shutdown when the
screen goes dark. They also check that Pictures still takes precedence and
that all visualizer labels fit and translate on the V1.

It checks the **Album art: Fill / Framed** choice, default
and saved:

- Fill is unchanged: the sleeve still covers its whole area, and it never
  asks for a decode. On the V1 that always means enlarging it.
- Framed asks for one copy of the artwork at exactly the frame's size (160 px
  on the V1), from the path the player read
  the artwork from. It asks as the panel goes dark, once the player has the
  artwork, and never again after a theme change or a failed decode.
- Until that copy lands, the player's sleeve stands in, never enlarged; a
  non-square Immersive crop is not used as a stand-in.
- The frame is centred in the area above the strip, with the margins, the
  player's rounded corners and no strip backdrop.
- The page behind the frame is right in all five themes.
- Small pictures are shown at their own size.
- Track changes, abandoned decodes, switching back to Fill, switching to
  Pictures, dismissing and switching off release every borrowed and owned
  buffer.

Rendered RGB565 snapshots verify that every pixel of the frame outside its
rounded corners is the decoded picture's own pixel: drawn one to one, not
shifted, not resampled. The test pictures are one-pixel checkerboards, so any
scaling fails. The three new texts are checked in every language file, and
the captioned pill row is checked to relabel on a language switch.

The same test checks the size limit the screensaver hands the Screensaver
folder. It reads the size the empty-folder note promises from every language
file, requires them all to agree, and requires the limit to match: 480x800, the
size the V1's inherited texts promise, larger than its 240x320 panel.

Set `SONIX_SCREENSAVER_SNAPSHOTS` to an output prefix to keep the rendered
screens as ignored `.ppm` files, for example:

```sh
SONIX_SCREENSAVER_SNAPSHOTS=.build/saver make -C sonix-player/tests ui
```

## Calculator arithmetic and the notes folder

`make -C sonix-player/tests calculator` and `make -C sonix-player/tests notes`
build and run the two new pages' plain-C halves: no LVGL, no screen, the same
files the firmware compiles.

The harness supplies two font metrics, a small one and a larger one, so the
page can be checked to draw the calculator's symbols a step up instead of
merely differently styled.

`test_calculator` drives the model through the twenty keys: the display
following every key, a digit after a result starting a new sum, chained
operators applied as they are pressed, the sign on a result and on a number
being typed, percent, backspace to zero, ten digits and no more, the decimal
point entered once, division by zero reported and cleared, and a number too
wide for the display rounded down through the fallback formats instead of
being cut off.

`test_notes` covers the folder on a temporary card: what counts as a note
(including the folder wearing a note's name and the `.tmp` left by a write
that was interrupted), the A-Z, case-insensitive, digit-aware order, the name
a note is written under, names that must not reach the filesystem, the next
free name for a new note, what the editor will hold -- counted in characters
rather than bytes, so a note of three-byte letters is measured by the letters
-- and reading the files a computer leaves behind: UTF-8 with a byte order
mark, UTF-16, CRLF, tabs, Windows-1252 accents, control characters, an empty
file, and a file too long for the editor.

## The dates tags carry

`make -C sonix-player/tests tagdate` checks the reader of date-tag text
(`src/system/library/tagdate.c`), which the podcast lists order episodes and
write "12 March 2026" from. Every shape the taggers write is read: a bare
year, a year and a month, the ISO date with dashes or slashes, the compact
"20260312", one- and two-digit parts, and any of them carrying a time, a zone
or the far end of an ID3v2.4 range after it. Parts that name no real month or
day drop to whatever the tag did say ("2026-13" is a year), and a text with
no date in it -- including a day-first date, which this reader will not guess
at -- comes back empty. The fuller of two dates wins whatever order they
arrive in, and each date resolves to one moment for sorting with the parts it
left out settled on the first of January, and of the month.

## Radio favourites and recents

`make -C sonix-player/tests radio-store` includes the real radio module and
SQLite store, with a temporary card directory. It checks that URL-only stations
can be added, found, removed and reopened as favourites without exposing the
synthetic storage key as a station UUID; that a repeated URL replaces its
Recently Played row; that the ten-row limit and newest-first order hold; that a
clean card gets its `.local` directory; and that replacing `radio.db` causes the
open store to be reopened.

## Playback LED sample-rate bands

`make -C sonix-player/tests led-rate` checks the stock PCM bands at and around
48 kHz and 192 kHz, along with the corresponding yellow, aqua and orange LED
patterns. It also checks that a 176.4 kHz DoP carrier stays in the PCM band
unless DSD is identified, and that DSD maps to white.

## Most played, against the real database

`make -C sonix-player/tests mostplayed` checks the list the Music page's
**Most played** tile opens, against the real `library.c` and the real SQLite.
The card is a temporary directory and the scan's file-type probes (the CUE
sheet, MP4 and APE lookers) are stubbed; the schema, the play upsert
`device_state.c` runs at track start, and every query are the production ones.
The suite records plays by hand and reads the list back both ways the player
does -- the row-id handle the page opens and the streaming reader the queue is
built from -- and it pins three properties: plays are counted one per start
from the beginning, the list runs in descending play-count order and follows
the counts as they change without invalidating a queue built from the old
handle, and the counts survive closing and reopening the database (a rescan or
a reboot). It is a regression suite for a handle that answered zero rows over a
table with plays in it: the row-id pass named a `sortkey` column that
`PLAY_COUNTS` has never had, so the statement failed to prepare and the page
showed its "nothing to show" note whatever was counted.

## Explicit advisory tag

`make -C sonix-player/tests explicit` links the real `library.c` and SQLite:
it checks that the advisory flag is stored per track, that one explicit song
marks its whole album (and only that album when two records share a name), that
an index written before the column existed still opens with its tracks
unmarked, and that the marker the lists draw is appended without changing the
name used to search for or open a record. The tag parsing itself is in
`make -C sonix-player/tests tags`, which builds small real M4A containers with
AAC and ALAC sample entries, native `rtng` atoms and freeform
`----:ITUNESADVISORY` tags.

## Boot-time playback state and automatic card checks

`make -C sonix-player/tests playback-state` links the real library, CUE parser
and SQLite. It checks that a saved `album.cue?track=3` is validated through its
real sheet rather than rejected as a missing filename, and that the track
position, ordered queue and album name survive closing and reopening the
database. With an indexed track and **Detect changes** explicitly off, it also
checks that `library_card_returned()` starts no worker and emits no update
notification. Unrelated codec and Smart Mix entry points are stubbed; no audio
or card scan is needed.

## Heard podcast episodes, against the real database

`make -C sonix-player/tests podcastplayed` checks the store behind the podcast
lists' tick and dimming, against a real `podcast.db` in a temporary card: the
marks themselves, the sorted set the lookup binary-searches, what survives a
restart, and a card whose database is deleted under the player. `utils.c`'s file
identity is the only stubbed helper -- its contract, that deleted or replaced
counts as changed, is reproduced with `stat()`.

## The podcast catalogue, on both of its directories

`make -C sonix-player/tests podcastdir` checks the seam between the two
directories the Podcasts section can use -- Apple's, which needs no key, and
Podcast Index, which needs a pair -- and that both fill the same structs the
pages, the cache and the downloader read. It needs no key, no account and no
network: the HTTP helper is stubbed the way `artsearch` stubs it, so every
assertion about a request is made on the URL and the headers the production
code built. The real `podcast.c`, JSON parser, settings store, region list and
SHA-1 are linked; the network, the streaming keys and the two language
functions are not.

The JSON is the shape each directory really answers with, trimmed to the parts
that are easy to get wrong. Checks include:

- which directory a configuration picks: no `api_base` and no keys is Apple,
  no `api_base` and a pair is Podcast Index, `apple` or an
  `itunes.apple.com` base is Apple whatever keys are present, an
  `api.podcastindex.org` base is Podcast Index, and a host that merely starts
  with the name (`itunes.apple.com.evil.example`) is not it;
- that an empty `api_base =` line reads as no value, rather than turning every
  request into a relative one;
- Apple's requests carry a User-Agent and nothing else -- no `X-Auth`, no
  `Authorization` -- and that Podcast Index's still carry all three headers,
  with the signature re-derived from the time in the request;
- the search term is encoded, the storefront is left off, and `limit` is
  capped at what Apple actually serves;
- the chart's storefront comes from the region row, its depth is one of the
  three Apple serves, its ids arrive as quoted strings, its 100 px artwork is
  asked at 600 px, and an empty storefront falls back to the American chart
  while Worldwide does not ask twice;
- an episode list leads with the show itself, which is not counted as an
  episode, and an episode with no audio is dropped from the count but not from
  the raw one that tells the list whether another page is worth asking for;
- a show longer than Apple's two-hundred-entry ceiling is listed from its own
  feed instead: the feed is fetched, its episodes come back newest first, the
  oldest one is reachable at all, an episode both sources know keeps the id the
  directory gave it, one only the feed knows gets an id derived from its guid,
  and that episode then plays when asked for by the id it was listed under;
- a show Apple lists with no feed address and no episode rows -- Radio
  France switches both off, which left its shows findable and followable
  with an empty episode list -- is listed from its own feed instead: the
  address is read from the `<link rel="alternate" type="application/rss+xml">`
  its page on radiofrance.fr declares, the page found from the station and
  title Apple returns, slugged with accents folded and up to three
  spellings tried (the title whole, without a trailing parenthesis, without
  the station's name, without its article), the result remembered per show
  including a page that declares no feed, and an episode listed from that
  feed found again by its id. A publisher outside the six stations fetches
  no page -- including one whose name merely contains a station's -- and a
  show with no episode rows whose row does carry a feed address is read
  from that address directly;
- the feed is *not* fetched when it would not help -- a show that has exactly
  as many episodes as arrived, a page smaller than the ceiling, a lookup whose
  list is one row short of it, or a show the directory did list episodes for
  whose row carries no feed address --
  and is not believed when it is the shorter of the two lists, which is what
  keeps a show that publishes only trailers from losing the episodes its
  directory does index;
- a feed that cannot be read leaves the directory's list untouched and sets no
  error: an error page where the feed was, a feed host that does not answer;
- durations arrive in milliseconds and leave in seconds, timestamps in ISO
  8601 and leave as unix time, with or without the time of day;
- an episode id the player has never seen is not guessed at and costs no
  request, one it has listed is found again inside its podcast, and one that
  is not in that podcast's list is gone rather than replaced by another;
- the shared failures read the same whichever directory refused: a 5xx, a 4xx,
  an unreachable network, and a body that is not JSON.

The suite was checked by mutation: it fails when the directory choice is
forced, when the show row is counted as an episode, when the artwork is left
at 100 px, when the duration is left in milliseconds, when the chart depth is
fixed, when the declared audio type is hardcoded, when the feed is read without
the list having hit the ceiling, when any feed at all is believed over the
directory's, when the episode-by-id lookup does not fall back to it, when
the memory of which show an episode belongs to is too small to reach the start
of a long list, when a show with no episode rows is left empty although its
page declares a feed, when a publisher that merely contains a station's name
is sent to radiofrance.fr, and when a resolved feed address -- or its
absence -- is not remembered.

This tests the requests and the parsing, not the download or the playback of
what comes back; those have their own suites and see only the structs, which
do not know which directory filled them.

## Reading a podcast's own feed

`make -C sonix-player/tests podcastrss` checks the reader behind that
fallback: `src/system/streaming/podcastrss.c`, on the XML scanner the ebook
reader already uses (`src/system/ebook/epub_xml.c`). No network, no keys, and
no directory -- the feed is a string in the test.

It is a scanner rather than a parser with a tree, because the wild is not
well-formed: the checks are about the disagreement between feeds rather than
about one conforming document. Three readings are exercised on their own
before any whole feed is read, since each fails differently --

- `podcastrss_pubdate`: RFC 822 with and without its weekday, with a named or
  a numeric zone and with no time at all, in lower case, and ISO 8601 instead;
  and nothing that is not a date, including a two-digit year, which is a guess
  about a century and sorts worse than no date;
- `podcastrss_duration_secs`: hours, minutes and seconds, minutes and seconds,
  a bare number of seconds, the whitespace a feed indents with, and a refusal
  of `40 minutes` -- a pattern that matches the first number in a field would
  read that as forty seconds and the row would lie about its length;
- `podcastrss_guid_id`: stable across calls, different for different guids,
  positive, and out of the range the directories hand out, because this is the
  id a downloaded episode is found again by.

Then the walk, against a feed carrying namespaces, CDATA with an entity inside
it, indentation around a field, an empty element, show notes in HTML, an item
with no audio and one with no title. Checks include that the channel's own
title and artwork are not read as an episode's, that the two items that are
not episodes are counted as seen but not shown, that a guid longer than the
buffer is cut rather than run off the end of it, that an episode the directory
numbered keeps that number, that a page smaller than the feed stops reading
once the page is full, and that a document with no items in it answers -1
rather than an empty list -- which is what tells the caller to keep the
directory's list. Finding one episode again by its derived id is checked the
same way, including the episode with no title, which is still the one that was
asked for.

## Headless calculator and notes page tests

The `ui` target also builds `test_tools_pages`, which lays the two new pages
out on the real renderer at the V1 panel size, with the Game Boy core compiled
in as the firmware does, so the More menu is laid out with the seven entries
the device has.

It checks that both destinations are on the More page in every theme -- the
tiles of Dark and Light, and the V1's single-column list under the palettes
built on function glyphs -- that nothing on either page is drawn outside the
panel, that every key is at least the size of the shell's own corner buttons
and every notes row a finger target, that the calculator's symbol keys are
drawn in the larger, bold font while its digits and the decimal point are not
and that every caption stays inside the key it is drawn on, that the calculator's display follows the
keys actually tapped and comes back holding the sum it was left with, that the
error state is drawn in the language's own words, that a note opens with its
file's text and its name as the title, that opening one is reading it -- no
keyboard, no caret, a tap on the text that changes nothing, and nothing
written to the card -- that the corner pencil is what turns the page into an
editor and the keyboard comes up with it, that leaving the editor with writing
unsaved leaves the writing on the card, that a note at the editor's ceiling
opens in the editor in a fraction of a second and whole, that a note past it
is shown by the text viewer instead, and that a new note is written and listed
before a single character is typed into it. Every language file is also
required to carry the two pages' strings: `tr()` falls back to the key it was
given, so a missing translation shows the tag itself rather than failing.

To inspect the pages, set `SONIX_PAGE_SNAPSHOTS` to an output prefix:

```sh
SONIX_PAGE_SNAPSHOTS=.build/page make -C sonix-player/tests ui
```

This writes ignored `.build/page-<board>-<page>-<theme>.ppm` files: one per
page, per More-page shape, per theme that draws one and per panel size.

## Screensaver folder rules

`make -C sonix-player/tests pictures` builds and runs `test_screensaverpics`,
plain C with no LVGL. It links the real folder code (`screensaverpics.c`) and
JPEG header reader (`jpeginfo.c`), and checks them on synthetic JPEGs in a
temporary card. Only headers matter here, so each file has a JPEG's segment
structure, with filler where the picture data would be.

- **Headers:** the size and coding are read even when the frame header sits
  behind about 93 KB of an editor's metadata (Exif with a thumbnail, a colour
  profile, XMP, Photoshop resources). The metadata filler contains frame
  markers of its own, as a real Exif thumbnail does, so a reader that looked
  inside a segment would be caught. Fill bytes, truncated files, scans with no
  frame, non-JPEGs and both extensions in either case are covered too.
- **Folder rules:** pictures over the limit, landscape or progressive are
  turned away, and so are hidden files (including a Mac's `._` companions),
  other names and missing files. Pictures made to the V1's note (480x800) are
  found with the V1's limit and not with its panel size, which is the fault
  this guards against.
- **Random pick:** it only ever returns a usable picture and reaches all of
  them. It avoids the picture already up while there is another, and falls
  back to it when it is the only one. Twenty `._` files beside one picture
  never make it miss.

## Smart Mix sizes

`make -C sonix-player/tests genius` links the real mix generator to a synthetic
memory-only similarity graph. It checks every popup size (10, 15, 20, 25, 30),
the seed counting toward the requested size, unique independently owned output
paths, invalid sizes, missing seeds, cancellation/card invalidation, shorter
mixes when candidates run out, and failure when only the seed is available.
No LVGL, database or card is required.

## Smart Mix on large libraries

`make -C sonix-player/tests geniuslarge` links the real builder, the real reader
and the real mix generator to a synthetic index and a temporary "card" directory
under `/tmp`. Only the library lookups are stubbed (`library_read_tags`,
`library_get_indexed`, `library_revision`); the staging database, the BLOB and
the atomic rename are the production ones, and so is the SQLite copy the tests
build.

Cases:

- **25,000 and 50,000 tracks**: the build publishes instead of reporting
  `GENIUSBUILD_LIMIT`, the decoded snapshot stays inside
  `GENIUSDB_MAX_SNAPSHOT_BYTES`, and a 30-track mix comes back from the middle
  of the library with no repeats (this is what caught the walker offering the
  seed again through a mutual edge).
- **One genre for the whole library** (20,000 tracks): the largest cluster the
  ranking can meet, which must finish in bounded time rather than be scanned
  whole for every seed.
- **Unchanged and changed input**: a second build of the same tags reports
  `GENIUSBUILD_CURRENT` without rewriting, and a changed tag rebuilds.
- **Caps**: one row past `GENIUSBUILD_MAX_TRACKS`, and a path pool over
  `GENIUSBUILD_MAX_TEXT_BYTES`, each report `GENIUSBUILD_LIMIT` and leave any
  previous graph in place.

It prints the build time, retained peak, blob and snapshot size per case; the
numbers in `PATCHES.md` come from this run. The times are host times, not V1
times. A case may also be run alone with an argument (`./.build/test_geniuslarge 2`
for 50,000 tracks), and the suite takes a few seconds.

## TempoTec base version in About

Run `make -C sonix-player/tests basebuild` from the repository root. This checks
extraction of the release version from the TempoTec V1 product section in stock
`usr/resource/config.json` (not the schema version, a library version or a date),
including invalid/missing metadata and ambiguous products. It also tests the
packer's JSON substitution and loading the separate `base_build_version` field
without confusing it with Sonix's build number. The C test checks older/missing
metadata and clearing cached values. No stock firmware, LVGL or cross-compiler
is required.

`make -C sonix-player/tests hiresbadge` checks the hi-res badge's quality
threshold, unknown stream metadata, lossy exclusion, DSD handling, the four
design values and their safe fallback. `make -C sonix-player/tests hiresbadge-ui`
renders all four designs on LVGL at small sleeve sizes and two font sizes: it
checks the exact text, the official logo's gold/black pixels, corner fit,
repeated switching, non-interactive badges, and moving between sleeves and the
header. Snapshots check the badge's visible size and mirrored chevron inset
with and without the player status bar.

`make -C sonix-player/tests quickpanel-layout` also exercises the optional
V1 dual-slider layout using LVGL hit-testing, both gesture positions, page
counts, DAC status, persistence, volume limits and separate slider callbacks.

## Smart status LED

`make -C sonix-player/tests led-rate led-telemetry` checks the stock
sample-rate colour bands and runs the real effect worker with a recording I²C
backend and in-memory sysfs. It covers saved Stealth at boot (no lit frame),
blackout while charging or blinking, suspend/resume, both fallback LED paths,
and the red/green notice counts, priority and return to the latest state.
Synthetic bass and treble exercise the real PCM tap, including stale samples
and independent screensaver/LED capture. A modest bass attack has to span the
full dim-to-peak range even over ongoing bass, hold briefly, and settle again
without a held note retriggering the pulse. The Energy Glow fixture checks
that the saved style starts up, treble and out-of-phase stereo contribute to
RMS energy, and the worker smoothly rises, holds, and fades instead of
flashing. It also checks switching styles while playing and the charging and
Stealth overrides. The Rainbow Breath fixture checks the six hues, smooth
colour transitions, the brightness envelope at every setting, and an active
wheel without PCM capture. It also verifies saved selection and returns to the
right state after an alert, charging, or Stealth. At brightness 1, only dark
and the first lit step are available. No physical LED or audio is needed.

`make -C sonix-player/tests wifitransfer wifitransfer-ui` also checks that a real
upload is confirmed only after publication and a quiet period, that failures,
aborts and restarts don't signal success, and that the page consumes the
notification exactly once. The I²C timing, brightness and listening experience
still need the on-device check in [the LED guide](../../docs/sgm31324-led-control.md).

## Display power and maximum brightness

`make -C sonix-player/tests power-display` uses the LVGL checkout above. It
compiles the production `power.c` and `chargescreen.c` display transitions with
an in-memory sysfs fixture and virtual time. The power tick is not dispatched;
transitions are called explicitly, with audio/radio/clock services stubbed. No
real sysfs node is opened and no actual sleeps or suspend/shutdown occur.

Checks include saved 100% brightness, adoption of a stock maximum, fallback
from a dark panel, unknown/invalid maximums, oversized config, unchanged lower
levels, the user-facing 100% range, and all hardware writes staying below full
duty while zero stays zero. Repeated normal wakes cover credible and fallback
vsync, both wake-hold settings, and brightness changes while dark. Other cases
cover Bluetooth TX/RX held-panel wakes, a stream starting/stopping while dark,
a platform without a blank node, the simulator's NULL paths and the independent
charger-only selection/off/wake path. A fade towards maximum must terminate at
the guarded level rather than loop forever.

This tests the userspace workaround for issue #267, not a physical PWM driver,
touch gesture, panel, audio link or standby current. Hardware acceptance steps
and the distinction from the separate battery-drain report are in `PATCHES.md`.

`make -C sonix-player/tests powersound powersound-ui` checks the optional power
sounds: independent saved choices, click-free chime edges and DAC lead-in,
WAV/FLAC/MP3 decoding through four seconds (including exact and over-limit
fixtures), custom paths and symlink refusal, the 240×320 selectors and SD
picker, preview errors and all 13 shipped languages. The sink is a recorder;
physical jack and Bluetooth routing still need an on-device check.

## Volume as voltage

`make -C sonix-player/tests volumereadout` checks the reading that Settings →
Screen → Volume as voltage puts in the status bar and on the volume pill. It is
plain C with no LVGL. `alsa-controls.c` is compiled into the test against the
declarations-only ALSA header in `tests/stubs/`, so the two gain tables, the
DSD offsets and the output profile are the real ones; its state is set by
writing its statics, and the config is two integers in memory.

Checks include the half-dB table against `pow()` over the whole of the DAC's
register, exact decades, and nothing above full scale or below the mute; the
three-figure text and its unit against the value it was made from, with every
edge where rounding gains a digit; each index of both gain tables on both
sockets rising strictly and never printing the same text twice; the gain
switch as 6.0 dB and the 4.4 mm socket as a factor of two; the DSD compensation
counted only while a DoP stream is open, and clamped at full scale; the plain
number over Bluetooth, on USB-C and with the option off; the two settings read
once and saved when set; and every reading being among the samples a label is
measured against. One test runs the production `write_dac_attenuation()`
against a mixer that only records, and requires the reading to be the
attenuation the two channel controls were left at for every index, gain, DoP
state and compensation setting.

`make -C sonix-player/tests volume-overlay` uses the LVGL checkout above. It
runs the production `volume_overlay.c` and `volumereadout.c` at 240×320 with
the audio side reduced to four functions the test sets. With the option off the
pill prints the index in the 28 px label it has always had. On, every one of
the 256 readings of each socket must sit on one line of a label that keeps one
width, with the glyph, the label and the scale inside the pill and the scale
still more than half its usual length. The slider must print the same reading
as the keys. The label must take its old width back over Bluetooth and be
measured again after a font change.

Both suites were checked by mutation: they fail when the write path and the
reading are made to disagree, when samples are left out of the measure, when
the label is one pixel short, and when a change of form or font is not
measured again.

This tests arithmetic and layout, not an output. The 2 V and 4 V the figure
starts from are TempoTec's published maximums and no host test can confirm
them; `PATCHES.md` lists what to check with a meter. `topbar.c` and
`settings.c` are not linked into either suite, so the status bar's label and
the settings card are covered by neither. The headless fonts are Montserrat,
which has no micro sign, so no pixel width other than the 28 px is asserted.

## Sticker layout geometry and layering

`make -C sonix-player/tests stickerlayout` links the production
`stickerlayout.c` against LVGL 9.6 on a 240×320 display and checks
`sticker_layout_box()` across both full-screen (320 px) and status-bar-visible
(296 px) heights and all three V1 text sizes, plus widget layering on the cover
panel (tilted neon frames behind the opaque sleeve, corner pills and discs in
front without horizontal overlap, and clean hide/restore).


### Network folders (outbound WebDAV / FTP)

`make -C sonix-player/tests networkmusic` uses the host's `libcurl.so.4` (7.66+
with HTTP and FTP support) and starts isolated loopback WebDAV and FTP fixtures.
It verifies authentication, directory listing (including MLSD and legacy LIST),
URL/path scoping, bytes and folders saved on a temporary card, skipping existing
tracks, transfer limits, and cancellation/USB-release cleanup. When `openssl`
is installed it also checks HTTPS and implicit FTPS with a temporary certificate.
No real server, account, or microSD is needed. `networkmusic-ui` checks the
240×320 LVGL setup, navigation, progress, and Save and play handoff with a stub
worker. `streaming-preview-ui` exercises the browser versions of the Network
folders and Listen Together screens on the same renderer, with no native network
backend linked. It opens them from the grid and list, edits each protocol's
profile, and checks that Connect, Start Hosting, and Join Stream stay disabled.
These tests do not substitute for the hardware checklist in
[`docs/network-folders.md`](../../docs/network-folders.md).

## Held hardware buttons (issue #632)

`make -C sonix-player/tests input-hold` includes the production `system.c` input
thread with a virtual clock (`clock_gettime()` and `poll()` wrapped at link
time) and recording stubs for the rest of the player, so no LVGL, ALSA or real
waiting is needed. It drives a held key one deadline at a time and checks the
exact repeat intervals: 24 volume steps (400 ms initial delay, then 70 ms) in
both directions, 7 seek steps (500 ms initial delay, then 250 ms) with one
scrub commit on release, a short press skipping once without seeking, a skip
key remapped to volume repeating as volume, the headset remote repeating, and
the 1.8.1 Play hold still opening Now Playing exactly once. It fails on the
1.8.1 regression, where the repeat loop stopped after its first step.
