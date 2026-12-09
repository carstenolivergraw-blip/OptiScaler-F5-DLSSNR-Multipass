//! Undo an install from its manifest. Only files listed in the manifest are deleted; junctions and links are never
//! followed or removed; a file somebody changed after we wrote it is never deleted without an explicit decision.
use crate::error::{Error, Result};
use crate::hashing::sha256_file;
use crate::log::{AppDirs, Logger};
use crate::manifest::{Entry, Manifest, MANIFEST_NAME};
use crate::{paths, registry};
use serde::{Deserialize, Serialize};
use std::collections::HashMap;
use std::fs;
use std::path::Path;

#[derive(Serialize, Deserialize, Clone, Copy, Debug, PartialEq, Eq)]
#[serde(rename_all = "snake_case")]
pub enum FileState {
    /// Still exactly what we wrote.
    Unchanged,
    /// Someone changed it after install: needs a decision.
    Modified,
    /// Already gone.
    Missing,
    /// Below a junction or link, or no longer a plain file: never touched.
    Blocked,
}

#[derive(Serialize, Deserialize, Clone, Debug)]
pub struct FileCheck {
    pub path: String,
    pub state: FileState,
    pub expected_sha256: String,
    pub actual_sha256: Option<String>,
}

#[derive(Serialize, Deserialize, Clone, Debug)]
pub struct BackupCheck {
    pub path: String,
    pub backup_path: String,
    pub present: bool,
}

#[derive(Serialize, Deserialize, Clone, Debug)]
pub struct RemovePreview {
    pub manifest_path: String,
    pub release: String,
    pub files: Vec<FileCheck>,
    pub backups: Vec<BackupCheck>,
    /// Paths of `Modified` files: remove asks for a decision on each.
    pub needs_decision: Vec<String>,
}

#[derive(Serialize, Deserialize, Clone, Copy, Debug, PartialEq, Eq)]
#[serde(rename_all = "snake_case")]
pub enum Decision {
    Keep,
    Delete,
}

#[derive(Serialize, Deserialize, Default, Debug)]
pub struct RemoveReport {
    pub deleted: Vec<String>,
    pub restored: Vec<String>,
    pub kept: Vec<String>,
    pub already_gone: Vec<String>,
    pub dirs_removed: Vec<String>,
    pub notes: Vec<String>,
    pub failed: Vec<String>,
}

fn check_files(game_dir: &Path, m: &Manifest) -> Result<Vec<FileCheck>> {
    let mut out = Vec::new();
    for (path, expected) in m.expected_hashes() {
        let full = paths::join(game_dir, &path);
        let blocked = paths::reparse_ancestor(game_dir, &path).is_some();
        let (state, actual) = if blocked {
            (FileState::Blocked, None)
        } else {
            match fs::symlink_metadata(&full) {
                Err(e) if e.kind() == std::io::ErrorKind::NotFound => (FileState::Missing, None),
                Err(e) => return Err(Error::io("look at", &full, e)),
                Ok(md) if paths::is_reparse(&md) || !md.is_file() => (FileState::Blocked, None),
                Ok(_) => {
                    let h = sha256_file(&full)?;
                    (if h == expected { FileState::Unchanged } else { FileState::Modified }, Some(h))
                }
            }
        };
        out.push(FileCheck { path, state, expected_sha256: expected, actual_sha256: actual });
    }
    Ok(out)
}

pub fn remove_preview(manifest_path: &Path) -> Result<RemovePreview> {
    let m = Manifest::load(manifest_path)?;
    let game_dir = Manifest::game_dir_of(manifest_path)?;
    let files = check_files(&game_dir, &m)?;
    let needs_decision = files.iter().filter(|f| f.state == FileState::Modified).map(|f| f.path.clone()).collect();
    let backups = m
        .entries
        .iter()
        .filter_map(|e| match e {
            Entry::Backup { path, backup_path, .. } => Some(BackupCheck {
                path: path.clone(),
                backup_path: backup_path.clone(),
                present: fs::symlink_metadata(paths::join(&game_dir, backup_path)).map(|m| m.is_file()).unwrap_or(false),
            }),
            _ => None,
        })
        .collect();
    Ok(RemovePreview { manifest_path: manifest_path.display().to_string(), release: m.release.clone(), files, backups, needs_decision })
}

/// Remove an install. Fails with `NeedsDecision` (before changing anything) if a file we wrote was changed
/// since and `decisions` has no entry for it.
pub fn remove(manifest_path: &Path, app: &AppDirs, log: &Logger, decisions: &HashMap<String, Decision>) -> Result<RemoveReport> {
    if manifest_path.file_name().and_then(|n| n.to_str()) != Some(MANIFEST_NAME) {
        return Err(Error::Plan("that is not an OptiScaler-F5 install file".into()));
    }
    let m = Manifest::load(manifest_path)?;
    let game_dir = Manifest::game_dir_of(manifest_path)?;
    log.line("REMOVE_START", &game_dir.display().to_string(), "");
    let rep = undo(&game_dir, &m, decisions, false, log)?;
    if rep.failed.is_empty() {
        fs::remove_file(manifest_path).map_err(|e| Error::io("delete manifest", manifest_path, e))?;
        registry::remove(app, &manifest_path.display().to_string())?;
        log.line("REMOVE_DONE", &game_dir.display().to_string(), &format!("deleted={} restored={} kept={}", rep.deleted.len(), rep.restored.len(), rep.kept.len()));
    } else {
        log.line("REMOVE_INCOMPLETE", &game_dir.display().to_string(), "manifest kept");
    }
    Ok(rep)
}

