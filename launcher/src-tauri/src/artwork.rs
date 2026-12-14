use crate::config::{validate_id, TitleEntry};
use crate::paths::{canonical_stripped, is_under};
use crate::title::package_dir;
use base64::{engine::general_purpose::STANDARD, Engine};
use serde::Serialize;
use std::collections::{BTreeMap, BTreeSet};
use std::path::{Path, PathBuf};
use std::sync::Mutex;

const MAX_ARTWORK_BYTES: u64 = 4 * 1024 * 1024;

/// Fixed candidate artwork file names, in priority order. Only plain
/// names joined onto the package directory are ever considered, and the
/// canonical result must stay inside that directory, so a symlink in the
/// package cannot make the launcher read outside it.
const CANDIDATES: &[&str] = &[
    "cover.png",
    "cover.jpg",
    "cover.jpeg",
    "cover.webp",
    "artwork.png",
    "artwork.jpg",
    "artwork.jpeg",
    "artwork.webp",
    "Wide310x150Logo.png",
    "Wide310x150Logo.jpg",
    "Square150x150Logo.png",
    "Square150x150Logo.jpg",
    "LargeLogo.png",
    "StoreLogo.png",
    "logo.png",
    "logo.jpg",
    "icon.png",
    "icon.jpg",
    "cover.bmp",
    "icon.ico",
];

/// id -> canonical artwork source path resolved earlier this process.
/// Later calls stat only that one file instead of re-scanning the package
/// root; the containment check is repeated on every use.
static ARTWORK_INDEX: Mutex<BTreeMap<String, PathBuf>> = Mutex::new(BTreeMap::new());

#[derive(Debug, Clone, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct ArtworkOut {
    pub mime: String,
    pub data_base64: String,
}

fn mime_for(ext: &str) -> Option<&'static str> {
    match ext {
        "png" => Some("image/png"),
        "jpg" | "jpeg" => Some("image/jpeg"),
        "webp" => Some("image/webp"),
        "bmp" => Some("image/bmp"),
        "ico" => Some("image/x-icon"),
        _ => None,
    }
}

fn extension_lower(path: &Path) -> String {
    path.extension()
        .map(|e| e.to_string_lossy().to_ascii_lowercase())
        .unwrap_or_default()
}

fn is_safe_relative_name(name: &str) -> bool {
    if name.is_empty() || name.contains(':') {
        return false;
    }
    if name.starts_with('\\') || name.starts_with('/') {
        return false;
    }
    !name
        .split(['\\', '/'])
        .any(|c| c.is_empty() || c == ".." || c == ".")
}

fn candidates_in(dir: &Path) -> Vec<PathBuf> {
    let mut out: Vec<PathBuf> = Vec::new();
    // 1. Manifest ShellVisuals artwork: widest/highest intent first, so a
    // wide/splash image wins over tiny logo files when both exist.
    for name in crate::title::shell_artwork_names(dir) {
        if is_safe_relative_name(&name) {
            out.push(dir.join(&name));
        }
    }
    // 2. Fixed candidate names in priority order.
    out.extend(CANDIDATES.iter().map(|name| dir.join(name)));
    // 3. Root-level *Logo*/*Splash* images, largest file first (best
    // available proxy for pixel dimensions without decoding images).
    if let Ok(entries) = std::fs::read_dir(dir) {
        let mut extra: Vec<(PathBuf, u64)> = entries
            .filter_map(|e| e.ok())
            .map(|e| e.path())
            .filter(|p| {
                let name = p
                    .file_name()
                    .map(|n| n.to_string_lossy().to_ascii_lowercase())
                    .unwrap_or_default();
                (name.contains("logo") || name.contains("splash"))
                    && mime_for(&extension_lower(p)).is_some()
            })
            .filter_map(|p| std::fs::metadata(&p).ok().map(|m| (p, m.len())))
            .collect();
        extra.sort_by(|a, b| b.1.cmp(&a.1).then_with(|| a.0.cmp(&b.0)));
        out.extend(extra.into_iter().map(|(p, _)| p));
    }
    // Dedupe, preserving order.
    let mut seen: BTreeSet<String> = BTreeSet::new();
    out.retain(|p| seen.insert(p.to_string_lossy().to_ascii_lowercase()));
    out
}

