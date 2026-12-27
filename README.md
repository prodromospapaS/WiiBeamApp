<p align="center"><img src="meta/logo.png" width="140" alt="WiiBeam logo"></p>

<h1 align="center">WiiBeam for Wii U</h1>

<p align="center">
  A standalone Wii U homebrew storefront &amp; installer.<br>
  Browse, download, convert, and install Wii and Wii U games straight to the Wii U Menu — no PC required.
</p>

<p align="center">
  <img alt="Platform" src="https://img.shields.io/badge/platform-Wii%20U%20(Aroma)-009AC7">
  <img alt="Language" src="https://img.shields.io/badge/language-C%2B%2B20-blue">
  <img alt="Build" src="https://img.shields.io/badge/build-Docker%20%2B%20devkitPro-2496ED">
  <img alt="Screenshots" src="https://img.shields.io/badge/screenshots-IGDB%20720p-9147FF">
</p>

---

## Screenshots

| Wii Catalog | Wii U Catalog |
| :---: | :---: |
| ![Wii Catalog](docs/screenshots/wii-browse.png) | ![Wii U Catalog](docs/screenshots/wiiu-browse.png) |

| Game Details (`Details` tab) | Gameplay Photos (`Photos` tab) |
| :---: | :---: |
| ![Game Details](docs/screenshots/game-details.png) | ![Game Photos](docs/screenshots/game-photos.png) |

<p align="center"><strong>Downloads Queue</strong><br><img src="docs/screenshots/downloads.png" width="70%" alt="Downloads Queue"></p>

---

## Features

