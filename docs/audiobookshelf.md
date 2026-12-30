# Audiobookshelf

**Streaming → Audiobookshelf** turns the player into a client for your own
[self-hosted Audiobookshelf](https://www.audiobookshelf.org/) server: browse the
libraries, play a book over Wi-Fi straight from the server, keep the listening
position in step with every other device signed into the same account, and save
a book to the card for offline listening.

No third-party API key is involved — only the address of your server and your
own account.

## Setting it up

1. **Settings → Plugins → Audiobookshelf** must be on. It starts on for a fresh
   install, beside Subsonic and Jellyfin.
2. Open **Streaming → Audiobookshelf** and tap the gear in the corner.
3. Enter the server's base URL, then your username and password.

   ```
   https://abs.example.com          a server on your LAN or behind a proxy
   http://192.168.1.10:13378        an address and port on the LAN
   https://example.com/abs          a reverse-proxy prefix is kept
   ```

   A URL pasted from the server's own API page (`.../api`) is accepted too: the
   trailing `/api` is dropped.
4. **Connect / save** checks the account against the server. **Test connection**
   re-checks a saved session without changing anything.

### What is written to the card

Only the revocable Audiobookshelf API token is ever stored, together with the
server address, user id and default library, in
`/usr/data/audiobookshelf-credentials.json`. The file is written atomically
(`.tmp`, `fsync`, `rename`) with mode **0600**, and the password is never part
of it. Turning **Remember credentials** off deletes the file; **Forget server**
erases both the file and the session.

Requests carry `Authorization: Bearer <token>`, and that header is only ever
attached to the configured server's scheme, host and port. A stream, cover or
download URL that points anywhere else gets no credentials at all.

### A server with a self-signed certificate

The usual home-server setup — HTTPS with a certificate no CA bundle can
validate — is refused by default. **Accept self-signed certificates** on the
Audiobookshelf settings page lets it through without `adb` and without a
restart. The server's name and the certificate's dates are still checked; only
the chain of trust is relaxed. The same switch exists in
`/usr/data/device_config.ini`:

```ini
[network]
tls_verify = relaxed
```

It applies to every `https://` connection the player makes, radio included.

## Browsing

The home page is four cards:

| Card | What it does |
| --- | --- |
| **Continue** | `/api/me/items-in-progress` — every book you have started, in the order the server keeps them |
| **Libraries** | the book libraries on the server; tap one for its items, a page of 50 at a time |
| **Search** | pick a library, then type a query. Long-press a library row in any list to search inside it directly |
| **Saved** | the books already downloaded to this card |

A book row shows its title and author, a bookmark when the server has a
position saved, and a long-press on a library offers **Search**.

The book page carries the metadata the server has: title, author, narrator,
series and sequence, total duration, the resume point, the description, and
whether the book is already on the card. **Play** becomes **Resume** when there
is a position to continue from.

## Playback

A book plays through the same bounded RAM transport as the Subsonic and Jellyfin
clients, so the decoder never touches a socket:

* **`POST /api/items/<id>/play`** opens a playback session. The server returns
  the book's audio tracks (direct-play `contentUrl`s for the original files),
  its chapters, the total duration and the saved position.
* The queue is the book's files in order, held as two fixed **1 MiB RAM**
  slots. The next file pre-caches its first **512 KiB** near the end of the
  current one, and is promoted once it is warm, so a book with many parts plays
  on without a gap where the network allows it.
* Streaming URLs are the server's own content path with `?token=`, so the
  server sees the same client it would see in a browser.
* Books stored as **HLS** (the server transcodes rather than direct-plays) are
  not decodable here: the page downloads those instead of streaming them.

Formats: **MP3, FLAC, Opus, DSF and DFF** stream natively. **M4B/M4A, WAV** and
anything else must be downloaded first — the book page says so rather than
failing at the decoder.

Seeking and reboot restoration do not apply to these ephemeral streams, exactly
as with Subsonic: the RAM ring is forward-only.

## Progress synchronisation

While a book plays, the page reports the position every **30 seconds**:

```
POST /api/session/<session>/sync
{"currentTime": <position in the book>, "timeListened": <seconds actually heard>, "duration": <book duration>}
```

`currentTime` is the book position, mapped from the file being played plus the
offset that file starts at, so a book split into parts reports the same number
the server would report to any other client. `timeListened` is how much the
clock actually advanced, capped at wall time, so a jump forward is not counted
as hours of listening.

When playback stops, moves to another source, or the page is left, the session
is closed with a final sync:

```
POST /api/session/<session>/close
```

That is what makes **Resume** work on the phone, the tablet and the player: the
position the server holds is the one this player reached.

## Downloads

**Download book** writes the whole book to the card as ordinary files, in the
server's own filenames:

```
<card>/Music/Audiobookshelf/<Author>/<Title>/
    01 - Chapter One.mp3
    02 - Chapter Two.mp3
    cover.jpg                     the book's artwork, once
    01 - Chapter One.mp3.tags     title/artist/album sidecars metadata.c reads
    .audiobookshelf-book           which book this folder is
```

* One book at a time, on its own thread; the Saved page shows the book's name
  and how far the current file has come.
* Every file is written under a hidden `.part` name and renamed when complete,
  so a cut transfer never appears in the browser as a track and a finished file
  is never replaced by a failed re-download.
* Files already on the card are counted as done and not fetched again.
* An empty or truncated transfer leaves nothing behind. A cover that is missing
  is not a failed download.
* **Saved** lists what is on the card, newest first. Tap a book to play it as
  ordinary local files; long-press it for **Play** and **Delete download**.
  Delete removes the folder only when its marker is present, so a folder made
  by hand is never touched. Nothing is ever pruned automatically.

Downloaded books are local music: the library scan, the browser, the audiobook
page, gapless playback and resume all treat them as the files they are.

## Limits worth knowing

* Streams need Wi-Fi; there is no disk cache for Audiobookshelf playback. A
  book you want on a train is a book to download.
* One playback session at a time. Starting another book closes the first one's
  session with its final position.
* The page keeps the last 128 tracks and 256 chapters of a book in RAM. A book
  with more parts than that is downloaded rather than streamed whole.
* Podcast libraries are not offered: the player speaks books.

## Validation

The host suites run without a server: the REST client is driven through a table
of canned responses, and streaming and downloading through a fake transport with
a real temporary card.

```sh
cd sonix-player
make -C tests audiobookshelf        # client, session, sync, download, stream, all 12 languages
make -C tests audiobookshelf-ui     # the home page at 240x320, 12 languages x 5 themes
make -C tests audiobookshelf-all    # both
```

On the device, with the player attached over ADB:

```sh
adb shell logcat -s sonix | grep -i audiobookshelf
```

A failed login, a refused stream and a rejected certificate each name
themselves in a toast, and the same text is in the log.
