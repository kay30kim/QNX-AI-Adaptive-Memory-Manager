//! memgov-studio: host viewer, recorder and policy optimizer for memgov on QNX 8.0.
//!
//!   memgov-studio live --host <ip> [--user root] [--port 22] [--ctl <path>] [--record <name>]
//!                      [--sessions <dir>] [--no-optimizer] [--dry-run] [--interval <s>]
//!                      [--reserve-mib <n>] [--http <addr>] [--duration <s>] [--open]
//!   memgov-studio replay <session> [--speed <x>] [--optimizer] [--http <addr>] [--open]
//!   memgov-studio optimize <session> [--every <s>]      what the optimizer would do, offline
//!   memgov-studio plms <memgov.conf> [--session <dir>]  PLMS rlimits lines for the tuned classes
//!   memgov-studio report <session>... [--json]          compare sessions (e.g. baseline vs managed)
//!
//! Live mode keeps one SSH session open running `memgovctl stream --commands`: telemetry arrives as
//! NDJSON on its stdout, policy commands go to its stdin. The optimizer never runs on the target and
//! never blocks it: it proposes changes every few seconds and memgov applies its own guards.

mod http;
mod optimizer;
mod report;
mod session;
mod store;

use optimizer::{Guards, Settings, Verdict};
use serde_json::{json, Value};
use session::Recorder;
use std::io::{BufRead, BufReader, Write};
use std::path::{Path, PathBuf};
use std::process::{Child, Command, Stdio};
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{mpsc, Arc, Mutex};
use std::thread;
use std::time::{Duration, Instant};
use store::{Status, Store};

pub struct Shared {
    pub store: Mutex<Store>,
    pub recorder: Mutex<Option<Recorder>>,
    pub cmd: Mutex<Option<mpsc::Sender<String>>>,
    pub optimizer_on: AtomicBool,
    pub stop: AtomicBool,
    pub child: Mutex<Option<Child>>,
}

impl Shared {
    /// Stores and records one NDJSON line. Lines that are not JSON objects are ignored.
    pub fn ingest(&self, line: &str) {
        let Ok(v) = serde_json::from_str::<Value>(line) else { return };
        if !v.is_object() {
            return;
        }
        self.store.lock().unwrap().push(line, &v);
        if let Some(r) = self.recorder.lock().unwrap().as_mut() {
            if let Err(e) = r.write(line, &v) {
                self.store.lock().unwrap().status.last_error = Some(format!("recording failed: {e}"));
            }
        }
    }

    pub fn host_record(&self, v: Value) {
        self.ingest(&v.to_string());
    }

    pub fn send_command(&self, line: &str) -> Result<(), String> {
        let t = self.store.lock().unwrap().latest_t_ns();
        let sent = match self.cmd.lock().unwrap().as_ref() {
            Some(tx) => tx.send(line.to_string()).map_err(|_| "link closed".to_string()),
            None => Err("no live link (replay mode or disconnected)".to_string()),
        };
        self.host_record(json!({"type": "command", "t_ns": t, "line": line, "sent": sent.is_ok(), "error": sent.as_ref().err()}));
        sent
    }
}

struct Args {
    cmd: String,
    pos: Option<String>,
    host: Option<String>,
    user: String,
    port: u16,
    ctl: String,
    record: Option<String>,
    sessions: PathBuf,
    optimizer: bool,
    dry_run: bool,
    interval_s: f64,
    reserve_mib: f64,
    http: String,
    duration_s: Option<f64>,
    open: bool,
    speed: f64,
    every_s: f64,
    session: Option<PathBuf>,
    raw: Vec<String>,
}

fn usage() -> ! {
    eprintln!(
        "usage:\n  memgov-studio live --host <ip> [--user root] [--port 22] [--ctl <path>] [--record <name>] [--sessions <dir>]\n                     [--no-optimizer] [--dry-run] [--interval <s>] [--reserve-mib <n>] [--http <addr>] [--duration <s>] [--open]\n  memgov-studio replay <session> [--speed <x>] [--optimizer] [--http <addr>] [--open]\n  memgov-studio optimize <session> [--every <s>]\n  memgov-studio plms <memgov.conf> [--session <dir>]
  memgov-studio report <session>... [--json]"
    );
    std::process::exit(2)
}

