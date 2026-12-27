# Save My Saves (PS5)

**English** | [Português (Brasil)](README.pt-BR.md)

A native homebrew app for **jailbroken PS5** that replaces PS Plus Cloud Saves, offering **bidirectional cloud sync** for **PS5 (`PPSA#####`)** and **PS4 (`CUSA#####`)** game saves directly with **Google Drive** — no PC and no PSN required.

---

## Screenshots

![Main Save List](assets/screenshots/main-ui.png)

| Per-Game Sync & Restore | Google Drive Account Menu |
| :---: | :---: |
| ![Game Sync Actions](assets/screenshots/game-detail.png) | ![Google Drive Account Menu](assets/screenshots/drive-menu.png) |

---

## Features

- **100% Autonomous on PS5:** ZIP packaging, SHA-256 integrity verification, Google OAuth Device Flow, and HTTPS transfers (TLS 1.2/1.3 via `mbedTLS` with an embedded CA root bundle) run natively on the console.
- **Sony DNS-Block Friendly:** Communicates only with `oauth2.googleapis.com`, `www.googleapis.com`, `prosperopatches.com` / `orbispatches.com` (for game titles and cover art), and `raw.githubusercontent.com` / `api.github.com` / `github.com` / `objects.githubusercontent.com` (for optional self-updates).
- **Native 10-Foot TV UI:** Installed on the PS5 **Media** tab (`SMSV00001`), fully controllable with **DualSense** (`D-Pad` / `Stick`, `✕`, `○`, `L1`/`R1`), and optionally accessible from any mobile/desktop browser on your LAN (`http://<PS5_IP>:8089/` when `bind_loopback_only` is set to `false`).
- **Bilingual UI (`en-US` & `pt-BR`):** Switch languages directly from the top-bar flag button without restarting the daemon.
- **Built-in Self-Updater & Optional Auto-Update:** Check for new releases directly from the footer, verify mandatory `SHA-256` integrity on the staged binary before atomic swap, and reload live via the local ELF Loader (`127.0.0.1:9021`).
- **Safe, Mount-Aware Auto-Sync (Local → Cloud Only):**
  - **One-way protection:** Automatic sync **never** overwrites local saves. Cloud restores (`Cloud Only`, `Cloud Newer`, `Conflict`) always require explicit user confirmation.
  - **Boot Catch-Up (Payload Manager):** On daemon startup, scans all profiles against Google Drive and uploads pending saves (handles direct shutdowns, power loss, and kernel panics).
  - **App-Open Catch-Up:** Opening the app checks for pending local updates automatically.
  - **Post-Game-Close Sync:** Waits for the game to exit and stabilize (`auto_sync_delay_sec`, default `20s`) before uploading.
  - **Long-Session Periodic Sync:** Every `15 minutes` (`auto_sync_interval_sec`, default `900s`), if a save changed, is **not mounted** (`getfsstat()`), has a stable `mtime`, and is within `auto_sync_ingame_max_mb` (default `512 MB`), uploads safely in the background.
  - **Single-Pass Safe Packing:** Computes `SHA-256` while packing the ZIP, checks active mounts before/during/after, and verifies file `size`, `mtime`, `inode`, and file count — aborting if anything changes mid-read.
- **Resumable Uploads & High-Throughput Transfers:** Saves larger than `4 MB` use Google Drive's **`uploadType=resumable`** in `32 MB` slices (`Content-Range`) with automatic retry/resume on network drops, tuned TCP socket buffers (`SO_SNDBUF`/`SO_RCVBUF` up to `2 MB`, `TCP_NODELAY`, `30s` send timeout), `128 KB` I/O buffers, and live Auto-Sync progress (`%`, MB, and `MB/s`) in the status bar — keeping **1 single atomic `.zip` file** per game on Drive.
- **Fast Store-Only ZIP Packing:** Encrypted PS5/PS4 saves are packed with `MZ_NO_COMPRESSION` (Store mode) using buffered sequential read/write (`256 KB` / `512 KB`) while keeping full byte-by-byte SHA-256 integrity checks.
- **Atomic Restore & Local Safety Backups:** Every restore verifies `Content-Length`, creates a mandatory local backup (keeping the last 3 per game), extracts to a staging directory on the same filesystem, verifies the full `SHA-256` against `manifest.json`, preserves original `mtime`, and performs an atomic `rename()` with rollback on failure.

---

## Installation (Quick Start)

`Save-My-Saves.elf` is **self-installing** — on first run, it automatically creates the **Save My Saves** shortcut on the PS5 **Media** tab (`SMSV00001`).

### Option 1: Payload Manager (Recommended)
1. In **Payload Manager**, add this repository URL:
   ```text
   https://raw.githubusercontent.com/clarexfather/savemysaves-ps5/main/pldmgr/payloads_v2.json
   ```
2. Install **Save My Saves**, enable **Autoload** (so Auto-Sync runs on every boot), and launch it.
3. Open **Save My Saves** on the PS5 **Media** tab and scan the QR Code to link your Google Drive.

