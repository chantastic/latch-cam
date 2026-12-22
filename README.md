# Latch Cam

![Latch Cam recording a screen, a microphone and system audio](share/screenshot.png)

Record every screen, camera and microphone at once. Each goes to its own file, all of them start on the same instant with the same timecode, and they line up in DaVinci Resolve (or any editor) without syncing.

Latch Cam is a nod to [Snatch Cam](https://snatch.camera) by Wes Bos ([source](https://github.com/wesbos/snatch-cam), MIT), a macOS app, but for Linux. It is a rewrite in C++ with Qt 6 and GStreamer that keeps his ideas, file layout and command shape. It is unofficial and not affiliated with him. It is built and tested on Omarchy (Arch, Hyprland, PipeWire); other Wayland desktops with xdg-desktop-portal should work and are untested.

## What it does

- **One file per source.** `SCREEN.mov`, `TALKING HEAD.mov`, `MIC.wav`, `SYSTEM.wav`… in one folder per take.
- **One clock.** Every file starts at the same instant and carries the same start timecode (a `tmcd` track in movies, a BWF time reference in WAVs). Microphones run on their own crystals, so audio is measured against the recorder's clock and resampled to stay in step for hours.
- **Crash-safe.** Movies are written in two-second fragments and WAV headers are rewritten every second. After a crash or power cut, `latch recover` makes everything playable up to the last moment.
- **Projects and takes.** Rate takes good or bad, add notes and markers, search transcripts. The folders on disk are the truth; the database is an index that `latch rescan` rebuilds.
- **Hardware encoding.** HEVC or H.264 on NVIDIA (NVENC), Intel and AMD (VA-API), with software encoders as a fallback, or ProRes Proxy/LT.
- **Driveable.** A `latch` command with `--json` everywhere, and an MCP server so an agent can record for you.

## Install

Needs Qt 6 (base, declarative), GStreamer with the good, bad and ugly plugin sets plus `gst-plugin-pipewire` and `gst-libav`, PipeWire with `pipewire-pulse`, `xdg-desktop-portal` with a screen-sharing backend, and `ffmpeg`. On Arch:

```sh
sudo pacman -S --needed base-devel cmake qt6-base qt6-declarative qt6-svg gstreamer gst-plugins-base gst-plugins-good \
  gst-plugins-bad gst-plugins-ugly gst-libav gst-plugin-pipewire pipewire-pulse ffmpeg
bin/build
cmake --install build --prefix ~/.local
latch doctor
```

`latch doctor` says what is missing. Uninstall with `xargs rm < build/install_manifest.txt`.

## The app

`latch-cam` opens the window: sources on the left, live previews in the middle, takes on the right.

| Key | Does |
| --- | --- |
| Space | Start or stop recording |
| M | Add a marker while recording |
| Ctrl+B | Stop and mark the take bad |
| Ctrl+P | Switch or create a project |
| T | Show or hide takes |
| Up / Down | Select a take |
| Enter | Play the selected take |
| G / B | Rate the selected take good or bad |
| / | Search what you said |
| ? | Show shortcuts |
| Q | Quit |

To record from anywhere, bind a key in `~/.config/hypr/bindings.conf`; the commands talk to the window that is already open:

```
bindd = SUPER SHIFT, R, Latch Cam record, exec, latch-cam --toggle
bindd = SUPER SHIFT, M, Latch Cam marker, exec, latch-cam --marker
```

The first time you add a screen, your desktop asks which screen or window to share. The choice is remembered.

## The command

```sh
latch project new "Grid Course"
latch sources
latch scene set --display pick --camera "Brio" --mic "Volt" --system
latch record                 # Ctrl-C stops
latch takes
latch take rate 1 good --note "clean intro"
latch recover                # after a crash
```

`latch --help` lists everything. Exit status is 0 when it worked, 1 when it failed, 3 when it worked with something to report (dropped frames, a silent microphone).

## For agents

```sh
latch skill install          # a skill for Claude Code, into ~/.claude/skills
claude mcp add latch -- latch mcp
```

## Where things are

- Projects: `~/Videos/Latch Cam/<project>/takes/<NNN date time>/`; change with `latch config projects-folder PATH`.
- The index and settings: `~/.local/share/latch-cam/` (or `$LATCH_HOME`).
- A take's `take.json` holds its start time, timecode, files, problems, rating, note and markers.

## Not here yet

Compared with Snatch Cam on the Mac: transcription, titles and segments (search works on a `transcript.txt` you put in a take folder); screen activity and pointer logs; camera-card and Insta360 import; an in-app take player (Enter opens your video player); a tray icon; transparent window corners; `record --out`. Telemetry and auto-update are left out on purpose. The command and the MCP server run their own recorder, so they can't use a camera while the window has it open.

## Developing

`bin/test` builds and runs the tests with no display: the drift corrector against simulated sound cards, crash-safe WAVs, the library, scene options, the MCP server, and a whole take from generated sources checked with `ffprobe`. `--test-video` and `--test-audio` (on `scene set` and `record`) add those generated sources, for trying things without devices.

## License

MIT. Latch Cam builds on the design of Snatch Cam, © Wes Bos; see [LICENSE](LICENSE).
