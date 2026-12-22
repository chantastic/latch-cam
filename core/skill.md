---
name: latch
description: Record the screen, cameras and microphones on this Linux computer with the `latch` command (Latch Cam), and manage the takes it makes. Use when asked to record a screen, a demo, a talking head or a voiceover, to start or stop a recording, to list, rate, find or clean up takes, or to check why a recording failed.
---

# Recording with latch

`latch` records any number of screens, cameras, microphones and the computer's sound at once. Every source gets its own file in one take folder, and all of them start on the same instant with the same timecode, so they line up in an editor without syncing.

Every command takes `--json`. Exit status: 0 it worked, 1 it failed (the reason is on stderr), 3 it worked with something to report (dropped frames, a silent mic).

## The usual run

```sh
latch doctor                      # can this computer record? Fix what it reports first.
latch sources --json              # cameras, microphones and screens there are now
latch project new "Grid Course"   # or: latch project use NAME
latch scene set --camera "Brio" --mic "Volt" --display pick --system
latch record --seconds 30 --json  # or without --seconds, and stop it with SIGINT
latch takes --json
latch take rate 3 good --note "clean intro"
```

- A project remembers its scene (what to record and how), so `latch record` alone records the same things again. Options given to `record` change that one take only.
- Cameras and microphones are matched by any part of their name, ignoring case. A name that matches nothing, or two devices, is an error that lists the choices.
- `--display pick` records one screen or window; `--display 2` records two. **The desktop asks the person which one the first time**, in a window you cannot answer. Say so before you start, and expect the command to wait. After that the choice is remembered; `--repick` asks again.
- `--area 1920x1080+0+0` records part of the first screen, in that screen's pixels.
- `--audio-in "SCREEN=MIC"` chooses which audio is also put inside a movie. Every audio source is always written as its own WAV too.

## While recording

`latch record --status-json` prints one JSON line a second: elapsed time, frames written and dropped per file, audio levels, and problems as they appear. Stop it with SIGINT or SIGTERM and it finishes the files before exiting; `--bad` marks the take bad when it stops. Never kill it with SIGKILL. If that happens anyway, or the power goes, `latch recover` makes the files playable up to the last second or two.

Only one program can use a camera at a time: if the Latch Cam window is open and recording, `latch record` on the same camera fails. A long recording needs a long-running command; use the MCP server instead when you have it.

## Takes

A take is a folder: `takes/007 2026-01-31 14.05.09/` with `SCREEN.mov`, `TALKING HEAD.mov`, `MIC.wav`, `SYSTEM.wav` and `take.json` (start time, timecode, duration, files, problems, rating, note, markers). The folders are the truth: after moving or copying takes by hand, run `latch rescan`.

- `latch take show N --json` gives the folder and everything in `take.json`.
- `latch take trash N --yes` moves a take to the trash. Ask the person before trashing anything they did not ask you to trash.
- `latch search "some words"` searches transcripts. This version does not transcribe by itself: put a `transcript.txt` in a take folder and run `latch rescan`.
- `latch preview [NAME] --out frame.jpg` saves what a camera or screen sees now. Look at it before a long recording to check the framing.

## As an MCP server

`latch mcp` speaks MCP on stdin and stdout, with tools for all of the above (`list_sources`, `update_scene`, `start_recording`, `stop_recording`, `add_marker`, `get_status`, `get_preview_frame`, `list_takes`, `rate_take`, `search_transcripts`, `recover_takes`…). Recording through it survives between calls, which makes it the better way to record something long. Pass `max_seconds` to `start_recording` whenever nobody will be there to stop it.

## When it goes wrong

- "screen sharing was cancelled": the person closed the desktop's chooser, or no monitor is attached. Ask them to pick a screen.
- A microphone "was silent": it is muted or the wrong one. `latch sources` shows which is the default.
- Dropped frames: the disk or the encoder can't keep up. Lower `--screen-fps` or `--screen-long-edge`, or record fewer sources.
- Anything else: `latch doctor`.
