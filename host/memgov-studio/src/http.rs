//! Minimal HTTP/1.1 server on std::net for the local web UI. One thread per connection,
//! Connection: close. Routes:
//!   GET  /                       the UI (embedded web/index.html)
//!   GET  /api/records?after=N    {"next":M,"status":{...},"records":[...raw NDJSON records...]}
//!   POST /api/command            body: "set-tier ..." or "set-proc ..." (sent with source=manual)
//!   POST /api/optimizer          body: "on" or "off"

use crate::Shared;
use std::io::{self, Read, Write};
use std::net::{TcpListener, TcpStream};
use std::sync::Arc;
use std::thread;

const INDEX: &str = include_str!("../web/index.html");

/// Binds `addr`, or the next free port above it (Windows reserves whole port ranges, for example
/// for Hyper-V, and binding inside one fails with WSAEACCES).
pub fn bind(addr: &str) -> io::Result<TcpListener> {
    let (host, port) = addr.rsplit_once(':').ok_or_else(|| io::Error::new(io::ErrorKind::InvalidInput, "expected host:port"))?;
    let port: u16 = port.parse().map_err(|_| io::Error::new(io::ErrorKind::InvalidInput, "bad port"))?;
    let mut last = None;
    for p in port..port.saturating_add(50) {
        match TcpListener::bind((host, p)) {
            Ok(l) => return Ok(l),
            Err(e) => last = Some(e),
        }
    }
    Err(last.unwrap())
}

pub fn serve(listener: TcpListener, shared: Arc<Shared>) -> io::Result<()> {
    for stream in listener.incoming() {
        let Ok(stream) = stream else { continue };
        let shared = shared.clone();
        thread::spawn(move || {
            let _ = handle(stream, &shared);
        });
    }
    Ok(())
}

fn respond(s: &mut TcpStream, code: &str, ctype: &str, body: &[u8]) -> io::Result<()> {
    write!(
        s,
        "HTTP/1.1 {code}\r\nContent-Type: {ctype}\r\nContent-Length: {}\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n",
        body.len()
    )?;
    s.write_all(body)?;
    s.flush()
}

fn query_param(query: &str, key: &str) -> Option<String> {
    query.split('&').find_map(|kv| {
        let (k, v) = kv.split_once('=')?;
        (k == key).then(|| v.to_string())
    })
}

fn json_escape(s: &str) -> String {
    serde_json::to_string(s).unwrap_or_else(|_| "\"\"".into())
}

fn handle(mut s: TcpStream, shared: &Shared) -> io::Result<()> {
    let mut buf = Vec::with_capacity(4096);
    let mut chunk = [0u8; 4096];
    let header_end = loop {
        let n = s.read(&mut chunk)?;
        if n == 0 {
            return Ok(());
        }
        buf.extend_from_slice(&chunk[..n]);
        if let Some(p) = buf.windows(4).position(|w| w == b"\r\n\r\n") {
            break p + 4;
        }
        if buf.len() > 65536 {
            return respond(&mut s, "431 Request Header Fields Too Large", "text/plain", b"too large");
        }
    };
    let head = String::from_utf8_lossy(&buf[..header_end]).to_string();
    let mut lines = head.lines();
    let request = lines.next().unwrap_or("");
    let mut parts = request.split_whitespace();
    let method = parts.next().unwrap_or("");
    let target = parts.next().unwrap_or("/");
    let (path, query) = target.split_once('?').unwrap_or((target, ""));
    let length: usize = lines
        .filter_map(|l| l.split_once(':'))
        .find(|(k, _)| k.trim().eq_ignore_ascii_case("content-length"))
        .and_then(|(_, v)| v.trim().parse().ok())
        .unwrap_or(0)
        .min(8192);
    let mut body = buf[header_end..].to_vec();
    while body.len() < length {
        let n = s.read(&mut chunk)?;
        if n == 0 {
            break;
        }
        body.extend_from_slice(&chunk[..n]);
    }
    let body = String::from_utf8_lossy(&body[..body.len().min(length)]).trim().to_string();

    match (method, path) {
        ("GET", "/") | ("GET", "/index.html") => respond(&mut s, "200 OK", "text/html; charset=utf-8", INDEX.as_bytes()),
        ("GET", "/api/records") => {
            let after = query_param(query, "after").and_then(|v| v.parse().ok()).unwrap_or(0usize);
            let store = shared.store.lock().unwrap();
            let (recs, next) = store.after(after, 4000);
            let st = &store.status;
            let mut out = String::with_capacity(recs.iter().map(|r| r.len() + 1).sum::<usize>() + 512);
            out.push_str(&format!(
                "{{\"next\":{next},\"status\":{{\"mode\":{},\"connected\":{},\"target\":{},\"recording\":{},\"optimizer\":{},\"dry_run\":{},\"last_error\":{},\"replay_done\":{}}},\"records\":[",
                json_escape(&st.mode),
                st.connected,
                json_escape(&st.target),
                st.recording.as_deref().map(json_escape).unwrap_or_else(|| "null".into()),
                shared.optimizer_on.load(std::sync::atomic::Ordering::Relaxed),
                st.dry_run,
                st.last_error.as_deref().map(json_escape).unwrap_or_else(|| "null".into()),
                st.replay_done
            ));
            for (i, r) in recs.iter().enumerate() {
                if i > 0 {
                    out.push(',');
                }
                out.push_str(r);
            }
            out.push_str("]}");
            drop(store);
            respond(&mut s, "200 OK", "application/json", out.as_bytes())
        }
        ("POST", "/api/command") => {
            let ok_shape = (body.starts_with("set-tier ") || body.starts_with("set-proc ")) && !body.contains('\n') && !body.contains('\r');
            if !ok_shape {
                return respond(&mut s, "400 Bad Request", "application/json", br#"{"ok":false,"error":"expected set-tier or set-proc"}"#);
            }
            let line = if body.contains("source=") { body.clone() } else { format!("{body} source=manual") };
            match shared.send_command(&line) {
                Ok(()) => respond(&mut s, "200 OK", "application/json", br#"{"ok":true}"#),
                Err(e) => respond(&mut s, "409 Conflict", "application/json", format!("{{\"ok\":false,\"error\":{}}}", json_escape(&e)).as_bytes()),
            }
        }
        ("POST", "/api/optimizer") => {
            let on = body == "on";
            shared.optimizer_on.store(on, std::sync::atomic::Ordering::Relaxed);
            respond(&mut s, "200 OK", "application/json", format!("{{\"ok\":true,\"optimizer\":{on}}}").as_bytes())
        }
        _ => respond(&mut s, "404 Not Found", "text/plain", b"not found"),
    }
}
