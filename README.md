<p align="center">
  <a href="https://b0hemia.github.io/diskOS/"><img src="docs/assets/lead.png" alt="diskOS. Give your Disc a new spin. A free interface for the FiiO Snowsky Disc. Now with an App Store." width="100%"></a>
</p>

<p align="center">
  <a href="docs/INSTALL.md#host-support"><img alt="Linux, macOS, and Windows" src="https://img.shields.io/badge/platform-Linux%20%7C%20macOS%20%7C%20Windows-3D424B?style=flat-square"></a>
  <a href="LICENSE"><img alt="GPL 3.0 or later" src="https://img.shields.io/badge/license-GPL--3.0--or--later-8EAF93?style=flat-square"></a>
  <a href="https://ko-fi.com/b0hemia"><img alt="Support diskOS on Ko-fi" src="https://img.shields.io/badge/Ko--fi-support%20diskOS-FF5E5B?style=flat-square&logo=ko-fi&logoColor=white"></a>
</p>

<p align="center">
  <a href="https://b0hemia.github.io/diskOS/">Website</a> |
  <a href="#see-diskos">Screenshots</a> |
  <a href="#before-you-install">Before you install</a> |
  <a href="#install">Install</a> |
  <a href="#update-restore-recover">Restore</a> |
  <a href="#documentation">Docs</a> |
  <a href="#contributing">Contribute</a>
</p>

