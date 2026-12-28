//! Secrets in the Mac's Keychain, Windows Credential Manager or the Linux desktop's keyring.

use anyhow::{bail, Result};

#[cfg(target_os = "macos")]
const NOT_FOUND: i32 = -25300;

#[cfg(target_os = "macos")]
pub fn save(service: &str, account: &str, secret: &str) -> Result<()> {
    security_framework::passwords::set_generic_password(service, account, secret.as_bytes())
        .map_err(|_| anyhow::anyhow!("Could not save to your Keychain"))
}

#[cfg(target_os = "macos")]
pub fn read(service: &str, account: &str) -> Result<Option<String>> {
    match security_framework::passwords::get_generic_password(service, account) {
        Ok(secret) => Ok(Some(String::from_utf8(secret)?)),
        Err(e) if e.code() == NOT_FOUND => Ok(None),
        Err(_) => bail!("Could not read from your Keychain"),
    }
}

/// Runs on a thread of its own, since the Linux keyring waits on a runtime and cannot start one inside another.
#[cfg(not(target_os = "macos"))]
fn entry<T: Send>(service: &str, account: &str, run: impl FnOnce(keyring::Entry) -> keyring::Result<T> + Send) -> Option<keyring::Result<T>> {
    std::thread::scope(|scope| scope.spawn(|| keyring::Entry::new(service, account).and_then(run)).join().ok())
}

#[cfg(not(target_os = "macos"))]
pub fn save(service: &str, account: &str, secret: &str) -> Result<()> {
    match entry(service, account, |entry| entry.set_password(secret)) {
        Some(Ok(())) => Ok(()),
        _ => bail!("Could not save to your system's password store"),
    }
}

#[cfg(not(target_os = "macos"))]
pub fn read(service: &str, account: &str) -> Result<Option<String>> {
    match entry(service, account, |entry| entry.get_password()) {
        Some(Ok(secret)) => Ok(Some(secret)),
        Some(Err(keyring::Error::NoEntry)) => Ok(None),
        _ => bail!("Could not read from your system's password store"),
    }
}
