<p align="center"><img src="meta/logo.png" width="140" alt="WiiBeam logo"></p>

<h1 align="center">WiiBeam for Wii U</h1>

<p align="center">
  <strong>Your Wii and Wii U library, directly on your console.</strong><br>
  Browse, preview, download, and install games straight to the Wii U Menu — no PC, no extra servers, no hassle.
</p>

<p align="center">
  <img alt="Platform" src="https://img.shields.io/badge/platform-Wii%20U%20(Aroma)-009AC7">
  <img alt="Language" src="https://img.shields.io/badge/language-C%2B%2B20-blue">
  <img alt="Build" src="https://img.shields.io/badge/build-Docker%20%2B%20devkitPro-2496ED">
</p>

---

## See it in action

| Wii Catalog | Wii U Catalog |
| :---: | :---: |
| ![Wii Catalog](docs/screenshots/wii-browse.png) | ![Wii U Catalog](docs/screenshots/wiiu-browse.png) |

| Game Details (`Details` tab) | Gameplay Photos (`Photos` tab) |
| :---: | :---: |
| ![Game Details](docs/screenshots/game-details.png) | ![Game Photos](docs/screenshots/game-photos.png) |

<p align="center"><strong>Downloads Queue</strong><br><img src="docs/screenshots/downloads.png" width="70%" alt="Downloads Queue"></p>

---

## Overview

WiiBeam lets you browse, download, and install both Wii and Wii U games straight from your Wii U, with no PC needed.

You can check a game's details and gameplay photos before downloading, and pick regional versions from the same page instead of scrolling past duplicates. For Wii games, it automatically suggests the right controller setup.

Downloads run in the background while you keep browsing. You can turn off the GamePad screen while you wait, or have the console shut down when the queue finishes. Large games are handled automatically for FAT32 SD cards and install to USB storage or console memory.

No accounts, API keys, or console keys are bundled with the app. See [SECURITY.md](SECURITY.md) for details.

---

## Requirements

- A Wii U running [Aroma](https://wiiu.hacks.guide/) with signature patches
- An active internet connection on the console
- A FAT32 SD card with free space for downloads and conversion
- A USB drive (recommended) or console memory for installing games

> Download only titles you own.

---

## Installation & Usage

1. Download `wiibeam.wuhb`.
2. Copy it to your SD card at:
   ```text
   sd:/wiiu/apps/wiibeam/wiibeam.wuhb
   ```
3. Launch **WiiBeam** from the Wii U Menu.
4. On first run, choose your default **Install target** (`USB storage`, `Console memory`, or `Ask each time`).
5. Browse the **Wii** or **Wii U** tab, switch between **Details** and **Photos**, select a game, and press **Download**.

> **Tip:** Signing in with a free Archive.org account can improve download speeds for Wii games.

---

## Credits

- [wut](https://github.com/devkitPro/wut) and [libmocha](https://github.com/wiiu-env/libmocha)
- [GameTDB](https://www.gametdb.com/), [IGDB](https://www.igdb.com/), [Archive.org](https://archive.org/), and [UWUVCI-Images](https://github.com/UWUVCI-Prime/UWUVCI-Images)
- [NUSspli](https://github.com/V10lator/NUSspli) (Wii U title list & key derivation)
- [NUSPacker](https://github.com/Maschell/nuspacker) (package layout)
- [Dolphin](https://github.com/dolphin-emu/dolphin/blob/master/docs/WiaAndRvz.md) (RVZ/WIA specification)
- [nfs2iso2nfs](https://github.com/FIX94/nfs2iso2nfs) (Wii firmware patches)

*Not affiliated with Nintendo.*
