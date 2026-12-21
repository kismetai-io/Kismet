//! Provider keys on macOS belong in the Keychain. That is not built yet, so no
//! key can be stored: saving fails and says so, and nothing is ever written to a
//! file instead. A key can still come from KISMET_API_KEY.

use anyhow::{bail, Result};

pub fn save(_provider: &str, _key: &str) -> Result<()> {
    bail!("keys cannot be stored on macOS yet: the Keychain is not built. Set KISMET_API_KEY instead")
}

pub fn load(_provider: &str) -> Option<String> {
    None
}

pub fn delete(_provider: &str) -> Result<()> {
    Ok(())
}

/// Deletes the keys of every provider. Returns how many there were.
pub fn delete_all() -> Result<usize> {
    Ok(0)
}
