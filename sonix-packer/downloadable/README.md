# Optional player downloads

These files are kept in the source repository but outside `assets/<model>/`,
which is the tree copied into the firmware image. The TempoTec V1 can fetch
its optional MiSans Bold face over HTTPS from the pinned raw GitHub URL in
`sonix-player/src/system/device/fontdownload.c`; the SHA-256 and exact byte
length are checked before the file is atomically installed on the SD card.

Keep `V1/bold.otf` byte-for-byte unchanged unless the URL and the expected
SHA-256/length in the player are updated together. The source asset is retained
here so the feature remains available without putting its 6.5 MiB into the
firmware payload.
