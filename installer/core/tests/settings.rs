//! "Reset to preset" and "Configure" on fixture folders, and the rules against the shipped ini and the guides.
use f5setup_core::plan::{Choice, IniSetting};
use f5setup_core::settings::{self, Request};
use f5setup_core::snapshot::snapshot;
use f5setup_core::*;
use std::collections::HashMap;
use std::fs;
use std::io::Write;
use std::path::{Path, PathBuf};

const PLAYER_INI: &[u8] = b"[Menu]\r\nShortcutKey=0x24\r\nCompactTheme=space\r\n[Old]\r\nGone=1\r\n";

fn repo() -> PathBuf {
    Path::new(env!("CARGO_MANIFEST_DIR")).join("../..")
}
fn shipped_ini() -> Vec<u8> {
    fs::read(repo().join("OptiScaler.ini")).unwrap()
}

struct Fx {
    _tmp: tempfile::TempDir,
    game: PathBuf,
    app: AppDirs,
    manifest: PathBuf,
}

/// Install a small release with the shipped ini. `before` are files already in the game folder.
fn installed(before: &[(&str, &[u8])], proxy: &str, choices: &[(&str, Choice)]) -> Fx {
    let tmp = tempfile::tempdir().unwrap();
    let zip = tmp.path().join("release.zip");
    let mut z = zip::ZipWriter::new(fs::File::create(&zip).unwrap());
    for (n, d) in [("OptiScaler.dll", b"MZ-ours".to_vec()), ("OptiScaler.ini", shipped_ini()), ("OptiScaler/a.dll", b"a".to_vec())] {
        z.start_file(n, zip::write::SimpleFileOptions::default()).unwrap();
        z.write_all(&d).unwrap();
    }
    z.finish().unwrap();
    let game = tmp.path().join("game");
    fs::create_dir_all(&game).unwrap();
    fs::write(game.join("Game.exe"), b"exe").unwrap();
    for (n, d) in before {
        fs::write(game.join(n), d).unwrap();
    }
    let app = AppDirs::new(tmp.path().join("app"));
    let st = Package::open(&zip).unwrap().stage(&tmp.path().join("st"), |_| true).unwrap();
    let c: HashMap<String, Choice> = choices.iter().map(|(p, c)| (p.to_string(), *c)).collect();
    let plan = Plan::build_with(&game.join("Game.exe"), &st, proxy, &[], "v-test", &c).unwrap();
    apply(&plan, &st, &app, &Logger::null()).unwrap();
    let manifest = game.join(MANIFEST_NAME);
    Fx { _tmp: tmp, game, app, manifest }
}

fn preset(id: &str, keep: &[&str]) -> Request {
    Request::Preset { preset: id.into(), addons: vec![], keep: keep.iter().map(|s| s.to_string()).collect() }
}
fn run(fx: &Fx, req: &Request) -> Result<settings::Preview> {
    let p = settings::preview(&fx.manifest, &fx.app, None, req)?;
    settings::commit(&fx.manifest, &fx.app, None, req, &p.token, &Logger::null())
}
fn ini_of(fx: &Fx) -> Vec<u8> {
    fs::read(fx.game.join("OptiScaler.ini")).unwrap()
}
fn value(fx: &Fx, s: &str, k: &str) -> String {
    ini::get_value(&ini_of(fx), s, k).unwrap()
}
/// A copy of the ini in some backup stamp folder with exactly these bytes?
fn backed_up(fx: &Fx, want: &[u8]) -> bool {
    fs::read_dir(fx.game.join("OptiScaler-F5 Backup")).map_or(false, |rd| rd.flatten().any(|e| fs::read(e.path().join("OptiScaler.ini")).map_or(false, |d| d == want)))
}

// ---------- the rules ----------

