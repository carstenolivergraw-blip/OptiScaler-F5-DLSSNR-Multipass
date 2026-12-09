//! Which file of the release zip goes where in the game folder. The one table Stories 2-3 reuse.
//!
//! Release zip layout (v0.1.42), paths relative to the game exe's folder:
//!
//! | In the zip                                 | In the game folder        | Why |
//! |--------------------------------------------|---------------------------|-----|
//! | `OptiScaler.dll`                           | the chosen proxy name     | the game loads it under that name |
//! | `OptiScaler.ini`                           | `OptiScaler.ini`          | settings |
//! | `OptiScaler/**` (dlls, plugins, streamline, LUTs, nr_kernels, ...) | same path | runtime files OptiScaler looks for here |
//! | `nvngx.dll_dlssnr.dll`                     | same                      | Neural Rendering forwarder, loaded by name |
//! | everything else (`docs/`, `Licenses/`, `*.md`, `LICENSE`, `setup_windows.bat`, `setup_linux.sh`, `get_*.ps1`, `SHA256SUMS.txt`, `redist/`, the "EXTRACT ALL FILES" marker) | not installed | documentation, the old scripts this app replaces, and manifests only those scripts read |
//!
//! Folder entries are never installed (a folder appears when a file needs it, and we record that).
use crate::error::{Error, Result};

/// Names OptiScaler can run under (the game loads one of these from its own folder).
pub const PROXY_NAMES: [&str; 8] = [
    "dxgi.dll",
    "winmm.dll",
    "version.dll",
    "d3d12.dll",
    "dbghelp.dll",
    "wininet.dll",
    "winhttp.dll",
    "OptiScaler.asi",
];
pub const DEFAULT_PROXY: &str = "dxgi.dll";

#[derive(Debug, PartialEq, Eq)]
pub enum Mapped {
    /// Install at this relative path.
    Install(String),
    /// Leave it out; the text says why (shown in the package summary).
    Skip(&'static str),
}

pub fn check_proxy(name: &str) -> Result<&'static str> {
    PROXY_NAMES
        .iter()
        .find(|p| p.eq_ignore_ascii_case(name))
        .copied()
        .ok_or_else(|| Error::Plan(format!("\"{}\" is not a name OptiScaler can run under", name)))
}

/// `zip_path` is the entry name already checked by `paths::check_rel` (`/` separators).
pub fn map_entry(zip_path: &str, proxy: &str) -> Mapped {
    if zip_path.eq_ignore_ascii_case("OptiScaler.dll") {
        return Mapped::Install(proxy.to_string());
    }
    if zip_path.eq_ignore_ascii_case("OptiScaler.ini") || zip_path.eq_ignore_ascii_case("nvngx.dll_dlssnr.dll") {
        return Mapped::Install(zip_path.to_string());
    }
    if zip_path.len() > 11 && zip_path.get(..11).map_or(false, |h| h.eq_ignore_ascii_case("OptiScaler/")) {
        return Mapped::Install(zip_path.to_string());
    }
    let lower = zip_path.to_ascii_lowercase();
    if lower.starts_with("docs/") || lower.starts_with("licenses/") {
        Mapped::Skip("documentation and licence texts")
    } else if lower.starts_with("redist/") {
        Mapped::Skip("manifests used only by the old get_*.ps1 scripts")
    } else if lower.ends_with(".md") || lower == "license" || lower == "sha256sums.txt" {
        Mapped::Skip("documentation")
    } else if lower.ends_with(".bat") || lower.ends_with(".sh") || lower.ends_with(".ps1") {
        Mapped::Skip("old setup scripts, replaced by this app")
    } else {
        Mapped::Skip("not part of the game install")
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn table() {
        assert_eq!(map_entry("OptiScaler.dll", "winmm.dll"), Mapped::Install("winmm.dll".into()));
        assert_eq!(map_entry("OptiScaler.ini", "x"), Mapped::Install("OptiScaler.ini".into()));
        assert_eq!(map_entry("OptiScaler/plugins/f5low.dll", "x"), Mapped::Install("OptiScaler/plugins/f5low.dll".into()));
        assert_eq!(map_entry("nvngx.dll_dlssnr.dll", "x"), Mapped::Install("nvngx.dll_dlssnr.dll".into()));
        for s in ["docs/a.md", "Licenses/x.txt", "README.md", "setup_windows.bat", "redist/fsr4/manifest.json", "LICENSE", "SHA256SUMS.txt", "!! EXTRACT ALL FILES TO GAME FOLDER !!"] {
            assert!(matches!(map_entry(s, "dxgi.dll"), Mapped::Skip(_)), "{}", s);
        }
    }
}