fn parse_args() -> Args {
    let raw: Vec<String> = std::env::args().collect();
    let mut a = Args {
        cmd: raw.get(1).cloned().unwrap_or_default(),
        pos: None,
        host: std::env::var("MEMGOV_HOST").ok(),
        user: "root".into(),
        port: 22,
        ctl: "/data/home/root/memgov/memgovctl".into(),
        record: None,
        sessions: PathBuf::from("sessions"),
        optimizer: true,
        dry_run: false,
        interval_s: 5.0,
        reserve_mib: 128.0,
        http: "127.0.0.1:7340".into(),
        duration_s: None,
        open: false,
        speed: 1.0,
        every_s: 5.0,
        session: None,
        raw: raw.clone(),
    };
    if a.cmd == "report" {
        return a; // takes several session paths and --json; read from `raw`
    }
    let mut i = 2;
    let mut explicit_optimizer = false;
    while i < raw.len() {
        let k = raw[i].as_str();
        let mut val = || {
            i += 1;
            raw.get(i).cloned().unwrap_or_else(|| usage())
        };
        match k {
            "--host" => a.host = Some(val()),
            "--user" => a.user = val(),
            "--port" => a.port = val().parse().unwrap_or_else(|_| usage()),
            "--ctl" => a.ctl = val(),
            "--record" => a.record = Some(val()),
            "--sessions" => a.sessions = PathBuf::from(val()),
            "--no-optimizer" => a.optimizer = false,
            "--optimizer" => explicit_optimizer = true,
            "--dry-run" => a.dry_run = true,
            "--interval" => a.interval_s = val().parse().unwrap_or_else(|_| usage()),
            "--reserve-mib" => a.reserve_mib = val().parse().unwrap_or_else(|_| usage()),
            "--http" => a.http = val(),
            "--duration" => a.duration_s = Some(val().parse().unwrap_or_else(|_| usage())),
            "--open" => a.open = true,
            "--speed" => a.speed = val().parse().unwrap_or_else(|_| usage()),
            "--every" => a.every_s = val().parse().unwrap_or_else(|_| usage()),
            "--session" => a.session = Some(PathBuf::from(val())),
            s if !s.starts_with("--") && a.pos.is_none() => a.pos = Some(s.to_string()),
            _ => usage(),
        }
        i += 1;
    }
    if a.cmd == "replay" {
        a.optimizer = explicit_optimizer;
    }
    a
}

fn git_commit() -> Option<String> {
    let out = Command::new("git").args(["rev-parse", "HEAD"]).output().ok()?;
    out.status.success().then(|| String::from_utf8_lossy(&out.stdout).trim().to_string())
}

fn ssh_command(a: &Args, host: &str, remote: &str) -> Command {
    let mut c = Command::new("ssh");
    c.args([
        "-T", "-o", "BatchMode=yes", "-o", "ConnectTimeout=5", "-o", "ServerAliveInterval=5", "-o", "ServerAliveCountMax=3",
        "-o", "MACs=hmac-sha2-512", "-o", "LogLevel=ERROR", "-p",
    ]);
    c.arg(a.port.to_string()).arg(format!("{}@{}", a.user, host)).arg(remote);
    c
}

