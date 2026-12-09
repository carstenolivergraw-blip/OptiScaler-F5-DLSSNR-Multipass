use std::path::Path;

pub type Result<T> = std::result::Result<T, Error>;

#[derive(Debug, thiserror::Error)]
pub enum Error {
    #[error("{context}: {source}")]
    Io { context: String, source: std::io::Error },
    #[error("Windows did not let OptiScaler-F5 Setup change {path}. The folder may need administrator rights.")]
    AccessDenied { path: String },
    #[error("The release zip is not safe to unpack: \"{name}\" ({reason}). Nothing was extracted.")]
    UnsafeEntry { name: String, reason: String },
    #[error("Not a usable release zip: {0}")]
    Zip(String),
    #[error("Unsafe path \"{path}\": {reason}")]
    BadPath { path: String, reason: String },
    #[error("{0}")]
    Plan(String),
    #[error("{0}")]
    Apply(String),
    #[error("These files were changed after they were installed and need a decision: {}", .0.join(", "))]
    NeedsDecision(Vec<String>),
    #[error("Bad data file {path}: {reason}")]
    Data { path: String, reason: String },
}

impl Error {
    /// Wrap an io error; "access denied" becomes its own plain message.
    pub fn io(context: &str, path: &Path, e: std::io::Error) -> Error {
        if e.kind() == std::io::ErrorKind::PermissionDenied {
            Error::AccessDenied { path: path.display().to_string() }
        } else {
            Error::Io { context: format!("{} ({})", context, path.display()), source: e }
        }
    }
}
