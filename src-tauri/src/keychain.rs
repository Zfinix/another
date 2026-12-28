//! Secrets in the Mac's Keychain.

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

#[cfg(not(target_os = "macos"))]
pub fn save(_service: &str, _account: &str, _secret: &str) -> Result<()> {
    bail!("This only works on a Mac")
}

#[cfg(not(target_os = "macos"))]
pub fn read(_service: &str, _account: &str) -> Result<Option<String>> {
    Ok(None)
}