/// Keeps the SSH link up: reads NDJSON from memgovctl, writes commands to it, reconnects.
fn link_loop(shared: Arc<Shared>, a: Arc<Args>, host: String) {
    while !shared.stop.load(Ordering::Relaxed) {
        let remote = format!("{} stream 0 --commands", a.ctl);
        let spawned = ssh_command(&a, &host, &remote).stdin(Stdio::piped()).stdout(Stdio::piped()).stderr(Stdio::piped()).spawn();
        let mut child = match spawned {
            Ok(c) => c,
            Err(e) => {
                shared.store.lock().unwrap().status.last_error = Some(format!("cannot start ssh: {e}"));
                thread::sleep(Duration::from_secs(3));
                continue;
            }
        };
        let (tx, rx) = mpsc::channel::<String>();
        let mut stdin = child.stdin.take().unwrap();
        thread::spawn(move || {
            for line in rx {
                if writeln!(stdin, "{line}").and_then(|_| stdin.flush()).is_err() {
                    break;
                }
            }
        });
        let stdout = child.stdout.take().unwrap();
        let stderr = child.stderr.take().unwrap();
        let s2 = shared.clone();
        thread::spawn(move || {
            for line in BufReader::new(stderr).lines().map_while(Result::ok) {
                if !line.trim().is_empty() {
                    s2.store.lock().unwrap().status.last_error = Some(line);
                }
            }
        });
        *shared.child.lock().unwrap() = Some(child);
        *shared.cmd.lock().unwrap() = Some(tx);
        shared.store.lock().unwrap().status.connected = true;
        for line in BufReader::new(stdout).lines().map_while(Result::ok) {
            shared.ingest(&line);
        }
        shared.store.lock().unwrap().status.connected = false;
        *shared.cmd.lock().unwrap() = None;
        if let Some(mut c) = shared.child.lock().unwrap().take() {
            let _ = c.kill();
            let _ = c.wait();
        }
        let t = shared.store.lock().unwrap().latest_t_ns();
        shared.host_record(json!({"type": "link", "t_ns": t, "state": "down"}));
        if !shared.stop.load(Ordering::Relaxed) {
            thread::sleep(Duration::from_secs(3));
        }
    }
}

/// One optimizer cycle over what is in the store. Returns the record it wrote, if any.
fn optimizer_cycle(shared: &Shared, settings: &Settings, guards: &mut Guards, started: Instant, dry_run: bool) -> Option<Value> {
    let (samples, start) = {
        let st = shared.store.lock().unwrap();
        (st.samples.iter().cloned().collect::<Vec<Value>>(), st.start_event.clone())
    };
    let refs: Vec<&Value> = samples.iter().collect();
    let obs = optimizer::observe(&refs, start.as_ref(), 60.0)?;
    if refs.len() < 6 {
        return None; // need a few seconds of history
    }
    let t0 = Instant::now();
    let out = optimizer::optimize(&obs, settings);
    let elapsed_us = t0.elapsed().as_micros() as u64;
    let props = optimizer::proposals(&obs, &out);
    let verdicts = guards.check(&obs, &props, started.elapsed().as_secs_f64());
    let mut listed = Vec::new();
    for (p, v) in props.iter().zip(verdicts.iter()) {
        let verdict = match v {
            Verdict::Send if dry_run => "dry-run: not sent".to_string(),
            Verdict::Send => {
                let line = format!("{} source=optimizer reason={}", p.command, p.reason);
                match shared.send_command(&line) {
                    Ok(()) => "sent".to_string(),
                    Err(e) => format!("not sent: {e}"),
                }
            }
            Verdict::Reject(why) => format!("rejected by host guard: {why}"),
        };
        listed.push(json!({"target": p.target, "command": p.command, "reason": p.reason, "verdict": verdict}));
    }
    let r = |x: &optimizer::SimResult| json!({"min_free": x.min_free as u64, "cost": (x.cost * 100.0).round() / 100.0, "deficit_mib_s": x.deficit_mib_s.iter().map(|d| (d * 10.0).round() / 10.0).collect::<Vec<_>>()});
    let rec = json!({
        "type": "optimizer",
        "t_ns": obs.t_ns,
        "elapsed_us": elapsed_us,
        "candidates": out.candidates,
        "horizon_s": settings.horizon_s,
        "reserve": settings.reserve_bytes as u64,
        "current": {"tier_normal": out.current.tier_normal, "tier_background": out.current.tier_background},
        "best": {"tier_normal": out.best.tier_normal, "tier_background": out.best.tier_background, "freeze": out.best.freeze},
        "predicted": {"current": r(&out.current_result), "best": r(&out.best_result)},
        "models": out.models.iter().map(|m| json!({"pid": m.pid, "name": m.name, "class": format!("{:?}", m.class).to_lowercase(), "current": m.current as u64, "slope_bps": m.slope as u64, "peak": m.peak as u64})).collect::<Vec<_>>(),
        "proposals": listed,
        "dry_run": dry_run,
    });
    shared.host_record(rec.clone());
    Some(rec)
}