- Browse both Wii (Archive.org Redump) and Wii U (Nintendo's CDN) libraries in one app, sorted A–Z with search, region, and genre filters plus favorites.
- View 720p gameplay screenshots from IGDB right on the game page. Switch between **Details** and **Photos** with **ZL / ZR**, and open any image fullscreen with **L / R** to step through.
- Wii games automatically recommend the right controller setup (Classic Controller, sideways Wii Remote, or real Wii Remotes) using GameTDB's input data, and you can still pick any mode manually.
- Demos, event previews, and multiple regional versions are tucked under each full game's **Version** selector instead of cluttering the grid.
- Downloads run in the background so you can keep browsing. You can toggle auto-shutdown from the Downloads screen (**+**) or turn off only the GamePad screen (**X**) while the TV keeps showing progress.
- Games over 4 GB are split into FAT32-safe parts automatically on the SD card, and everything installs directly to USB storage or console memory.
- No API keys, logins, or console keys are bundled with the app (see [SECURITY.md](SECURITY.md)).

---

## Requirements

- A Wii U running [Aroma](https://wiiu.hacks.guide/) with signature patches
- An active internet connection on the console
- A FAT32 SD card with free space for downloads and conversion
- A USB drive (recommended) or console memory for installing games

> WiiBeam does **not** include games, base titles, or console keys. Any required Wii base setup is handled automatically during first-run startup. Download only titles you own.

---

## Installation & Usage

1. Download or build `wiibeam.wuhb`.
2. Copy it to your SD card at:
   ```text
   sd:/wiiu/apps/wiibeam/wiibeam.wuhb
   ```
3. Launch **WiiBeam** from the Wii U Menu.
4. On first run, choose your default **Install target** (`USB storage`, `Console memory`, or `Ask each time`).
5. Browse the **Wii** or **Wii U** tab, press **ZL / ZR** to switch between **Details** and **Photos**, select a game, and press **Download**.

### Key Controls

| Screen | Controls |
| :-- | :-- |
| **Browse** | `L`/`R` Switch tabs · `−` Region · `X` Genre · `Y` Search · `A` Open game |
| **Game Page** | `ZL`/`ZR` Details / Photos · `L`/`R` Prev / Next photo · `X` Favorite · `+` Download / Remove · `B` Back |
| **Downloads** | `+` Turn off when done · `X` GamePad off (TV stays live) · `A` Cancel / Remove · `Y` Move up / Retry |

---

## Building from Source

All build, test, and preview scripts require only **Docker**.

```sh
./build.sh         # builds build/wiibeam.wuhb
./send.sh <ip>     # uploads build/wiibeam.wuhb via FTPiiU (close WiiBeam on console first)
tests/run.sh       # runs converter tests against wit, nod, and NUSPacker
preview/run.sh     # runs the desktop UI preview and saves screenshots to build/preview/
```

### Optional: Refreshing the IGDB Screenshot Index

The repository includes a pre-built, key-free `content/screenshots.json` (1280×720 IGDB image IDs for Wii and Wii U). To refresh it automatically:

1. Create a free Twitch Developer application at https://dev.twitch.tv/console/apps (`https://localhost`, category `Application Integration`, type `Confidential`).
2. Add repository secrets `IGDB_CLIENT_ID` and `IGDB_CLIENT_SECRET` in GitHub **Settings → Secrets and variables → Actions**.
3. Run the **Update IGDB screenshot index** workflow (also runs automatically once a month).

---

## Repository Structure

```text
├── .github/workflows/screenshots.yml   # Automated monthly IGDB screenshot index refresh
├── content/                            # Bundled catalogs & metadata (no secrets/keys)
│   ├── cacert.pem
│   ├── genres.json
│   ├── screenshots.json                # 720p IGDB image ID index (Wii + Wii U)
│   ├── titles.txt                      # Wii GameTDB titles
│   ├── wii-controllers.txt             # GameTDB recommended controller modes (4,931 titles)
│   ├── wii-descs.txt                   # Wii game descriptions
│   └── wiiu-catalog.txt                # Wii U title catalog (no title keys)
├── docs/screenshots/                   # README showcase screenshots
├── meta/                               # App icon, TV/DRC splash images, and logo
├── preview/                            # Headless desktop UI preview harness
├── source/                             # C++20 Wii U application source
│   ├── archive.{h,cpp}                 # Archive.org catalog, grouping, controller hints
│   ├── artwork.{h,cpp}                 # Covers, icons, boot screens, IGDB 720p screenshots
│   ├── console.{h,cpp}                 # Installed titles, console keys, MCP installer
│   ├── convert.{h,cpp}                 # Wii → Wii U VC container & firmware patches
│   ├── crypto.{h,cpp}                  # AES / SHA / title key derivation
│   ├── disc.{h,cpp}                    # ISO, WBFS, RVZ, and WIA readers
│   ├── main.cpp                        # App flow, queues, settings, caching
│   ├── net.{h,cpp}                     # Keep-alive HTTP/HTTPS resumable downloader
│   ├── nus.{h,cpp}                     # Nintendo CDN metadata & download
│   ├── package.{h,cpp}                 # Installable NUS package writer
│   ├── ui.{h,cpp}                      # SDL2 UI, Details/Photos tabs, lightbox, GamePad sleep
│   └── zip.{h,cpp}                     # Archive extraction
├── tests/                              # Disc conversion & installer tests
├── tools/                              # Metadata index builders
│   ├── build-screenshots.py            # IGDB v4 → content/screenshots.json
│   ├── build-titles.py                 # napi + GameTDB → content/wiiu-catalog.txt
│   ├── build-wii-controllers.py        # GameTDB wiitdb.xml → content/wii-controllers.txt
│   └── build-wii-descs.py              # GameTDB → content/wii-descs.txt
├── Dockerfile
├── Makefile
├── build.sh
├── send.sh
└── SECURITY.md
```

---

## Credits

- [wut](https://github.com/devkitPro/wut) and [libmocha](https://github.com/wiiu-env/libmocha)
- [GameTDB](https://www.gametdb.com/), [IGDB](https://www.igdb.com/), [Archive.org](https://archive.org/), and [UWUVCI-Images](https://github.com/UWUVCI-Prime/UWUVCI-Images)
- [NUSspli](https://github.com/V10lator/NUSspli) (Wii U title list & key derivation)
- [NUSPacker](https://github.com/Maschell/nuspacker) (package layout)
- [Dolphin](https://github.com/dolphin-emu/dolphin/blob/master/docs/WiaAndRvz.md) (RVZ/WIA specification)
- [nfs2iso2nfs](https://github.com/FIX94/nfs2iso2nfs) (Wii firmware patches)

*Not affiliated with Nintendo.*