#[test]
fn every_rule_key_is_in_the_shipped_ini() {
    let data = shipped_ini();
    let has = |s: &str, k: &str| assert!(ini::get_value(&data, s, k).is_some(), "[{}] {} is not in OptiScaler.ini", s, k);
    let r = rules::presets();
    for (s, k, _) in r.presets.iter().flat_map(|p| p.settings.iter()).chain(r.addons.iter().flat_map(|a| a.settings.iter())) {
        has(s, k);
    }
    // The four PostLutFile keys are read by OptiScaler but only written by its menu.
    for (s, k) in r.keep.iter().flat_map(|g| g.keys.iter()).filter(|(_, k)| !k.starts_with("PostLutFile")) {
        has(s, k);
    }
    for c in rules::configure().groups.iter().flat_map(|g| g.settings.iter()) {
        has(&c.section, &c.key);
        // the shipped value must be a choice, or the page could not show a fresh install
        let v = ini::get_value(&data, &c.section, &c.key).unwrap();
        assert!(c.choices.iter().any(|o| o.0 == v), "[{}] {} ships as {}", c.section, c.key, v);
    }
    for p in &r.presets {
        for n in p.proxy.iter().chain(p.avoid_proxy.iter()) {
            mapping::check_proxy(n).unwrap();
        }
        assert!(!p.proxy.iter().any(|n| p.avoid_proxy.contains(n)));
        assert!(p.avoid_proxy.is_empty() || !p.proxy.is_empty());
    }
}

#[test]
fn presets_match_their_guides() {
    let r = rules::presets();
    let docs = r.presets.iter().map(|p| (&p.doc, &p.settings)).chain(r.addons.iter().map(|a| (&a.doc, &a.settings)));
    let mut seen = 0;
    for (doc, settings) in docs {
        let Some(doc) = doc else { continue };
        let text = fs::read_to_string(repo().join(doc)).unwrap().replace("\r\n", "\n");
        let body = text.split("```ini\n").nth(1).expect("an ini block").split("```").next().unwrap();
        assert_eq!(&ini::entries(body.as_bytes()), settings, "{} and presets.json differ", doc);
        seen += 1;
    }
    assert_eq!(seen, 4);
    // This one is a line in the DirectX 11 guide, not a block.
    let dx11 = fs::read_to_string(repo().join("docs/SETUP-DX11.md")).unwrap();
    assert!(dx11.contains("`[Upscalers] Dx11Upscaler = dlss_12`"));
}

// ---------- reset to preset ----------

#[test]
fn each_preset_gives_the_release_ini_plus_its_keys() {
    for p in &rules::presets().presets {
        let fx = installed(&[], "version.dll", &[]);
        fs::write(fx.game.join("OptiScaler.ini"), PLAYER_INI).unwrap();
        run(&fx, &preset(&p.id, &[])).unwrap();
        let mut want = shipped_ini();
        for (s, k, v) in &p.settings {
            want = ini::set_value(&want, s, k, v).unwrap();
        }
        assert!(ini_of(&fx) == want, "{}", p.id);
        assert!(backed_up(&fx, PLAYER_INI), "{}", p.id);
    }
}

#[test]
fn a_reset_keeps_only_the_ticked_groups_and_lists_every_difference() {
    let fx = installed(&[], "version.dll", &[]);
    fs::write(fx.game.join("OptiScaler.ini"), PLAYER_INI).unwrap();
    let req = preset("vulkan", &["menu_key"]);
    let p = settings::preview(&fx.manifest, &fx.app, None, &req).unwrap();
    assert!(ini_of(&fx) == PLAYER_INI, "a preview changes nothing");
    assert!(p.backs_up_ini && !p.changes.iter().any(|c| c.key == "ShortcutKey"));
    let gone = p.changes.iter().find(|c| c.key == "Gone").unwrap();
    assert_eq!((gone.from.as_deref(), gone.to.as_deref()), (Some("1"), None));
    run(&fx, &req).unwrap();
    assert_eq!(value(&fx, "Menu", "ShortcutKey"), "0x24");
    assert_eq!(value(&fx, "Menu", "CompactTheme"), "auto");
    assert_eq!(value(&fx, "FrameGen", "FGOutput"), "xefg");
    assert!(settings::preview(&fx.manifest, &fx.app, None, &req).unwrap().changes.is_empty());
}

#[test]
fn an_untouched_ini_needs_no_backup_and_the_addon_goes_with_its_preset_only() {
    let fx = installed(&[], "dxgi.dll", &[]);
    let req = Request::Preset { preset: "d3d12".into(), addons: vec!["reshade".into()], keep: vec![] };
    let p = run(&fx, &req).unwrap();
    assert!(!p.backs_up_ini && !fx.game.join("OptiScaler-F5 Backup").exists());
    assert_eq!(p.changes.len(), 1);
    assert!(p.warnings.iter().any(|w| w.contains("ReShade64.dll")));
    let bad = Request::Preset { preset: "vulkan".into(), addons: vec!["reshade".into()], keep: vec![] };
    assert!(settings::preview(&fx.manifest, &fx.app, None, &bad).is_err());
    assert!(settings::preview(&fx.manifest, &fx.app, None, &preset("nope", &[])).is_err());
}

