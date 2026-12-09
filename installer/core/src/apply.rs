//! Run a Plan. Steps run in order; the first failure rolls back everything done so far.
//!
//! Crash safety: the manifest is written before the first step with status "applying" and rewritten after every
//! finished step, so a crash (power loss, killed process) in the middle leaves a manifest that lists exactly what
//! was done, and Remove can undo it. It becomes "complete" only after the last step.
use crate::error::{Error, Result};
use crate::hashing::{hash_file, hex, sha256_bytes};
use crate::log::{now_iso, AppDirs, Logger};
use crate::manifest::{write_atomic, Entry, Manifest, MANIFEST_NAME};
use crate::package::StagedPackage;
use crate::plan::Plan;
use crate::registry::{self, InstallRecord};
use crate::remove;
use crate::{ini, paths};
use sha2::{Digest, Sha256};
use std::collections::HashMap;
use std::fs;
use std::io::{Read, Write};
use std::path::Path;

pub fn apply(plan: &Plan, staged: &StagedPackage, app: &AppDirs, log: &Logger) -> Result<Manifest> {
    apply_with_hook(plan, staged, app, log, &mut |_, _| Ok(()))
}

/// Like `apply`, with a hook called before each step (used by tests to inject a failure).
pub fn apply_with_hook(
    plan: &Plan,
    staged: &StagedPackage,
    app: &AppDirs,
    log: &Logger,
    hook: &mut dyn FnMut(usize, &Entry) -> Result<()>,
) -> Result<Manifest> {
    let game_dir = &plan.game_dir;
    let manifest_path = game_dir.join(MANIFEST_NAME);
    if manifest_path.exists() {
        return Err(Error::Apply("OptiScaler-F5 is already set up in this folder".into()));
    }
    for e in &plan.entries {
        e.check()?;
    }
    let mut m = Manifest {
        version: 1,
        status: "applying".into(),
        app_version: env!("CARGO_PKG_VERSION").into(),
        release: plan.release.clone(),
        installed_at: now_iso(),
        exe: plan.exe.clone(),
        proxy_name: plan.proxy_name.clone(),
        game_dir: game_dir.display().to_string(),
        created_dirs: Vec::new(),
        entries: Vec::new(),
    };
    log.line("INSTALL_START", &game_dir.display().to_string(), &format!("release={} proxy={}", plan.release, plan.proxy_name));
    m.save(&manifest_path)?;

    for (i, entry) in plan.entries.iter().enumerate() {
        let r = hook(i, entry).and_then(|_| run_entry(entry, game_dir, staged, &mut m, log));
        match r {
            Ok(()) => {
                m.entries.push(entry.clone());
                m.save(&manifest_path)?;
            }
            Err(e) => {
                log.line("INSTALL_FAILED", entry.path(), &e.to_string());
                // Undo what was done, then drop the manifest. If undoing fails the manifest stays so Remove can retry.
                let undo = remove::undo(game_dir, &m, &HashMap::new(), true, log);
                match undo {
                    Ok(rep) if rep.failed.is_empty() => {
                        let _ = fs::remove_file(&manifest_path);
                        log.line("ROLLBACK_DONE", &game_dir.display().to_string(), "");
                        return Err(e);
                    }
                    _ => {
                        log.line("ROLLBACK_INCOMPLETE", &game_dir.display().to_string(), "manifest kept");
                        return Err(Error::Apply(format!(
                            "{} Undoing the changes was not fully possible; use Remove for this game to finish.",
                            e
                        )));
                    }
                }
            }
        }
    }
    m.status = "complete".into();
    m.save(&manifest_path)?;
    registry::add(
        app,
        InstallRecord {
            exe_path: game_dir.join(&plan.exe).display().to_string(),
            game_dir: game_dir.display().to_string(),
            manifest_path: manifest_path.display().to_string(),
            release: plan.release.clone(),
            proxy_name: plan.proxy_name.clone(),
            installed_at: m.installed_at.clone(),
        },
    )?;
    log.line("INSTALL_DONE", &game_dir.display().to_string(), &format!("{} steps", m.entries.len()));
    Ok(m)
}

