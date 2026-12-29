#!/usr/bin/env python3
"""Power sound codecs, defaults and translation coverage; no external encoders."""

from pathlib import Path
import re
import subprocess
import sys
import tempfile

from media_fixtures import flac, mp3, mp3_xing

root = Path(__file__).resolve().parents[2]
source = root / "sonix-player/src"
used = set()
for path in [source / "gui/settings/powersettings.c", source / "gui/settings/powersoundfilepage.c", source / "system/audio/powersound.c"]:
    used.update(re.findall(r'"(power_sound(?:s|_[A-Za-z0-9_]+)?)"', path.read_text(encoding="utf-8")))
# The selector labels are data, not literal tr() calls at their use sites.
used.update({"power_sound_none", "power_sound_chime1", "power_sound_chime2", "power_sound_chime3", "power_sound_custom"})
files = sorted((root / "sonix-packer/assets/V1/usr/resource/sonix/language").glob("*.ini"))
assert len(files) == 12, files
for path in files:
    entries = {}
    for line in path.read_text(encoding="utf-8").splitlines():
        if not line.strip() or line.lstrip().startswith(("#", ";")) or "=" not in line:
            continue
        key, value = (s.strip() for s in line.split("=", 1))
        if key.startswith("power_sound"):
            assert key not in entries, (path.name, key)
            assert value, (path.name, key)
            entries[key] = value
    assert used <= entries.keys(), (path.name, sorted(used - entries.keys()))
    assert not (entries.keys() - used), (path.name, sorted(entries.keys() - used))
    for key in ("power_sound_note", "power_sound_invalid"):
        assert "4" in entries[key] and "3" not in entries[key].replace("MP3", ""), (path.name, key)

with tempfile.TemporaryDirectory(prefix="sonix-powersound-") as tmp:
    card = Path(tmp)
    (card / "short.flac").write_bytes(flac(count=6))
    (card / "four.flac").write_bytes(flac(samples=44100 * 4))
    (card / "over.flac").write_bytes(flac(samples=44100 * 4 + 1))
    (card / "long.flac").write_bytes(flac())
    (card / "short.mp3").write_bytes(mp3(frames=40))
    (card / "near.mp3").write_bytes(mp3(frames=153))  # 3.997 s without gapless metadata
    (card / "four.mp3").write_bytes(mp3_xing(frames=155, padding=1584))  # exact 4 s after LAME delay/padding
    (card / "over.mp3").write_bytes(mp3_xing(frames=155, padding=1583))  # 4 s plus one sample
    (card / "long.mp3").write_bytes(mp3())
    subprocess.run([str(Path(sys.argv[1]).resolve()), tmp], check=True)

print(f"PASS power sound translations ({len(used)} keys, {len(files)} languages)")
