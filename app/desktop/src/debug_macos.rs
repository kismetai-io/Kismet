//! For test/window_test.mjs on macOS, and only when KISMET_DESKTOP_DEBUG_PORT is
//! set. WKWebView has no debugging port, so this serves three requests on 127.0.0.1:
//!
//!   POST /eval    the body is a JavaScript expression; the answer is JSON,
//!                 {"value": …} or {"error": "…"}. A promise is awaited.
//!   GET  /shot    the page as a PNG, drawn by the web view itself.
//!   POST /size    "width,height" of the page in points, for the narrow layouts.
//!
//! Neither needs a permission: nothing outside this app's own window is read.

use block2::RcBlock;
use objc2::runtime::AnyObject;
use objc2::{class, msg_send};
use objc2_foundation::{NSPoint, NSRect, NSSize};
use std::ffi::{c_char, CStr, CString};
use std::io::{BufRead, BufReader, Read, Write};
use std::net::{TcpListener, TcpStream};
use std::sync::atomic::{AtomicU64, Ordering};
use std::sync::mpsc::{channel, Sender};
use std::time::{Duration, Instant};
use tauri::{LogicalSize, WebviewWindow};

/// NSBitmapImageFileTypePNG
const PNG: usize = 4;

pub fn serve(window: WebviewWindow, port: u16) {
    let Ok(listener) = TcpListener::bind(("127.0.0.1", port)) else { return };
    std::thread::spawn(move || {
        for stream in listener.incoming().flatten() {
            let _ = answer(&window, stream);
        }
    });
}

fn answer(window: &WebviewWindow, stream: TcpStream) -> std::io::Result<()> {
    let mut reader = BufReader::new(stream.try_clone()?);
    let mut request = String::new();
    reader.read_line(&mut request)?;
    let mut length = 0;
    loop {
        let mut header = String::new();
        reader.read_line(&mut header)?;
        if header.trim().is_empty() {
            break;
        }
        if let Some((name, value)) = header.split_once(':') {
            if name.eq_ignore_ascii_case("content-length") {
                length = value.trim().parse().unwrap_or(0);
            }
        }
    }
    let mut body = vec![0; length];
    reader.read_exact(&mut body)?;
    let (kind, data) = match request.split(' ').nth(1) {
        Some("/eval") => ("application/json", evaluate(window, &String::from_utf8_lossy(&body)).into_bytes()),
        Some("/shot") => ("image/png", snapshot(window).unwrap_or_default()),
        Some("/size") => {
            let size = String::from_utf8_lossy(&body).split_once(',').and_then(|(w, h)| Some((w.trim().parse().ok()?, h.trim().parse().ok()?)));
            let done = size.is_some_and(|(w, h): (f64, f64)| window.set_size(LogicalSize::new(w, h)).is_ok());
            ("application/json", done.to_string().into_bytes())
        }
        _ => ("text/plain", Vec::new()),
    };
    let mut stream = stream;
    write!(stream, "HTTP/1.1 200 OK\r\ncontent-type: {kind}\r\ncontent-length: {}\r\nconnection: close\r\n\r\n", data.len())?;
    stream.write_all(&data)
}

/// The JSON for an expression's value, waiting for a promise.
fn evaluate(window: &WebviewWindow, expression: &str) -> String {
    static NEXT: AtomicU64 = AtomicU64::new(0);
    let id = NEXT.fetch_add(1, Ordering::Relaxed);
    let start = format!(
        "window.__debug ??= {{}}; (async () => ({expression}))().then(value => ({{ value }}), error => ({{ error: String(error?.stack ?? error) }}))\
         .then(answer => {{ window.__debug[{id}] = JSON.stringify(answer) ?? '{{}}'; }}); ''"
    );
    if native(window, &start).is_none() {
        return r#"{"error":"the page did not take the script: it may have a syntax error"}"#.into();
    }
    let take = format!("(() => {{ const answer = window.__debug[{id}]; if (answer !== undefined) delete window.__debug[{id}]; return answer ?? ''; }})()");
    let deadline = Instant::now() + Duration::from_secs(60);
    while Instant::now() < deadline {
        match native(window, &take) {
            Some(answer) if !answer.is_empty() => return answer,
            _ => std::thread::sleep(Duration::from_millis(5)),
        }
    }
    r#"{"error":"no answer after 60 s"}"#.into()
}

