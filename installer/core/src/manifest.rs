//! What was done to a game folder. Written beside the exe as OptiScaler-F5.install.json.
use crate::error::{Error, Result};
use crate::paths;
use serde::{Deserialize, Serialize};
use std::collections::HashMap;
use std::path::{Path, PathBuf};

pub const MANIFEST_NAME: &str = "OptiScaler-F5.install.json";

/// One step of a plan, and (once done) one line of the manifest. Paths are relative to the game folder, `/` style.
#[derive(Serialize, Deserialize, Clone, Debug, PartialEq, Eq)]
#[serde(tag = "kind", rename_all = "snake_case")]
pub enum Entry {
    /// Put a file from the release zip in place. `source` is its path inside the zip.
    Add { path: String, sha256: String, size: u64, source: String },
    /// Rename an existing file out of the way. `sha256` / `crc32` are the file as found.
    Backup { path: String, backup_path: String, crc32: String, sha256: String },
    /// Set one ini value in a file we added. Hashes are of the whole file before and after.
    IniSet { path: String, section: String, key: String, value: String, before_sha256: String, after_sha256: String },
}

impl Entry {
    pub fn path(&self) -> &str {
        match self {
            Entry::Add { path, .. } | Entry::Backup { path, .. } | Entry::IniSet { path, .. } => path,
        }
    }
    /// Validate every path in the entry (manifests are not trusted either).
    pub fn check(&self) -> Result<()> {
        paths::check_rel(self.path())?;
        if let Entry::Backup { backup_path, .. } = self {
            paths::check_rel(backup_path)?;
        }
        Ok(())
    }
}

#[derive(Serialize, Deserialize, Clone, Debug)]
pub struct Manifest {
    pub version: u32,
    /// "applying" while the install runs (a crash leaves this, and Remove still works), then "complete".
    pub status: String,
    pub app_version: String,
    pub release: String,
    pub installed_at: String,
    pub exe: String,
    pub proxy_name: String,
    pub game_dir: String,
    /// Folders we created, in creation order (parents first).
    pub created_dirs: Vec<String>,
    /// Steps done so far, in order.
    pub entries: Vec<Entry>,
}

impl Manifest {
    pub fn load(path: &Path) -> Result<Manifest> {
        let data = std::fs::read(path).map_err(|e| Error::io("read manifest", path, e))?;
        let m: Manifest = serde_json::from_slice(&data)
            .map_err(|e| Error::Data { path: path.display().to_string(), reason: e.to_string() })?;
        if m.version != 1 {
            return Err(Error::Data { path: path.display().to_string(), reason: format!("unknown version {}", m.version) });
        }
        for e in &m.entries {
            e.check()?;
        }
        for d in &m.created_dirs {
            paths::check_rel(d)?;
        }
        paths::check_file_name(&m.exe)?;
        Ok(m)
    }

    pub fn save(&self, path: &Path) -> Result<()> {
        let json = serde_json::to_vec_pretty(self).map_err(|e| Error::Apply(e.to_string()))?;
        write_atomic(path, &json)
    }

    /// The hash each file we wrote should have now: the last Add / IniSet that touched it.
    pub fn expected_hashes(&self) -> Vec<(String, String)> {
        let mut order: Vec<String> = Vec::new();
        let mut map: HashMap<String, String> = HashMap::new();
        for e in &self.entries {
            match e {
                Entry::Add { path, sha256, .. } => {
                    if !map.contains_key(path) {
                        order.push(path.clone());
                    }
                    map.insert(path.clone(), sha256.clone());
                }
                Entry::IniSet { path, after_sha256, .. } => {
                    map.insert(path.clone(), after_sha256.clone());
                }
                Entry::Backup { .. } => {}
            }
        }
        order.into_iter().map(|p| { let h = map[&p].clone(); (p, h) }).collect()
    }

    pub fn game_dir_of(manifest_path: &Path) -> Result<PathBuf> {
        manifest_path
            .parent()
            .map(|p| p.to_path_buf())
            .ok_or_else(|| Error::Plan("manifest has no folder".into()))
    }
}

/// Write via a temp file in the same folder, then rename over the target.
pub fn write_atomic(path: &Path, data: &[u8]) -> Result<()> {
    let tmp = path.with_extension("tmp-f5setup");
    std::fs::write(&tmp, data).map_err(|e| Error::io("write", &tmp, e))?;
    std::fs::rename(&tmp, path).map_err(|e| Error::io("rename", path, e))
}
