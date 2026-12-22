//! Provider keys, in the user's login Keychain: one generic password per provider,
//! service "KismetApp". They are never written to a file or printed.
//!
//! The Keychain ties an item to the program that made it. Another program, and a
//! new build of this one while it is not signed, makes macOS ask the user before
//! the key is read.

use anyhow::{bail, Result};
use security_framework::item::{ItemClass, ItemSearchOptions, Limit, SearchResult};
use security_framework::passwords::{delete_generic_password, get_generic_password, set_generic_password};

/// What a person calls the place the keys are in.
pub const STORE: &str = "the macOS Keychain";

const SERVICE: &str = "KismetApp";
/// errSecItemNotFound
const NOT_FOUND: i32 = -25300;

pub fn save(provider: &str, key: &str) -> Result<()> {
    if let Err(error) = set_generic_password(SERVICE, provider, key.as_bytes()) {
        bail!("the Keychain refused the key: {error}");
    }
    Ok(())
}

pub fn load(provider: &str) -> Option<String> {
    let key = get_generic_password(SERVICE, provider).ok()?;
    String::from_utf8(key).ok().filter(|key| !key.is_empty())
}

/// Whether a key is stored for the provider. This reads the item's name and not
/// the key, so macOS has no reason to ask the user.
pub fn stored(provider: &str) -> bool {
    providers().is_ok_and(|all| all.iter().any(|one| one == provider))
}

pub fn delete(provider: &str) -> Result<()> {
    match delete_generic_password(SERVICE, provider) {
        Err(error) if error.code() != NOT_FOUND => bail!("the Keychain could not delete the key: {error}"),
        _ => Ok(()),
    }
}

/// Deletes the keys of every provider. Returns how many there were.
pub fn delete_all() -> Result<usize> {
    let providers = providers()?;
    for provider in &providers {
        delete(provider)?;
    }
    Ok(providers.len())
}

/// The providers that have a key. Reads the items' names only, not the keys.
fn providers() -> Result<Vec<String>> {
    let found = ItemSearchOptions::new().class(ItemClass::generic_password()).service(SERVICE).load_attributes(true).limit(Limit::All).search();
    let items = match found {
        Ok(items) => items,
        Err(error) if error.code() == NOT_FOUND => return Ok(Vec::new()),
        Err(error) => bail!("the Keychain could not list the keys: {error}"),
    };
    let account = |item: &SearchResult| item.simplify_dict()?.remove("acct");
    Ok(items.iter().filter_map(account).collect())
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
        assert!(stored(&provider));
        delete(&provider).unwrap();
        assert_eq!(load(&provider), None);
        assert!(!stored(&provider));
        delete(&provider).unwrap();
    }
}