#[test]
fn dxvk_reset_renames_and_gives_dxvk_its_dxgi_back_then_remove_restores_everything() {
    let before: &[(&str, &[u8])] = &[("dxgi.dll", b"dxvk dxgi"), ("d3d11.dll", b"dxvk d3d11")];
    let clean = installed(before, "dxgi.dll", &[]);
    let fx = installed(before, "dxgi.dll", &[]);
    let p = run(&fx, &preset("dxvk", &[])).unwrap();
    assert_eq!((p.proxy_to.as_str(), p.proxy_restores, p.proxy_replaces), ("winmm.dll", true, false));
    assert!(p.warnings.is_empty(), "{:?}", p.warnings);
    assert_eq!(fs::read(fx.game.join("dxgi.dll")).unwrap(), b"dxvk dxgi");
    assert_eq!(fs::read(fx.game.join("winmm.dll")).unwrap(), b"MZ-ours");
    assert_eq!(registry::list(&fx.app).unwrap()[0].proxy_name, "winmm.dll");
    remove(&fx.manifest, &fx.app, &Logger::null(), &HashMap::new()).unwrap();
    // The reset ini counts as the player's and is kept beside; everything else is as before the install.
    fs::remove_file(fx.game.join("OptiScaler.ini.f5kept")).unwrap();
    remove(&clean.manifest, &clean.app, &Logger::null(), &HashMap::new()).unwrap();
    assert_eq!(snapshot(&fx.game).unwrap(), snapshot(&clean.game).unwrap());
}

#[test]
fn dxvk_without_its_files_is_warned_about() {
    let fx = installed(&[], "dxgi.dll", &[]);
    let p = settings::preview(&fx.manifest, &fx.app, None, &preset("dxvk", &[])).unwrap();
    assert_eq!(p.warnings.len(), 2, "{:?}", p.warnings); // our own dxgi.dll is not dxvk's
}

#[test]
fn a_reset_takes_a_free_name_and_configure_moves_a_taken_one_to_the_backup() {
    let fx = installed(&[("winmm.dll", b"other mod")], "dxgi.dll", &[]);
    assert_eq!(settings::preview(&fx.manifest, &fx.app, None, &preset("vulkan", &[])).unwrap().proxy_to, "version.dll");
    let p = run(&fx, &Request::Configure { values: vec![], proxy: "winmm.dll".into() }).unwrap();
    assert!(p.proxy_replaces && p.changes.is_empty());
    assert_eq!(fs::read(fx.game.join("winmm.dll")).unwrap(), b"MZ-ours");
    assert!(!fx.game.join("dxgi.dll").exists());
    remove(&fx.manifest, &fx.app, &Logger::null(), &HashMap::new()).unwrap();
    let mut names: Vec<String> = fs::read_dir(&fx.game).unwrap().flatten().map(|e| e.file_name().to_string_lossy().to_string()).collect();
    names.sort();
    assert_eq!(names, ["Game.exe", "winmm.dll"]);
    assert_eq!(fs::read(fx.game.join("winmm.dll")).unwrap(), b"other mod");
}

#[test]
fn a_dll_the_player_swapped_in_still_needs_a_decision_after_a_rename() {
    let fx = installed(&[], "dxgi.dll", &[]);
    fs::write(fx.game.join("dxgi.dll"), b"my own build").unwrap();
    run(&fx, &Request::Configure { values: vec![], proxy: "winmm.dll".into() }).unwrap();
    assert_eq!(fs::read(fx.game.join("winmm.dll")).unwrap(), b"my own build");
    assert_eq!(remove_preview(&fx.manifest).unwrap().needs_decision, ["winmm.dll"]);
}

#[test]
fn the_players_kept_ini_comes_back_at_remove() {
    let fx = installed(&[("OptiScaler.ini", PLAYER_INI)], "dxgi.dll", &[]); // Keep is the default
    run(&fx, &preset("d3d11", &["menu_key"])).unwrap();
    assert_eq!(value(&fx, "DlssNr", "NativeMotion"), "true");
    // a second change must not replace the recorded original
    run(&fx, &preset("d3d12", &[])).unwrap();
    remove(&fx.manifest, &fx.app, &Logger::null(), &HashMap::new()).unwrap();
    assert!(ini_of(&fx) == PLAYER_INI);
}

