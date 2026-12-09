//! Core tests on fixture folders. No Tauri, no game: temp folders and small crafted zips.
use f5setup_core::manifest::{Manifest, MANIFEST_NAME};
use f5setup_core::plan::IniSetting;
use f5setup_core::snapshot::snapshot;
use f5setup_core::*;
use std::collections::HashMap;
use std::fs;
use std::io::Write;
use std::path::{Path, PathBuf};

const INI: &[u8] = b"; OptiScaler\r\n[Upscalers]\r\nDx12Upscaler=auto\r\nDx11Upscaler=auto\r\n\r\n[Menu]\r\nShortcutKey=0x2D\r\n";

fn release_zip(path: &Path) {
    let f = fs::File::create(path).unwrap();
    let mut z = zip::ZipWriter::new(f);
    let o = zip::write::SimpleFileOptions::default();
    let files: Vec<(&str, Vec<u8>)> = vec![
        ("OptiScaler.dll", b"MZ-new-optiscaler".to_vec()),
        ("OptiScaler.ini", INI.to_vec()),
        ("OptiScaler/amd_fidelityfx_loader_dx12.dll", b"loader".to_vec()),
        ("OptiScaler/plugins/f5low.dll", b"f5low".to_vec()),
        ("OptiScaler/LUTs/identity.cube", b"lut".to_vec()),
        ("nvngx.dll_dlssnr.dll", b"fwd".to_vec()),
        ("README.md", b"readme".to_vec()),
        ("docs/guide.md", b"doc".to_vec()),
        ("setup_windows.bat", b"@echo off".to_vec()),
        ("!! EXTRACT ALL FILES TO GAME FOLDER !!", Vec::new()),
    ];
    z.add_directory("OptiScaler/nr_kernels/", o).unwrap();
    for (n, d) in files {
        z.start_file(n, o).unwrap();
        z.write_all(&d).unwrap();
    }
    z.finish().unwrap();
}

struct Fx {
    _tmp: tempfile::TempDir,
    zip: PathBuf,
    game: PathBuf,
    exe: PathBuf,
    app: AppDirs,
    staging: PathBuf,
}

fn fixture() -> Fx {
    let tmp = tempfile::tempdir().unwrap();
    let zip = tmp.path().join("release.zip");
    release_zip(&zip);
    let game = tmp.path().join("game");
    fs::create_dir_all(game.join("data")).unwrap();
    let exe = game.join("Game.exe");
    fs::write(&exe, b"exe").unwrap();
    fs::write(game.join("dxgi.dll"), b"old dxgi from another tool").unwrap();
    fs::write(game.join("OptiScaler.ini"), b"[Menu]\r\nShortcutKey=0x24\r\n").unwrap();
    fs::write(game.join("data").join("pak.bin"), b"pak").unwrap();
    let app = AppDirs::new(tmp.path().join("appdata"));
    let staging = tmp.path().join("staging");
    Fx { _tmp: tmp, zip, game, exe, app, staging }
}

fn stage(fx: &Fx, proxy: &str) -> StagedPackage {
    let _ = fs::remove_dir_all(&fx.staging);
    let pkg = Package::open(&fx.zip).unwrap();
    pkg.stage(&fx.staging, |n| matches!(mapping::map_entry(n, proxy), mapping::Mapped::Install(_))).unwrap()
}

fn settings() -> Vec<IniSetting> {
    vec![
        IniSetting { section: "Upscalers".into(), key: "Dx12Upscaler".into(), value: "xess".into() },
        IniSetting { section: "Menu".into(), key: "ShortcutKey".into(), value: "0x7B".into() },
    ]
}

fn mklink_junction(link: &Path, target: &Path) {
    let st = std::process::Command::new("cmd")
        .args(["/C", "mklink", "/J"])
        .arg(link.to_string_lossy().replace('/', "\\"))
        .arg(target.to_string_lossy().replace('/', "\\"))
        .output()
        .unwrap();
    assert!(st.status.success(), "mklink failed: {}", String::from_utf8_lossy(&st.stdout));
}

fn install(fx: &Fx, log: &Logger) -> (Plan, Manifest) {
    let st = stage(fx, "dxgi.dll");
    let plan = Plan::build(&fx.exe, &st, "dxgi.dll", &settings(), "test-release").unwrap();
    let m = apply(&plan, &st, &fx.app, log).unwrap();
    (plan, m)
}

// ---------- package ----------