> [!IMPORTANT]
> **Installing replaces the Disc's system software.** Flashing keeps stored data and leaves the SD card untouched.
> On boot, diskOS with SD theme support can add a starter theme to a writable card.
> Keep the USB cable connected and the computer awake until the flash finishes, and keep a copy of the saved stock image.
> If a flash is interrupted, the Disc may need [mask-ROM recovery](docs/INSTALL.md#restore-stock-and-recover).

## See diskOS

<table align="center">
<tr>
<td align="center" width="50%"><img src="docs/assets/see-app-store.png" width="280" alt="The App Store with Night sky, Stopwatch and Timer"><br><b>App Store</b><br>Pick an app, tap Get and it is on your Disc.</td>
<td align="center" width="50%"><img src="docs/assets/see-night-sky.png" width="280" alt="Night sky with Venus, Mars, Jupiter and the Moon named"><br><b>Night sky</b><br>The stars, planets and Moon above you.</td>
</tr>
<tr>
<td align="center" width="50%"><img src="docs/assets/see-cover-flow.png" width="280" alt="Cover Flow with an album cover in the middle"><br><b>Cover Flow</b><br>Turn through your albums by their covers.</td>
<td align="center" width="50%"><img src="docs/assets/see-lyrics.png" width="280" alt="Lyrics with the line being sung lit up"><br><b>Timed lyrics</b><br>The line you are on lights up. Tap a line to jump there.</td>
</tr>
<tr>
<td align="center" width="50%"><img src="docs/assets/see-now-playing.png" width="280" alt="City Of Stars on Now Playing"><br><b>Now Playing</b><br>Play, pause, skip and seek, with the cover in the middle.</td>
<td align="center" width="50%"><img src="docs/assets/see-apps.png" width="280" alt="The Apps page with six apps, three side by side"><br><b>Apps</b><br>Three side by side. Hold one to rearrange.</td>
</tr>
</table>

**[See every screen in the diskOS tour](docs/TOUR.md).**

## At a glance

- **Device:** FiiO Snowsky Disc.
- **Release described here:** diskOS and installer 1.3.2.
- **Stock firmware supported:** V2.09, V2.28, V2.40, V2.57 and V2.73. AirPlay receiving needs V2.40, V2.57 or V2.73. A few features are not available on V2.73; see [Installing on V2.73](docs/INSTALL.md#installing-on-v273).
- **Hosts:** Linux x86-64 (Debian, Ubuntu, Arch, CachyOS, Fedora); macOS Apple Silicon release package. Intel Macs can build the native tools. Windows 10/11 x64 release ZIP.
- **Languages:** 12 UI languages, including Polish (Polski).
- **Flash time:** about 20 minutes, including the firmware check and verification.
- **Going back:** restore the saved stock image, boot the stock UI once, or set stock as the default UI.

## App Store

Open Apps, tap App Store, pick an app and tap Get. It downloads over Wi-Fi, no computer needed. Timer, Stopwatch and Night sky are the first three apps. You can [look at them in your browser](https://b0hemia.github.io/diskos-apps/) too.

You can also add another app store source, or copy an app to the SD card yourself. diskOS opens apps in FiiO's V2.73 app format, on every supported firmware version. For now it opens apps without sound, and the app has to say so in its `app.json` with `"silent": "y"`. Only add apps and stores you trust: apps get full control of your Disc. See [App Store](docs/TOUR.md#app-store) in the tour.

## Make your own themes

<p align="center">
  <img src="docs/assets/themes-home.png" alt="Eight diskOS themes on the Disc Home screen" width="100%">
</p>

Every look in diskOS is a `.disktheme` file: one plain-text file that sets the colours, fonts and layout of each main screen, and can carry its own images. Put theme files in `Themes` on your SD card, then open Settings > Display > Theme to preview and apply them. diskOS adds `Themes/Starter.disktheme` for you to copy, and the eight built-in themes use the same format. See [Make a diskOS theme](docs/THEME_AUTHORING.md).

## Built around the Disc

### For listening

- [Now Playing](docs/TOUR.md#now-playing) puts music controls on the round display.
- Ogg Opus files (.opus, .oga, and .ogg) are indexed with tags and available lengths
  and played through the stock player. WAV files show their title, artist, album, genre and
  track tags after a rescan. Embedded covers can be read from Ogg Opus, Vorbis and FLAC-in-Ogg.
- Gurmukhi and Devanagari names are shaped correctly, Urdu and Hebrew names read right to left,
  and Thai names and lyrics are shown.
- The [App Store](docs/TOUR.md#app-store) on the Apps page installs, updates and removes apps. Every
  list is signed. You can add another app store source with your phone.
- Home's now-playing border shows playback progress in the halo theme.
- Beam plays the Disc's music on Cast and AirPlay speakers and TVs on your Wi-Fi, from the
  Beam button on Now Playing, the Options page or an optional Quick Settings tile.
  Playback controls, volume keys and the volume dial control the receiver. If Beam
  cannot start, the reason stays on screen with guidance for trying again.
- AirPlay Receiving (V2.40, V2.57 and V2.73) lets an iPhone or Mac play to the Disc; pick it as a source.
- [Up Next](docs/TOUR.md#up-next) shows the player's queue and lets you jump to a displayed song,
  even when the queue has missing entries.
- [Lyrics and Song Info](docs/TOUR.md#song-info-and-lyrics) show words and available file details.
  Tap a timed line to seek during Local Playback.
- [Library and cover flow](docs/TOUR.md#library) offer several ways to browse indexed music.
  Artist, album artist and album sort tags set the order after a rescan, and featured artists
  ("feat.", "ft.") get their own Artists entry.
- [Playlists, favourites, and books](docs/TOUR.md#playlists) keep different listening collections close.
- [Themes and display choices](docs/TOUR.md#eight-themes) include eight built-in .disktheme layouts
  and a picker to preview and apply themes from the SD card.

### For tinkering

- [Display settings](docs/TOUR.md#settings-display) let you change theme and type size and
  choose Dark, Light or Auto appearance.
- [Quick Settings](docs/TOUR.md#quick-settings) lets you choose the controls in the pull-down drawer.
- [Device settings](docs/TOUR.md#settings-device) include Debug Mode for temporary SSH access.
- [Library settings](docs/TOUR.md#settings-library) include Tag Encoding
  (Auto by default / Western / Cyrillic); use Rescan Library after changing legacy tag or CUE-sheet decoding.
- [Screensaver](docs/TOUR.md#screensaver-and-screen-off) can show your own JPG, PNG, BMP or
  animated GIF from the CustomCover folder on the SD card, with optional time, date, battery,
  now-playing and weather overlays.
- [Network settings](docs/TOUR.md#settings-network) can rename the Disc and its Bluetooth name,
  and give paired devices nicknames. The Disc's network name needs a full flash of 1.2.2 or later.
- Settings > Device > Automatic Update Checks (off by default) can check and announce a release
  while Local Playback is confirmed paused. Downloading or installing still needs your tap.
- Swipe up from the bottom edge to go straight Home. A flick that starts on a list scrolls that list.
- [Updates and startup](docs/TOUR.md#updates-startup-and-power) explain signed updates and boot behavior.
- [Stock UI choices](docs/TOUR.md#safety-and-stock-ui) give you an interface fallback; [restore](docs/INSTALL.md#restore-stock-and-recover) removes the diskOS image.

## Before you install

**You need**

- a FiiO Snowsky Disc and a reliable USB cable
- about 20 uninterrupted minutes for flashing
- your music backed up, and a separate copy of the saved stock image

**Choose your firmware**

1. In the installer, choose the firmware version already on your Disc. You do not need to update to V2.73 to use diskOS 1.3.2.
2. Press **Get firmware**. The installer downloads FiiO's official files for that version and checks them.
3. To prepare offline, use a saved verified copy, or **Browse...** with the matching official ZIP.

**Good to know**

- On V2.73 you can also pass `--base 273` on the command line. If the installer asks for a recovery reference, give it FiiO's official V2.57 or V2.73 ZIP. See [Installing on V2.73](docs/INSTALL.md#installing-on-v273).
- Coming from 1.2.3? Some changes need a **full flash** with the complete 1.3.2 installer: see [Update, restore, recover](#update-restore-recover).
- The installer checks the firmware and the Disc before it writes. If it refuses a firmware archive, use a matching unmodified official ZIP. Read the on-screen message before you retry a failed flash.
- The Linux, macOS and Windows downloads include everything they need. Running from source needs Python 3.8 or newer.
- The root filesystem image is built on your computer. This project does not distribute FiiO's root filesystem.

See the [full requirements](docs/INSTALL.md#requirements).

## Install

Reinstalling starts the diskOS version included in this installer and clears
downloaded diskOS updates. Your settings and music are kept.

### macOS

Download the Apple Silicon release archive, extract it and open **diskOS Installer.app**.
No Python, Homebrew or extra libraries are needed. Follow the [macOS steps](docs/INSTALL.md#macos)
for first-run Gatekeeper approval, mask-ROM mode and flashing.

### Linux

Download `diskos-installer-linux-x86_64.tar.gz` from the release. It targets
Linux x86-64 with glibc 2.31 or newer (Debian 11 or Ubuntu 22.04 and newer).
The GUI needs X11 or XWayland. Device detection requires
[the system libusb-1.0 runtime](docs/INSTALL.md#linux).

```sh
tar -xzf diskos-installer-linux-x86_64.tar.gz
cd diskos-installer
chmod +x diskos-installer
sudo ./install-udev.sh
./diskos-installer
```

Run the udev setup once, then reconnect the Disc in mask-ROM mode.
The release tarball keeps the full guides and corresponding source under `source/`.

Under **Which firmware is on your Disc?**, select its version, then press **Get firmware**.
Wait for firmware verification to finish, then normally choose **Public**; **Dev** is under **Advanced**.
**Browse...** accepts a matching official ZIP you already have. See [Get firmware](docs/INSTALL.md#get-firmware)
and the [privacy disclosure](docs/PRIVACY.md#the-installer-this-repo).
Power off the Disc, hold **Volume Down**, and connect USB to enter flash (mask-ROM) mode;
the screen stays black. The Ready checklist shows items needing attention and flash-mode help;
USB access is checked before flashing. Select **Install diskOS...**, then tick
**I understand and will keep the USB cable connected until it finishes.** on the confirmation
screen and select **Begin flash (~20 min)**. Keep the computer awake and
wait for verification before power-cycling the Disc. The Public variant has no always-on root shell;
Debug Mode can enable temporary SSH on the Disc.

For the command line, the equivalent install is:

```sh
./diskos-installer install --firmware SNOWSKY_DISC_update_*.zip --variant public
```

On V2.73, `./diskos-installer install --base 273 --variant public` downloads FiiO's V2.73 update files instead.

Read the [installation guide](docs/INSTALL.md) for OS packages, USB permissions, source checkouts,
options for your own build, and error codes. Do not run the installer with `sudo`.

### Windows

Use **Windows 10/11 x64**:

1. Extract the complete **diskos-installer-windows-x86_64.zip** from the 1.3.2 release.
   Open **diskos-installer.exe**; keep `_internal`, **RECOVERY.txt**, and all files together.
   The program is not code-signed. Windows SmartScreen may show "Windows protected your PC"
   on first run; if it does, select **More info**, then **Run anyway**.
2. Read the firmware version on the Disc, then power it off. Hold **Volume Down** and
   connect USB; the screen stays black.
3. If the Ready checklist offers **Set up USB driver...**, select it, confirm WinUSB
   setup, and approve the administrator prompt. A ready WinUSB driver needs no setup.
   If Windows requests a restart, restart and check again.
4. Select the firmware version already on your Disc and press **Get firmware** (or **Browse...**
   for a matching ZIP). Once verified, choose **Public**, then **Install diskOS...**.
   Tick the acknowledgement and select **Begin flash (~20 min)**; keep the computer
   awake and cable connected until verification succeeds, then power-cycle the Disc.
   During flashing, Windows may show an empty console window for the flash tool.
   Leave it open; closing it interrupts the host flash tool, and the Disc may keep writing.

Terminal commands use `diskos-installer-cli.exe`. See the [Windows guide](docs/INSTALL.md#windows)
and [RECOVERY.txt](RECOVERY.txt) for errors and recovery.

## Update, restore, recover

On diskOS 1.3.1 and 1.3.0, and on 1.2.3 with stock firmware V2.57 or older, the signed 1.3.2 update is available over Wi-Fi.
Open Settings > Device, scroll to Updates, turn on Allow diskOS Updates, then tap Check on the Update diskOS row.
V2.73 Discs on 1.3.0 or 1.3.1 can use it too. Fresh installs and older versions use the installer.
Updates over Wi-Fi do not replace stock firmware, the boot script or the image's minimum update epoch.
The installer fixes in 1.3.1 (the flash chip status rule and F213, the Windows Get firmware fix and the macOS libusb fix) need the 1.3.1 installer or later; an update over Wi-Fi does not carry them.
The boot supervisor (#57), full data partition repair (#54), rollback rules and newer image minimum come with a full flash using the 1.3.0 installer or later.
A full flash starts the diskOS version that comes with the installer and clears diskOS updates that were
downloaded over Wi-Fi. Your apps, settings and music are kept. The network name hook, per-flash identity and boot-script update-retention
fix introduced in 1.2.2 also require a full flash with 1.2.2 or later;
see the [1.2.2 release notes](docs/RELEASE_NOTES_1.2.2.md).
The 1.3.2 release image includes the diskOS release key by default. Turn updates off
on the Disc, or untick **Allow diskOS updates over Wi-Fi** when flashing. See [upgrading](docs/INSTALL.md#upgrading-to-132).

To use the stock interface without reflashing, set **Settings > Device > Startup > Default UI > Stock**.
Holding **Volume Up** from power-on boots the other interface once: Stock when diskOS is the
default, or diskOS when Stock is the default. The verified install result explains how to change
a saved Stock default if the Disc opens the FiiO interface. See [boot and recovery help](docs/INSTALL.md#restore-stock-and-recover).
To remove the diskOS image, select
**Restore stock firmware...** in the installer, or run `restore-stock`. It uses the saved stock
image after validating it. If it is missing or unusable, the GUI offers the same version dropdown,
**Get firmware** and **Browse...** flow to rebuild stock firmware. The command line accepts
`restore-stock --firmware` for rebuilding from a local ZIP. A failed flash may need
mask-ROM reflashing. A qualifying unreadable-recovery refusal can offer a
[confirmed retry](docs/INSTALL.md#unreadable-recovery-pages). Read [restore and recovery](docs/INSTALL.md#restore-stock-and-recover)
before you need it.

### Any host: unknown or timed-out flash result

If flashing may have started and the result is unknown, **leave the Disc powered and
connected for at least 25 minutes after the error**. Keep the computer awake; do not retry
or disconnect during this wait. Follow [RECOVERY.txt](RECOVERY.txt), also included in the
Windows ZIP, for the full recovery steps, saved backup locations, and error codes.

## Current limitations

**On every firmware**

- USB audio output is not available in this release.
- Apps with sound cannot be opened. diskOS opens apps without sound, on every supported firmware version.
- Last.fm is still in beta.

**By stock firmware**

| Firmware | What to know |
| --- | --- |
| V2.73 | The power-key charging dialog, Bluetooth auto-next and NAS are not available. |
| V2.57 and V2.73 | Custom EQ edits the ten-band USER presets. Advanced parametric presets are view-only. |
| V2.28 to V2.73 | [Folders](docs/TOUR.md#browse-files) use the stock folder queue. If the listing cannot be verified, an indexed song can play by itself. |
| V2.09 | Playlists and books may fail to play. Browse Files plays indexed songs through the all-songs queue. |

**Playing files**

- A file can be in your library and still fail to play on the Disc.
- Some mono FLAC, MP3 and Opus files can play slowed down in the stock player.
- After one mono Opus file moves on to another, Now Playing may still show the old song.
- The stock player and connected headphones also affect some audio and Bluetooth choices.

**Beam**

- Cast plays MP3, AAC, Opus, Ogg Vorbis, and 16- or 24-bit FLAC and PCM WAV up to 96 kHz, in mono or stereo. Google Home Mini takes FLAC up to 48 kHz.
- AirPlay plays mono or stereo MP3, FLAC and PCM WAV at 8-384 kHz, and converts AAC, ALAC, Opus, Ogg Vorbis, WMA, APE and DSD.
- Unsupported files, CUE tracks and audiobooks cannot be beamed. See the [Beam guide](docs/TOUR.md#beam).

**Wi-Fi after starting**

- Wi-Fi can take about a minute to connect. On V2.57 it is quicker when Bluetooth is off.
- If no IP address appears, reconnect in Settings > Network > Wi-Fi.

More in the [tour's limits](docs/TOUR.md#limits) and the [privacy disclosure](docs/PRIVACY.md).
This project is not affiliated with or endorsed by FiiO, Snowsky, or Ingenic.

## How it works

diskOS replaces the stock interface while keeping the stock player and audio engine for local playback. Beam plays through the selected receiver.
The installer extracts your official FiiO firmware locally, saves a stock image for restore,
and adds diskOS to a new root filesystem image. It flashes that image over the Disc's mask-ROM
USB mode and verifies the written blocks. A boot hook starts the diskOS UI; the stock UI remains
available as a fallback. Images flashed with the updated boot supervisor can restart the player
independently, retry the verified flashed UI, or fall back to Stock after early UI failures.
See the [hardware notes](docs/HARDWARE.md) for the device layout.

## Documentation

Start with the [documentation index](docs/README.md) for installation, the screen-by-screen tour,
development notes, hardware research, privacy, and license information.

## Contributing

Bug reports, hardware findings, documentation fixes, and focused patches are welcome.
Read [CONTRIBUTING.md](CONTRIBUTING.md) before changing flashing or security-sensitive code.
Report vulnerabilities privately through [SECURITY.md](SECURITY.md).

## License and support

diskOS is free software under the GNU GPL v3.0 or later; see [LICENSE](LICENSE). This covers the
installer, scripts, documentation, the on-device UI in [ui/](ui/) and the website in [site/](site/).
Third-party components keep their own licences (see [NOTICE.md](NOTICE.md)). Releases up to 1.2.2
published the installer and tools under the MIT licence; see [NOTICE.md](NOTICE.md).
The website grant covers only rights held by diskOS contributors; third-party artwork and
trademarks remain with their respective owners.
Website fonts retain their own licences; see [licenses/README.md](licenses/README.md#website-fonts).
Third-party license details and corresponding source are listed in [NOTICE.md](NOTICE.md),
[SPL_SOURCE.md](SPL_SOURCE.md), and [licenses/](licenses/).

DiskOS is an open-source hobby project maintained by b0hemia, with community contributions.
Tips are optional, but they help keep testing, reverse-engineering, documentation, and release
work moving.

<p align="center">
  <a href="https://ko-fi.com/b0hemia">
    <img alt="Support diskOS on Ko-fi" src="https://img.shields.io/badge/Support%20diskOS%20on%20Ko--fi-FF5E5B?style=for-the-badge&logo=ko-fi&logoColor=white">
  </a>
</p>

> [!WARNING]
> Do not redistribute generated `diskos_*.bin` images. They contain FiiO's root filesystem.
> Build them locally from firmware you obtained from FiiO and share the installer instead.
