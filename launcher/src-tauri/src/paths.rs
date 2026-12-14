use std::path::{Path, PathBuf};

/// The native runtime stores paths in wchar_t[MAX_PATH] buffers
/// (src/core/title.h). A stored title path, and the executable path built
/// from it, must therefore stay below 260 UTF-16 code units.
pub const MAX_PATH_UTF16: usize = 260;

#[cfg(windows)]
pub fn utf16_len(path: &Path) -> usize {
    use std::os::windows::ffi::OsStrExt;
    path.as_os_str().encode_wide().count()
}

#[cfg(not(windows))]
pub fn utf16_len(path: &Path) -> usize {
    path.to_string_lossy().encode_utf16().count()
}

/// Removes the verbatim prefix that std::fs::canonicalize adds on Windows
/// ("\\?\C:\..." -> "C:\...", "\\?\UNC\srv\share" -> "\\srv\share") so the
/// stored form matches what the native MAX_PATH buffers can hold, instead
/// of silently overflowing them once the prefix is counted.
#[cfg(windows)]
pub fn strip_verbatim_prefix(path: &Path) -> PathBuf {
    use std::ffi::OsString;
    use std::os::windows::ffi::{OsStrExt, OsStringExt};
    let wide: Vec<u16> = path.as_os_str().encode_wide().collect();
    let prefix: [u16; 4] = [0x5c, 0x5c, 0x3f, 0x5c]; // \\?\
    if wide.len() >= 4 && wide[..4] == prefix {
        let unc: [u16; 4] = [0x55, 0x43, 0x4e, 0x5c]; // UNC\
        if wide.len() >= 8 && wide[4..8] == unc {
            let mut out: Vec<u16> = vec![0x5c, 0x5c];
            out.extend_from_slice(&wide[8..]);
            return PathBuf::from(OsString::from_wide(&out));
        }
        return PathBuf::from(OsString::from_wide(&wide[4..]));
    }
    path.to_path_buf()
}

#[cfg(not(windows))]
pub fn strip_verbatim_prefix(path: &Path) -> PathBuf {
    path.to_path_buf()
}

/// Canonicalizes (resolving symlinks and "." / "..") and strips the
/// verbatim prefix. This is the only form ever stored or compared.
pub fn canonical_stripped(path: &Path) -> Result<PathBuf, String> {
    let canonical = std::fs::canonicalize(path)
        .map_err(|e| format!("Cannot access {}: {}", path.display(), e))?;
    Ok(strip_verbatim_prefix(&canonical))
}

pub fn check_max_path(path: &Path, what: &str) -> Result<(), String> {
    let len = utf16_len(path);
    if len >= MAX_PATH_UTF16 {
        return Err(format!(
            "{} path is {} UTF-16 code units, at or over the {}-character native limit: {}",
            what,
            len,
            MAX_PATH_UTF16,
            path.display()
        ));
    }
    Ok(())
}

/// Component-wise containment (Path::starts_with), never string prefix:
/// C:\foo\bar is under C:\foo, C:\foobar is not.
pub fn is_under(child: &Path, parent: &Path) -> bool {
    child.starts_with(parent)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn counts_utf16_units_including_surrogates() {
        assert_eq!(utf16_len(Path::new("abc")), 3);
        // One astral-plane character is a surrogate pair: 2 code units.
        assert_eq!(utf16_len(Path::new("\u{1F600}")), 2);
    }

    #[test]
    fn containment_is_component_wise() {
        assert!(is_under(Path::new(r"C:\foo\bar.png"), Path::new(r"C:\foo")));
        assert!(!is_under(
            Path::new(r"C:\foobar\bar.png"),
            Path::new(r"C:\foo")
        ));
        // Callers canonicalize before containment checks, so ".." is already resolved away.
    }
}
