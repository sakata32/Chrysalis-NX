<p align="center">
  <img src="assets/chrysalis-logo.png" alt="Chrysalis Icon" width="150" />
</p>

<h1 align="center">Chrysalis-NX</h1>

<p align="center">
  <b>A modern, hardware-accelerated Nintendo Switch HOME menu replacement (QLaunch) &amp; standalone launcher built on deko3d.</b>
</p>

<p align="center">
  <i>Displayed on-console as <b>Chrysalis</b> · Official repository: <b>Chrysalis-NX</b></i><br/>
  <i>Visually inspired primarily by <b>Cocoon</b> (independent clean-room Switch implementation — zero shared code or assets), built with gratitude to <b>SwitchU</b>, <b>CardsNX / HomeNX</b>, <b>HeliumNX</b>, <b>Sphaira</b>, <b>uLaunch</b>, <b>Switube</b>, <b>SwitchCord</b> &amp; <b>Tico</b>.</i>
</p>

---

## Showcase

<p align="center">
  <img src="assets/screenshots/hero-shelf.jpg" alt="Chrysalis Hero + Shelf Home Menu" width="100%" />
</p>

<p align="center">
  <img src="assets/screenshots/playstation-top.jpg" alt="Chrysalis PlayStation Top Layout" width="100%" />
</p>

| Full Squircle Grid | Cinema Cover Flow |
| :---: | :---: |
| ![Chrysalis Full Squircle Grid](assets/screenshots/full-grid.jpg) | ![Chrysalis Cinema Cover Flow](assets/screenshots/cover-flow.jpg) |

| Console-Branded Folders | First-Time Setup Wizard |
| :---: | :---: |
| ![Chrysalis Console-Branded Folders](assets/screenshots/console-folders.jpg) | ![Chrysalis First-Time Setup Wizard](assets/screenshots/setup-wizard.jpg) |

| 5-Part Artwork Studio | Snapshots Media Gallery & Video Player |
| :---: | :---: |
| ![Chrysalis 5-Part Artwork Studio](assets/screenshots/artwork-studio.jpg) | ![Chrysalis Snapshots Gallery](assets/screenshots/snapshots.jpg) |

| Game Info & Per-Game Captures | RetroAchievements Progress |
| :---: | :---: |
| ![Chrysalis Game Info & Media](assets/screenshots/game-info.jpg) | ![Chrysalis RetroAchievements](assets/screenshots/achievements.jpg) |

---

## Features

### Home Layouts & Visuals
- **4 Live-Switchable Layouts (`X` anytime):** **Hero + Shelf** (1 or 2 rows), **Full Squircle Grid** (4–7 column live zoom), **Cinema Cover Flow** (2:3 box art), and **PlayStation Top**.
- **Themes & Icon Reordering:** **Light**, **Dark**, **Frosted Glass**, Auto Day/Night, custom SD Theme Packs, adaptive per-game accent glow, and drag/controller tile reordering.
- **36-Platform HD Logos & Custom Covers:** Switch between *Compact Emblems*, *Full-Color HD*, *Minimal White*, or *Classic Text* logos, pick **Folder Cover Icons** independently (2×2 live game peek or console logos), and toggle between **New Glossy** and **Classic Old** bottom dock icons.
- **Native 1080p Docked Mode:** Automatic live `1920×1080` docked rendering with `1.5×` crisp font rasterization (while keeping `720p` handheld with zero FPS impact, toggleable live in *Display & TV*).
- **Native Console Polish:** Official Switch firmware button glyphs, live Joy-Con/Pro controller color indicators, GameCard inserted/ejected badges, 3DS-style new-install gift wrap, OLED idle dimming, and tactile HD Rumble haptics.

### Setup, Dock & Audio
- **6-Step First-Time Setup Wizard:** Configure default profile, optional Discord QR login, HOME layout, visual theme, dock style, platform logos, folder covers, and library extras on first boot — re-runnable anytime from Settings.
- **Bottom Dock Button Editor:** Reorder any of the 8 bottom dock slots or redirect buttons to built-in actions or any installed Homebrew `.nro` app.
- **Clean-Room Audio & Custom Music:** 4 procedurally synthesized retro-inspired UI SFX packs, console folder chimes, and custom HOME background music (drop `.mp3`, `.ogg`, `.flac`, `.opus`, or `.wav` files in `sdmc:/switch/ChrysalisNX/music/`).