#[test]
fn unsafe_zip_entries_are_rejected_before_extraction() {
    let tmp = tempfile::tempdir().unwrap();
    let cases: Vec<(&str, &str)> = vec![
        ("dotdot", "OptiScaler/../../evil.dll"),
        ("backslash dotdot", "..\\evil.dll"),
        ("absolute", "/windows/evil.dll"),
        ("absolute backslash", "\\windows\\evil.dll"),
        ("drive", "C:/evil.dll"),
        ("drive relative", "C:evil.dll"),
        ("unc", "//server/share/evil.dll"),
        ("unc backslash", "\\\\server\\share\\evil.dll"),
        ("stream", "OptiScaler/a.dll:hidden"),
        ("device", "OptiScaler/NUL.txt"),
        ("trailing dot", "OptiScaler/a.dll."),
    ];
    for (label, name) in cases {
        let p = tmp.path().join(format!("{}.zip", label.replace(' ', "_")));
        let mut z = zip::ZipWriter::new(fs::File::create(&p).unwrap());
        let o = zip::write::SimpleFileOptions::default();
        z.start_file("OptiScaler.dll", o).unwrap();
        z.write_all(b"x").unwrap();
        z.start_file(name, o).unwrap();
        z.write_all(b"x").unwrap();
        z.finish().unwrap();
        let err = Package::open(&p).unwrap_err();
        assert!(matches!(err, Error::UnsafeEntry { .. }), "{}: {:?}", label, err);
    }
}

#[test]
fn symlink_entry_and_duplicates_are_rejected() {
    let tmp = tempfile::tempdir().unwrap();
    let p = tmp.path().join("link.zip");
    let mut z = zip::ZipWriter::new(fs::File::create(&p).unwrap());
    let o = zip::write::SimpleFileOptions::default();
    z.add_symlink("OptiScaler/link.dll", "C:/Windows/System32/kernel32.dll", o).unwrap();
    z.finish().unwrap();
    assert!(matches!(Package::open(&p).unwrap_err(), Error::UnsafeEntry { .. }));

    let p = tmp.path().join("dup.zip");
    let mut z = zip::ZipWriter::new(fs::File::create(&p).unwrap());
    z.start_file("A.dll", o).unwrap();
    z.start_file("a.DLL", o).unwrap();
    z.finish().unwrap();
    assert!(matches!(Package::open(&p).unwrap_err(), Error::UnsafeEntry { .. }));
}

#[test]
fn staging_writes_only_what_is_asked_and_hashes_it() {
    let fx = fixture();
    let st = stage(&fx, "winmm.dll");
    let names: Vec<_> = st.files.iter().map(|f| f.zip_path.as_str()).collect();
    assert!(names.contains(&"OptiScaler.dll") && names.contains(&"nvngx.dll_dlssnr.dll"));
    assert!(!names.iter().any(|n| n.ends_with(".md") || n.ends_with(".bat") || n.starts_with("docs")));
    let f = st.find("OptiScaler.dll").unwrap();
    assert_eq!(f.sha256, hashing::sha256_file(&st.path_of("OptiScaler.dll")).unwrap());
}

// ---------- plan ----------

#[test]
fn plan_lists_backups_adds_and_ini_with_expected_hashes() {
    let fx = fixture();
    let st = stage(&fx, "dxgi.dll");
    let plan = Plan::build(&fx.exe, &st, "dxgi.dll", &settings(), "r").unwrap();
    let kinds: Vec<_> = plan.entries.iter().map(|e| match e { Entry::Backup { .. } => 'B', Entry::Add { .. } => 'A', Entry::IniSet { .. } => 'I' }).collect();
    assert_eq!(kinds.iter().collect::<String>(), "BBAAAAAAII"); // dxgi.dll + ini backed up, 6 adds, 2 ini keys
    // the proxy is the zip's OptiScaler.dll under the chosen name
    assert!(plan.entries.iter().any(|e| matches!(e, Entry::Add { path, source, .. } if path == "dxgi.dll" && source == "OptiScaler.dll")));
    // backup name = old name + CRC32 of the old file (8 upper-case hex)
    let crc = format!("{:08X}", crc32fast::hash(b"old dxgi from another tool"));
    assert!(plan.entries.iter().any(|e| matches!(e, Entry::Backup { backup_path, .. } if *backup_path == format!("dxgi.dll.f5bak_{}", crc))));
    // nothing changed on disk by planning
    assert_eq!(fs::read(fx.game.join("dxgi.dll")).unwrap(), b"old dxgi from another tool");
    assert!(!fx.game.join("OptiScaler").exists());
}