### Option 2: Direct ELF Loader
1. Download `Save-My-Saves.elf` from the [Releases](https://github.com/clarexfather/savemysaves-ps5/releases/latest) page.
2. Send `Save-My-Saves.elf` to your PS5 ELF Loader (port `9021`).
3. Open **Save My Saves** on the PS5 **Media** tab and link your Google Drive.

---

## Architecture

- **Native Daemon (`Save-My-Saves.elf`):** Built with `ps5-payload-sdk` (`-march=znver2`) + static `mbedTLS` (`-O3 -march=znver2`, `AES-NI`), serving the embedded WebUI on port `8089`, auto-installing the Media tile (`SMSV00001`), and running the background Auto-Sync watcher.
- **Media Tab Tile (`SMSV00001`):** Automatically registered on first launch via `sceAppInstUtilAppInstallAll`, launching `http://127.0.0.1:8089/` inside `SceNKWebProcess`.

### Google Drive Structure
```text
My Drive/
  savemysaves-ps5/
    <profile_username>/
      manifest.json
      <TITLE_ID>_PS5.zip
      <TITLE_ID>_PS4.zip
```

### Local PS5 Paths
- `/data/pldmgr/payloads/local/save-my-saves/Save-My-Saves.elf` — daemon binary (Payload Manager autoload)
- `/user/app/SMSV00001/sce_sys/{param.json, icon0.png}` — Media tab shortcut
- `/data/savemysave/config.json` — OAuth tokens and settings
- `/data/savemysave/backups/` — automatic pre-restore local `.zip` backups
- `/data/savemysave/cache/` — cached game titles and cover art

---

## Building from Source

### 1. Google OAuth Credentials
1. Create an OAuth 2.0 Client ID of type **TVs and Limited Input devices** in Google Cloud Console (with the **Google Drive API** enabled).
2. Copy `oauth.env.example` to `oauth.env` and fill in `SAVEMYSAVE_CLIENT_ID` and `SAVEMYSAVE_CLIENT_SECRET`.

### 2. Build via Docker
Build the reproducible toolchain image once (`ubuntu:24.04` + `ps5-payload-sdk v0.50` + `mbedTLS v3.6.2`):
```bash
docker build -t savemysave-dev:latest .
```

Compile `Save-My-Saves.elf` (bash / PowerShell; on Windows `cmd.exe`, replace `${PWD}` with `%cd%`):
```bash
docker run --rm -v "${PWD}:/work" savemysave-dev:latest make clean all
```

### 3. Deploy to PS5
With FTP (`:2121`) and ELF Loader (`:9021`) active on your PS5:
```bash
python deploy.py <PS5_IP>
```

---

## Configuration (`/data/savemysave/config.json`)

| Key | Default | Description |
| :--- | :---: | :--- |
| `language` | `"pt-BR"` | UI language (`"en-US"` or `"pt-BR"`). Can be toggled from the TV UI. |
| `auto_sync_enabled` | `true` | Enables background Auto-Sync (boot, app-open, game-close, and periodic). |
| `auto_sync_delay_sec` | `20` | Stability wait (in seconds) before uploading after a save stops changing. |
| `auto_sync_interval_sec` | `900` | Periodic in-game sync interval in seconds (default: 15 minutes). |
| `auto_sync_ingame_max_mb` | `512` | Max save size (MB) eligible for in-game periodic sync (`0` = unlimited). |
| `auto_backup_before_restore` | `true` | Creates a local backup `.zip` before overwriting a save on restore. |
| `auto_update_enabled` | `false` | Enables automatic background self-updates when a new verified release is published. |
| `bind_loopback_only` | `true` | Restricts the WebUI to `127.0.0.1` by default for security. Set to `false` to enable LAN access (`http://<PS5_IP>:8089/`). |
| `console_name` | *(auto)* | Identifier recorded in `manifest.json` for multi-console conflict detection (auto-detected from PS5 model + serial suffix). |

---

## Credits

Save My Saves would not be possible without the PS5 homebrew community and the open-source projects it builds upon:

- **[PS5 Payload SDK](https://github.com/ps5-payload-dev/sdk)** (by John Törnblom & contributors) — native PS5 payload toolchain and libraries.
- **[PS5 Payload Manager (`pldmgr`)](https://github.com/itsPLK/ps5-payload-manager)** (by `itsPLK`) — payload catalog (`payloads_v2.json`), autoload, and update ecosystem.
- **[PROSPEROPatches](https://prosperopatches.com/)** & **[ORBISPatches](https://orbispatches.com/)** — game title and cover art lookup.
- **Third-Party Libraries:** [Mbed TLS](https://github.com/Mbed-TLS/mbedtls), [cJSON](https://github.com/DaveGamble/cJSON), [miniz](https://github.com/richgel999/miniz), [qrcode-generator](https://github.com/kazuhikoarase/qrcode-generator), and [Mozilla Root CA Certificates](https://wiki.mozilla.org/CA/Included_Certificates).

See [THIRD_PARTY.md](THIRD_PARTY.md) for full attributions and license details.

---

## License

This project is licensed under the **GNU General Public License v3.0 (GPL-3.0)** — see the [LICENSE](LICENSE) file for details.

---

## Support the Project

Save My Saves is free and open-source. If it helped protect your saves and you'd like to support ongoing development:

- **Ko-fi (Card / PayPal):**

  [![ko-fi](https://ko-fi.com/img/githubbutton_sm.svg)](https://ko-fi.com/clarexfather)

  <img src="assets/kofi-qr.png" alt="Ko-fi QR Code" width="180" />

- **Pix (Brazil):** `clarexfather@gmail.com`