#[test]
fn a_kept_proxy_cannot_be_renamed() {
    let fx = installed(&[("dxgi.dll", b"other")], "dxgi.dll", &[("dxgi.dll", Choice::Keep)]);
    assert!(settings::preview(&fx.manifest, &fx.app, None, &preset("vulkan", &[])).is_err());
    assert_eq!(fs::read(fx.game.join("dxgi.dll")).unwrap(), b"other");
}

#[test]
fn without_stored_defaults_the_release_beside_is_used_with_a_warning() {
    let fx = installed(&[], "dxgi.dll", &[]);
    fs::remove_dir_all(fx.app.root.join("defaults")).unwrap();
    assert!(settings::preview(&fx.manifest, &fx.app, None, &preset("d3d12", &[])).is_err());
    let p = settings::preview(&fx.manifest, &fx.app, Some(&repo()), &preset("d3d12", &[])).unwrap();
    assert_eq!(p.warnings.len(), 1);
}

#[test]
fn a_file_changed_after_the_preview_is_refused() {
    let fx = installed(&[], "dxgi.dll", &[]);
    let req = preset("d3d11", &[]);
    let p = settings::preview(&fx.manifest, &fx.app, None, &req).unwrap();
    fs::write(fx.game.join("OptiScaler.ini"), PLAYER_INI).unwrap();
    assert!(settings::commit(&fx.manifest, &fx.app, None, &req, &p.token, &Logger::null()).is_err());
    assert!(ini_of(&fx) == PLAYER_INI);
}

#[cfg(windows)]
#[test]
fn a_locked_dll_leaves_the_folder_and_the_record_as_they_were() {
    use std::os::windows::fs::OpenOptionsExt;
    let fx = installed(&[("winmm.dll", b"other mod")], "dxgi.dll", &[]);
    let before = snapshot(&fx.game).unwrap();
    // readable, but not deletable: what a loaded dll looks like
    let lock = fs::OpenOptions::new().read(true).share_mode(1).open(fx.game.join("dxgi.dll")).unwrap();
    assert!(run(&fx, &Request::Configure { values: vec![], proxy: "winmm.dll".into() }).is_err());
    drop(lock);
    let m = Manifest::load(&fx.manifest).unwrap();
    assert!(m.proxy_name == "dxgi.dll" && m.pending.is_none() && m.other_proxy.is_none());
    for (p, h) in &before {
        if p != MANIFEST_NAME {
            assert_eq!(snapshot(&fx.game).unwrap().get(p), Some(h), "{}", p);
        }
    }
    remove(&fx.manifest, &fx.app, &Logger::null(), &HashMap::new()).unwrap();
    assert_eq!(fs::read(fx.game.join("winmm.dll")).unwrap(), b"other mod");
    assert!(!fx.game.join("OptiScaler-F5 Backup").exists());
}

// ---------- configure ----------

#[test]
fn configure_changes_only_the_chosen_values() {
    let fx = installed(&[], "dxgi.dll", &[]);
    let (proxy, mut vals) = settings::current_values(&fx.manifest).unwrap();
    let v = vals.iter_mut().find(|v| v.key == "LogToFile").unwrap();
    assert_eq!(v.value, "auto");
    v.value = "true".into();
    let p = run(&fx, &Request::Configure { values: vals, proxy }).unwrap();
    assert_eq!(p.changes.len(), 1);
    assert!(ini_of(&fx) == ini::set_value(&shipped_ini(), "Log", "LogToFile", "true").unwrap());
}

#[test]
fn configure_keeps_a_value_it_does_not_know_and_refuses_others() {
    let fx = installed(&[], "dxgi.dll", &[]);
    let own = ini::set_value(&shipped_ini(), "Menu", "ShortcutKey", "0x70").unwrap();
    fs::write(fx.game.join("OptiScaler.ini"), &own).unwrap();
    let key = |k: &str, v: &str| Request::Configure { values: vec![IniSetting { section: "Menu".into(), key: k.into(), value: v.into() }], proxy: "dxgi.dll".into() };
    assert!(run(&fx, &key("ShortcutKey", "0x70")).unwrap().changes.is_empty());
    assert!(run(&fx, &key("ShortcutKey", "0x99")).is_err());
    assert!(run(&fx, &key("FpsShortcutKey", "0x70")).is_err());
    assert!(ini_of(&fx) == own);
}