fn new_shared(status: Status, optimizer: bool) -> Arc<Shared> {
    Arc::new(Shared {
        store: Mutex::new(Store::new(status)),
        recorder: Mutex::new(None),
        cmd: Mutex::new(None),
        optimizer_on: AtomicBool::new(optimizer),
        stop: AtomicBool::new(false),
        child: Mutex::new(None),
    })
}

fn start_ui(shared: &Arc<Shared>, addr: &str, open: bool) -> thread::JoinHandle<()> {
    let listener = match http::bind(addr) {
        Ok(l) => l,
        Err(e) => {
            // Recording and the optimizer keep working without the UI.
            eprintln!("memgov-studio: cannot serve the UI on {addr} or the next 49 ports: {e}");
            return thread::spawn(|| loop {
                thread::sleep(Duration::from_secs(3600));
            });
        }
    };
    let addr = listener.local_addr().map(|a| a.to_string()).unwrap_or_else(|_| addr.to_string());
    let s = shared.clone();
    let h = thread::spawn(move || {
        if let Err(e) = http::serve(listener, s) {
            eprintln!("memgov-studio: UI server stopped: {e}");
        }
    });
    println!("memgov-studio: UI at http://{addr}/");
    let _ = std::io::stdout().flush();
    if open {
        let _ = Command::new("cmd").args(["/c", "start", "", &format!("http://{addr}/")]).spawn();
    }
    h
}

fn spawn_optimizer(shared: &Arc<Shared>, a: &Arc<Args>) {
    let s = shared.clone();
    let a = a.clone();
    thread::spawn(move || {
        let settings = Settings { horizon_s: 30, reserve_bytes: a.reserve_mib * optimizer::MIB };
        let mut guards = Guards::new();
        let started = Instant::now();
        while !s.stop.load(Ordering::Relaxed) {
            thread::sleep(Duration::from_secs_f64(a.interval_s.max(1.0)));
            if s.optimizer_on.load(Ordering::Relaxed) {
                optimizer_cycle(&s, &settings, &mut guards, started, a.dry_run || a.cmd == "replay");
            }
        }
    });
}

fn finish(shared: &Arc<Shared>, extra: Value) {
    shared.stop.store(true, Ordering::Relaxed);
    if let Some(mut c) = shared.child.lock().unwrap().take() {
        let _ = c.kill();
    }
    if let Some(r) = shared.recorder.lock().unwrap().as_mut() {
        match r.finish(extra) {
            Ok(()) => println!("memgov-studio: session saved in {}", r.dir.display()),
            Err(e) => eprintln!("memgov-studio: could not finish the session: {e}"),
        }
    }
}

fn live(a: Arc<Args>) {
    let host = a.host.clone().unwrap_or_else(|| {
        eprintln!("memgov-studio: --host is required (or set MEMGOV_HOST)");
        std::process::exit(2)
    });
    let target = format!("{}@{}:{}", a.user, host, a.port);
    let status = Status { mode: "live".into(), target: target.clone(), optimizer: a.optimizer, dry_run: a.dry_run, ..Default::default() };
    let shared = new_shared(status, a.optimizer);
    if let Some(name) = &a.record {
        let meta = json!({
            "tool": "memgov-studio", "version": env!("CARGO_PKG_VERSION"), "mode": "live", "target": target, "memgovctl": a.ctl,
            "created_utc": session::utc_stamp(session::now_unix()), "args": a.raw, "git_commit": git_commit(),
            "optimizer": {"enabled": a.optimizer, "interval_s": a.interval_s, "horizon_s": 30, "reserve_mib": a.reserve_mib, "dry_run": a.dry_run},
        });
        match Recorder::create(&a.sessions, name, meta) {
            Ok(r) => {
                println!("memgov-studio: recording to {}", r.dir.display());
                shared.store.lock().unwrap().status.recording = Some(r.dir.display().to_string());
                *shared.recorder.lock().unwrap() = Some(r);
            }
            Err(e) => {
                eprintln!("memgov-studio: cannot create the session: {e}");
                std::process::exit(1);
            }
        }
    }
    {
        let s = shared.clone();
        let a2 = a.clone();
        thread::spawn(move || link_loop(s, a2, host));
    }
    spawn_optimizer(&shared, &a);
    let ui = start_ui(&shared, &a.http, a.open);
    if let Some(d) = a.duration_s {
        thread::sleep(Duration::from_secs_f64(d));
        let n = shared.store.lock().unwrap().len();
        finish(&shared, json!({"stopped": "duration", "duration_s": d, "records_seen": n}));
        std::process::exit(0);
    }
    let _ = ui.join();
}

