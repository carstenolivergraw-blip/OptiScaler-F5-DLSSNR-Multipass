//! Build the list of changes (the Plan) from a game folder and a staged package. Nothing on disk is changed here.
use crate::error::{Error, Result};
use crate::hashing::{hash_file, sha256_bytes};
use crate::manifest::{Entry, MANIFEST_NAME};
use crate::mapping::{check_proxy, map_entry, Mapped};
use crate::package::StagedPackage;
use crate::{ini, paths};
use serde::{Deserialize, Serialize};
use std::fs;
use std::path::{Path, PathBuf};

#[derive(Serialize, Deserialize, Clone, Debug)]
pub struct IniSetting {
    pub section: String,
    pub key: String,
    pub value: String,
}

/// A file the zip has that we will not install, and why (shown to the player).
#[derive(Serialize, Deserialize, Clone, Debug)]
pub struct Skipped {
    pub path: String,
    pub reason: String,
}

#[derive(Serialize, Deserialize, Clone, Debug)]
pub struct Plan {
    pub game_dir: PathBuf,
    /// File name of the game exe (the manifest sits beside it).
    pub exe: String,
    pub proxy_name: String,
    /// Release label for the manifest and the list, e.g. the zip's file name.
    pub release: String,
    /// In run order: all Backups, then all Adds, then all IniSets.
    pub entries: Vec<Entry>,
    /// Zip files that are not part of the game install (documentation, old scripts, ...).
    pub not_installed: Vec<Skipped>,
    /// Zip files that would have been installed but cannot be: they sit below a junction or link in the game folder.
    pub left_out: Vec<Skipped>,
}

impl Plan {
    /// `exe` is the full path of the game's exe; its folder is the game folder.
    pub fn build(
        exe: &Path,
        staged: &StagedPackage,
        proxy: &str,
        ini_settings: &[IniSetting],
        release: &str,
    ) -> Result<Plan> {
        let proxy = check_proxy(proxy)?;
        let exe_name = exe
            .file_name()
            .and_then(|n| n.to_str())
            .ok_or_else(|| Error::Plan("the game exe path has no file name".into()))?
            .to_string();
        if !exe_name.to_ascii_lowercase().ends_with(".exe") {
            return Err(Error::Plan("please pick the game's .exe file".into()));
        }
        let exe_meta = fs::metadata(exe).map_err(|e| Error::io("find the game exe", exe, e))?;
        if !exe_meta.is_file() {
            return Err(Error::Plan("the game exe is not a file".into()));
        }
        let game_dir = fs::canonicalize(exe.parent().ok_or_else(|| Error::Plan("exe has no folder".into()))?)
            .map_err(|e| Error::io("open the game folder", exe, e))?;
        let game_dir = strip_verbatim(game_dir);
        if game_dir.join(MANIFEST_NAME).exists() {
            return Err(Error::Plan(
                "OptiScaler-F5 is already set up in this folder. Remove it first, or use Update (coming later).".into(),
            ));
        }
        // Installing the proxy needs a name that is not the game's own exe.
        if proxy.eq_ignore_ascii_case(&exe_name) {
            return Err(Error::Plan("the proxy name is the same as the game exe".into()));
        }

        let mut dests: Vec<(String, String, String, u64)> = Vec::new(); // (dest, source, sha, size)
        let mut not_installed = Vec::new();
        let mut left_out = Vec::new();
        for f in &staged.files {
            match map_entry(&f.zip_path, proxy) {
                Mapped::Install(dest) => {
                    if let Some(link) = paths::reparse_ancestor(&game_dir, &dest) {
                        left_out.push(Skipped {
                            path: dest,
                            reason: format!("\"{}\" in the game folder is a junction or link; files are not written through it", link),
                        });
                    } else {
                        dests.push((dest, f.zip_path.clone(), f.sha256.clone(), f.size));
                    }
                }
                Mapped::Skip(reason) => not_installed.push(Skipped { path: f.zip_path.clone(), reason: reason.to_string() }),
            }
        }
        for name in &staged.skipped {
            if let Mapped::Skip(reason) = map_entry(name, proxy) {
                not_installed.push(Skipped { path: name.clone(), reason: reason.to_string() });
            }
        }
        dests.sort_by(|a, b| a.0.cmp(&b.0));

        let mut backups = Vec::new();
        let mut adds = Vec::new();
        for (dest, source, sha, size) in &dests {
            let target = paths::join(&game_dir, dest);
            match fs::symlink_metadata(&target) {
                Ok(m) if m.is_file() && !paths::is_reparse(&m) => {
                    let (sha_old, crc, _) = hash_file(&target)?;
                    let backup_path = format!("{}.f5bak_{}", dest, crc);
                    if paths::join(&game_dir, &backup_path).exists() {
                        return Err(Error::Plan(format!("{} already exists; move it away first", backup_path)));
                    }
                    backups.push(Entry::Backup { path: dest.clone(), backup_path, crc32: crc, sha256: sha_old });
                }
                Ok(_) => {
                    return Err(Error::Plan(format!(
                        "{} exists and is a folder or link, not a file; OptiScaler-F5 will not replace it",
                        dest
                    )))
                }
                Err(e) if e.kind() == std::io::ErrorKind::NotFound => {}
                Err(e) => return Err(Error::io("look at", &target, e)),
            }
            adds.push(Entry::Add { path: dest.clone(), sha256: sha.clone(), size: *size, source: source.clone() });
        }

        // Ini edits: computed on the staged bytes so the resulting hash is known before anything runs.
        let mut ini_entries = Vec::new();
        if !ini_settings.is_empty() {
            let ini_dest = "OptiScaler.ini";
            let Some((_, source, _, _)) = dests.iter().find(|d| d.0 == ini_dest) else {
                return Err(Error::Plan("ini settings were asked for but the package has no OptiScaler.ini to put them in".into()));
            };
            let mut bytes = fs::read(staged.path_of(source)).map_err(|e| Error::io("read staged ini", &staged.path_of(source), e))?;
            for s in ini_settings {
                let before = sha256_bytes(&bytes);
                bytes = ini::set_value(&bytes, &s.section, &s.key, &s.value)?;
                ini_entries.push(Entry::IniSet {
                    path: ini_dest.to_string(),
                    section: s.section.clone(),
                    key: s.key.clone(),
                    value: s.value.clone(),
                    before_sha256: before,
                    after_sha256: sha256_bytes(&bytes),
                });
            }
        }
        if !dests.iter().any(|d| d.0 == proxy) {
            return Err(Error::Plan("the release zip has no OptiScaler.dll".into()));
        }

        let mut entries = backups;
        entries.extend(adds);
        entries.extend(ini_entries);
        Ok(Plan {
            game_dir,
            exe: exe_name,
            proxy_name: proxy.to_string(),
            release: release.to_string(),
            entries,
            not_installed,
            left_out,
        })
    }
}

/// `canonicalize` on Windows returns `\\?\C:\...`; keep paths in the form the player knows.
pub fn strip_verbatim(p: PathBuf) -> PathBuf {
    let s = p.to_string_lossy();
    if let Some(rest) = s.strip_prefix(r"\\?\") {
        if !rest.starts_with("UNC\\") {
            return PathBuf::from(rest.to_string());
        }
    }
    p
}
