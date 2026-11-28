# b2b-studio-linux (unofficial)

Build an unofficial **Linux package of B2B Studio** from the official Windows
installer, with the fixes needed to actually use it on Linux — most notably a
working **rekordbox USB drive picker**.

> **This repository contains no B2B Studio code.** It contains only a build
> script and small original patches (MIT, see `LICENSE`). The script downloads
> the official installer from b2bstudio.live and a matching Electron runtime,
> extracts them locally, applies the patches, and assembles the Linux package
> on your machine. B2B Studio is a product of its developers; this project is
> unofficial and not affiliated with them.

## Why

The official desktop app is an Electron shell around https://b2bstudio.live/,
shipped for Windows and macOS only. The shell itself is platform-neutral, so
it can run on the Linux Electron runtime — with three problems, all fixed here:

1. **Folder picking is broken** (the big one). In this Electron/Chromium
   build, `showDirectoryPicker()` on Linux resolves *every* dialog dismissal
   as `AbortError` — measured, not guessed — so "USB DRIVE" (and any folder
   grant) can never succeed: the site treats it as "user cancelled" and does
   nothing. The patch routes picking through Electron's native
   `dialog.showOpenDialog` and hands the site a `FileSystemDirectoryHandle`
   facade backed by main-process file reads (`patches/`).
2. **Push-to-talk hook**: the bundled `uiohook-napi` binary is a Windows DLL;
   the build swaps in the Linux prebuild that already ships inside the
   official package.
3. **File choosers under Wayland** get cancelled through the desktop portal;
   the launcher forces X11 (`--ozone-platform=x11`). It also ships an
   installer for the `b2bstudio://` URL scheme so the Google sign-in return
   button works.

## Requirements

- Linux x86_64
- `curl`, `unzip`, `7z` (p7zip), `python3`, `bash`

## Build & run

```bash
git clone https://github.com/SEKITEI810/b2b-studio-linux.git
cd b2b-studio-linux
./build.sh            # downloads ~350 MB total; or: ./build.sh /path/to/installer.exe
cd dist/B2B-Studio-linux
./install.sh          # once: registers the b2bstudio:// scheme (Google sign-in)
./b2b-studio
```

Verified against B2B Studio **2.7.2** / Electron **45.3.2** (the build script
reads the Electron version from the extracted app when available).

## USB fallback (`usb-path.txt`)

If the folder dialog still misbehaves on your system: quit the app, create
`usb-path.txt` next to `b2b-studio` containing one line with the USB mount
path, e.g. `/run/media/you/REKORDBOX U`, and start the app again — USB DRIVE
then opens that path directly, no dialog involved.

## Known limitations

- No native pro-audio engine on Linux (the official engine binary is
  Windows/macOS only); the booth runs on the WebAudio path.
- Stream/record helper features are not available on Linux.
- The app's built-in auto-updater may overwrite the repacked app when the
  official app updates; re-run `build.sh` after upstream releases.
- If upstream changes the shell's internals, the patches may need adjusting.

## Layout

- `build.sh` — the whole pipeline
- `patches/` — `main-patch.js` (IPC + injection), `preload-patch.js`
  (bridge), `pickpatch.js` (the in-page picker replacement)
- `tools/asar_extract.py` — minimal stdlib asar extractor
- `launcher/` — `b2b-studio` launcher and the scheme `install.sh`

## Legal

Patch code in this repository is MIT-licensed. B2B Studio itself is
proprietary software of its developers; this project distributes none of it —
you supply the official installer yourself, and the build happens locally.