/// Reads one candidate if it is a confined, size-capped image. Returns
/// the payload plus the canonical source path for the session index.
/// Disk cache lives in the app cache named by id only, so no path
/// component from the title package reaches the cache file name.
fn read_candidate(
    app: &tauri::AppHandle,
    entry: &TitleEntry,
    candidate: &Path,
    dir_canonical: &Path,
) -> Option<(ArtworkOut, PathBuf)> {
    use tauri::Manager;
    let metadata = std::fs::metadata(candidate).ok()?;
    if !metadata.is_file() || metadata.len() > MAX_ARTWORK_BYTES || metadata.len() == 0 {
        return None;
    }
    let ext = extension_lower(candidate);
    let mime = mime_for(&ext)?;
    let canonical = canonical_stripped(candidate).ok()?;
    if !is_under(&canonical, dir_canonical) {
        return None;
    }
    let cache_dir = app.path().app_cache_dir().ok()?.join("artwork");
    let cache_file = cache_dir.join(format!("{}.{}", entry.id, ext));
    let cached_len = std::fs::metadata(&cache_file).map(|m| m.len()).ok();
    let bytes = if cached_len == Some(metadata.len()) {
        match std::fs::read(&cache_file) {
            Ok(b) => b,
            Err(_) => std::fs::read(&canonical).ok()?,
        }
    } else {
        let b = std::fs::read(&canonical).ok()?;
        if !b.is_empty() {
            let _ = std::fs::create_dir_all(&cache_dir);
            let _ = std::fs::write(&cache_file, &b);
        }
        b
    };
    if bytes.is_empty() {
        return None;
    }
    Some((
        ArtworkOut {
            mime: mime.to_string(),
            data_base64: STANDARD.encode(&bytes),
        },
        canonical,
    ))
}

/// Deletes every cached artwork file. The directory is derived from the
/// app cache path in Rust; no path comes from the frontend.
pub fn clear_cache(app: &tauri::AppHandle) -> Result<u32, String> {
    use tauri::Manager;
    let dir = app
        .path()
        .app_cache_dir()
        .map_err(|e| format!("Cannot locate the app cache directory: {}", e))?
        .join("artwork");
    if !dir.exists() {
        return Ok(0);
    }
    let mut removed = 0u32;
    let entries = std::fs::read_dir(&dir)
        .map_err(|e| format!("Cannot list artwork cache {}: {}", dir.display(), e))?;
    for entry in entries.flatten() {
        let path = entry.path();
        if path.is_file() && std::fs::remove_file(&path).is_ok() {
            removed += 1;
        }
    }
    Ok(removed)
}

pub fn load_artwork(
    app: &tauri::AppHandle,
    entry: &TitleEntry,
) -> Result<Option<ArtworkOut>, String> {
    validate_id(&entry.id)?;
    let dir = match package_dir(entry) {
        Ok(d) => d,
        Err(_) => return Ok(None),
    };
    let dir_canonical = match canonical_stripped(&dir) {
        Ok(d) => d,
        Err(_) => return Ok(None),
    };

    let indexed = ARTWORK_INDEX
        .lock()
        .ok()
        .and_then(|index| index.get(&entry.id).cloned());
    if let Some(source) = indexed {
        if let Some((out, _)) = read_candidate(app, entry, &source, &dir_canonical) {
            return Ok(Some(out));
        }
    }

    for candidate in candidates_in(&dir_canonical) {
        if let Some((out, canonical)) = read_candidate(app, entry, &candidate, &dir_canonical) {
            if let Ok(mut index) = ARTWORK_INDEX.lock() {
                index.insert(entry.id.clone(), canonical);
            }
            return Ok(Some(out));
        }
    }
    Ok(None)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn base64_vectors() {
        assert_eq!(STANDARD.encode(b""), "");
        assert_eq!(STANDARD.encode(b"f"), "Zg==");
        assert_eq!(STANDARD.encode(b"fo"), "Zm8=");
        assert_eq!(STANDARD.encode(b"foo"), "Zm9v");
        assert_eq!(STANDARD.encode(b"hello"), "aGVsbG8=");
    }

    #[test]
    fn candidate_names_are_plain() {
        for name in CANDIDATES {
            assert!(!name.contains('/') && !name.contains('\\') && !name.contains(':'));
        }
    }
}
