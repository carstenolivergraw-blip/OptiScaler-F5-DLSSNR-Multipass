# OptiScaler-F5 Setup

A small Windows app that puts an OptiScaler-F5 release zip into a game folder, shows every change first, and takes
it out again exactly. Tauri 2 (Rust core + WebView2 window), GPL-3.0 like the rest of the repository.

Story 1 (this folder): local release zip, change list, apply, remove, log. Scan, online download and channels come in
later stories.

## Build (one command)

Needs Rust (stable), Node 24 and the WebView2 runtime that ships with Windows 11.

```
cd installer
npm install
npm run tauri build
```

The exe is `target/release/optiscaler-f5-setup.exe` (set `CARGO_TARGET_DIR` to build somewhere else). It is a single
portable exe; no installer, no admin rights needed for folders you can write to.

## Test

```
cd installer
cargo test                     # core library: zip safety, plan, apply, remove, junctions, rollback, ini
cargo run --release -p f5setup-core --example e2e -- <release.zip> <fixture game.exe> <data dir>
```

`e2e` installs a real release zip into a fixture folder, removes it, and compares the hash of every file before and
after. Use a fixture folder, never a real game.

## How it is laid out

- `core/` crate `f5setup-core`: all logic, no UI.
  - `package` opens the zip, rejects unsafe entries (`..`, absolute, drive letter, UNC, links, duplicates) before
    anything is extracted, stages the needed files with their SHA-256.
  - `mapping` is the one table that says which zip file goes where (documented at the top of the file).
  - `plan` builds the ordered change list: `Backup` (existing file renamed to `<name>.f5bak_<CRC32>`), `Add`,
    `IniSet`; each entry carries the hash it expects.
  - `apply` runs it, writes `OptiScaler-F5.install.json` beside the exe after every step (a crash leaves a manifest
    Remove can use), rolls back on the first failure.
  - `remove` undoes it from the manifest: deletes only listed files whose hash still matches (a changed file needs an
    explicit keep / delete choice), puts backups back, removes folders it created if empty, never follows or deletes
    junctions and links.
  - `ini` edits OptiScaler.ini as bytes (CRLF kept, only the value text changes).
  - `registry` is `%LOCALAPPDATA%/OptiScaler-F5/installs.json`, `log` writes `%LOCALAPPDATA%/OptiScaler-F5/logs/<date>.log`
    (UTC times). Set `F5SETUP_DATA_DIR` to use another folder (tests and tools do).
- `src-tauri/` the Tauri shell: wires commands to the core.
- `src/` the web UI (plain TypeScript). It only calls the commands.
