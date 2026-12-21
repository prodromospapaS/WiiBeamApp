<p align="center"><img src="wiibeam/icon.png" width="140" alt="WiiBeam logo"></p>

# WiiBeam for Home Assistant and Wii U

Turn dumps of your own Wii discs into Wii U channels. Home Assistant does the conversion, and an app on the
Wii U downloads and installs the result. The two can be on different networks.

**[Download the Wii U app (wiibeam.wuhb)](https://github.com/prodromospapaS/WiiBeamApp/releases/latest)**

> **Status: early version.** The server and the Home Assistant connection are tested. The Wii U app compiles but has
> not been run on a console yet, so treat your first install as a test.

## What you need

- Home Assistant OS on a 64-bit Intel/AMD or ARM machine, with at least 20 GB free
- A Home Assistant address that works from outside your home, with HTTPS
- A Wii U with [Aroma](https://wiiu.hacks.guide/), its signature patches, and free space on the SD card
- Dumps of Wii discs you own (`.iso`, `.wbfs`, `.rvz` or `.wia`)
- One Wii title from your own Wii U to use as the base, such as a Wii game you bought in the eShop

WiiBeam does not include or download games, base titles or console keys.

## 1. Install in Home Assistant

1. Open **Settings > Apps** (called *Add-ons* in older versions) and go to the store.
2. Open the menu in the top right, choose **Repositories**, and add
   `https://github.com/prodromospapaS/WiiBeamApp`
3. Install **WiiBeam** and start it. The first install builds the app on your machine and can take several minutes.
4. Open WiiBeam and press **Install integration**, then restart Home Assistant.
5. Under **Settings > Devices & services**, accept **WiiBeam**. If it is not listed, choose **Add integration** and
   search for WiiBeam. The host is the app's hostname, shown on its info page, and the port is `8098`.

## 2. Install on the Wii U

1. Copy `wiibeam.wuhb` to `wiiu/apps/` on the SD card.
2. Open WiiBeam from the Wii U Menu and choose **Start setup**:
   1. **Server:** type your Home Assistant address.
   2. **Pairing:** type the code from **Create pairing code** on the WiiBeam page.
   3. **Base title:** pick an installed Wii title. It is copied to your server.
   4. **Keys:** agree to send the two encryption keys that packages need. They are the same on every Wii U.

If no Wii title is installed, copy the `code`, `content` and `meta` folders of one you dumped to
`share/wiibeam/base`, then press **Import from share** on the WiiBeam page.

## 3. Play

Add dumps on the WiiBeam page or copy them to `share/wiibeam/games`. On the Wii U, open **Library**, pick a game and how
the GamePad should work, and wait. The app then downloads and installs the game. Interrupted downloads continue where
they stopped.

## How it connects

```
Wii U app --HTTPS--> your Home Assistant address --> WiiBeam integration --> WiiBeam app
```

The Wii U always makes the connection, so nothing needs opening at its end. Pairing gives each console its own key,
which you can revoke on the WiiBeam page. That key only works for WiiBeam, not for the rest of Home Assistant. The admin
page stays behind your Home Assistant sign-in. The console keeps its key in `wiibeam/settings.txt` on the SD card, so
unpair it if you give the card away.

## Development

All scripts need only Docker.

```sh
wiibeam/test.sh   # server tests, using synthetic discs
wiiu/build.sh     # builds wiiu/build/wiibeam.wuhb
wiiu/preview/run.sh  # runs the Wii U UI on your PC and saves screenshots
```

| Folder | Contents |
| :-- | :-- |
| `wiibeam/` | Home Assistant app: conversion server and admin page |
| `wiibeam/integration/` | Home Assistant integration that forwards console requests |
| `wiiu/` | Wii U app |

## Credits

[wit](https://wit.wiimm.de/), [nod](https://github.com/encounter/nod),
[NUSPacker](https://github.com/Maschell/nuspacker), [wut](https://github.com/devkitPro/wut),
[libmocha](https://github.com/wiiu-env/libmocha), [GameTDB](https://www.gametdb.com/) and
[UWUVCI-Images](https://github.com/UWUVCI-Prime/UWUVCI-Images). The firmware patches come from FIX94's
[nfs2iso2nfs](https://github.com/FIX94/nfs2iso2nfs).

Not affiliated with Nintendo.