fn replay(a: Arc<Args>) {
    let dir = PathBuf::from(a.pos.clone().unwrap_or_else(|| usage()));
    let lines = session::read_stream(&dir).unwrap_or_else(|e| {
        eprintln!("memgov-studio: cannot read {}: {e}", dir.display());
        std::process::exit(1)
    });
    let status = Status { mode: "replay".into(), target: dir.display().to_string(), optimizer: a.optimizer, ..Default::default() };
    let shared = new_shared(status, a.optimizer);
    {
        let s = shared.clone();
        let speed = a.speed.max(0.01);
        thread::spawn(move || {
            let mut last_t = 0u64;
            for line in lines {
                let t = serde_json::from_str::<Value>(&line).ok().and_then(|v| v.get("t_ns").and_then(Value::as_u64)).unwrap_or(0);
                if t > last_t && last_t > 0 {
                    let wait = ((t - last_t) as f64 / 1e9 / speed).min(2.0);
                    thread::sleep(Duration::from_secs_f64(wait));
                }
                if t > last_t {
                    last_t = t;
                }
                s.ingest(&line);
            }
            s.store.lock().unwrap().status.replay_done = true;
        });
    }
    if a.optimizer {
        spawn_optimizer(&shared, &a);
    }
    let ui = start_ui(&shared, &a.http, a.open);
    if let Some(d) = a.duration_s {
        thread::sleep(Duration::from_secs_f64(d));
        std::process::exit(0);
    }
    let _ = ui.join();
}

/// Runs the optimizer over a recording, as if live, and prints one line per cycle.
fn optimize_offline(a: &Args) {
    let dir = PathBuf::from(a.pos.clone().unwrap_or_else(|| usage()));
    let lines = session::read_stream(&dir).unwrap_or_else(|e| {
        eprintln!("memgov-studio: cannot read {}: {e}", dir.display());
        std::process::exit(1)
    });
    let shared = new_shared(Status { mode: "offline".into(), ..Default::default() }, true);
    let settings = Settings { horizon_s: 30, reserve_bytes: a.reserve_mib * optimizer::MIB };
    let mut guards = Guards::new();
    let started = Instant::now();
    let mut next_t = 0u64;
    let mut first_t = 0u64;
    let mut cycles = 0;
    for line in lines {
        let Ok(v) = serde_json::from_str::<Value>(&line) else { continue };
        if v.get("type").and_then(Value::as_str) == Some("optimizer") || v.get("type").and_then(Value::as_str) == Some("command") {
            continue; // re-decide, do not reuse the recorded decisions
        }
        shared.store.lock().unwrap().push(&line, &v);
        if v.get("type").and_then(Value::as_str) != Some("sample") {
            continue;
        }
        let t = v.get("t_ns").and_then(Value::as_u64).unwrap_or(0);
        if first_t == 0 {
            first_t = t;
            next_t = t + (a.every_s * 1e9) as u64;
        }
        if t < next_t {
            continue;
        }
        next_t = t + (a.every_s * 1e9) as u64;
        let _ = started;
        if let Some(rec) = optimizer_cycle(&shared, &settings, &mut guards, Instant::now() - Duration::from_secs_f64((t - first_t) as f64 / 1e9), true) {
            cycles += 1;
            let p = &rec["predicted"];
            let props: Vec<String> = rec["proposals"].as_array().into_iter().flatten().map(|x| format!("{} [{}]", x["command"].as_str().unwrap_or(""), x["verdict"].as_str().unwrap_or(""))).collect();
            println!(
                "t={:7.1}s tiers n={} b={} -> best n={} b={} freeze={} | min_free {} -> {} MiB | cost {} -> {} | {} candidates in {} us{}",
                (t - first_t) as f64 / 1e9,
                rec["current"]["tier_normal"], rec["current"]["tier_background"],
                rec["best"]["tier_normal"], rec["best"]["tier_background"], rec["best"]["freeze"],
                p["current"]["min_free"].as_u64().unwrap_or(0) / (1 << 20), p["best"]["min_free"].as_u64().unwrap_or(0) / (1 << 20),
                p["current"]["cost"], p["best"]["cost"], rec["candidates"], rec["elapsed_us"],
                if props.is_empty() { String::new() } else { format!(" | {}", props.join("; ")) }
            );
        }
    }
    println!("{cycles} optimizer cycles");
}