#[test]
fn plan_refuses_bad_proxy_name_and_second_install() {
    let fx = fixture();
    let st = stage(&fx, "dxgi.dll");
    assert!(Plan::build(&fx.exe, &st, "..\\evil.dll", &[], "r").is_err());
    assert!(Plan::build(&fx.exe, &st, "kernel32.dll", &[], "r").is_err());
    let log = Logger::null();
    let (_p, _m) = install(&fx, &log);
    let st = stage(&fx, "dxgi.dll");
    assert!(Plan::build(&fx.exe, &st, "dxgi.dll", &[], "r").is_err());
}

// ---------- round trip ----------

#[test]
fn install_then_remove_restores_every_hash() {
    let fx = fixture();
    let before = snapshot(&fx.game).unwrap();
    let log = Logger::to_app_dir(&fx.app);
    let (_plan, m) = install(&fx, &log);
    assert_eq!(m.status, "complete");

    // after install
    let g = &fx.game;
    assert_eq!(fs::read(g.join("dxgi.dll")).unwrap(), b"MZ-new-optiscaler");
    assert!(g.join("OptiScaler/plugins/f5low.dll").is_file());
    assert!(g.join("nvngx.dll_dlssnr.dll").is_file());
    assert!(!g.join("README.md").exists() && !g.join("docs").exists() && !g.join("setup_windows.bat").exists());
    let crc = format!("{:08X}", crc32fast::hash(b"old dxgi from another tool"));
    assert_eq!(fs::read(g.join(format!("dxgi.dll.f5bak_{}", crc))).unwrap(), b"old dxgi from another tool");
    // ini: CRLF kept, only the two values changed
    let ini = fs::read(g.join("OptiScaler.ini")).unwrap();
    assert_eq!(String::from_utf8_lossy(&ini), "; OptiScaler\r\n[Upscalers]\r\nDx12Upscaler=xess\r\nDx11Upscaler=auto\r\n\r\n[Menu]\r\nShortcutKey=0x7B\r\n");
    assert_eq!(ini.iter().filter(|&&c| c == b'\r').count(), ini.iter().filter(|&&c| c == b'\n').count());
    // manifest and registry
    let mp = g.join(MANIFEST_NAME);
    assert!(mp.is_file());
    assert_eq!(registry::list(&fx.app).unwrap().len(), 1);
    // every plan entry once in the log
    let text = fs::read_to_string(log.path().unwrap()).unwrap();
    for e in &m.entries {
        let tag = match e { Entry::Add { .. } => "ADD", Entry::Backup { .. } => "BACKUP", Entry::IniSet { .. } => "INI_SET" };
        let hits = text.lines().filter(|l| l.contains(&format!(" {} {} ", tag, e.path())) || l.ends_with(&format!(" {} {}", tag, e.path()))).count();
        let expect = m.entries.iter().filter(|x| x.path() == e.path() && std::mem::discriminant(*x) == std::mem::discriminant(e)).count();
        assert_eq!(hits, expect, "{} {}", tag, e.path());
    }

    // remove
    let prev = remove_preview(&mp).unwrap();
    assert!(prev.needs_decision.is_empty());
    let rep = remove(&mp, &fx.app, &log, &HashMap::new()).unwrap();
    assert!(rep.failed.is_empty(), "{:?}", rep);
    assert_eq!(snapshot(&fx.game).unwrap(), before);
    assert!(registry::list(&fx.app).unwrap().is_empty());
}

#[test]
fn clean_folder_round_trip_removes_created_folders() {
    let fx = fixture();
    fs::remove_file(fx.game.join("dxgi.dll")).unwrap();
    fs::remove_file(fx.game.join("OptiScaler.ini")).unwrap();
    let before = snapshot(&fx.game).unwrap();
    let log = Logger::null();
    let (_p, m) = install(&fx, &log);
    assert!(m.created_dirs.iter().any(|d| d == "OptiScaler/plugins"));
    remove(&fx.game.join(MANIFEST_NAME), &fx.app, &log, &HashMap::new()).unwrap();
    assert_eq!(snapshot(&fx.game).unwrap(), before);
}

// ---------- changed file on remove ----------

