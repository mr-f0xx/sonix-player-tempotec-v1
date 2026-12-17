# Apple Music on the TempoTec V1

Native Apple Music streaming with FairPlay decryption running **on the device
itself**, entirely in C. A normal Apple ID signs in from the player's own
settings page — Apple ID, password, and the six-digit two-factor code typed on
the V1's keyboard. No app-specific password, no PC, no qemu guest tree, no
`ampdaemon`: the sign-in, the catalog, the playback dispatch, the FairPlay SPC
exchange, the content-key unwrap and the sample decryption all run inside the
player.

## Requirements

- An **Apple Music subscription** (catalog browse and the thirty-second
  previews work without one; full tracks decrypt subscriber streams only).
- Wi-Fi on the V1.
- No external provisioning service or PC: the player derives its Android
  device identity and provisions its local ADI/Store profile itself.

## Setup

1. Enable **Apple Music** under **Settings → Plugins** if it is not already on.
2. Open **Streaming → Apple Music → Apple Music settings** and sign in with
   your **Apple ID**. When Apple asks for the second factor, type the code from
   your other device and send it.
3. The account row shows whose session is live; **Sign out** ends it and clears
   the remembered credentials if **Remember password** was on.

The sign-in runs on the V1 itself and speaks the Android Apple Music app
(6.5.3) flow in C: it fetches Apple's bag, opens a SAP setup session with the
setup certificate, signs the Store login plist with `X-Apple-ActionSignature`,
provisions the local ADI/Store profile (`amd-finish-provisioning`) and sends
the resulting AMD headers (`X-Apple-AMD` / `X-Apple-AMD-M`, OTP) to the Store
login endpoint. The Store session's cookies, DSID, password token and
Store-Front are then exchanged for the AMP developer token
(`sf-api-token-service`) and media-user token (`createMusicToken`), which
drive catalog, lyrics and playback requests. The FairPlay `/music/fps` call
uses the same Store cookies, AMD headers and SAP action signature.

The password lives in memory only while the flow runs, unless **Remember
password** is on — then it is written `0600` to a private device-local file,
never to the card. The Store session lives under
`.local/amp-account/session.txt`; the local Android device identity and
provisioned Store profile live under `.local/amp-account/device.txt`.

## App layout

The Apple Music page follows the Android Apple Music app's structure on the
V1's small panel:

- **Signed out** — the app opens on a sign-in landing screen with the Apple
  Music mark and a **Sign in** button. Signing in accepts the Apple ID,
  password and two-factor code; after success the app lands on Home.
- **Top bar** — the current tab title on the left and a circular **profile**
  button on the top right. Tapping the profile button opens Apple Music
  settings (account, sound quality, Dolby Atmos, remember password, sign out).
- **Bottom tab bar** — **Home**, **New**, **Radio**, **Library** and
  **Search**, each with an icon and label. The selected tab uses the theme
  accent; inactive tabs stay secondary.
- **Home** — the account's live personalized shelves from
  `/v1/me/recommendations` (recommended playlists, recently played, new
  releases, recommended stations and genre shelves). Contents change with
  Apple's current recommendations.
- **New** — the storefront's live charts from
  `/v1/catalog/{storefront}/charts` (top songs, top albums, top playlists);
  contents change over time.
- **Radio** — recently played stations from
  `/v1/me/recent/radio-stations` plus recommended stations from the account's
  recommendations. Tapping a station fetches its next tracks through
  `POST /v1/me/stations/next-tracks/{id}` and opens them as a playable list.
- **Library** — grouped rows for Songs, Albums, Artists and Playlists backed
  by `/v1/me/library/*`.
- **Search** — a search field plus Browse Categories (Songs, Albums, Artists,
  Playlists), with the last search remembered on the page. Catalog searches
  use the account storefront like the Android app; a legacy/invalid
  `[applemusic] storefront` value falls back to `/v1/me/storefront` instead of
  causing HTTP 400.

On the 240×320 panel the layout keeps Apple's hierarchy while staying
touch-friendly: cards are sized so two fit per row with the next peeking in,
shelves scroll horizontally, text truncates after two lines, and the bottom
tabs keep 44 px touch targets. Library tracks also resolve their catalog
`playParams.catalogId` before playback, so songs added to My Library play
through `/music/fps` just like catalog songs.

