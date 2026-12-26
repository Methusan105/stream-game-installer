# Stream Game Installer

Streams a game from release assets straight into a folder: no archive on disk, split
tar parts, per-file verification and repair, and update chains that apply themselves.

## Use it

Open **https://methusan105.github.io/stream-game-installer/** — pick a release, say where
it should go, and copy the one-liner it writes. That command runs on your machine:

- **Windows**: fetches `GameInstaller.exe` once and streams the parts into the folder.
- **Linux**: uses `stream_install` if it is installed, otherwise unpacks the package into
  a temporary folder and runs from there. The line hands the work to `sh`, so it pastes
  the same into bash, zsh, fish or plain sh.

Nothing installs from the browser itself — the page only builds the command, so there is
no daemon to run, no token, and nothing to keep in step.

## Parts

- `docs/index.html` — the page above (GitHub Pages, branch `main`, folder `/docs`).
- Windows: `GameInstaller.exe` (native window, console menu, `--pack`, `--install`),
  `GameInstaller.ps1` and its `GameInstaller.cmd` launcher from
  [stream-game-installer → mr](https://github.com/Methusan105/stream-game-installer/releases/tag/mr).
- Linux: `stream-game-installer` package from the same
  [mr release](https://github.com/Methusan105/stream-game-installer/releases/tag/mr) (Arch,
  `gtk4` + `curl`), with the same manifest format.

## Manifests

`game_installer.json` lists the parts, and every member with its path, size, byte offset
and which part holds it — which is what makes verify, one-file repair and resumable
streaming possible. `next` points at the following update, so a chain applies itself.