#[test]
fn changed_file_is_not_deleted_without_a_decision() {
    let fx = fixture();
    let log = Logger::null();
    install(&fx, &log);
    let mp = fx.game.join(MANIFEST_NAME);
    fs::write(fx.game.join("OptiScaler/plugins/f5low.dll"), b"someone else's build").unwrap();

    let prev = remove_preview(&mp).unwrap();
    assert_eq!(prev.needs_decision, vec!["OptiScaler/plugins/f5low.dll".to_string()]);

    let snap = snapshot(&fx.game).unwrap();
    let err = remove(&mp, &fx.app, &log, &HashMap::new()).unwrap_err();
    assert!(matches!(&err, Error::NeedsDecision(v) if v == &vec!["OptiScaler/plugins/f5low.dll".to_string()]));
    assert_eq!(snapshot(&fx.game).unwrap(), snap, "nothing may change before the player decides");

    // Keep: the file stays, everything else goes
    let mut d = HashMap::new();
    d.insert("OptiScaler/plugins/f5low.dll".to_string(), Decision::Keep);
    let rep = remove(&mp, &fx.app, &log, &d).unwrap();
    assert_eq!(rep.kept, vec!["OptiScaler/plugins/f5low.dll".to_string()]);
    assert_eq!(fs::read(fx.game.join("OptiScaler/plugins/f5low.dll")).unwrap(), b"someone else's build");
    assert!(!fx.game.join("OptiScaler/amd_fidelityfx_loader_dx12.dll").exists());
    assert!(fx.game.join("OptiScaler/plugins").is_dir(), "folder with a kept file stays");
    assert!(!mp.exists());
}

#[test]
fn changed_file_can_be_deleted_by_explicit_choice() {
    let fx = fixture();
    let before = snapshot(&fx.game).unwrap();
    let log = Logger::null();
    install(&fx, &log);
    let mp = fx.game.join(MANIFEST_NAME);
    fs::write(fx.game.join("dxgi.dll"), b"patched by user").unwrap();
    let mut d = HashMap::new();
    d.insert("dxgi.dll".to_string(), Decision::Delete);
    remove(&mp, &fx.app, &log, &d).unwrap();
    assert_eq!(snapshot(&fx.game).unwrap(), before);
}

#[test]
fn modified_ini_counts_as_changed() {
    let fx = fixture();
    let log = Logger::null();
    install(&fx, &log);
    // the player saves their own settings from the menu
    let p = fx.game.join("OptiScaler.ini");
    let mut b = fs::read(&p).unwrap();
    b.extend_from_slice(b"X=1\r\n");
    fs::write(&p, b).unwrap();
    let prev = remove_preview(&fx.game.join(MANIFEST_NAME)).unwrap();
    assert_eq!(prev.needs_decision, vec!["OptiScaler.ini".to_string()]);
}

// ---------- junctions ----------

#[test]
fn junction_in_game_folder_is_not_written_through_nor_followed() {
    let fx = fixture();
    let shared = fx.game.parent().unwrap().join("shared_luts");
    fs::create_dir_all(&shared).unwrap();
    fs::write(shared.join("mine.cube"), b"central lut").unwrap();
    fs::create_dir_all(fx.game.join("OptiScaler")).unwrap();
    mklink_junction(&fx.game.join("OptiScaler").join("LUTs"), &shared);
    let before = snapshot(&fx.game).unwrap();
    let shared_before = snapshot(&shared).unwrap();

    let log = Logger::null();
    let (plan, m) = install(&fx, &log);
    assert!(plan.left_out.iter().any(|s| s.path == "OptiScaler/LUTs/identity.cube"));
    assert!(!m.entries.iter().any(|e| e.path().starts_with("OptiScaler/LUTs")));
    assert_eq!(snapshot(&shared).unwrap(), shared_before, "files were written through the junction");

    remove(&fx.game.join(MANIFEST_NAME), &fx.app, &log, &HashMap::new()).unwrap();
    assert_eq!(snapshot(&fx.game).unwrap(), before);
    assert_eq!(snapshot(&shared).unwrap(), shared_before);
}

#[test]
fn junction_added_later_inside_our_folder_is_left_alone() {
    let fx = fixture();
    let log = Logger::null();
    let (_p, _m) = install(&fx, &log);
    let shared = fx.game.parent().unwrap().join("shared_other");
    fs::create_dir_all(&shared).unwrap();
    fs::write(shared.join("keep.me"), b"precious").unwrap();
    // our folder OptiScaler/plugins now has a junction the player made
    mklink_junction(&fx.game.join("OptiScaler/plugins/extra"), &shared);
    let shared_before = snapshot(&shared).unwrap();

    let rep = remove(&fx.game.join(MANIFEST_NAME), &fx.app, &log, &HashMap::new()).unwrap();
    assert!(rep.failed.is_empty());
    assert_eq!(snapshot(&shared).unwrap(), shared_before, "remove followed the junction");
    assert!(fx.game.join("OptiScaler/plugins/extra").exists(), "the junction itself must stay");
    assert!(rep.notes.iter().any(|n| n.contains("OptiScaler/plugins")));
    assert!(!fx.game.join("OptiScaler/plugins/f5low.dll").exists());
}

