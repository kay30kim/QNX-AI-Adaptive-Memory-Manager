//! Minimal HTTP/1.1 server on std::net for the local web UI. One thread per connection,
//! Connection: close. Routes:
//!   GET  /                       the UI (embedded web/index.html)
//!   GET  /api/records?after=N    {"next":M,"status":{...},"records":[...raw NDJSON records...]}
//!   POST /api/command            body: "set-tier ..." or "set-proc ..." (sent with source=manual)
//!   POST /api/optimizer          body: "on" or "off" (planning on the host)
//!   POST /api/fault              body: advisor-hang | solver-hang | solver-error | studio-hang <s> |
//!                                      memgov-hang | memgov-kill | clear
//!   POST /api/advisor            body: "once" (external AI), "mock" (demo), or "off"
//!   GET  /api/scenarios          the preloaded scenario battery
//!   POST /api/scenario           body: "<name> [managed|baseline]" runs it on the VM (live mode)
//!   GET  /api/bench              the planners on the preloaded synthetic cases

use crate::Shared;
use std::io::{self, Read, Write};
use std::net::{TcpListener, TcpStream};
use std::sync::Arc;
use std::thread;

const INDEX: &str = include_str!("../web/index.html");
const BENCHMARK: &str = include_str!("../web/benchmark.js");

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
    // `handle` takes &Arc<Shared> so a request can start a scenario thread.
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

fn same_origin(head: &str) -> bool {
    let headers = || head.lines().skip(1).filter_map(|l| l.split_once(':'));
    let host = headers().find(|(k, _)| k.eq_ignore_ascii_case("host")).map(|(_, v)| v.trim());
    let origin = headers().find(|(k, _)| k.eq_ignore_ascii_case("origin")).map(|(_, v)| v.trim());
    let local = host.map(|h| {
        let name = h.rsplit_once(':').map(|(name,_)| name).unwrap_or(h);
        matches!(name, "127.0.0.1" | "localhost" | "[::1]")
    }).unwrap_or(false);
    if !local { return false; } // reject DNS rebinding to the local listener
    match (host, origin) {
        (Some(host), Some(origin)) => origin.eq_ignore_ascii_case(&format!("http://{host}")),
        (Some(_), None) => true, // local CLI clients do not send Origin
        _ => false,
    }
}

fn advisor_action(head: &str, body: &str) -> Result<String, &'static str> {
    let content_type = head.lines().skip(1).filter_map(|l| l.split_once(':'))
        .find(|(k, _)| k.eq_ignore_ascii_case("content-type")).map(|(_, v)| v.trim().split(';').next().unwrap_or(""));
    if !content_type.map(|v| v.eq_ignore_ascii_case("application/json")).unwrap_or(false) {
        return Err("expected application/json");
    }
    let value: serde_json::Value = serde_json::from_str(body).map_err(|_| "expected JSON action")?;
    value["action"].as_str().map(str::to_string).ok_or("expected JSON action")
}

