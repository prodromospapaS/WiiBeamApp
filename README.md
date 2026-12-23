<p align="center"><img src="meta/logo.png" width="140" alt="WiiBeam logo"></p>

# WiiBeam for Wii U

Downloads Wii games from Archive.org's Redump collections and Wii U titles from Nintendo's servers, and installs them
to the Wii U Menu. The console does everything itself: no server, no PC and no pairing.

> Looking for the version that converts on Home Assistant? It is now
> [WiiBeamAppHAOS](https://github.com/prodromospapaS/WiiBeamAppHAOS).

> **Early version.** The converter is tested on a PC, but it has not been confirmed on a real console yet.

## What you need

- A Wii U with [Aroma](https://wiiu.hacks.guide/) and its signature patches
- An internet connection: games are downloaded, never read from local dumps
- An SD card with room for the download and the converted game (more while an archive unpacks)
- For Wii games, a base Wii title — installed, downloaded from Nintendo, or dumped to `wiibeam/base`

WiiBeam does not include games, base titles or console keys. Wii downloads come from Archive.org's public Redump
collections using your own connection (and your own account when a collection asks for one); Wii U titles come straight
from Nintendo's own servers. Download only titles you own.

## Use

1. Copy the `wiibeam` folder with `wiibeam.wuhb` to `wiiu/apps/` on the SD card.
2. Open **WiiBeam**. For Wii games, choose a base Wii title to build around (**Settings → Base title**); it is only
   read, never changed.
3. On the **Wii** tab (Archive.org) or the **Wii U** tab (Nintendo's servers), pick a game, choose its options, and
   install.

You choose where to install before the conversion starts, so you can leave the console alone after that. Keep the app
open: the HOME Menu is blocked while it works. If installing fails, the converted game stays on the **Ready** page.

If no Wii title is installed, you can instead have WiiBeam download one. **Settings → Base title → Download a base from
Nintendo (NUS)** fetches a Wii Virtual Console title you own straight from Nintendo's servers and unpacks it into
`wiibeam/base`, so nothing has to be installed first. Enter its Title ID; the title key is worked out from the ID, so
no key is needed. The title's own disc data is skipped, so only the small base files are downloaded. You can also copy
the `code`, `content` and `meta` folders of a title you dumped to `wiibeam/base` yourself.

### Games

The **Games** page lists the games in Archive.org's Wii Redump collections. Pick one, choose a version if more than one
exists, and it downloads to the SD card, unpacks, and converts and installs. Where to install and the other questions
come before the download starts. Most games download without an account; if a collection asks you to sign in, add your
Archive.org email and password under **Settings → Archive.org account**, which are sent only to Archive.org and kept on
the SD card.

By default the download is deleted once the game is installed, and a stopped download is removed. Turn on
**Settings → Keep downloaded games** to keep disc images in `wiibeam/downloads` (a reinstall then skips the download)
and to resume stopped downloads. **Settings → Downloaded games** shows their size and deletes them, and **Settings →
SD card** shows the card's free space.

The Wii U reads only FAT32 SD cards, which hold at most 4 GB per file, so extracted disc images are saved in parts
(`.iso`, `.is1`, ...). A few Archive.org downloads are themselves a single file over 4 GB; those cannot be downloaded.

### Wii U titles

The **Wii U** tab is a catalog of Wii U titles. Pick one and it downloads straight from Nintendo's servers and installs
to the Wii U Menu — no title key to find or enter, because WiiBeam works each title's key out from its Title ID. You
choose the console or a USB drive first. Download only titles you own.

The catalog is refreshed at build time from a public title list, and a `wiibeam/catalog.txt` you drop on the SD card
adds to it (one title per line, `TITLEID|TITLEKEY|Name|Region|Genre|ArtID|Description`; only the Title ID is required).
A title you add by hand from the tab, with its own key if you have one, is kept in `wiibeam/nus.txt`.

### Formats

| Format | Notes |
| :-- | :-- |
| `.rvz` | Recommended. Use Zstandard compression, Dolphin's default. |
| `.wbfs` | Also split into `.wbf1`, `.wbf2`, ... |
| `.iso` | FAT32 cannot hold files over 4 GB, so split it into `.iso`, `.is1`, ... or use RVZ |
| `.wia` | Only uncompressed |

Korean discs need RVZ, because the console does not provide their key.

## How it works

The dump is read, converted and packed in one pass from the SD card to the SD card. Sectors that no file on the disc uses
are left out, which also skips the update partition. Reading, encryption on all three processor cores, and writing run
side by side. The package needs hashes of up to 256 MB of data that comes later, so that much is held in memory instead of
going back and forth on the SD card.

The encryption keys are read from the console, kept in memory and never saved or sent. Apart from downloading games (the
Games page and the Wii U tab), the app only goes online for covers, menu artwork and descriptions, and works without them.

## Development

All scripts need only Docker.

```sh
./build.sh       # builds build/wiibeam.wuhb
tests/run.sh     # converts made-up discs and checks them against wit, nod and NUSPacker
preview/run.sh   # runs the app on your PC and saves screenshots
```

| File | Contents |
| :-- | :-- |
| `source/disc.cpp` | Reads ISO, WBFS, RVZ and WIA |
| `source/convert.cpp` | Builds the Wii U title: disc container, firmware patches and settings |
| `source/package.cpp` | Writes the installable package |
| `source/artwork.cpp`, `net.cpp` | Covers, menu icon and boot screens; HTTP, including the resumable downloader |
| `source/archive.cpp` | Archive.org catalog, sign-in and game download |
| `source/zip.cpp`, `json.h` | Unpacks a downloaded archive; reads catalog and sign-in replies |
| `source/console.cpp` | Installed titles, keys and installing |
| `source/ui.cpp`, `main.cpp` | Screens and app flow |

## Credits

[wut](https://github.com/devkitPro/wut), [libmocha](https://github.com/wiiu-env/libmocha),
[GameTDB](https://www.gametdb.com/) and [UWUVCI-Images](https://github.com/UWUVCI-Prime/UWUVCI-Images). The Wii U title
list and the key-from-Title-ID scheme follow [NUSspli](https://github.com/V10lator/NUSspli). The package layout
follows [NUSPacker](https://github.com/Maschell/nuspacker), RVZ support follows
[Dolphin's documentation](https://github.com/dolphin-emu/dolphin/blob/master/docs/WiaAndRvz.md), and the firmware patches
come from FIX94's [nfs2iso2nfs](https://github.com/FIX94/nfs2iso2nfs).

Not affiliated with Nintendo.
