// SPDX-License-Identifier: MIT
// Copyright (c) 2026 John Knipper

//! Credentials for an AROS application, kept in one file of the user's.
//!
//! AROS has no keychain or secret service. Systems without one keep tokens
//! in a file only the user may read (git's credential store, `.netrc`, the
//! GitHub CLI without a keyring); this is the same: every entry is one line,
//! `url`, `username` and `password` hex-encoded and separated by tabs, so no
//! byte needs escaping. The file is rewritten whole through a temporary file
//! and a rename, so a crash leaves either the old file or the new one, and
//! it is made readable and writable by its owner only.

use std::fs;
use std::io::{self, Write};
use std::path::{Path, PathBuf};

use anyhow::{Context, Result, anyhow};

/// One stored credential: the username and the secret for a URL.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Entry {
    pub url: String,
    pub username: String,
    pub password: Vec<u8>,
}

/// The file the platform keeps credentials in.
pub fn default_path() -> PathBuf {
    PathBuf::from("HOME:.config/gpui/credentials")
}

fn hex(bytes: &[u8]) -> String {
    const DIGITS: &[u8; 16] = b"0123456789abcdef";
    let mut text = String::with_capacity(bytes.len() * 2);
    for byte in bytes {
        text.push(DIGITS[(byte >> 4) as usize] as char);
        text.push(DIGITS[(byte & 15) as usize] as char);
    }
    text
}

fn unhex(text: &str) -> Option<Vec<u8>> {
    fn digit(c: u8) -> Option<u8> {
        match c {
            b'0'..=b'9' => Some(c - b'0'),
            b'a'..=b'f' => Some(c - b'a' + 10),
            b'A'..=b'F' => Some(c - b'A' + 10),
            _ => None,
        }
    }
    let bytes = text.as_bytes();
    if bytes.len() % 2 != 0 {
        return None;
    }
    bytes
        .chunks(2)
        .map(|pair| Some(digit(pair[0])? << 4 | digit(pair[1])?))
        .collect()
}

/// The entries of a credentials file's text. A line that does not parse is
/// skipped rather than costing every other entry.
pub fn parse(text: &str) -> Vec<Entry> {
    text.lines()
        .filter_map(|line| {
            let mut fields = line.split('\t');
            let url = String::from_utf8(unhex(fields.next()?)?).ok()?;
            let username = String::from_utf8(unhex(fields.next()?)?).ok()?;
            let password = unhex(fields.next()?)?;
            if fields.next().is_some() {
                return None;
            }
            Some(Entry {
                url,
                username,
                password,
            })
        })
        .collect()
}

/// The text of a credentials file holding these entries.
pub fn format(entries: &[Entry]) -> String {
    let mut text = String::new();
    for entry in entries {
        text.push_str(&hex(entry.url.as_bytes()));
        text.push('\t');
        text.push_str(&hex(entry.username.as_bytes()));
        text.push('\t');
        text.push_str(&hex(&entry.password));
        text.push('\n');
    }
    text
}

fn load(path: &Path) -> Result<Vec<Entry>> {
    match fs::read_to_string(path) {
        Ok(text) => Ok(parse(&text)),
        Err(error) if error.kind() == io::ErrorKind::NotFound => Ok(Vec::new()),
        Err(error) => Err(error).with_context(|| format!("reading {}", path.display())),
    }
}

fn store(path: &Path, entries: &[Entry]) -> Result<()> {
    let directory = path
        .parent()
        .ok_or_else(|| anyhow!("{} has no parent directory", path.display()))?;
    fs::create_dir_all(directory).with_context(|| format!("creating {}", directory.display()))?;
    let temporary = path.with_extension("new");
    {
        let mut file = fs::File::create(&temporary)
            .with_context(|| format!("creating {}", temporary.display()))?;
        owner_only(&temporary);
        file.write_all(format(entries).as_bytes())?;
        file.sync_all()?;
    }
    fs::rename(&temporary, path).with_context(|| format!("replacing {}", path.display()))
}

#[cfg(unix)]
fn owner_only(path: &Path) {
    use std::os::unix::fs::PermissionsExt;
    let _ = fs::set_permissions(path, fs::Permissions::from_mode(0o600));
}

#[cfg(not(unix))]
fn owner_only(_path: &Path) {}

/// The username and secret stored for `url`, if any.
pub fn read(path: &Path, url: &str) -> Result<Option<(String, Vec<u8>)>> {
    Ok(load(path)?
        .into_iter()
        .find(|entry| entry.url == url)
        .map(|entry| (entry.username, entry.password)))
}

/// Stores the username and secret for `url`, replacing what it had.
pub fn write(path: &Path, url: &str, username: &str, password: &[u8]) -> Result<()> {
    let mut entries = load(path)?;
    entries.retain(|entry| entry.url != url);
    entries.push(Entry {
        url: url.to_string(),
        username: username.to_string(),
        password: password.to_vec(),
    });
    store(path, &entries)
}

/// Forgets what is stored for `url`; nothing stored is not an error.
pub fn delete(path: &Path, url: &str) -> Result<()> {
    let mut entries = load(path)?;
    let before = entries.len();
    entries.retain(|entry| entry.url != url);
    if entries.len() == before {
        return Ok(());
    }
    store(path, &entries)
}

#[cfg(test)]
mod tests {
    use super::*;

    fn scratch(name: &str) -> PathBuf {
        let directory = std::env::temp_dir().join(format!(
            "gpui-aros-credentials-{}-{}",
            name,
            std::process::id()
        ));
        let _ = fs::remove_dir_all(&directory);
        directory.join("sub").join("credentials")
    }

    #[test]
    fn round_trip_keeps_every_byte() {
        let entries = vec![Entry {
            url: "https://api.anthropic.com\tx".into(),
            username: "Bearer\nüser".into(),
            password: vec![0, 9, 10, 255, b'a'],
        }];
        assert_eq!(parse(&format(&entries)), entries);
    }

    #[test]
    fn bad_lines_are_skipped() {
        let good = format(&[Entry {
            url: "u".into(),
            username: "n".into(),
            password: b"p".to_vec(),
        }]);
        let text = format!("zz\tqq\n{good}75\t6e\n75\t6e\t70\t70\n");
        assert_eq!(parse(&text).len(), 1);
    }

    #[test]
    fn write_replaces_and_delete_forgets() {
        let path = scratch("write");
        assert_eq!(read(&path, "a").unwrap(), None);
        write(&path, "a", "one", b"1").unwrap();
        write(&path, "b", "two", b"2").unwrap();
        write(&path, "a", "three", b"3").unwrap();
        assert_eq!(read(&path, "a").unwrap(), Some(("three".into(), b"3".to_vec())));
        assert_eq!(read(&path, "b").unwrap(), Some(("two".into(), b"2".to_vec())));
        delete(&path, "a").unwrap();
        delete(&path, "missing").unwrap();
        assert_eq!(read(&path, "a").unwrap(), None);
        assert_eq!(load(&path).unwrap().len(), 1);
        assert!(!path.with_extension("new").exists());
        #[cfg(unix)]
        {
            use std::os::unix::fs::PermissionsExt;
            let mode = fs::metadata(&path).unwrap().permissions().mode() & 0o777;
            assert_eq!(mode, 0o600);
        }
        let _ = fs::remove_dir_all(path.parent().unwrap().parent().unwrap());
    }
}
