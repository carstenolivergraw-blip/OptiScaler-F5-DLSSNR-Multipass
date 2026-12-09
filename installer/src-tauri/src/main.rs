// OptiScaler-F5 Setup: the Tauri shell. All logic is in f5setup-core; this file only wires commands to it.
#![cfg_attr(not(debug_assertions), windows_subsystem = "windows")]

use f5setup_core::mapping::{self, Mapped};
use f5setup_core::registry::{self, InstallRecord};
use f5setup_core::*;
use serde::Serialize;
use std::collections::HashMap;
use std::path::{Path, PathBuf};
use std::sync::Mutex;

/// A plan the player is looking at, with the unpacked files it will use.
struct Pending {
    plan: Plan,
    staged: StagedPackage,
}

#[derive(Default)]
struct State(Mutex<Option<Pending>>);

fn dirs() -> std::result::Result<AppDirs, String> {
    AppDirs::from_env().map_err(|e| e.to_string())
}

fn clear_pending(state: &State) {
    if let Some(p) = state.0.lock().unwrap().take() {
        let _ = std::fs::remove_dir_all(&p.staged.root);
    }
}

#[derive(Serialize)]
struct ProxyInfo {
    names: Vec<&'static str>,
    default: &'static str,
}

#[tauri::command]
fn proxy_names() -> ProxyInfo {
    ProxyInfo { names: mapping::PROXY_NAMES.to_vec(), default: mapping::DEFAULT_PROXY }
}

/// Open the zip, unpack what is needed, build the change list. Nothing in the game folder changes.
#[tauri::command]
async fn prepare(state: tauri::State<'_, State>, zip_path: String, exe_path: String, proxy: String) -> std::result::Result<Plan, String> {
    clear_pending(&state);
    let app = dirs()?;
    let log = Logger::to_app_dir(&app);
    let r = tauri::async_runtime::spawn_blocking(move || -> Result<Pending> {
        let pkg = Package::open(Path::new(&zip_path))?;
        let proxy_name = mapping::check_proxy(&proxy)?.to_string();
        let stamp = std::time::SystemTime::now().duration_since(std::time::UNIX_EPOCH).map(|d| d.as_millis()).unwrap_or(0);
        let staging = app.staging().join(format!("s{}", stamp));
        let staged = pkg.stage(&staging, |n| matches!(mapping::map_entry(n, &proxy_name), Mapped::Install(_)))?;
        let release = Path::new(&zip_path).file_name().and_then(|n| n.to_str()).unwrap_or("release").to_string();
        let plan = match Plan::build(Path::new(&exe_path), &staged, &proxy_name, &[], &release) {
            Ok(p) => p,
            Err(e) => {
                let _ = std::fs::remove_dir_all(&staging);
                return Err(e);
            }
        };
        log.line("PLAN", &plan.game_dir.display().to_string(), &format!("{} steps, release={}", plan.entries.len(), release));
        Ok(Pending { plan, staged })
    })
    .await
    .map_err(|e| e.to_string())?
    .map_err(|e| e.to_string())?;
    let plan = r.plan.clone();
    *state.0.lock().unwrap() = Some(r);
    Ok(plan)
}

#[tauri::command]
async fn apply_prepared(state: tauri::State<'_, State>) -> std::result::Result<Manifest, String> {
    let pending = state.0.lock().unwrap().take().ok_or("There is no change list to apply. Start again.")?;
    let app = dirs()?;
    let log = Logger::to_app_dir(&app);
    let res = tauri::async_runtime::spawn_blocking(move || {
        let r = apply(&pending.plan, &pending.staged, &app, &log);
        let _ = std::fs::remove_dir_all(&pending.staged.root);
        r
    })
    .await
    .map_err(|e| e.to_string())?;
    res.map_err(|e| e.to_string())
}

#[tauri::command]
fn cancel_prepared(state: tauri::State<'_, State>) {
    clear_pending(&state);
}

#[tauri::command]
fn list_installs() -> std::result::Result<Vec<InstallRecord>, String> {
    registry::list(&dirs()?).map_err(|e| e.to_string())
}

#[tauri::command]
fn remove_check(manifest_path: String) -> std::result::Result<RemovePreview, String> {
    remove_preview(&PathBuf::from(manifest_path)).map_err(|e| e.to_string())
}

#[tauri::command]
async fn remove_install(manifest_path: String, decisions: HashMap<String, Decision>) -> std::result::Result<RemoveReport, String> {
    let app = dirs()?;
    let log = Logger::to_app_dir(&app);
    tauri::async_runtime::spawn_blocking(move || remove(&PathBuf::from(manifest_path), &app, &log, &decisions))
        .await
        .map_err(|e| e.to_string())?
        .map_err(|e| e.to_string())
}

/// Open today's log in the player's default viewer.
#[tauri::command]
fn open_log() -> std::result::Result<String, String> {
    let app = dirs()?;
    let log = Logger::to_app_dir(&app);
    let path = log.path().ok_or("no log")?.to_path_buf();
    if !path.exists() {
        log.line("LOG", &path.display().to_string(), "opened by the player");
    }
    std::process::Command::new("explorer.exe").arg(&path).spawn().map_err(|e| e.to_string())?;
    Ok(path.display().to_string())
}

fn main() {
    tauri::Builder::default()
        .plugin(tauri_plugin_dialog::init())
        .manage(State::default())
        .invoke_handler(tauri::generate_handler![
            proxy_names, prepare, apply_prepared, cancel_prepared, list_installs, remove_check, remove_install, open_log
        ])
        .run(tauri::generate_context!())
        .expect("OptiScaler-F5 Setup could not start");
}
