//! Model servers on this computer: Ollama and LM Studio. Asks only 127.0.0.1, and sends nothing.

use serde_json::Value;
use std::io::{Read, Write};
use std::net::{Ipv4Addr, SocketAddr, TcpStream};
use std::time::Duration;

/// The models a local server offers, or None when it is not running.
pub fn models(provider: &str) -> Option<Vec<String>> {
    match provider {
        "ollama" => ask(11434, "/api/tags", "models", "name"),
        "lmstudio" => ask(1234, "/v1/models", "data", "id"),
        _ => None,
    }
}

fn ask(port: u16, path: &str, list: &str, name: &str) -> Option<Vec<String>> {
    let mut stream = TcpStream::connect_timeout(&SocketAddr::from((Ipv4Addr::LOCALHOST, port)), Duration::from_millis(300)).ok()?;
    stream.set_read_timeout(Some(Duration::from_secs(2))).ok()?;
    // HTTP/1.0: the answer comes in one piece and ends with the connection.
    stream.write_all(format!("GET {path} HTTP/1.0\r\nHost: 127.0.0.1:{port}\r\n\r\n").as_bytes()).ok()?;
    let mut answer = Vec::new();
    stream.take(4 << 20).read_to_end(&mut answer).ok()?;
    let text = String::from_utf8_lossy(&answer);
    let body: Value = serde_json::from_str(text.split_once("\r\n\r\n")?.1).ok()?;
    Some(body[list].as_array()?.iter().filter_map(|m| m[name].as_str().map(String::from)).collect())
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::net::TcpListener;

    #[test]
    fn a_local_server_names_its_models_and_a_missing_one_is_not_running() {
        let listener = TcpListener::bind("127.0.0.1:0").unwrap();
        let port = listener.local_addr().unwrap().port();
        let server = std::thread::spawn(move || {
            let (mut stream, _) = listener.accept().unwrap();
            let size = stream.read(&mut [0; 512]).unwrap();
            assert!(size > 0);
            write!(stream, "HTTP/1.0 200 OK\r\n\r\n{{\"models\":[{{\"name\":\"a:7b\"}},{{\"name\":\"b\"}}]}}").unwrap();
        });
        assert_eq!(ask(port, "/api/tags", "models", "name").unwrap(), ["a:7b", "b"]);
        server.join().unwrap();
        assert!(ask(port, "/api/tags", "models", "name").is_none());
    }
}
