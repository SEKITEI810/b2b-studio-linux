# b2b-studio-linux (unofficial)

Build an unofficial **Linux package of B2B Studio** from the official Windows
installer, with the fixes needed to actually use it on Linux.

> **This repository contains no B2B Studio code.** It contains only a build
> script and small original patches (MIT, see `LICENSE`). The script downloads
> the official installer from b2bstudio.live and a matching Electron runtime,
> extracts them locally, applies the patches, and assembles the Linux package
> on your machine. B2B Studio is a product of its developers; this project is
> unofficial and not affiliated with them.

## Why

The official desktop app is an Electron shell around https://b2bstudio.live/,
shipped for Windows and macOS only. The shell itself is platform-neutral, so
it can run on the Linux Electron runtime — with a few problems, all fixed here:

1. **Folder picking** does not work in this Electron build on Linux; the
   patches in `patches/` route it through a native-dialog bridge instead.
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
- For the bundled audio engine (see below): `g++` and `make`. Recommended
  for real audio backends: `libpipewire-0.3-dev` and `libasound2-dev` —
  without them the engine still builds, with a null (silent) backend only.
  Optional: `libwebrtc-audio-processing-dev` enables WebRTC echo
  cancellation on the mic path (a built-in NLMS canceller is used
  otherwise).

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

## Audio engine

The official pro-audio engine (`b2b-engine`) ships for Windows/macOS only,
so this repo includes an original **protocol-compatible reimplementation**
in `engine/` (C++17; optional system libraries only). `build.sh` compiles it
and installs it as `resources/engine/b2b-engine` inside the package, where
the shell picks it up automatically — no shell changes needed.

It speaks the shell's full engine protocol: hello/clock sync, position
reports, deck playback from `alloc`/`patch` data (stdio or the bulk TCP
lane), jog/scratch with the deck worklet's platter physics, master-tempo /
key time-stretching, the mixer graph with gain automation, channel-strip
EQ/filter/fader laws, master isolator, beat FX and send FX (including a
plate reverb), limiters with gain-reduction reports, real post-mix tap
output, and mic capture with echo cancellation. It renders to a real
device through a **PipeWire** backend (preferred, low-quantum with
measured latency reporting and automatic recovery from device loss) or
**ALSA**, with a null backend as fallback. Which backends were compiled in
depends on the dev packages found at build time; `build.sh` prints them.
See `engine/README.md` for the exact implemented-vs-remaining split and
how it compares to the official engine.

## USB fallback (`usb-path.txt`)

If the folder dialog still misbehaves on your system: quit the app, create
`usb-path.txt` next to `b2b-studio` containing one line with the USB mount
path, e.g. `/run/media/you/REKORDBOX U`, and start the app again — USB DRIVE
then opens that path directly, no dialog involved.

## Known limitations

- The bundled compatible engine is not the official one. Remaining gaps
  (details in `engine/README.md`): per-model mixer voicing for the
  Xone/A9/M1 models beyond their trim laws, per-type BeatFx engines,
  pedal DSP, and AEC3-generation echo cancellation (it uses WebRTC APM
  or an NLMS canceller). If the engine is missing or fails to start, the
  booth falls back to the WebAudio path.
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
- `engine/` — the protocol-compatible audio engine (C++), built and
  bundled by `build.sh`; see `engine/README.md`

## Disclosure

This project was built with heavy AI assistance (Muse) — directed and
tested on real hardware by the maintainer.

## Legal

Patch code in this repository is MIT-licensed. B2B Studio itself is
proprietary software of its developers; this project distributes none of it —
you supply the official installer yourself, and the build happens locally.