/// Shared by Remove and the rollback in apply. `force` treats Modified files as Delete (rollback only).
pub(crate) fn undo(game_dir: &Path, m: &Manifest, decisions: &HashMap<String, Decision>, force: bool, log: &Logger) -> Result<RemoveReport> {
    let files = check_files(game_dir, m)?;
    if !force {
        let missing: Vec<String> = files
            .iter()
            .filter(|f| f.state == FileState::Modified && !decisions.contains_key(&f.path))
            .map(|f| f.path.clone())
            .collect();
        if !missing.is_empty() {
            return Err(Error::NeedsDecision(missing));
        }
    }
    let mut rep = RemoveReport::default();
    let mut kept: Vec<&str> = Vec::new();
    for f in files.iter().rev() {
        let full = paths::join(game_dir, &f.path);
        match f.state {
            FileState::Missing => {
                rep.already_gone.push(f.path.clone());
                log.line("GONE", &f.path, "was already missing");
            }
            FileState::Blocked => {
                rep.kept.push(f.path.clone());
                kept.push(&f.path);
                rep.notes.push(format!("{} is behind a junction or link and was left alone", f.path));
                log.line("KEEP", &f.path, "blocked: junction or link");
            }
            FileState::Modified if !force && decisions.get(&f.path) == Some(&Decision::Keep) => {
                rep.kept.push(f.path.clone());
                kept.push(&f.path);
                rep.notes.push(format!("{} was changed after install and was kept", f.path));
                log.line("KEEP", &f.path, "changed since install, kept by choice");
            }
            FileState::Unchanged | FileState::Modified => {
                match fs::remove_file(&full) {
                    Ok(()) => {
                        rep.deleted.push(f.path.clone());
                        log.line("DELETE", &f.path, &format!("sha256={}", f.actual_sha256.clone().unwrap_or_default()));
                    }
                    Err(e) => {
                        rep.failed.push(f.path.clone());
                        rep.notes.push(format!("could not delete {}: {}", f.path, e));
                        log.line("FAILED", &f.path, &format!("delete: {}", e));
                    }
                }
            }
        }
    }
    // Backups back in place, last first.
    for e in m.entries.iter().rev() {
        if let Entry::Backup { path, backup_path, .. } = e {
            let from = paths::join(game_dir, backup_path);
            let to = paths::join(game_dir, path);
            if paths::reparse_ancestor(game_dir, path).is_some() || paths::reparse_ancestor(game_dir, backup_path).is_some() {
                rep.notes.push(format!("{} was not put back: its folder is a junction or link", path));
                continue;
            }
            if fs::symlink_metadata(&to).is_ok() {
                rep.notes.push(format!("{} could not be put back because {} is still there; the backup stays as {}", path, path, backup_path));
                log.line("KEEP", backup_path, "target still exists");
                continue;
            }
            match fs::symlink_metadata(&from) {
                Ok(md) if md.is_file() => match fs::rename(&from, &to) {
                    Ok(()) => {
                        rep.restored.push(path.clone());
                        log.line("RESTORE", path, &format!("<- {}", backup_path));
                    }
                    Err(er) => {
                        rep.failed.push(backup_path.clone());
                        rep.notes.push(format!("could not put back {}: {}", path, er));
                        log.line("FAILED", backup_path, &format!("restore: {}", er));
                    }
                },
                _ => {
                    rep.notes.push(format!("the backup {} is missing, so {} could not be put back", backup_path, path));
                    log.line("MISSING", backup_path, "backup not found");
                }
            }
        }
    }
    // Folders we created: only if empty and not a link. Never recursive.
    for d in m.created_dirs.iter().rev() {
        let full = paths::join(game_dir, d);
        match fs::symlink_metadata(&full) {
            Err(_) => {}
            Ok(md) if paths::is_reparse(&md) => {
                rep.notes.push(format!("folder {} is now a junction or link and was left alone", d));
            }
            Ok(md) if md.is_dir() => match fs::remove_dir(&full) {
                Ok(()) => {
                    rep.dirs_removed.push(d.clone());
                    log.line("RMDIR", d, "");
                }
                Err(_) => {
                    rep.notes.push(format!("folder {} was left because it still contains files that are not ours", d));
                    log.line("KEEP", d, "folder not empty");
                }
            },
            Ok(_) => {}
        }
    }
    Ok(rep)
}