## Playback pipeline

- **Dispatch** — the native WebPlayback call supplies the legacy assets and
  the MusicKit catalog call supplies `extendedAssetUrls.enhancedHls`, which is
  where the ALAC and Atmos renditions live.
- **HLS walk** — the player selects the rendition, fetches the `EXT-X-MAP`
  init segment and slices each media segment's fMP4 samples itself.
- **FairPlay** — `ampfairplay.c` builds a production SPC v2 request (RSA-OAEP
  to Apple's FPS leaf key, the client `D(R2)` derivation, TLLV layout and
  extended device auth block), posts it to `/music/fps` with the Store session
  or to WebPlayback for `afs_...` keys, unwraps the CKC to AES-128-CBC key/IV
  and decrypts each protected sample natively. No persistent-key blob and no
  external decrypt peer.
- **Output** — decrypted AAC is emitted as ADTS, ALAC as length-prefixed access
  units, and E-AC-3 as length-prefixed syncframes, into the same RAM rings the
  other streaming services use. The Lossless / Hi-Res badge reads what actually
  plays.

The player does not register a playback lease or report listening history to
Apple; those official-client calls are omitted, so a play does not pause
another signed-in device and does not appear in the account's play history.

## Browsing and playback

- **Search** — the Apple catalog (songs, albums, artists, playlists) and your
  own library (playlists, albums, artists, songs) once signed in. The storefront
  follows the player's language (Japanese → `jp`, English → `us`, and so on for
  all eleven), with `[applemusic] storefront` as an override.
- **Previews** — signed out, the token-free iTunes catalog answers searches
  and plays thirty-second previews.
- **Album downloads** — the album page can download its tracks one at a time;
  each lands as a plain, seekable `.m4a` under
  `Music/Apple Music/<artist>/<album>/` with a `.tags` sidecar and artwork, so
  the library scan finds an ordinary track with an ordinary title and sleeve.
- **Keep on card** — the track menu's download for the track playing now.
  Downloaded tracks are ordinary files: they play offline, they seek, they
  appear in the library like anything else on the card, and **Delete track**
  removes them.
- **Lyrics** — synced and unsynced words come from Apple Music's own catalog
  endpoint as TTML, rendered on the lyrics overlay. Apple Music tracks do not
  query LRCLIB.

## Sound quality and Dolby Atmos

Four renditions under the quality pills:

| Pill | Stream |
|---|---|
| **AAC 256 kbps** | the catalog's default AAC rendition |
| **HE-AAC 64 kbps** | the data-saver rendition |
| **Lossless (ALAC)** | the catalog's ALAC rendition, up to 24-bit/48 kHz |
| **Hi-Res Lossless** | ALAC above that, up to 24-bit/96 kHz on this device |

Lossless picks ALAC and falls back AAC-ward when a track has none. A 24-bit/192
kHz rendition steps down to 24-bit/96 kHz because the larger slices do not fit
the device's RAM budget.

**Dolby Atmos** is a separate toggle in Apple Music settings, not a quality
pill. When on and the track has an Atmos rendition (E-AC-3 with JOC), playback
prefers it — even when the selected quality is Lossless/ALAC. When off, the
selected quality plays even on tracks that have Atmos. The E-AC-3 5.1/7.1 bed
is folded to stereo, JOC objects are rendered by the bundled OpenJOC decoder,
and the result runs through the Spatial Audio DSP plugin like every other codec.
E-AC-3 playback works from Apple's HLS stream and from M4A/MP4 containers
(including kept/downloaded files).

## Notes and limits

- Streamed tracks do not seek — the ring has no index. **Keep on card** files
  are ordinary m4a files and seek normally.
- The catalog's storefront steers what the search answers; the account's own
  country must match for the library tabs to fill.
- OpenJOC renders the 5.1.4 speaker layout to stereo with the Spatial Audio
  filter; the optional HRTF binaural assets are not bundled.
- Network playback depends on Apple's endpoints; a Store session can be
  invalidated server-side, in which case sign out and sign in again.
