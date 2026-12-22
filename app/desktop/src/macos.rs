//! What the window needs from macOS itself.

use objc2::runtime::AnyObject;
use objc2::{class, msg_send};
use std::ffi::CString;

/// Text typed into the window stays as typed. A web view in a Mac app otherwise
/// turns ' and " into curly quotes, two hyphens into a dash, and corrects words,
/// which breaks code, paths and editor arguments. These are WebKit's own
/// settings, given as defaults of this process: nothing is written to disk, and
/// a setting the user made for this app still wins.
pub fn keep_typed_text() {
    const OFF: [&str; 4] = [
        "WebAutomaticQuoteSubstitutionEnabled",
        "WebAutomaticDashSubstitutionEnabled",
        "WebAutomaticTextReplacementEnabled",
        "WebAutomaticSpellingCorrectionEnabled",
    ];
    unsafe {
        let settings: *mut AnyObject = msg_send![class!(NSMutableDictionary), dictionary];
        let no: *mut AnyObject = msg_send![class!(NSNumber), numberWithBool: false];
        for name in OFF {
            let Ok(name) = CString::new(name) else { continue };
            let key: *mut AnyObject = msg_send![class!(NSString), stringWithUTF8String: name.as_ptr()];
            let _: () = msg_send![settings, setObject: no, forKey: key];
        }
        let defaults: *mut AnyObject = msg_send![class!(NSUserDefaults), standardUserDefaults];
        let _: () = msg_send![defaults, registerDefaults: settings];
    }
}
