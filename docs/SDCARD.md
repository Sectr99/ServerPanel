# microSD card

Every panel has a card (8 GB SDHC). Everything works without one exactly as before: the mount gives up in 250 ms, and each feature below just skips itself. Card helpers are in `src/sdcard.cpp` (`sdSaveFile`/`sdLoadFile`, raw sprites with `sdSaveSprite`/`sdLoadSprite`, the log); `ui.cpp` reads card files itself through `uiSetCardDir("/sdcard")` with plain stdio, so the PC preview runs the same code from `.pio/preview/`.

**The one rule:** never write to the card while a big Wi-Fi transfer streams in (on panel B's slower card that wedged the Wi-Fi link until a reboot). Reads are fine any time. Everything that writes waits until no camera, radar or Spotify connection is open and no upload is running; writes go to `<path>.part` and are renamed when complete. The card runs at 40 MHz, the Wi-Fi slot's speed (they share the SD host's clock divider; at 20 MHz the card timed out under Wi-Fi traffic).

## What's on the card

| Path | What | Written by |
| --- | --- | --- |
| `/fonts/<role>.vlw` | Japanese and accented glyphs behind each Inter size (36 MB). Loaded after the first frame (2.3 s on B) so they don't hold up the boot; until then those characters draw as boxes. | you: `python tools/mkfonts.py sd`, then `sd_upload.py` |
| `/history/graphs.bin` | Every graph's history (~450 KB): the 15/30/60 min ring and the 6 h, 24 h and 7 d windows (360 points of 1, 4 and 28 minutes, lined up with the clock). Saved every 5 minutes, restored at boot once the clock is set, with the gap filled empty. | main.cpp (`historyCard`) |
| `/logs/<date>.log` | Everything the firmware logs, each line stamped with the time (or `+seconds` since boot before the clock is set). Buffered in a 64 KB PSRAM ring, appended once a minute. | sdcard.cpp (`logOut`) |
| `/logs/<date time>-crash.core` | A crash's core dump, copied off the `coredump` partition at the next boot (then erased), with the panic reason in the log. Decode as in CLAUDE.md (Hardware quirks). | sdcard.cpp (`sdCrashSave`) |
| `/radar/<lat>_<lon>_<zoom>_base`, `_labels` | The radar map's built layers (raw 16-bit, 1.1 MB each), reused for 30 days: the map appears without fetching ~40 tiles. | radar.cpp |
| `/radar/<lat>_<lon>_<zoom>_loop` | The last radar loop's PNG frames, shown on reopening if under an hour old while a fresh one loads. | radar.cpp |
| `/spotify/art/<image id>`, `/spotify/cover/<image id>` | Decoded album art (with its tint) and library covers. Spotify never changes an image under an ID, so they never expire. | spotify.cpp |
| `/prints.csv` | One line per finished or failed print: `start,end,FINISH\|FAILED,layers,name`. The Printer app's History tab. Every panel keeps its own. | printer.cpp |
| `/timelapse/<start> <job>/<layer>.jpg` | A camera frame per layer, on the one panel named by `TIMELAPSE_MAC` in config.h (several would fight over the printer's camera). Grabbed from the live view if it's open, otherwise over a short connection while no radar or Spotify one is open. | printer.cpp |
| `/jellyfin/<width>/<id>.raw` | Jellyfin posters, decoded (raw 16-bit), by size and item id; reused for 30 days. | panel |
| `/icons/docker/<container name>.png` | A container's icon on the Docker page (any size, fitted; transparency works, on glass too). | you |
| `/photos/*.jpg` | The photo frame: while the screen would sleep, one photo a minute in name order, with the time. Night hours stay dark. A tap wakes the panel as before. | you: `python tools/photos.py <folder>` |

Nothing is pruned yet (`ponytail:` notes in the code): old radar places, art, logs and timelapses stay until deleted. At a few MB a week that's years on 8 GB.

## Getting files on and off

- **On:** put them under `sd/` in the repo (git-ignored) and run `python tools/sd_upload.py <ip>`. It copies the folder to the card's root in 1 MB pieces (the panel writes each between transfers), skips files already there at the same size, then reboots the panel.
- **Off:** `GET /sd?path=<file>` downloads one (digest auth, user `panel`, the OTA password from ota.ini); `GET /sd?path=<folder>` lists one. For example:
  `curl --digest -u panel:<password> "http://<ip>/sd?path=/logs/2026-12-11.log"`
- **Timelapse to video:** download the job's folder, then `ffmpeg -framerate 30 -pattern_type glob -i "*.jpg" -c:v libx264 -pix_fmt yuv420p timelapse.mp4`.

## Still to do

- **Firmware recovery from the card:** flash `/update/firmware.bin` at boot if present (check the header first, try once), for a panel that can't take OTA.
- **Screenshots:** a settings button that saves the screen as a PNG (`createPng`, as the preview does).
- **Per-panel config on the card:** would let one build suit every panel, but puts secrets in plain text on a removable card. Decide first.
