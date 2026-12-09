//! Open a release zip, refuse unsafe entries before extracting anything, stage the files we need.
use crate::error::{Error, Result};
use crate::hashing::hex;
use crate::paths;
use sha2::{Digest, Sha256};
use std::collections::HashSet;
use std::fs;
use std::io::{Read, Write};
use std::path::{Path, PathBuf};

/// Upper bound for one zip's unpacked size; a real release is about 0.4 GB.
const MAX_TOTAL: u64 = 6 << 30;

#[derive(Debug, Clone)]
pub struct PackageEntry {
    /// Normalised name (`/` separators, no trailing slash).
    pub name: String,
    pub size: u64,
    pub is_dir: bool,
    index: usize,
}

#[derive(Debug)]
pub struct Package {
    pub zip_path: PathBuf,
    pub entries: Vec<PackageEntry>,
}

#[derive(Debug, Clone)]
pub struct StagedFile {
    pub zip_path: String,
    pub sha256: String,
    pub size: u64,
}

#[derive(Debug)]
pub struct StagedPackage {
    pub root: PathBuf,
    pub files: Vec<StagedFile>,
    /// Zip files that were not extracted because the caller did not want them.
    pub skipped: Vec<String>,
}

impl StagedPackage {
    pub fn path_of(&self, zip_path: &str) -> PathBuf {
        paths::join(&self.root, zip_path)
    }
    pub fn find(&self, zip_path: &str) -> Option<&StagedFile> {
        self.files.iter().find(|f| f.zip_path == zip_path)
    }
}

fn unsafe_entry(name: &str, reason: &str) -> Error {
    Error::UnsafeEntry { name: name.to_string(), reason: reason.to_string() }
}

impl Package {
    /// Read the zip's directory and check every entry. Any unsafe entry rejects the whole zip.
    pub fn open(zip_path: &Path) -> Result<Package> {
        let f = fs::File::open(zip_path).map_err(|e| Error::io("open release zip", zip_path, e))?;
        let mut zip = zip::ZipArchive::new(f).map_err(|e| Error::Zip(e.to_string()))?;
        let mut entries = Vec::new();
        let mut seen = HashSet::new();
        let mut total = 0u64;
        for i in 0..zip.len() {
            let file = zip.by_index_raw(i).map_err(|e| Error::Zip(e.to_string()))?;
            let raw = file.name().to_string();
            let is_dir = file.is_dir() || raw.ends_with('/') || raw.ends_with('\\');
            if file.is_symlink() {
                return Err(unsafe_entry(&raw, "link"));
            }
            if let Some(mode) = file.unix_mode() {
                // 0o120000 = symlink, 0o140000 socket, 0o010000 fifo, 0o060000 / 0o020000 devices
                let t = mode & 0o170000;
                if t != 0 && t != 0o100000 && t != 0o040000 {
                    return Err(unsafe_entry(&raw, "not a plain file or folder"));
                }
            }
            if file.encrypted() {
                return Err(unsafe_entry(&raw, "encrypted"));
            }
            let trimmed = raw.trim_end_matches(|c| c == '/' || c == '\\');
            let name = paths::check_rel(trimmed).map_err(|e| match e {
                Error::BadPath { reason, .. } => unsafe_entry(&raw, &reason),
                o => o,
            })?;
            if !seen.insert(name.to_ascii_lowercase()) {
                return Err(unsafe_entry(&raw, "same name twice"));
            }
            total = total.saturating_add(file.size());
            if total > MAX_TOTAL {
                return Err(unsafe_entry(&raw, "unpacked size is unreasonably large"));
            }
            entries.push(PackageEntry { name, size: file.size(), is_dir, index: i });
        }
        // A file and a folder with the same path would make extraction ambiguous.
        for e in entries.iter().filter(|e| !e.is_dir) {
            let prefix = format!("{}/", e.name.to_ascii_lowercase());
            if seen.iter().any(|n| n.starts_with(&prefix)) {
                return Err(unsafe_entry(&e.name, "is both a file and a folder"));
            }
        }
        Ok(Package { zip_path: zip_path.to_path_buf(), entries })
    }

    /// Extract the files for which `want(name)` is true into `staging_dir` (must not exist yet), hashing as it goes.
    pub fn stage(&self, staging_dir: &Path, want: impl Fn(&str) -> bool) -> Result<StagedPackage> {
        if staging_dir.exists() {
            return Err(Error::Plan(format!("staging folder {} already exists", staging_dir.display())));
        }
        let r = self.stage_inner(staging_dir, want);
        if r.is_err() {
            let _ = fs::remove_dir_all(staging_dir); // never leave a half-unpacked release behind
        }
        r
    }

    fn stage_inner(&self, staging_dir: &Path, want: impl Fn(&str) -> bool) -> Result<StagedPackage> {
        fs::create_dir_all(staging_dir).map_err(|e| Error::io("create staging folder", staging_dir, e))?;
        let f = fs::File::open(&self.zip_path).map_err(|e| Error::io("open release zip", &self.zip_path, e))?;
        let mut zip = zip::ZipArchive::new(f).map_err(|e| Error::Zip(e.to_string()))?;
        let mut files = Vec::new();
        let skipped: Vec<String> = self.entries.iter().filter(|e| !e.is_dir && !want(&e.name)).map(|e| e.name.clone()).collect();
        let mut buf = vec![0u8; 1 << 20];
        for e in self.entries.iter().filter(|e| !e.is_dir && want(&e.name)) {
            let mut src = zip.by_index(e.index).map_err(|e| Error::Zip(e.to_string()))?;
            let dest = paths::join(staging_dir, &e.name);
            if let Some(p) = dest.parent() {
                fs::create_dir_all(p).map_err(|e| Error::io("create staging folder", p, e))?;
            }
            let mut out = fs::File::create(&dest).map_err(|e| Error::io("write staged file", &dest, e))?;
            let mut sha = Sha256::new();
            let mut size = 0u64;
            loop {
                let n = src.read(&mut buf).map_err(|er| Error::Zip(format!("{}: {}", e.name, er)))?;
                if n == 0 {
                    break;
                }
                size += n as u64;
                if size > e.size {
                    return Err(unsafe_entry(&e.name, "unpacks larger than its header says"));
                }
                sha.update(&buf[..n]);
                out.write_all(&buf[..n]).map_err(|er| Error::io("write staged file", &dest, er))?;
            }
            if size != e.size {
                return Err(Error::Zip(format!("{} is shorter than its header says", e.name)));
            }
            files.push(StagedFile { zip_path: e.name.clone(), sha256: hex(&sha.finalize()), size });
        }
        Ok(StagedPackage { root: staging_dir.to_path_buf(), files, skipped })
    }
}
