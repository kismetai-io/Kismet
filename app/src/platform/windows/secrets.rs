//! Provider keys, in Windows Credential Manager. They are never written to a file
//! or printed.

use super::{from_wide_ptr, wide};
use anyhow::{bail, Result};
use std::io::Error;
use std::ptr::null_mut;
use windows_sys::Win32::Foundation::ERROR_NOT_FOUND;
use windows_sys::Win32::Security::Credentials::*;

/// What a person calls the place the keys are in.
pub const STORE: &str = "Windows Credential Manager";

fn target(provider: &str) -> Vec<u16> {
    wide(format!("KismetApp/{provider}"))
}

pub fn save(provider: &str, key: &str) -> Result<()> {
    let mut name = target(provider);
    let mut user = wide("api-key");
    let mut blob = key.as_bytes().to_vec();
    let credential = CREDENTIALW {
        Type: CRED_TYPE_GENERIC,
        TargetName: name.as_mut_ptr(),
        CredentialBlobSize: blob.len() as u32,
        CredentialBlob: blob.as_mut_ptr(),
        // This Windows user on this PC. Not carried to others by a roaming profile.
        Persist: CRED_PERSIST_LOCAL_MACHINE,
        UserName: user.as_mut_ptr(),
        ..unsafe { std::mem::zeroed() }
    };
    if unsafe { CredWriteW(&credential, 0) } == 0 {
        bail!("Windows Credential Manager refused the key: {}", Error::last_os_error());
    }
    Ok(())
}

pub fn load(provider: &str) -> Option<String> {
    let mut found: *mut CREDENTIALW = null_mut();
    unsafe {
        if CredReadW(target(provider).as_ptr(), CRED_TYPE_GENERIC, 0, &mut found) == 0 {
            return None;
        }
        let blob = match (*found).CredentialBlobSize {
            0 => Vec::new(),
            size => std::slice::from_raw_parts((*found).CredentialBlob, size as usize).to_vec(),
        };
        CredFree(found.cast());
        String::from_utf8(blob).ok().filter(|key| !key.is_empty())
    }
}

/// Whether a key is stored for the provider.
pub fn stored(provider: &str) -> bool {
    load(provider).is_some()
}

pub fn delete(provider: &str) -> Result<()> {
    if unsafe { CredDeleteW(target(provider).as_ptr(), CRED_TYPE_GENERIC, 0) } == 0 {
        let error = Error::last_os_error();
        if error.raw_os_error() != Some(ERROR_NOT_FOUND as i32) {
            bail!("Windows Credential Manager could not delete the key: {error}");
        }
    }
    Ok(())
}

/// Deletes the keys of every provider. Returns how many there were.
pub fn delete_all() -> Result<usize> {
    let mut count = 0;
    let mut found: *mut *mut CREDENTIALW = null_mut();
    let names: Vec<String> = unsafe {
        if CredEnumerateW(target("*").as_ptr(), 0, &mut count, &mut found) == 0 {
            return Ok(0);
        }
        let names = std::slice::from_raw_parts(found, count as usize).iter().map(|c| from_wide_ptr((**c).TargetName)).collect();
        CredFree(found.cast());
        names
    };
    for name in &names {
        delete(name.trim_start_matches("KismetApp/"))?;
    }
    Ok(names.len())
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn a_key_is_saved_replaced_and_deleted() {
        let provider = format!("test-{}", std::process::id());
        assert_eq!(load(&provider), None);
        save(&provider, "first").unwrap();
        save(&provider, "second-ключ").unwrap();
        assert_eq!(load(&provider).as_deref(), Some("second-ключ"));
        delete(&provider).unwrap();
        assert_eq!(load(&provider), None);
        delete(&provider).unwrap();
    }
}