// ---------- rollback ----------

#[test]
fn failure_in_the_middle_rolls_everything_back() {
    let fx = fixture();
    let before = snapshot(&fx.game).unwrap();
    let st = stage(&fx, "dxgi.dll");
    let plan = Plan::build(&fx.exe, &st, "dxgi.dll", &settings(), "r").unwrap();
    let n = plan.entries.len();
    for fail_at in [1usize, 4, n - 1] {
        let log = Logger::null();
        let mut hook = |i: usize, _e: &Entry| -> Result<()> {
            if i == fail_at { Err(Error::Apply("injected failure".into())) } else { Ok(()) }
        };
        let err = apply::apply_with_hook(&plan, &st, &fx.app, &log, &mut hook).unwrap_err();
        assert!(err.to_string().contains("injected"));
        assert_eq!(snapshot(&fx.game).unwrap(), before, "fail_at={}", fail_at);
        assert!(registry::list(&fx.app).unwrap().is_empty());
    }
}

#[test]
fn real_failure_target_is_a_folder_rolls_back() {
    let fx = fixture();
    let before = snapshot(&fx.game).unwrap();
    let st = stage(&fx, "dxgi.dll");
    let plan = Plan::build(&fx.exe, &st, "dxgi.dll", &[], "r").unwrap();
    // After planning, something appears where one of our files goes.
    fs::create_dir_all(fx.game.join("nvngx.dll_dlssnr.dll")).unwrap();
    let mut b = before.clone();
    b.insert("nvngx.dll_dlssnr.dll".into(), "<dir>".into());
    assert!(apply(&plan, &st, &fx.app, &Logger::null()).is_err());
    assert_eq!(snapshot(&fx.game).unwrap(), b);
}

#[test]
fn file_changed_between_plan_and_apply_is_refused() {
    let fx = fixture();
    let st = stage(&fx, "dxgi.dll");
    let plan = Plan::build(&fx.exe, &st, "dxgi.dll", &[], "r").unwrap();
    fs::write(fx.game.join("dxgi.dll"), b"changed after the list was shown").unwrap();
    let snap = snapshot(&fx.game).unwrap();
    assert!(apply(&plan, &st, &fx.app, &Logger::null()).is_err());
    assert_eq!(snapshot(&fx.game).unwrap(), snap);
}

#[test]
fn manifest_is_untrusted() {
    let fx = fixture();
    let log = Logger::null();
    install(&fx, &log);
    let mp = fx.game.join(MANIFEST_NAME);
    let mut v: serde_json::Value = serde_json::from_slice(&fs::read(&mp).unwrap()).unwrap();
    v["entries"][2]["path"] = serde_json::Value::String("..\\..\\outside.txt".into());
    fs::write(&mp, serde_json::to_vec(&v).unwrap()).unwrap();
    assert!(matches!(remove_preview(&mp), Err(Error::BadPath { .. })));
}

#[test]
fn partial_manifest_from_a_crash_can_be_removed() {
    // Simulate a crash: run the first steps, then stop without rolling back (copy the half-done state).
    let fx = fixture();
    let before = snapshot(&fx.game).unwrap();
    let st = stage(&fx, "dxgi.dll");
    let plan = Plan::build(&fx.exe, &st, "dxgi.dll", &settings(), "r").unwrap();
    // A plan cut short after 4 steps and then "crashed": apply the short plan's steps, leave status applying.
    let mut short = plan.clone();
    short.entries.truncate(4);
    let mut m = apply(&short, &st, &fx.app, &Logger::null()).unwrap();
    m.status = "applying".into();
    let mp = fx.game.join(MANIFEST_NAME);
    m.save(&mp).unwrap();
    registry::remove(&fx.app, &mp.display().to_string()).unwrap();
    remove(&mp, &fx.app, &Logger::null(), &HashMap::new()).unwrap();
    assert_eq!(snapshot(&fx.game).unwrap(), before);
}