fn run_entry(entry: &Entry, game_dir: &Path, staged: &StagedPackage, m: &mut Manifest, log: &Logger) -> Result<()> {
    match entry {
        Entry::Backup { path, backup_path, sha256, crc32 } => {
            let from = paths::join(game_dir, path);
            let to = paths::join(game_dir, backup_path);
            if let Some(l) = paths::reparse_ancestor(game_dir, path) {
                return Err(Error::Apply(format!("{} is below a link ({})", path, l)));
            }
            let (now, _, _) = hash_file(&from)?;
            if &now != sha256 {
                return Err(Error::Apply(format!("{} changed since the change list was made; start again", path)));
            }
            if to.exists() {
                return Err(Error::Apply(format!("{} already exists", backup_path)));
            }
            fs::rename(&from, &to).map_err(|e| Error::io("rename to backup", &from, e))?;
            log.line("BACKUP", path, &format!("-> {} crc32={} sha256={}", backup_path, crc32, sha256));
        }
        Entry::Add { path, sha256, source, .. } => {
            let target = paths::join(game_dir, path);
            ensure_parents(game_dir, path, m)?;
            let src = staged.path_of(source);
            let mut inp = fs::File::open(&src).map_err(|e| Error::io("open staged file", &src, e))?;
            let mut out = fs::OpenOptions::new()
                .write(true)
                .create_new(true)
                .open(&target)
                .map_err(|e| Error::io("create", &target, e))?;
            let mut sha = Sha256::new();
            let mut buf = vec![0u8; 1 << 20];
            loop {
                let n = inp.read(&mut buf).map_err(|e| Error::io("read staged file", &src, e))?;
                if n == 0 {
                    break;
                }
                sha.update(&buf[..n]);
                out.write_all(&buf[..n]).map_err(|e| Error::io("write", &target, e))?;
            }
            drop(out);
            let got = hex(&sha.finalize());
            if &got != sha256 {
                let _ = fs::remove_file(&target);
                return Err(Error::Apply(format!("staged file for {} does not match its hash", path)));
            }
            log.line("ADD", path, &format!("sha256={}", sha256));
        }
        Entry::IniSet { path, section, key, value, before_sha256, after_sha256 } => {
            let target = paths::join(game_dir, path);
            let data = fs::read(&target).map_err(|e| Error::io("read ini", &target, e))?;
            if &sha256_bytes(&data) != before_sha256 {
                return Err(Error::Apply(format!("{} is not what the change list expected", path)));
            }
            let new = ini::set_value(&data, section, key, value)?;
            if &sha256_bytes(&new) != after_sha256 {
                return Err(Error::Apply(format!("ini edit of {} gave an unexpected result", path)));
            }
            write_atomic(&target, &new)?;
            log.line("INI_SET", path, &format!("[{}] {}={} sha256={}", section, key, value, after_sha256));
        }
    }
    Ok(())
}

/// Create missing folders on the way to `rel` one by one, recording each as ours.
fn ensure_parents(game_dir: &Path, rel: &str, m: &mut Manifest) -> Result<()> {
    let parts: Vec<&str> = rel.split('/').collect();
    let mut acc = String::new();
    let mut cur = game_dir.to_path_buf();
    for part in &parts[..parts.len() - 1] {
        if !acc.is_empty() {
            acc.push('/');
        }
        acc.push_str(part);
        cur.push(part);
        match fs::symlink_metadata(&cur) {
            Ok(md) if paths::is_reparse(&md) => {
                return Err(Error::Apply(format!("{} is a junction or link; refusing to write through it", acc)))
            }
            Ok(md) if md.is_dir() => {}
            Ok(_) => return Err(Error::Apply(format!("{} is a file, not a folder", acc))),
            Err(e) if e.kind() == std::io::ErrorKind::NotFound => {
                fs::create_dir(&cur).map_err(|e| Error::io("create folder", &cur, e))?;
                m.created_dirs.push(acc.clone());
            }
            Err(e) => return Err(Error::io("look at", &cur, e)),
        }
    }
    Ok(())
}