### Artwork, Retro ROMs & Media
- **Zero-Key Instant Art + SteamGridDB v2:** Automatic out-of-the-box heroes, logos, and box art with no API key required — plus optional SteamGridDB integration (auto-imports existing CardsNX / HeliumNX / SwitchU keys), a **5-Part Artwork Studio** (*Hero / Logo / Tile Cover / Box Art / Local SD*), and `Y` *Wrong Game? Search*.
- **Switch, Homebrew & Tico ROMs:** Auto-discovers Switch titles, `.nro` homebrew, and **Tico** retro ROMs (PS2, PSP, 3DS, DS, GBA, SNES, N64, PS1, GameCube/Wii & more) with Full-RAM launching, active playtime tracking, optional ROMs on HOME + *Last Played*, and **Change Console / Platform** (reassign any title across 36 consoles and auto-create its branded console folder).
- **Snapshots, Achievements & Stats:** Full-screen screenshot viewer, hardware-accelerated FFmpeg video player, read-only **TrophyNX** integration for Switch game trophies, per-game **RetroAchievements** for retro ROMs, and a 7-day **Activity Log** & **Most Played** breakdown.

### Music, Social & Power-User Tools
- **YouTube Music & Spotify Connect:** Built-in free **YouTube Music** background streaming (Speed Dial, queue, offline downloads) with a 1-tap switcher to **Spotify Connect Remote** *(playback controls require Spotify Premium)*.
- **Integrated Discord Client & PIN Privacy:** Optional Social Drawer (`L`) for DMs, servers, channels, and QR login, opt-in Rich Presence (disabled by default), an optional **Discord 4-Digit PIN Lock** (masks HOME notification previews & auto-relocks), and a PIN-protected **Locked Games Vault** folder to keep selected games private across HOME, Search, folders, and Pick for Me.
- **Quick Controls (`R`) & Game Actions (`-`):** Instant glass drawer for brightness, decoupled BGM/music volumes, Wi-Fi/BT Audio, live SoC temperature, 32-band FFT visualizer, and power options — plus per-game status tags (*Playing / Backlog / Beaten / 100% / Dropped*), favorites, and folder management.
- **Maintenance & Companion Tools:** **QR Phone-to-Switch LAN Companion** (paste API keys, upload art, browse captures), **Pick for Me** backlog roulette, **Sysmodules Manager**, **HB App Store `.nro` Updater**, **USB MTP**, **Config Backup & Restore**, and **1-tap GitHub OTA Updates**.

### QLaunch Safety & Native Applets
- **Brick-Safe QLaunch Replacement (`0100000000001000`):** Dedicated daemon with **3-strike boot-loop recovery**, Safe Mode (`recovery.flag`), and **Chrysalis Manager** for 1-tap enable/disable and automatic backup/restore of your previous HOME menu.
- **Smart Web Browser & Horizon Applets:** Launches **Chromium NX** directly in 39-bit Full-RAM mode with no forwarder needed (or BrowseNX / NetSurf / Built-in Applet), plus Nintendo eShop, Wi-Fi, Controller Grip/Order, Bluetooth pairing, Button Remapping, and Mii/Profile applets.

---

## Installation (Drop-in Release ZIP)

> **Requirements:** Nintendo Switch running **Atmosphère** (tested on HOS 16.0.0 – 23.x; Erista V1, Mariko V2, Lite, and OLED).

