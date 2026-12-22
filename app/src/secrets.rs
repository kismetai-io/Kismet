//! Provider keys, in the system's own store: Windows Credential Manager, or the
//! macOS Keychain. They are never written to a file or printed.

pub use crate::platform::secrets::{delete, delete_all, load, save, stored, STORE};
