# PocketBook Verse Pro Color — RSVP Reader

**RSVP Reader** — a Rapid Serial Visual Presentation (RSVP) app for reading EPUB on the **PocketBook Verse Pro Color (B300)**. Built with InkView / SDK 6. Other PocketBook models are untested — use at your own risk.

The on-device UI is in **English**.

## Download

**[Download the latest release](https://github.com/Sableworks/pocketbook-verse-pro-rsvp-reader/releases/latest)** — ZIP with `rsvp.app`, ready for your PocketBook. No build tools required.

(GitHub does not allow uploading bare `.app` files, so the binary ships inside a ZIP.)

## Install on device

1. Download the ZIP from the [latest release](https://github.com/Sableworks/pocketbook-verse-pro-rsvp-reader/releases/latest) and unzip it to get `rsvp.app`.
2. Connect the PocketBook via USB (PC Link / mass storage).
3. Copy `rsvp.app` to `applications/` on device storage (`/mnt/ext1/applications/`).
4. **Disconnect USB** (important — with PC Link active, apps often cannot see files).
5. Launch **RSVP Reader** (`rsvp.app`) from the applications menu.

Settings and progress are saved in `/mnt/ext1/.rsvp_saves.ini`:

| Key | Meaning |
| --- | --- |
| `wpm=` | Last reading speed (clamped to **30–200**) |
| `dictionary=` | Last chosen PocketBook `.dic` name |
| `<full path to .epub>=` | Word index to resume that book |

## Startup

On launch you see the same two-step **Sableworks splash** as other Sableworks apps: brand mark, then **RSVP Reader** logo. Tap or press a key to advance; when both steps finish, the EPUB browser opens.

## Reading speed (WPM)

Color e-ink on the **Verse Pro Color (B300 / Kaleido 3)** limits how fast RSVP can go. Faster settings need a higher panel refresh than the device can deliver, which leads to freezes or skipped-looking frames.

| | WPM |
| --- | --- |
| **Recommended** | **~150** — tested; smooth on B300 |
| **Default** | **150** |
| **Hard cap** | **200** (`WPM_MAX` in code) — UI will not go higher |
| Practical range | about 120–180 |

Swipe or the pause panel adjusts speed in steps of **±10**. Prefer staying near **150** unless you have verified a higher rate on your device.

## Controls

| Action | Gesture / key |
| --- | --- |
| Pause | Tap while playing |
| Start / Resume | **Play** button, or tap the word area above the dictionary card |
| Speed ±10 WPM | Swipe up/down, or **− / +** on the pause screen (**cap 200**, default **150**) |
| Dictionary lookup | Pause screen card — current word via PocketBook `.dic` (one active dictionary) |
| Choose dictionary | Books icon on the dictionary card |
| Step ±1 word (paused) | Hardware **◄ / ►** |
| Chapters | **Chapter** button on the pause screen |
| Another book | **‹ Library** (or **Back**) |
| Exit app | **Home** |

After opening a book, playback does **not** start automatically. The pause screen shows the current word, a dictionary card, WPM / Play / chapter controls, and **Book %** / **Chapter %** progress.

## Troubleshooting

| Message | What to try |
| --- | --- |
| Could not read this EPUB | Another export (standard EPUB 2/3), or copy via USB with PC Link **off** after install |
| Out of memory while loading | Shorter book or free device storage/RAM; very large books may be rejected to avoid truncated text |
| No text in this EPUB | Fixed-layout or image-only books are not supported |
| Could not open that dictionary | Pick another `.dic` in the dictionary list (system dictionaries only) |

## Build from source (optional)

Only needed if you want to modify or rebuild the app. End users should use the [prebuilt release](https://github.com/Sableworks/pocketbook-verse-pro-rsvp-reader/releases/latest).

The Docker image includes the PocketBook ARM toolchain and dependencies (libzip, libxml2).

```bash
# One-time — build the image (Apple Silicon: force amd64)
docker build --platform linux/amd64 -t pb-rsvp-builder .

# Compile
docker run --rm --platform linux/amd64 -v "$(pwd):/project" pb-rsvp-builder \
  -c 'mkdir -p build && cd build && cmake -DCMAKE_TOOLCHAIN_FILE=/SDK/share/cmake/arm_conf.cmake .. && cmake --build .'
```

Output: `build/rsvp.app` (binary filename; the app displays as **RSVP Reader** in the UI).

## Host tests (optional)

Simple smoke test for helper algorithms (no InkView SDK):

```bash
./scripts/run-host-smoke.sh
```

Optional: copy `scripts/github-actions-ci.yml` to `.github/workflows/ci.yml` to run the same checks on GitHub Actions.

Full EPUB parsing (spine / OPF) requires libzip + libxml2 and is verified on device / in the Docker image.

## Credits

Made by Mateusz Blumensztajn ([Sableworks](https://github.com/Sableworks)).