fn handle(mut s: TcpStream, shared: &Arc<Shared>) -> io::Result<()> {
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
    if method == "POST" && !same_origin(&head) {
        return respond(&mut s, "403 Forbidden", "application/json", br#"{"ok":false,"error":"cross-origin requests are forbidden"}"#);
    }

    match (method, path) {
        ("GET", "/benchmark.js") => respond(&mut s, "200 OK", "text/javascript; charset=utf-8", BENCHMARK.as_bytes()),
        ("GET", "/") | ("GET", "/index.html") => respond(&mut s, "200 OK", "text/html; charset=utf-8", INDEX.as_bytes()),
        ("GET", "/api/records") => {
            let after = query_param(query, "after").and_then(|v| v.parse().ok()).unwrap_or(0usize);
            let control = shared.control_json();
            let store = shared.store.lock().unwrap();
            let (recs, next) = store.after(after, 4000);
            let st = &store.status;
            let mut out = String::with_capacity(recs.iter().map(|r| r.len() + 1).sum::<usize>() + 512);
            out.push_str(&format!(
                "{{\"next\":{next},\"status\":{{\"mode\":{},\"connected\":{},\"target\":{},\"recording\":{},\"optimizer\":{},\"dry_run\":{},\"last_error\":{},\"replay_done\":{},\"control\":{}}},\"records\":[",
                json_escape(&st.mode),
                st.connected,
                json_escape(&st.target),
                st.recording.as_deref().map(json_escape).unwrap_or_else(|| "null".into()),
                shared.optimizer_on.load(std::sync::atomic::Ordering::Relaxed),
                shared.dry_run.load(std::sync::atomic::Ordering::Relaxed),
                st.last_error.as_deref().map(json_escape).unwrap_or_else(|| "null".into()),
                st.replay_done,
                control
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
            if body != "on" && body != "off" {
                return respond(&mut s, "400 Bad Request", "application/json", br#"{"ok":false,"error":"expected on or off"}"#);
            }
            let on = body == "on";
            let _action = shared.planning_action.lock().unwrap();
            shared.optimizer_on.store(on, std::sync::atomic::Ordering::Relaxed);
            if !on {
                crate::manual_advisor::cancel(shared);
                let _ = shared.send_line(&format!("lease 0 holder={} mode=solver", crate::lease_holder(&shared.args)), true);
            }
            respond(&mut s, "200 OK", "application/json", format!("{{\"ok\":true,\"optimizer\":{on}}}").as_bytes())
        }
        ("POST", "/api/fault") => match crate::apply_fault(shared, &body) {
            Ok(m) => respond(&mut s, "200 OK", "application/json", format!("{{\"ok\":true,\"message\":{}}}", json_escape(&m)).as_bytes()),
            Err(e) => respond(&mut s, "409 Conflict", "application/json", format!("{{\"ok\":false,\"error\":{}}}", json_escape(&e)).as_bytes()),
        },
        ("POST", "/api/advisor") => {
            let body = match advisor_action(&head, &body) {
                Ok(v) => v,
                Err(e) => return respond(&mut s, "415 Unsupported Media Type", "application/json", format!("{{\"ok\":false,\"error\":{}}}", json_escape(e)).as_bytes()),
            };
            if body == "once" {
                return match crate::manual_advisor::request(shared) {
                    Ok(()) => respond(&mut s, "200 OK", "application/json", br#"{"ok":true,"requests":1,"automatic":false}"#),
                    Err(e) => respond(&mut s, "409 Conflict", "application/json", format!("{{\"ok\":false,\"error\":{}}}", json_escape(&e)).as_bytes()),
                };
            } else if body == "off" {
                let _action = shared.planning_action.lock().unwrap();
                crate::manual_advisor::withdraw(shared);
                let mut c = shared.ctl.lock().unwrap();
                c.advisor = None;
                c.ladder = crate::control::Ladder::new(crate::control::Level::Solver, shared.args.retry_s);
            } else if body == "mock" {
                let _action = shared.planning_action.lock().unwrap();
                crate::manual_advisor::withdraw(shared);
                crate::set_advisor(shared, Some("mock"), true);
            } else {
                return respond(&mut s, "400 Bad Request", "application/json", br#"{"ok":false,"error":"expected once, mock, or off"}"#);
            }
            respond(&mut s, "200 OK", "application/json", br#"{"ok":true}"#)
        }
        ("GET", "/api/scenarios") => respond(&mut s, "200 OK", "application/json", shared.battery.to_string().as_bytes()),
        ("GET", "/api/bench") => respond(&mut s, "200 OK", "application/json", serde_json::to_string(&crate::experiments::bench::run()).unwrap_or_default().as_bytes()),
        ("POST", "/api/scenario") => {
            let mut it = body.split_whitespace();
            let name = it.next().unwrap_or("").to_string();
            let mode = it.next().unwrap_or("managed").to_string();
            let Some(sc) = crate::scenario::find(&shared.battery, &name).cloned() else {
                return respond(&mut s, "404 Not Found", "application/json", br#"{"ok":false,"error":"no such scenario"}"#);
            };
            let (Some(host), true) = (shared.host.clone(), shared.args.cmd == "live") else {
                return respond(&mut s, "409 Conflict", "application/json", br#"{"ok":false,"error":"scenarios run in live mode only"}"#);
            };
            if shared.scenario_running.swap(true, std::sync::atomic::Ordering::Relaxed) {
                return respond(&mut s, "409 Conflict", "application/json", br#"{"ok":false,"error":"a scenario is already running"}"#);
            }
            let sh = shared.clone();
            thread::spawn(move || {
                let _ = crate::scenario::run(&sh, &sh.args.clone(), &host, &sh.battery.clone(), &sc, &mode);
            });
            respond(&mut s, "200 OK", "application/json", br#"{"ok":true}"#)
        }
        _ => respond(&mut s, "404 Not Found", "text/plain", b"not found"),
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn paid_actions_require_same_origin_and_json() {
        assert!(same_origin("POST / HTTP/1.1\r\nHost: 127.0.0.1:8765\r\nOrigin: http://127.0.0.1:8765\r\n"));
        assert!(!same_origin("POST / HTTP/1.1\r\nHost: 127.0.0.1:8765\r\nOrigin: https://attacker.example\r\n"));
        assert!(!same_origin("POST / HTTP/1.1\r\nHost: 127.0.0.1:8765\r\nOrigin: null\r\n"));
        assert!(!same_origin("POST / HTTP/1.1\r\nHost: rebound.example:8765\r\nOrigin: http://rebound.example:8765\r\n"));
        assert!(advisor_action("POST / HTTP/1.1\r\nContent-Type: text/plain\r\n", "once").is_err());
        assert_eq!(advisor_action("POST / HTTP/1.1\r\nContent-Type: application/json\r\n", r#"{"action":"once"}"#).unwrap(), "once");
    }
}
