# WiiU USB Loader

> [!WARNING]
> **Proof of concept.** This is an experimental project, provided **as-is, without warranty of any kind**, express or
> implied (see the [LICENSE](LICENSE)). It patches the console's system software while it runs. Use it at your own
> risk, and keep backups of your saves.
>
> **AI disclosure:** the code in this repository was written by an AI (Anthropic's Claude), under the direction of
> and tested by [@sw684](https://github.com/sw684). The exception is `libfat/`, an existing library by its authors with
> AI-written patches (see [libfat/README.md](libfat/README.md)).

Run Wii U games, with their updates and DLC, from a **FAT32 USB drive** on [Aroma](https://aroma.foryour.cafe/).
A Loadiine-style loader: games stay as plain folders on the drive (`usb:/wiiu/games/<game>/`) instead of being
installed, and saves go to the SD card.

It has three parts. You need all three:

| Part | Repo | Goes on the SD card at |
|---|---|---|
| **App**: lists the games on the drive and starts them | this repo | `wiiu/apps/WiiUUSBLoader.wuhb` |
| **Plugin**: gives the running game its files from the USB drive | [WiiU-USB-Loader-Plugin](https://github.com/sw684/WiiU-USB-Loader-Plugin) | `wiiu/environments/aroma/plugins/WiiUUSBLoader.wps` |
| **Mocha fork**: loads the game's code | [MochaPayload](https://github.com/sw684/MochaPayload) (fork of [wiiu-env/MochaPayload](https://github.com/wiiu-env/MochaPayload)) | `wiiu/environments/aroma/modules/setup/00_mocha.rpx` |

## Requirements

- A Wii U running **Aroma** (firmware 5.5.x), with an SD card.
- A USB drive formatted **FAT32** with an **MBR** partition table (not GPT, not exFAT, not the Wii U's own format).
  Drives over 32 GB need a third-party tool to format as FAT32 (for example *guiformat* / *FAT32 Format* on Windows).
  Drives with 512-byte sectors are limited to 2 TB by MBR; drives with 4096-byte (4K) sectors can go up to 16 TB.
  The loader detects the sector size by itself. Tested with a 62 GB drive (512-byte sectors) and a 4 TB drive (4K).
- **Daily Log**, a system app every Wii U has. The loader runs games in its place, so it must not be deleted.
- Your own dumps of the games (and their updates and DLC) in the usual `code` / `content` / `meta` folder format.

## Installation

1. Download the latest release zip from each repo:
   - `WiiUUSBLoader-App-<version>.zip` from [this repo's releases](https://github.com/sw684/WiiU-USB-Loader/releases)
   - `WiiUUSBLoader-Plugin-<version>.zip` from the [plugin's releases](https://github.com/sw684/WiiU-USB-Loader-Plugin/releases)
   - `MochaPayload-USBLoader-<version>.zip` from the [Mocha fork's releases](https://github.com/sw684/MochaPayload/releases)
2. Unzip all three to the **root of the SD card**, letting them merge into the existing `wiiu` folder.
   The Mocha zip replaces Aroma's stock `00_mocha.rpx`; this is expected.
3. Put the SD card back and **power the console fully off and on** (Mocha and plugins only load at boot).
4. *WiiU USB Loader* now appears on the Wii U Menu.

**After running the Aroma Updater**, it puts stock Mocha back: copy the Mocha fork's `00_mocha.rpx` again. The app
tells you if Mocha or the plugin is missing or the wrong version.

**Upgrading from the old "USB Loadiine" names:** delete `sd:/wiiu/apps/USBLoadiine.wuhb` and
`sd:/wiiu/environments/aroma/plugins/USBLoadiine.wps`, and rename the folder `sd:/wiiu/usbloadiine` to
`sd:/wiiu/usbloader` to keep your saves.

## Putting games on the USB drive

One folder per game under `wiiu/games/` (the folder name can be anything):

```
usb:/wiiu/games/
    Mario Kart 8/
        code/          the game (title id 00050000xxxxxxxx)
        content/
        meta/
        update/        optional: the update (0005000Exxxxxxxx)
            code/
            content/
            meta/
        dlc/           optional: the DLC (0005000Cxxxxxxxx)
            code/
            content/
            meta/
```

- The update and DLC must belong to the same game: same last 8 digits of the title id. If they don't, the game is
  greyed out in the list with the reason.
- The list shows `update vN` and `DLC` next to a game when they're found.

## Using it

Open *WiiU USB Loader*, pick a game, press **A**. The app copies the game's code to the SD card (a few seconds) and
starts it. Close the game with **HOME → Close** as usual.

On the SD card:

- `sd:/wiiu/usbloader/saves/<title id>/` holds the saves, kept separate from installed copies of the same game.
- `sd:/wiiu/usbloader/cache/` holds the running game's code. It's emptied and recopied at every launch.

## How it works

1. The app reads the game's `meta.xml`, `app.xml` and `cos.xml`, copies `code/` (merged with `update/code/`) to
   the SD card, and sends the code folder and the game's memory settings to the Mocha fork.
2. It writes `sd:/wiiu/usbloader/pending.txt` for the plugin and launches Daily Log.
3. The Mocha fork makes IOS load the game's `.rpx`/`.rpl` files from the SD card instead of Daily Log's.
4. The plugin mounts the USB drive and redirects `/vol/content` (with the update layered on top), the DLC folder
   and `/vol/save` through Aroma's ContentRedirection module, and reports the DLC as owned.

## Building

With [devkitPro](https://devkitpro.org/wiki/Getting_Started) (wut, wiiu-sdl2, wiiu-sdl2_ttf) and
[libmocha](https://github.com/wiiu-env/libmocha) installed: `make`. Or with Docker:

```
docker build . -t wiiuusbloader-builder
docker run --rm -v ${PWD}:/project wiiuusbloader-builder make
```

`libfat/` is a patched copy of wiiu-env/libfat (faster and alignment-safe USB reads), built by the Makefile; see
[libfat/README.md](libfat/README.md). The icon is drawn by `make_icons.ps1`.

Releases are built by GitHub Actions: push a tag like `v1.2.3` and the release appears with the SD card zip.

## Credits

- [Aroma](https://github.com/wiiu-env), MochaPayload, ContentRedirectionModule, libmocha: Maschell and contributors
- Loadiine: dimok and contributors, the original idea
- libfat: Michael "Chishm" Chisholm and contributors

## License

GPL-3.0, see [LICENSE](LICENSE). `libfat/` keeps its own BSD-style license.