/// Prints PLMS `rlimits` lines for every rule of a memgov config, with tiers from the config or
/// from the last sample of a session (the tuned values).
fn plms(a: &Args) {
    let path = PathBuf::from(a.pos.clone().unwrap_or_else(|| usage()));
    let text = std::fs::read_to_string(&path).unwrap_or_else(|e| {
        eprintln!("memgov-studio: cannot read {}: {e}", path.display());
        std::process::exit(1)
    });
    let mut tiers = std::collections::HashMap::from([("normal".to_string(), 900u64), ("background".to_string(), 750u64)]);
    let mut rules = Vec::new();
    for line in text.lines() {
        let line = line.split('#').next().unwrap_or("").trim();
        let Some((k, v)) = line.split_once('=') else { continue };
        match k.trim() {
            "rule" => {
                let mut it = v.trim().split(':');
                if let (Some(p), Some(c)) = (it.next(), it.next()) {
                    rules.push((p.to_string(), c.to_string(), it.next() == Some("killable")));
                }
            }
            "tier.normal" => {
                tiers.insert("normal".into(), v.trim().parse().unwrap_or(900));
            }
            "tier.background" => {
                tiers.insert("background".into(), v.trim().parse().unwrap_or(750));
            }
            _ => {}
        }
    }
    let mut source = format!("{}", path.display());
    if let Some(dir) = &a.session {
        if let Ok(lines) = session::read_stream(dir) {
            if let Some(last) = lines.iter().rev().filter_map(|l| serde_json::from_str::<Value>(l).ok()).find(|v| v["type"] == "sample") {
                for c in ["normal", "background"] {
                    if let Some(t) = last["tiers"][c].as_u64() {
                        tiers.insert(c.into(), t);
                    }
                }
                source = format!("{} with tiers tuned in {}", path.display(), dir.display());
            }
        }
    }
    println!("# PLMS launch limits generated by memgov-studio from {source}");
    println!("# Paste each rlimits line into the task block that starts the matching program.");
    println!("# RLIMIT_FREEMEM is in tenths of a percent of total RAM; memgov keeps adjusting it at run time.");
    for (pattern, class, killable) in rules {
        match class.as_str() {
            "normal" | "background" => {
                println!("\n# {pattern}: class {class}{}", if killable { ", killable" } else { "" });
                println!("rlimits = [\"FREEMEM:{}\"]", tiers[&class]);
            }
            _ => println!("\n# {pattern}: class {class}: no FREEMEM tier (inherits unlimited)"),
        }
    }
}

fn main() {
    let a = Arc::new(parse_args());
    match a.cmd.as_str() {
        "live" => live(a),
        "replay" => replay(a),
        "optimize" => optimize_offline(&a),
        "plms" => plms(&a),
        "report" => {
            let dirs: Vec<String> = a.raw.iter().skip(2).filter(|x| !x.starts_with("--")).cloned().collect();
            if dirs.is_empty() {
                usage();
            }
            report::print_report(&dirs, a.raw.iter().any(|x| x == "--json"));
        }
        _ => usage(),
    }
    let _ = Path::new(".");
}
