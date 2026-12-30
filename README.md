<p align="center">
  <img src="src/launcher/icons/app-icon.png" width="124" alt="Kyty — Play Beyond">
</p>
<h1 align="center">KytyPS5</h1>
<p align="center">
  Experimental PlayStation 5 emulator · <strong>Gr33k's fork</strong><br>
  <a href="https://github.com/gr33k/KytyPS5/releases/download/v0.4.0/KytyPS5-0.4.0-Windows-x64.zip"><img src="https://img.shields.io/badge/Download_0.4.0-Windows_x64-1265d9?style=for-the-badge" alt="Download 0.4.0 for Windows x64"></a>
</p>
<p align="center">
  <a href="docs/releases/v0.4.0.md">Changelog</a> &nbsp; · &nbsp;
  <a href="docs/BUILDING.md">Build guide</a> &nbsp; · &nbsp;
  <a href="docs/emuhub.md">EmuHub</a> &nbsp; · &nbsp;
  <a href="docs/compatibility-history.md">Game reports</a>
</p>

![GreedFall selected in Cover Flow, with title artwork, trophy progress and launch controls](docs/cover-flow.png)

## From ZIP to first launch

1. [Download the Windows x64 ZIP](https://github.com/gr33k/KytyPS5/releases/tag/v0.4.0) and extract it into a new, writable folder. Keep all files together.
2. Open **`kyty_launcher.exe`** and choose **Library → Add Game Folder**. Select a folder containing your extracted games or `.zar` archives.
3. Press **Ctrl+3** for Cover Flow. Browse with **← →** or a controller, press **F11** for fullscreen, then **Enter** to play. Move the pointer to the top to bring back the navigation banner.

Use a current **Vulkan 1.3** driver. Cover Flow also requires OpenGL. For a portable profile, start `kyty_launcher.exe --local`. [Upgrading from an older build?](docs/releases/v0.4.0.md#upgrading)

## Network access · Off by default

Open **Global Settings → Network** to choose what can connect. The two switches are independent.

- **Launcher online features** fetch compatibility ratings from GitHub Pages at startup (except in `--local` mode). Opening Patches can fetch catalogs and selected files from GitHub Pages and GitHub Raw. GitHub sees your IP address and requested URLs. Title matching happens locally. Automatic updates are unavailable in this fork.
- **Game networking** lets games use DNS, connect over your LAN or the internet, and listen for connections. Check per-game settings for overrides. The CLI equivalent is `--network-connected`. PSN emulation runs locally.

The **EmuHub adapter** exchanges JSON through local process pipes. It needs no open port. Local games and saves work offline. Network drives still use your operating system's file sharing. The optional **Tracy profiler** opens a separate listener and broadcasts discovery messages when enabled. Leave it off for offline play.

## Inside the launcher

| | What you can do |
| :--- | :--- |
| **Cover Flow** | Browse 3D covers with reflections, animated backdrops and title audio. Start on the last game played or the first in the list. |
| **Library** | Switch between List, Grid and Cover Flow. Search by title or serial. SQLite caches artwork, metadata, sizes and play history. |
| **Game Details** | Check trophies, compatibility, playtime and firmware. Edit per-game settings, patches and controller mappings. |
| **Smart Launch** | Check game files and GPU support before launch. Find the log and relevant shader IDs if a game fails. |
| **Save Manager** | Browse primary and guest saves. Restore a verified backup or let Kyty back up existing saves before play. |
| **Install PKG** | Stage supported plaintext packages separately from existing installs. Includes FIH/NAPS extraction. |
| **EmuHub** | Launch by title or path, stream session events and run [automated boot tests](docs/emuhub.md) through `kyty_hub.exe`. |

<details>
<summary><strong>Keyboard shortcuts</strong></summary>

| Keys | Action |
| --- | --- |
| `Ctrl+1` · `Ctrl+2` · `Ctrl+3` | List · Grid · Cover Flow |
| `←` · `→` · `Home` · `End` | Previous · Next · First · Last cover |
| `Enter` | Run selected game |
| `Ctrl+I` | Game Details |
| `Ctrl+J` | Recently Played |
| `F11` · `Esc` | Toggle fullscreen Cover Flow · Exit fullscreen |

Recently Played reopens a game normally. It does not restore a running session.
</details>

## Compatibility

**Booting is only the first test.** Games can still crash, hang or render incorrectly. See [what we tested in 0.4.0](docs/notes/smart-launch-validation.md) and the [upstream compatibility list](https://kytyps5.github.io/compatibility).

[Report a problem](https://github.com/gr33k/KytyPS5/issues) with the build label, title ID, game version, GPU, driver and steps to reproduce. Remove personal paths from logs before sharing.

---

Built on [KytyPS5](https://github.com/KytyPS5/KytyPS5) and [InoriRus/Kyty](https://github.com/InoriRus/Kyty), with contributions and references from KytyPlus, KytyPS5-Erlou and [shadPS4](https://github.com/shadps4-emu/shadPS4).

[GPL-2.0-only](LICENSE) · [Original MIT notice](LICENSES/Kyty-MIT.txt) · [Standalone NAPS utility: GPL-3.0-or-later](tools/naps/NOTICE.md)

Unaffiliated with Sony Interactive Entertainment or PlayStation. No games, keys or firmware are included. Use only content you have the right to use.