/// Runs a script whose value is a string. None when it failed.
fn native(window: &WebviewWindow, script: &str) -> Option<String> {
    let script = CString::new(script).ok()?;
    on_web_view(window, move |web_view, done: Sender<Option<String>>| unsafe {
        let source: *mut AnyObject = msg_send![class!(NSString), stringWithUTF8String: script.as_ptr()];
        let handler = RcBlock::new(move |result: *mut AnyObject, error: *mut AnyObject| {
            let text = if !error.is_null() || result.is_null() || !is_kind(result, class!(NSString)) {
                None
            } else {
                let bytes: *const c_char = msg_send![result, UTF8String];
                (!bytes.is_null()).then(|| CStr::from_ptr(bytes).to_string_lossy().into_owned())
            };
            let _ = done.send(text);
        });
        let _: () = msg_send![web_view, evaluateJavaScript: source, completionHandler: &*handler];
    })
}

fn snapshot(window: &WebviewWindow) -> Option<Vec<u8>> {
    on_web_view(window, |web_view, done: Sender<Option<Vec<u8>>>| unsafe {
        let handler = RcBlock::new(move |image: *mut AnyObject, _error: *mut AnyObject| {
            let _ = done.send(png(image));
        });
        // The view reaches under the title bar, and the page does not: only the page is wanted.
        let view: NSRect = msg_send![web_view, frame];
        let window: *mut AnyObject = msg_send![web_view, window];
        let below_title: NSRect = if window.is_null() { view } else { msg_send![window, contentLayoutRect] };
        let page = NSRect::new(NSPoint::new(0.0, 0.0), NSSize::new(view.size.width, below_title.size.height.min(view.size.height)));
        let configuration: *mut AnyObject = msg_send![class!(WKSnapshotConfiguration), new];
        let _: () = msg_send![configuration, setRect: page];
        let _: () = msg_send![web_view, takeSnapshotWithConfiguration: configuration, completionHandler: &*handler];
        let _: () = msg_send![configuration, release];
    })
}

unsafe fn png(image: *mut AnyObject) -> Option<Vec<u8>> {
    if image.is_null() {
        return None;
    }
    let tiff: *mut AnyObject = msg_send![image, TIFFRepresentation];
    let bitmap: *mut AnyObject = msg_send![class!(NSBitmapImageRep), imageRepWithData: tiff];
    if bitmap.is_null() {
        return None;
    }
    let none: *mut AnyObject = msg_send![class!(NSDictionary), dictionary];
    let data: *mut AnyObject = msg_send![bitmap, representationUsingType: PNG, properties: none];
    if data.is_null() {
        return None;
    }
    let bytes: *const u8 = msg_send![data, bytes];
    let length: usize = msg_send![data, length];
    Some(std::slice::from_raw_parts(bytes, length).to_vec())
}

unsafe fn is_kind(object: *mut AnyObject, class: &objc2::runtime::AnyClass) -> bool {
    msg_send![object, isKindOfClass: class]
}

/// Calls `work` with the WKWebView on the main thread, and waits for what it sends.
fn on_web_view<T: Send + 'static>(window: &WebviewWindow, work: impl FnOnce(*mut AnyObject, Sender<Option<T>>) + Send + 'static) -> Option<T> {
    let (sender, receiver) = channel();
    window.with_webview(move |web_view| work(web_view.inner().cast(), sender)).ok()?;
    receiver.recv_timeout(Duration::from_secs(30)).ok().flatten()
}
