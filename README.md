<p align="center"><img src="wiibeam/icon.png" width="140" alt="WiiBeam logo"></p>

# WiiBeam for Home Assistant and Wii U

Turn dumps of your own Wii discs into Wii U channels. Home Assistant does the conversion, and an app on the
Wii U downloads, installs, and cleans up the result. The two can be on different networks.

**[Download the latest Wii U app (`wiibeam.zip` / `wiibeam.wuhb`)](https://github.com/prodromospapaS/WiiBeamAppHAOS/releases/latest)**

> Extract `wiibeam.zip` and copy the `wiibeam` folder straight into `wiiu/apps/` on your SD card.

## What you need

- Home Assistant OS on a 64-bit Intel/AMD or ARM machine, with at least 20 GB free
- A Home Assistant address reachable from your Wii U (local `http://<ip>:8123` on your home network, or HTTPS for remote use)
- A Wii U with [Aroma](https://wiiu.hacks.guide/), its signature patches, and free space on the SD card
- Dumps of Wii discs you own (`.iso`, `.wbfs`, `.rvz` or `.wia`)
- One Wii title from your own Wii U to use as the base, such as a Wii game you bought in the eShop

WiiBeam does not include games, base titles or console keys.

## 1. Install in Home Assistant

1. Open **Settings > Apps** (called *Add-ons* in older versions) and go to the store.
2. Open the menu in the top right, choose **Repositories**, and add
   `https://github.com/prodromospapaS/WiiBeamAppHAOS`
3. Install **WiiBeam** and start it. The first install builds the app on your machine and can take several minutes.
4. Open WiiBeam from the sidebar and press **Install integration**, then **restart Home Assistant** (*Developer Tools → Restart*).
5. Go to **Settings > Devices & services** and accept **WiiBeam** under **Discovered**. If it is not listed, click **+ Add integration**, search for **WiiBeam**, enter the add-on's hostname (shown on its Info page), and port `8098`. *(The Wii U app will say "WiiBeam was not found at this address" until this integration is added.)*

The **WiiBeam** integration page displays your **Home network address**, **Remote address**, and **App host** as diagnostic sensors.

## 2. Set up Home Assistant and Wii U together

1. Open the **WiiBeam** page in Home Assistant and leave it open. It shows your current Home Assistant address and lets you create a pairing code.
2. Copy `wiibeam/wiibeam.wuhb` to `wiiu/apps/wiibeam/` on your SD card.
3. Open **WiiBeam** from the Wii U Menu and choose **Start setup**:
   1. **Server:** type the Home Assistant address shown on the WiiBeam page.
   2. **Pairing:** type the 8-character code from **Create pairing code** on the WiiBeam page.
   3. **Base title:** pick an installed Wii title. It is copied to your server.
   4. **Keys:** agree to send the two encryption keys that packages need. They are the same on every Wii U.

If no Wii title is installed, copy the `code`, `content` and `meta` folders of one you dumped to
`share/wiibeam/base`, then press **Import from share** on the WiiBeam page.

## 3. Add games and play

You can get games in any of four ways:
- **Archive.org Redump catalog (built in, same method as desktop WiiBeam):** Enabled by default using the
  `Wii-Redump-2024-Individual-Games-Part1`–`Part6` collections. Open the **WiiBeam** page in Home Assistant to
  sign in with your free Archive.org account (email/password or cookies), optionally filter by region, browse/search
  the catalog, or browse and trigger conversions directly from the Wii U. Downloads support resume and automatically
  extract and clean up temporary files when done.
- Upload your own disc dumps directly on the **WiiBeam** page in Home Assistant.
- Copy them to `share/wiibeam/games`.
- Set a **Remote library URL** on the WiiBeam page pointing to your own HTTP/HTTPS directory listing or JSON index.
  You can use the included helper script (with HTTP `Range` support for fast header probing):
  ```sh
  python scripts/serve_library.py "D:\WiiGames" --port 8000
  # or serve a text file with one local URL per line:
  python scripts/serve_library.py --urls local_urls.txt --port 8000
  ```

On the Wii U, open **Library** to browse your games with box cover art, genre filtering (`X`), and search (`Y`).
Pick a game and how the GamePad should work, and Home Assistant converts it (downloading remote sources on demand
and deleting the temporary disc copy when done). The Wii U app shows free SD space, downloads with resume support,
installs directly to USB storage or console memory, and deletes the temporary files from both the SD card and the
server once installed.

## How it connects

```
Wii U app --HTTPS/HTTP--> your Home Assistant address --> WiiBeam integration --> WiiBeam app
```

The Wii U always makes the connection, so nothing needs opening at its end. Pairing gives each console its own key,
which you can revoke on the WiiBeam page. That key only works for WiiBeam, not for the rest of Home Assistant. The admin
page stays behind your Home Assistant sign-in. The console keeps its key in `wiibeam/settings.txt` on the SD card, so
unpair it if you give the card away.

## Development

All scripts need only Docker.

```sh
wiibeam/test.sh      # server tests, using synthetic discs
wiiu/build.sh        # builds wiiu/build/wiibeam.wuhb
wiiu/preview/run.sh  # runs the Wii U UI on your PC and saves screenshots
```

| Folder | Contents |
| :-- | :-- |
| `wiibeam/` | Home Assistant app: conversion server and admin page |
| `wiibeam/integration/` | Home Assistant integration that forwards console requests and exposes address sensors |
| `wiiu/` | Wii U app |
| `scripts/` | Optional helper script (`serve_library.py`) to serve a local disc folder or URL list |

## Credits

[wit](https://wit.wiimm.de/), [nod](https://github.com/encounter/nod),
[NUSPacker](https://github.com/Maschell/nuspacker), [wut](https://github.com/devkitPro/wut),
[libmocha](https://github.com/wiiu-env/libmocha), [GameTDB](https://www.gametdb.com/) and
[UWUVCI-Images](https://github.com/UWUVCI-Prime/UWUVCI-Images). The firmware patches come from FIX94's
[nfs2iso2nfs](https://github.com/FIX94/nfs2iso2nfs).

Not affiliated with Nintendo.
