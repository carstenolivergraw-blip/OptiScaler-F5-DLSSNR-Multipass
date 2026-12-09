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
  - `apply` runs it. The manifest `OptiScaler-F5.install.json` is created first (it doubles as a lock against a second
    instance) and each step is saved as `pending` before it runs (write-ahead), folders are recorded before they are
    created, files are written to `<name>.f5part` and renamed into place when complete. A crash anywhere leaves a
    manifest Remove can use. Any failure, including a manifest save failure, rolls back; the app's `installs.json`
    gets a record before the first step, and a registry problem never fails an install.
  - `remove` undoes it from the manifest: deletes only listed files whose hash still matches (a changed file needs an
    explicit keep / delete choice; a kept file whose backup must return is renamed `<name>.f5kept`; a changed
    OptiScaler.ini is always kept as `OptiScaler.ini.f5kept` and the earlier ini comes back), puts backups back,
    removes folders it created if empty, never follows or deletes junctions and links, refuses while the game runs.
    Manifests are not trusted: only paths the install mapping can produce are accepted.
  - `ini` edits OptiScaler.ini as bytes (CRLF kept, only the value text changes).
  - `registry` is `%LOCALAPPDATA%/OptiScaler-F5/installs.json`, `log` writes `%LOCALAPPDATA%/OptiScaler-F5/logs/<date>_<time>.log`
    (one file per app session, UTC times). Set `F5SETUP_DATA_DIR` to use another folder (tests and tools do).
- `src-tauri/` the Tauri shell: wires commands to the core.
- `src/` the web UI (plain TypeScript). It only calls the commands.