1. Download the latest `Chrysalis-NX-vX.Y.Z.zip` from [Releases](https://github.com/sakata32/Chrysalis-NX/releases).
2. Extract the archive to the **root of your microSD card** (`sdmc:/`), merging `atmosphere/` and `switch/`:
   ```text
   sdmc:/
   ├── atmosphere/contents/0100000000001000/exefs.nsp
   └── switch/
       ├── ChrysalisNX/
       │   ├── ChrysalisNX.nro              # Standalone NRO preview mode
       │   ├── assets/                      # Fonts, shaders, icon atlases, clean-room SFX
       │   ├── backups/chrysalis_exefs.nsp  # Backup copy for Chrysalis Manager
       │   ├── bin/                         # QLaunch menu, chainloader & 36/39-bit loaders
       │   ├── music/                       # Drop your own .mp3/.ogg/.flac/.wav BGM here
       │   ├── sounds/                      # Optional custom UI .wav overrides
       │   └── themes/                      # Optional custom SD Theme Packs
       └── ChrysalisManager/
           └── ChrysalisManager.nro         # Emergency & 1-tap HOME switcher
   ```
3. **Reboot your Switch** to boot straight into **Chrysalis**.

> **Switching from SwitchU, CardsNX, or uLaunch?**  
> Copy only the `switch/` folder first, launch **`ChrysalisManager.nro`**, and pick **Option 1 ("Enable Chrysalis as Default HOME Menu")** — it automatically backs up your previous custom QLaunch before activating Chrysalis.

### Safe Mode & Recovery
- **Automatic 3-Strike Protection:** If Chrysalis fails to reach `MenuReady` 3 boots in a row, the daemon automatically disables `0100000000001000/exefs.nsp` and returns to stock Horizon OS.
- **Manual Recovery Anytime:** Delete/rename `sdmc:/atmosphere/contents/0100000000001000/exefs.nsp` or run **`ChrysalisManager.nro`** from the Homebrew Menu.

---

## Optional Add-Ons

- **Custom Music & SFX:** Drop `.mp3`, `.ogg`, `.flac`, `.opus`, or `.wav` tracks in `sdmc:/switch/ChrysalisNX/music/` and optional UI overrides in `sdmc:/switch/ChrysalisNX/sounds/`.
- **Chromium NX:** Place [`chromium-nx.nro` + `chromium-full.ext4`](https://github.com/shodowlo/chromium-nx/releases) in `sdmc:/switch/chromium-nx/` to launch directly from the Web Browser dock button in 39-bit Full-RAM.
- **SteamGridDB & RetroAchievements:** Add your free API keys in **Settings → Chrysalis & Home** or paste them from your phone via the built-in **QR LAN Companion**.
- **Discord & YouTube Music:** Completely optional. Discord user-token clients / Rich Presence sit outside Discord's Terms of Service — Rich Presence is **off by default**.

---

## Building from Source

Chrysalis-NX builds standalone with **devkitA64 / devkitPro** (including compiling deko3d shaders via `uam` and generating loader NPDMs via `npdmtool`):

```bash
git clone --recursive https://github.com/sakata32/Chrysalis-NX.git
cd Chrysalis-NX

# Build all Switch binaries inside the devkitPro Switch container (Podman or Docker):
podman run --rm -v "$PWD":/work:Z -w /work ghcr.io/autorunhq/switch-dev:2026.10.05 ./build.sh

# Package drop-in SD card release ZIP (dist/Chrysalis-NX-vX.Y.Z.zip):
./scripts/package_release.sh 2.4.0
```

---

## Inspiration, Credits & License

Huge thanks to the Switch homebrew projects and designers that inspired and powered **Chrysalis-NX**:
- **Cocoon** — primary visual and aesthetic inspiration (Chrysalis-NX is an independent clean-room Switch QLaunch implementation with zero shared code or assets).
- **[HolyJoey / HeliumNX](https://github.com/HolyJoey/HeliumNX)** (**GPL-3.0**) — inspired SteamGridDB matching/framing, logo baking, Artwork Studio, QR LAN Companion, `R`-button Quick Control Center, Pick for Me, Sysmodules Manager, HB App Store updater, USB 3.0 toggle, backups, and OLED dimming.
- **[ad3333m / CardsNX](https://github.com/ad3333m/CardsNX)** (**CardsNX / HomeNX**, **GPL-3.0**) — inspired daemon & sleep/wake improvements, SteamGridDB scoring, adaptive accents, 32-band FFT visualizer, video player, and Discord/media integrations.
- **[PoloNX / SwitchU](https://github.com/PoloNX/SwitchU)** (**SwitchU / `libnxui`**, **GPL-3.0**) — deko3d UI framework, shaders, and QLaunch foundation.
- **[ITotalJustice / Sphaira](https://github.com/ITotalJustice/sphaira)** (**GPL-3.0**) — Switch homebrew NACP/NRO conventions and HB App Store patterns.
- **[Cyan (`cyanctl`)](https://github.com/cyanctl)** — lock screen, Discord sign-in, music player, and RAM stability work upstream in HomeNX/CardsNX.
- **[dl3g0](https://github.com/dl3g0/Switube)** (**Switube**) — YouTube Music streaming & PCM audio architecture.
- **Community projects** — **iiSU**, **Corando98** (**LemoNX**), **SwitchCord**, **Tico**, **[Atmosphère-NX](https://github.com/Atmosphere-NX)** (`libstratosphere`, `libhaze`), **[XorTroll](https://github.com/XorTroll/uLaunch)** (`uLoader`), and **[switchbrew](https://github.com/switchbrew)** (`libnx`, `nx-hbloader`).

Released under the **GNU General Public License v3.0** (`LICENSE`). See [`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md) and `licenses/` for full upstream attributions.

---

## Disclaimer

- **Not affiliated with Nintendo:** Chrysalis-NX is an independent open-source project and is not affiliated with, endorsed by, or supported by Nintendo. All trademarks belong to their respective owners.
- **No Warranty & CFW Risk:** Provided **"as is"** under GPL-3.0. Running custom firmware (Atmosphère) is done at your own risk; always back up your microSD card and saves.
- **No Piracy:** Chrysalis-NX does not include, host, download, or link to games, ROMs, firmware, cryptographic keys, or copyrighted material.
- **Third-Party Services:** Optional Discord and YouTube Music integrations interact with unofficial third-party endpoints and are used strictly at your own risk.
