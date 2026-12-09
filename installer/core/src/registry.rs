//! %LOCALAPPDATA%/OptiScaler-F5/installs.json: one record per game folder we installed into (or started to).
use crate::error::{Error, Result};
use crate::log::{now_iso, AppDirs};
use crate::manifest::write_atomic;
use serde::{Deserialize, Serialize};

#[derive(Serialize, Deserialize, Clone, Debug)]
pub struct InstallRecord {
    pub exe_path: String,
    pub game_dir: String,
    pub manifest_path: String,
    pub release: String,
    pub proxy_name: String,
    pub installed_at: String,
    /// "applying" for an unfinished install (still removable), "complete" otherwise.
    #[serde(default)]
    pub status: String,
}

#[derive(Serialize, Deserialize, Default)]
struct File {
    installs: Vec<InstallRecord>,
}

/// A broken installs.json is moved aside (installs.json.bad_<time>) and replaced by an empty list, so one bad
/// file can never block installing or removing.
fn load(dirs: &AppDirs) -> Result<File> {
    let p = dirs.installs_json();
    match std::fs::read(&p) {
        Ok(d) => match serde_json::from_slice(&d) {
            Ok(f) => Ok(f),
            Err(_) => {
                let stamp = now_iso().replace(':', "");
                let bad = p.with_file_name(format!("installs.json.bad_{}", stamp));
                let _ = std::fs::rename(&p, bad);
                Ok(File::default())
            }
        },
        Err(e) if e.kind() == std::io::ErrorKind::NotFound => Ok(File::default()),
        Err(e) => Err(Error::io("read", &p, e)),
    }
}

fn save(dirs: &AppDirs, f: &File) -> Result<()> {
    std::fs::create_dir_all(&dirs.root).map_err(|e| Error::io("create app folder", &dirs.root, e))?;
    write_atomic(&dirs.installs_json(), &serde_json::to_vec_pretty(f).map_err(|e| Error::Apply(e.to_string()))?)
}

pub fn list(dirs: &AppDirs) -> Result<Vec<InstallRecord>> {
    Ok(load(dirs)?.installs)
}

pub fn add(dirs: &AppDirs, rec: InstallRecord) -> Result<()> {
    let mut f = load(dirs)?;
    f.installs.retain(|r| !r.manifest_path.eq_ignore_ascii_case(&rec.manifest_path));
    f.installs.push(rec);
    save(dirs, &f)
}

pub fn remove(dirs: &AppDirs, manifest_path: &str) -> Result<()> {
    let mut f = load(dirs)?;
    f.installs.retain(|r| !r.manifest_path.eq_ignore_ascii_case(manifest_path));
    save(dirs, &f)
}
