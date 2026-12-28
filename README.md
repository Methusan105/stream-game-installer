# Stream Game Installer

Streams a game from release assets straight into a folder: no archive on disk, split
tar parts, per-file verification and repair, and update chains that apply themselves.

## Use it

Open **https://methusan105.github.io/stream-game-installer/** — pick a release, say where
it should go, and copy the one-liner it writes. That command runs on your machine:

- **Windows**: fetches the current `GameInstaller.exe` and streams the parts into the folder.
- **Linux**: fetches the current static `stream_install` binary and runs it. The line hands
  the work to `sh`, so it pastes the same into bash, zsh, fish or plain sh — and the static
  binary runs on any x86_64 distro.

Nothing installs from the browser itself — the page only builds the command, so there is
no daemon to run, no token, and nothing to keep in step.

## Parts

- `docs/index.html` — the page above (GitHub Pages, branch `main`, folder `/docs`).
- Windows: `GameInstaller.exe` (console, `--pack`, `--install`) from
  [stream-game-installer → mr](https://github.com/Methusan105/stream-game-installer/releases/tag/mr).
- Linux: static `stream_install` and `pack_game` binaries from the same release — CLI only,
  no shared libraries, any x86_64 distro, same manifest format.

## Manifests

`game_installer.json` lists the parts, and every member with its path, size, byte offset
and which part holds it — which is what makes verify, one-file repair and resumable
streaming possible. `next` points at the following update, so a chain applies itself.
