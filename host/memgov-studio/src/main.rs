//! memgov-studio: host viewer, recorder, policy solver and fallback controller for memgov on QNX 8.0.
//!
//!   memgov-studio live --host <ip> [--user root] [--port 22] [--ctl <path>] [--record <name>]
//!                      [--sessions <dir>] [--no-optimizer] [--dry-run] [--interval <s>]
//!                      [--reserve-mib <n>] [--advisor mock|<command>] [--http <addr>]
//!                      [--duration <s>] [--open]
//!                      [--identity <path>] [--known-hosts <path>] [--advisor-command <JSON argv>]
//!   memgov-studio battery --host <ip> [--only a,b] [--modes managed,baseline] [--battery <file>] ...
//!                                                    run the preloaded scenarios on the VM
//!   memgov-studio replay <session> [--speed <x>] [--optimizer] [--http <addr>] [--open]
//!   memgov-studio optimize <session> [--every <s>]      what the planners would do, offline
//!   memgov-studio bench [--json]                        planners side by side on preloaded cases
//!   memgov-studio plms <memgov.conf> [--session <dir>]  PLMS rlimits lines for the tuned classes
//!   memgov-studio report <session>... [--json]          compare sessions (e.g. baseline vs managed)
//!   memgov-studio advisor-mock                          stand-in advisor (NDJSON on stdin/stdout)
//!
//! Live mode keeps one SSH session open running `memgovctl stream --commands`: telemetry arrives as
//! NDJSON on its stdout, policy commands and the control-lease heartbeat go to its stdin. Planning
//! runs on the host on a fallback ladder (control.rs): AI advisor -> MILP solver -> memgov's own
//! rules -> plain QNX (memgov-guard on the target). Nothing a planner proposes is applied without the
//! host guards and memgov's own guards.

#![recursion_limit = "256"] // serde_json::json! with large objects (report.rs)

mod experiments;
use experiments::{bench, capacity, experiment};
mod advisor;
mod manual_advisor;
mod control;
mod http;
mod optimizer;
mod report;
mod scenario;
mod session;
mod native;
mod solver;
mod store;

use advisor::Advisor;
use control::{Ladder, Level};
use optimizer::{Guards, Outcome, Plan, Settings, Verdict};
use serde_json::{json, Value};
use session::Recorder;
use solver::SolverConfig;
use std::io::{BufRead, BufReader, Read, Write};
use std::path::PathBuf;
use std::process::{Child, Command, Stdio};
use std::sync::atomic::{AtomicBool, AtomicI64, AtomicU64, Ordering};
use std::sync::{mpsc, Arc, Mutex};
use std::thread;
use std::time::{Duration, Instant};
use store::{Status, Store};

/// Fault injection for demos and tests (POST /api/fault, scenario "faults").
#[derive(Default)]
pub struct Faults {
    pub solver_hang: AtomicBool,
    pub solver_error: AtomicBool,
    pub studio_hang_until: Mutex<Option<Instant>>,
}

pub struct Controller {
    pub ladder: Ladder,
    pub advisor: Option<Advisor>,
    pub last_progress: Instant,
    pub started: Instant,
    /// the last cycle's planner timings, for the UI
    pub last: Value,
}

pub struct Shared {
    pub store: Mutex<Store>,
    pub recorder: Mutex<Option<Recorder>>,
    pub cmd: Mutex<Option<mpsc::Sender<String>>>,
    pub optimizer_on: AtomicBool,
    pub dry_run: AtomicBool,
    pub stop: AtomicBool,
    pub child: Mutex<Option<Child>>,
    pub ctl: Mutex<Controller>,
    pub faults: Faults,
    pub scenario_running: AtomicBool,
    pub args: Arc<Args>,
    pub host: Option<String>,
    pub battery: Value,
    pub manual_advisor: Mutex<manual_advisor::ManualAdvisor>,
    pub planning_action: Mutex<()>,
    pub latest_sample_at: Mutex<Option<Instant>>,
    link_pid: AtomicI64,
    link_seq: AtomicU64,
}

impl Shared {
    /// Stores and records one NDJSON line. Lines that are not JSON objects are ignored.
    pub fn ingest(&self, line: &str) {
        let Ok(v) = serde_json::from_str::<Value>(line) else { return };
        if !v.is_object() {
            return;
        }
        if v["type"] == "sample" { *self.latest_sample_at.lock().unwrap() = Some(Instant::now()); }
        manual_advisor::observe(self, &v);
        {
            let mut store = self.store.lock().unwrap();
            if let Err(e) = store.push(line, &v) { store.status.last_error = Some(e.to_string()); return; }
        }
        if let Some(r) = self.recorder.lock().unwrap().as_mut() {
            if let Err(e) = r.write(line, &v) {
                self.store.lock().unwrap().status.last_error = Some(format!("recording failed: {e}"));
            }
        }
    }

    pub fn host_record(&self, v: Value) {
        self.ingest(&v.to_string());
    }

    pub fn t_ns(&self) -> u64 {
        self.store.lock().unwrap().latest_t_ns()
    }

    /// Sends a command line to memgovctl. `quiet` lines (lease renewals) are not recorded.
    pub fn send_line(&self, line: &str, quiet: bool) -> Result<(), String> {
        let sent = match self.cmd.lock().unwrap().as_ref() {
            Some(tx) => tx.send(line.to_string()).map_err(|_| "link closed".to_string()),
            None => Err("no live link (replay mode or disconnected)".to_string()),
        };
        if !quiet {
            self.host_record(json!({"type": "command", "t_ns": self.t_ns(), "line": line, "sent": sent.is_ok(), "error": sent.as_ref().err()}));
        }
        sent
    }

    pub fn send_command(&self, line: &str) -> Result<(), String> {
        self.send_line(line, false)
    }

    pub fn studio_hung(&self) -> bool {
        matches!(*self.faults.studio_hang_until.lock().unwrap(), Some(t) if Instant::now() < t)
    }

    /// Status for the UI (merged into /api/records).
    pub fn control_json(&self) -> Value {
        let c = self.ctl.lock().unwrap();
        let now = c.started.elapsed().as_secs_f64();
        let hang_left = self.faults.studio_hang_until.lock().unwrap().map(|t| t.saturating_duration_since(Instant::now()).as_secs_f64()).filter(|s| *s > 0.0);
        json!({
            "ladder": c.ladder.to_json(now),
            "advisor": c.advisor.as_ref().map(|a| a.label.clone()),
            "advisor_hang": c.advisor.as_ref().map(|a| a.hang).unwrap_or(false),
            "external_advisor": self.manual_advisor.lock().unwrap().to_json(self.args.advisor_command.is_some()),
            "faults": {"solver_hang": self.faults.solver_hang.load(Ordering::Relaxed), "solver_error": self.faults.solver_error.load(Ordering::Relaxed),
                       "studio_hang_s": hang_left.map(|s| (s * 10.0).round() / 10.0)},
            "planning": self.optimizer_on.load(Ordering::Relaxed),
            "dry_run": self.dry_run.load(Ordering::Relaxed),
            "scenario_running": self.scenario_running.load(Ordering::Relaxed),
            "solver_engine": solver::ENGINE,
            "last": c.last,
        })
    }
}

pub struct Args {
    pub cmd: String,
    pub pos: Option<String>,
    pub host: Option<String>,
    pub user: String,
    pub port: u16,
    /// the target the caller asked for (qemu, bare-metal...); recorded next to what memgov detected
    pub target_profile: Option<String>,
    pub identity: Option<PathBuf>,
    pub known_hosts: Option<PathBuf>,
    pub ctl: String,
    pub record: Option<String>,
    pub sessions: PathBuf,
    pub optimizer: bool,
    pub dry_run: bool,
    pub interval_s: f64,
    pub reserve_mib: f64,
    pub http: String,
    pub duration_s: Option<f64>,
    pub open: bool,
    pub speed: f64,
    pub every_s: f64,
    pub session: Option<PathBuf>,
    pub advisor: Option<String>,
    pub advisor_command: Option<Vec<String>>,
    pub advisor_deadline_ms: u64,
    pub solver_deadline_ms: u64,
    pub retry_s: f64,
    pub battery: Option<PathBuf>,
    pub only: Vec<String>,
    pub modes: Option<Vec<String>>,
    pub repeats: usize,
    /// battery: run every scenario for this long instead of its own duration
    pub seconds: Option<f64>,
    pub json: bool,
    pub raw: Vec<String>,
}

fn usage() -> ! {
    eprintln!("SSH options: --identity <path> --known-hosts <path>\nExternal AI (paused until Ask AI once): --advisor-command <JSON argv array> --advisor-deadline-ms 30000");
    eprintln!(
        "usage:\n  memgov-studio live --host <ip> [--user root] [--port 22] [--target-profile qemu|bare-metal] [--ctl <path>] [--record <name>] [--sessions <dir>]\n                     [--no-optimizer] [--dry-run] [--interval <s>] [--reserve-mib <n>] [--advisor mock|<cmd>]\n                     [--advisor-deadline-ms <n>] [--solver-deadline-ms <n>] [--retry-s <s>] [--http <addr>] [--duration <s>] [--open]\n  memgov-studio battery --host <ip> [--only a,b] [--modes managed,baseline] [--repeat 1..100] [--seconds <s>] [--battery <file>] [--open]\n  memgov-studio replay <session> [--speed <x>] [--optimizer] [--http <addr>] [--open]\n  memgov-studio optimize <session> [--every <s>]\n  memgov-studio bench [--json]\n  memgov-studio plms <memgov.conf> [--session <dir>]\n  memgov-studio report <session>... [--json]\n  memgov-studio verify <scenario-session>... [--json]\n  memgov-studio capacity <sweep-dir>... [--scenario ram-contract] [--reference static] [--target adaptive] [--json]\n  memgov-studio advisor-mock"
    );
    std::process::exit(2)
}

fn parse_args() -> Args {
    let raw: Vec<String> = std::env::args().collect();
    parse_args_from(raw)
}

fn parse_args_from(raw: Vec<String>) -> Args {
    let mut a = Args {
        cmd: raw.get(1).cloned().unwrap_or_default(),
        pos: None,
        host: std::env::var("MEMGOV_HOST").ok(),
        user: "root".into(),
        port: 22,
        target_profile: std::env::var("MEMGOV_TARGET_PROFILE").ok().filter(|s| !s.is_empty()),
        identity: None,
        known_hosts: None,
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
        advisor: None,
        advisor_command: None,
        advisor_deadline_ms: 2000,
        solver_deadline_ms: 1500,
        retry_s: 10.0,
        battery: None,
        only: vec![],
        modes: None,
        repeats: 1,
        seconds: None,
        json: false,
        raw: raw.clone(),
    };
    if matches!(a.cmd.as_str(), "report" | "verify" | "capacity" | "advisor-mock") {
        return a; // report takes several session paths and --json; read from `raw`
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
            "--target-profile" => a.target_profile = Some(val()),
            "--identity" => a.identity = Some(PathBuf::from(val())),
            "--known-hosts" => a.known_hosts = Some(PathBuf::from(val())),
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
            "--advisor" => a.advisor = Some(val()).filter(|s| s != "off"),
            "--advisor-command" => {
                let command: Vec<String> = serde_json::from_str(&val()).unwrap_or_else(|_| usage());
                if command.is_empty() || command[0].is_empty() || command.iter().any(|s| s.contains('\0')) { usage(); }
                a.advisor_command = Some(command);
            }
            "--advisor-deadline-ms" => a.advisor_deadline_ms = val().parse().unwrap_or_else(|_| usage()),
            "--solver-deadline-ms" => a.solver_deadline_ms = val().parse().unwrap_or_else(|_| usage()),
            "--retry-s" => a.retry_s = val().parse().unwrap_or_else(|_| usage()),
            "--battery" => a.battery = Some(PathBuf::from(val())),
            "--only" => a.only = val().split(',').map(|s| s.trim().to_string()).filter(|s| !s.is_empty()).collect(),
            "--modes" => a.modes = Some(val().split(',').map(|s| s.trim().to_string()).collect()),
            "--repeat" if a.cmd == "battery" => a.repeats = val().parse().ok().filter(|n| (1..=100).contains(n)).unwrap_or_else(|| usage()),
            "--json" => a.json = true,
            "--seconds" => a.seconds = Some(val().parse::<f64>().ok().filter(|s| s.is_finite() && *s >= 1.0).unwrap_or_else(|| usage())),
            s if !s.starts_with("--") && a.pos.is_none() => a.pos = Some(s.to_string()),
            _ => usage(),
        }
        i += 1;
    }
    if a.cmd == "replay" {
        a.optimizer = explicit_optimizer;
    }
    // External programs are always user-triggered. Legacy command strings are
    // accepted for compatibility; JSON argv preserves spaces without a shell.
    if let Some(spec) = a.advisor.as_ref().filter(|s| s.as_str() != "mock") {
        if a.advisor_command.is_none() { a.advisor_command = Some(spec.split_whitespace().map(str::to_string).collect()); }
        a.advisor = None;
    }
    if a.advisor_command.is_some() && !raw.iter().any(|s| s == "--advisor-deadline-ms") {
        a.advisor_deadline_ms = 30000;
    }
    a
}

pub fn git_commit() -> Option<String> {
    let out = Command::new("git").args(["rev-parse", "HEAD"]).output().ok()?;
    out.status.success().then(|| String::from_utf8_lossy(&out.stdout).trim().to_string())
}

/// The ssh invocation for the target. MEMGOV_SSH_CONFIG names an OpenSSH config file (written by
/// scripts/target.ps1 for a QEMU guest: its port, host key and identity); without it ssh uses
/// the user's own configuration. --port is passed only when it is not the default 22, so that the
/// config's Port applies.
pub fn ssh_command(a: &Args, user: &str, host: &str, remote: &str) -> Command {
    let mut c = Command::new("ssh");
    c.env_remove("OPENAI_API_KEY");
    if let Some(cfg) = std::env::var_os("MEMGOV_SSH_CONFIG").filter(|v| !v.is_empty()) {
        c.arg("-F").arg(cfg);
    }
    c.args([
        "-T", "-o", "BatchMode=yes", "-o", "ConnectTimeout=5", "-o", "ServerAliveInterval=5", "-o", "ServerAliveCountMax=3",
        "-o", "MACs=hmac-sha2-512", "-o", "LogLevel=ERROR",
    ]);
    if let Some(path) = &a.identity { c.arg("-i").arg(path).args(["-o", "IdentitiesOnly=yes"]); }
    if let Some(path) = &a.known_hosts {
        c.arg("-o").arg(format!("UserKnownHostsFile=\"{}\"", path.to_string_lossy().replace('\\', "/"))).args(["-o", "StrictHostKeyChecking=yes"]);
    }
    if a.port != 22 {
        c.arg("-p").arg(a.port.to_string());
    }
    c.arg(format!("{user}@{host}")).arg(remote);
    c
}

/// Bounds each remote command and propagates a failed transport or remote exit status.
pub fn ssh_run(a: &Args, user: &str, host: &str, remote: &str, timeout: Duration) -> Result<String, String> {
    let mut child = ssh_command(a, user, host, remote).stdin(Stdio::null()).stdout(Stdio::piped()).stderr(Stdio::piped()).spawn().map_err(|e| format!("cannot start ssh: {e}"))?;
    let mut out = child.stdout.take().unwrap();
    let mut err = child.stderr.take().unwrap();
    let t_out = thread::spawn(move || {
        let mut s = String::new();
        let _ = out.read_to_string(&mut s);
        s
    });
    let t_err = thread::spawn(move || {
        let mut s = String::new();
        let _ = err.read_to_string(&mut s);
        s
    });
    let t0 = Instant::now();
    let status = loop {
        if let Some(status) = child.try_wait().map_err(|e| e.to_string())? {
            break status;
        }
        if t0.elapsed() > timeout {
            let _ = child.kill();
            let _ = child.wait();
            return Err(format!("ssh {user}@{host} timed out after {} s: {remote}", timeout.as_secs()));
        }
        thread::sleep(Duration::from_millis(50));
    };
    let output = format!("{}{}", t_out.join().unwrap_or_default(), t_err.join().unwrap_or_default());
    if status.success() { Ok(output) } else { Err(format!("ssh {user}@{host}: {status}: {}", output.trim())) }
}

/// Keeps the SSH link up: reads NDJSON from memgovctl, writes commands to it, reconnects.
/// After a reconnect it asks for the last 256 records and drops the ones it already has, so a
/// restarted memgov's start event (with memgov-guard's note) is never missed.
fn link_loop(shared: Arc<Shared>, host: String) {
    let a = shared.args.clone();
    let mut first = true;
    while !shared.stop.load(Ordering::Relaxed) {
        let remote = format!("{} stream {} --commands", a.ctl, if first { 0 } else { 256 });
        first = false;
        let spawned = ssh_command(&a, &a.user, &host, &remote).stdin(Stdio::piped()).stdout(Stdio::piped()).stderr(Stdio::piped()).spawn();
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
            if let Ok(v) = serde_json::from_str::<Value>(&line) {
                if v["type"] == "hello" {
                    let pid = v["memgov_pid"].as_i64().unwrap_or(0);
                    if shared.link_pid.swap(pid, Ordering::Relaxed) != pid {
                        shared.link_seq.store(0, Ordering::Relaxed); // another memgov: take its whole backlog
                    }
                } else if let Some(seq) = v.get("seq").and_then(Value::as_u64) {
                    if seq <= shared.link_seq.load(Ordering::Relaxed) {
                        continue; // already seen before the reconnect
                    }
                    shared.link_seq.store(seq, Ordering::Relaxed);
                }
            }
            shared.ingest(&line);
        }
        shared.store.lock().unwrap().status.connected = false;
        *shared.cmd.lock().unwrap() = None;
        if let Some(mut c) = shared.child.lock().unwrap().take() {
            let _ = c.kill();
            let _ = c.wait();
        }
        shared.host_record(json!({"type": "link", "t_ns": shared.t_ns(), "state": "down"}));
        // What happened on the target? memgov-guard keeps a status line in RAM.
        if let Ok(out) = ssh_run(&a, "root", &host, "cat /dev/shmem/memgov-guard.status 2>/dev/null", Duration::from_secs(6)) {
            if let Some(line) = out.lines().find(|l| l.starts_with("{\"type\":\"guard\"")) {
                shared.ingest(line);
            }
        }
        if !shared.stop.load(Ordering::Relaxed) {
            thread::sleep(Duration::from_secs(2));
        }
    }
}

/// Planning settings for one observation: the reserve is --reserve-mib, raised to memgov's CRITICAL
/// exit level plus 16 MiB when that is higher.
fn settings(a: &Args, obs: &optimizer::Observation) -> Settings {
    Settings { horizon_s: 30, reserve_bytes: obs.reserve(a.reserve_mib * optimizer::MIB) }
}

/// The solver on its own thread with a deadline (and the fault flags applied).
fn run_solver(shared: &Arc<Shared>, obs: &optimizer::Observation) -> Result<Outcome, String> {
    let hang = shared.faults.solver_hang.load(Ordering::Relaxed);
    let error = shared.faults.solver_error.load(Ordering::Relaxed);
    let deadline = Duration::from_millis(shared.args.solver_deadline_ms);
    let reserve = settings(&shared.args, obs).reserve_bytes;
    let obs = obs.clone();
    let faults = shared.clone();
    control::run_with_deadline(deadline, move || {
        if hang {
            // injected fault: the solver does not answer while the fault stands (at most 30 s);
            // clearing it ends the hung call, as a solver that recovers would
            let t0 = Instant::now();
            while faults.faults.solver_hang.load(Ordering::Relaxed) && t0.elapsed() < Duration::from_secs(30) {
                thread::sleep(Duration::from_millis(100));
            }
        }
        if error {
            return Err("injected fault: solver error".into());
        }
        let s = Settings { horizon_s: 30, reserve_bytes: reserve };
        let t = Instant::now();
        let grid = optimizer::optimize(&obs, &s);
        let grid_us = t.elapsed().as_micros() as u64;
        let mut out = solver::solve(&obs, &s, &SolverConfig::default(), Some(&grid.best))?;
        out.stats["grid"] = json!({"best": grid.best.to_json(), "predicted": grid.best_result.to_json(), "candidates": grid.candidates, "elapsed_us": grid_us});
        Ok(out)
    })
}

/// The advisor (outside the controller lock: asking can take up to its deadline). The solver
/// checks the advisor's plan and overrules it when its own is clearly cheaper.
fn run_advisor(shared: &Arc<Shared>, obs: &optimizer::Observation) -> Result<Outcome, String> {
    let mut adv = shared.ctl.lock().unwrap().advisor.take().ok_or("no advisor configured")?;
    let s = settings(&shared.args, obs);
    let ms = optimizer::models(obs);
    let msg = advisor::observation_message(obs, &ms, &s);
    let t = Instant::now();
    let answer = adv.ask(&msg, Duration::from_millis(shared.args.advisor_deadline_ms));
    let advisor_ms = t.elapsed().as_secs_f64() * 1e3;
    shared.ctl.lock().unwrap().advisor = Some(adv);
    let (plan, explanation) = answer?;
    advisor::validate(obs, &ms, &plan)?;
    let current = Plan::keep(obs.tier_normal, obs.tier_background);
    let current_result = optimizer::simulate(obs, &ms, &current, &s, &current);
    let best_result = optimizer::simulate(obs, &ms, &plan, &s, &current);
    let mut out = Outcome {
        current,
        best: plan,
        current_result,
        best_result,
        candidates: 1,
        models: ms,
        planner: "advisor".into(),
        stats: json!({"explanation": explanation, "advisor_ms": (advisor_ms * 10.0).round() / 10.0}),
    };
    match run_solver(shared, obs) {
        Ok(check) => {
            let margin = (0.05 * out.best_result.cost).max(10.0);
            let overruled = check.best_result.cost < out.best_result.cost - margin;
            let note = json!({"solver_cost": (check.best_result.cost * 10.0).round() / 10.0, "advisor_cost": (out.best_result.cost * 10.0).round() / 10.0, "overruled": overruled});
            if overruled {
                let mut c = check;
                c.planner = "milp (overruled the advisor)".into();
                c.stats["advisor"] = json!({"plan": out.best.to_json(), "explanation": explanation, "check": note});
                out = c;
            } else {
                out.stats["solver_check"] = note;
                out.stats["milp"] = check.stats;
            }
        }
        Err(e) => out.stats["solver_check"] = json!({"error": e}),
    }
    Ok(out)
}

fn control_event(shared: &Shared, event: &str, from: Level, to: Level, reason: &str) {
    shared.host_record(json!({"type": "control", "t_ns": shared.t_ns(), "event": event, "from": from.name(), "to": to.name(), "level": to.name(), "label": to.label(), "reason": reason}));
}

/// One planning cycle on the ladder. Returns the optimizer record, if a planner produced a plan.
fn cycle(shared: &Arc<Shared>, guards: &mut Guards, started: Instant) -> Option<Value> {
    let (samples, start) = {
        let st = shared.store.lock().unwrap();
        (st.samples(), st.start_event())
    };
    if samples.len() < 6 {
        return None; // need a few seconds of history
    }
    let refs: Vec<&Value> = samples.iter().collect();
    let obs = optimizer::observe(&refs, start.as_ref(), 60.0)?;
    let live = shared.args.cmd == "live" || shared.args.cmd == "battery";
    let dry = shared.dry_run.load(Ordering::Relaxed) || !live;
    let now_s = started.elapsed().as_secs_f64();
    let t0 = Instant::now();

    // A probe of the level above, when one is due.
    let probe = shared.ctl.lock().unwrap().ladder.probe_due(now_s);
    let mut outcome = None;
    if let Some(up) = probe {
        let r = if up == Level::Advisor { run_advisor(shared, &obs) } else { run_solver(shared, &obs) };
        let mut c = shared.ctl.lock().unwrap();
        match r {
            Ok(o) => {
                let (from, to) = c.ladder.recover(now_s, up);
                drop(c);
                control_event(shared, "recovered", from, to, &format!("{} answered again", up.label()));
                outcome = Some(o);
            }
            Err(e) => {
                c.ladder.probe_failed(now_s, &e);
                drop(c);
                shared.host_record(json!({"type": "control", "t_ns": shared.t_ns(), "event": "probe_failed", "level": up.name(), "reason": e}));
            }
        }
    }
    // The active level.
    while outcome.is_none() {
        let active = shared.ctl.lock().unwrap().ladder.active;
        let r = match active {
            Level::Advisor => run_advisor(shared, &obs),
            Level::Solver => run_solver(shared, &obs),
            Level::Rules | Level::Plain => break,
        };
        match r {
            Ok(o) => outcome = Some(o),
            Err(e) => {
                let (from, to) = shared.ctl.lock().unwrap().ladder.fail(now_s, &e);
                control_event(shared, "fallback", from, to, &e);
                if to == Level::Rules && live && !dry {
                    // step back explicitly: memgov undoes our tiers and caps at once
                    let _ = shared.send_line(&format!("lease 0 holder={} mode={}", lease_holder(&shared.args), from.name()), false);
                }
            }
        }
    }
    if let Some(ref mut baseline) = outcome {
        manual_advisor::cycle(shared, &obs, samples.last().unwrap(), baseline);
    }
    let level = shared.ctl.lock().unwrap().ladder.active;
    let elapsed_us = t0.elapsed().as_micros() as u64;
    {
        let mut c = shared.ctl.lock().unwrap();
        c.last_progress = Instant::now();
        c.last = json!({"level": level.name(), "elapsed_us": elapsed_us, "planner": outcome.as_ref().map(|o| o.planner.clone()),
                        "solve_ms": outcome.as_ref().and_then(|o| o.stats["solve_ms"].as_f64().or(o.stats["milp"]["solve_ms"].as_f64()))});
    }
    let Some(out) = outcome else {
        shared.host_record(json!({"type": "control", "t_ns": obs.t_ns, "event": "status", "level": level.name(), "label": level.label()}));
        return None;
    };
    let external = out.planner == "advisor-external";
    // Serialize sends with Planning off, so its lease release follows all earlier
    // planner commands and no in-flight solve can install a new cap afterward.
    let _action = shared.planning_action.lock().unwrap();
    if live && !shared.optimizer_on.load(Ordering::Relaxed) { return None; }
    let props = if external { vec![] } else { optimizer::proposals(&obs, &out) };
    let verdicts = guards.check(&obs, &props, now_s);
    let mut listed = Vec::new();
    if external {
        listed.push(json!({"target": "atomic live-plan", "command": "live-plan", "reason": "current identity and solver check", "verdict": manual_advisor::apply(shared, &obs, &out, dry)}));
    }
    for (p, v) in props.iter().zip(verdicts.iter()) {
        let verdict = match v {
            Verdict::Send if dry => "dry-run: not sent".to_string(),
            Verdict::Send => {
                let source = if out.planner == "advisor" { "advisor" } else { "solver" };
                let line = format!("{} source={source} reason={}", p.command, p.reason);
                match shared.send_command(&line) {
                    Ok(()) => "sent".to_string(),
                    Err(e) => format!("not sent: {e}"),
                }
            }
            Verdict::Reject(why) => format!("rejected by host guard: {why}"),
        };
        listed.push(json!({"target": p.target, "command": p.command, "reason": p.reason, "verdict": verdict}));
    }
    let s = settings(&shared.args, &obs);
    let rec = json!({
        "type": "optimizer",
        "t_ns": obs.t_ns,
        "level": level.name(),
        "planner": out.planner,
        "elapsed_us": elapsed_us,
        "candidates": out.candidates,
        "horizon_s": s.horizon_s,
        "reserve": s.reserve_bytes as u64,
        "current": out.current.to_json(),
        "best": out.best.to_json(),
        "predicted": {"current": out.current_result.to_json(), "best": out.best_result.to_json()},
        "stats": out.stats,
        "models": out.models.iter().map(optimizer::Model::to_json).collect::<Vec<_>>(),
        "proposals": listed,
        "dry_run": dry,
    });
    shared.host_record(rec.clone());
    Some(rec)
}

fn new_shared(status: Status, a: Arc<Args>, battery: Value) -> Arc<Shared> {
    let top = if a.advisor.is_some() { Level::Advisor } else { Level::Solver };
    let advisor = a.advisor.as_deref().map(Advisor::new);
    Arc::new(Shared {
        store: Mutex::new(Store::new(status)),
        recorder: Mutex::new(None),
        cmd: Mutex::new(None),
        optimizer_on: AtomicBool::new(a.optimizer),
        dry_run: AtomicBool::new(a.dry_run),
        stop: AtomicBool::new(false),
        child: Mutex::new(None),
        ctl: Mutex::new(Controller { ladder: Ladder::new(top, a.retry_s), advisor, last_progress: Instant::now(), started: Instant::now(), last: json!({}) }),
        faults: Faults::default(),
        scenario_running: AtomicBool::new(false),
        host: a.host.clone(),
        args: a,
        battery,
        manual_advisor: Mutex::new(manual_advisor::ManualAdvisor::default()),
        planning_action: Mutex::new(()),
        latest_sample_at: Mutex::new(None),
        link_pid: AtomicI64::new(0),
        link_seq: AtomicU64::new(0),
    })
}

/// Turns the advisor slot on (`Some("mock")` or a command) or back to what the command line asked
/// for (`None`). With `reset` the ladder restarts at its top.
pub fn set_advisor(shared: &Arc<Shared>, spec: Option<&str>, reset: bool) {
    let mut c = shared.ctl.lock().unwrap();
    match spec.or(shared.args.advisor.as_deref()) {
        Some(s) if c.advisor.is_none() => c.advisor = Some(Advisor::new(s)),
        Some(_) => {}
        None => c.advisor = None,
    }
    let top = if c.advisor.is_some() { Level::Advisor } else { Level::Solver };
    if reset || c.ladder.top != top {
        c.ladder = Ladder::new(top, shared.args.retry_s);
    }
}

pub fn reset_ladder(shared: &Arc<Shared>) {
    let mut c = shared.ctl.lock().unwrap();
    let top = c.ladder.top;
    c.ladder = Ladder::new(top, shared.args.retry_s);
}

/// Fault injection: advisor-hang, solver-hang, solver-error, studio-hang [s], memgov-hang,
/// memgov-kill, clear.
pub fn apply_fault(shared: &Arc<Shared>, spec: &str) -> Result<String, String> {
    let mut it = spec.split_whitespace();
    let kind = it.next().unwrap_or("");
    let r = match kind {
        "advisor-hang" => {
            let mut c = shared.ctl.lock().unwrap();
            match c.advisor.as_mut() {
                Some(a) => {
                    a.set_hang(true);
                    Ok("the advisor stops answering".to_string())
                }
                None => Err("no advisor configured (start with --advisor mock or turn it on)".to_string()),
            }
        }
        "solver-hang" => {
            shared.faults.solver_hang.store(true, Ordering::Relaxed);
            Ok("the solver stops answering".into())
        }
        "solver-error" => {
            shared.faults.solver_error.store(true, Ordering::Relaxed);
            Ok("the solver returns an error".into())
        }
        "studio-hang" => {
            let s: f64 = it.next().and_then(|v| v.parse().ok()).unwrap_or(10.0f64).clamp(1.0, 120.0);
            *shared.faults.studio_hang_until.lock().unwrap() = Some(Instant::now() + Duration::from_secs_f64(s));
            Ok(format!("controller and lease heartbeat stopped for {s} s (simulated studio hang)"))
        }
        "memgov-hang" => shared.send_command("fault hang-memgov").map(|_| "SIGSTOP to memgov; memgov-guard should recover".to_string()),
        "memgov-kill" => shared.send_command("fault kill-memgov").map(|_| "SIGKILL to memgov; memgov-guard should recover".to_string()),
        "clear" => {
            shared.faults.solver_hang.store(false, Ordering::Relaxed);
            shared.faults.solver_error.store(false, Ordering::Relaxed);
            *shared.faults.studio_hang_until.lock().unwrap() = None;
            if let Some(a) = shared.ctl.lock().unwrap().advisor.as_mut() {
                a.set_hang(false);
            }
            Ok("faults cleared; levels come back at their next probe".into())
        }
        _ => Err(format!("unknown fault \"{spec}\"")),
    };
    shared.host_record(json!({"type": "fault", "t_ns": shared.t_ns(), "fault": spec, "ok": r.is_ok(), "result": r.as_ref().map(|s| s.clone()).unwrap_or_else(|e| e.clone())}));
    r
}

fn start_ui(shared: &Arc<Shared>, addr: &str, open: bool) -> thread::JoinHandle<()> {
    let listener = match http::bind(addr) {
        Ok(l) => l,
        Err(e) => {
            // Recording and planning keep working without the UI.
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

/// The planning loop and the lease heartbeat.
fn lease_holder(a: &Args) -> &'static str {
    if a.advisor_command.is_some() { "ai-live" } else { "studio" }
}

fn spawn_controller(shared: &Arc<Shared>) {
    let s = shared.clone();
    thread::spawn(move || {
        let mut guards = Guards::new();
        let started = s.ctl.lock().unwrap().started;
        while !s.stop.load(Ordering::Relaxed) {
            thread::sleep(Duration::from_secs_f64(s.args.interval_s.max(1.0)));
            while s.studio_hung() {
                thread::sleep(Duration::from_millis(100)); // simulated hang: no planning, no heartbeat
            }
            if s.optimizer_on.load(Ordering::Relaxed) {
                cycle(&s, &mut guards, started);
            }
        }
    });
    if shared.args.cmd == "replay" {
        return;
    }
    let s = shared.clone();
    thread::spawn(move || {
        while !s.stop.load(Ordering::Relaxed) {
            thread::sleep(Duration::from_secs(1));
            manual_advisor::monitor(&s);
            if s.studio_hung() || s.dry_run.load(Ordering::Relaxed) || !s.optimizer_on.load(Ordering::Relaxed) {
                continue;
            }
            let (holds, mode, fresh) = {
                let c = s.ctl.lock().unwrap();
                (c.ladder.holds_lease(), c.ladder.active.name(), c.last_progress.elapsed().as_secs_f64() < s.args.interval_s * 3.0 + 5.0)
            };
            let _action = s.planning_action.lock().unwrap();
            if holds && fresh && s.optimizer_on.load(Ordering::Relaxed) {
                let _ = s.send_line(&format!("lease 3000 holder={} mode={mode}", lease_holder(&s.args)), true);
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

fn load_battery(a: &Args) -> Value {
    scenario::load(a.battery.as_deref()).unwrap_or_else(|e| {
        eprintln!("memgov-studio: {e}");
        std::process::exit(2)
    })
}

fn start_live(a: Arc<Args>) -> (Arc<Shared>, String) {
    let host = a.host.clone().unwrap_or_else(|| {
        eprintln!("memgov-studio: --host is required (or set MEMGOV_HOST)");
        std::process::exit(2)
    });
    let target = format!("{}@{}:{}", a.user, host, a.port);
    let status = Status { mode: "live".into(), target: target.clone(), optimizer: a.optimizer, dry_run: a.dry_run, ..Default::default() };
    let battery = load_battery(&a);
    let shared = new_shared(status, a.clone(), battery);
    if let Some(name) = &a.record {
        let meta = json!({
            "tool": "memgov-studio", "version": env!("CARGO_PKG_VERSION"), "mode": "live", "target": target, "memgovctl": a.ctl,
            "created_utc": session::utc_stamp(session::now_unix()), "args": a.raw, "git_commit": git_commit(),
            "target_profile": a.target_profile,
            "planning": {"enabled": a.optimizer, "interval_s": a.interval_s, "horizon_s": 30, "reserve_mib": a.reserve_mib, "dry_run": a.dry_run,
                         "advisor": a.advisor, "solver": solver::ENGINE},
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
        let h = host.clone();
        thread::spawn(move || link_loop(s, h));
    }
    spawn_controller(&shared);
    (shared, host)
}

fn live(a: Arc<Args>) {
    let (shared, _host) = start_live(a.clone());
    let ui = start_ui(&shared, &a.http, a.open);
    if let Some(d) = a.duration_s {
        thread::sleep(Duration::from_secs_f64(d));
        let n = shared.store.lock().unwrap().len();
        finish(&shared, json!({"stopped": "duration", "duration_s": d, "records_seen": n}));
        std::process::exit(0);
    }
    let _ = ui.join();
}

/// Runs the scenario battery on the VM with the live view open, then prints the results.
fn battery(a: Arc<Args>) {
    let definitions = load_battery(&a);
    let list: Vec<_> = definitions["scenarios"].as_array().unwrap().iter().filter(|s| a.only.is_empty() || a.only.iter().any(|o| s["name"] == o.as_str())).collect();
    if list.is_empty() || a.only.iter().any(|name| scenario::find(&definitions, name).is_none()) {
        eprintln!("memgov-studio: unknown or empty scenario selection: {}", a.only.join(","));
        std::process::exit(2);
    }
    let schedule: Vec<_> = list.into_iter().map(|sc| {
        let jobs = experiment::schedule(sc, a.modes.as_deref(), a.repeats).unwrap_or_else(|e| { eprintln!("{e}"); std::process::exit(2) });
        (sc, jobs)
    }).collect();
    let (shared, host) = start_live(a.clone());
    let _ui = start_ui(&shared, &a.http, a.open);
    let mut results = Vec::new();
    for (sc, jobs) in schedule {
        for (round, mode) in jobs {
            let mut sc = sc.clone();
            if sc["alternate_starts"] == true && round % 2 == 0 {
                let jobs = sc["workloads"].as_array_mut().unwrap();
                let delays: Vec<_> = jobs.iter().rev().map(|w| w["start_s"].as_u64().unwrap_or(0)).collect();
                for (w, delay) in jobs.iter_mut().zip(delays) { w["start_s"] = json!(delay); }
            }
            println!("memgov-studio: round {round}/{}: scenario {} ({mode}): {}", a.repeats, sc["name"].as_str().unwrap_or(""), sc["title"].as_str().unwrap_or(""));
            let _ = std::io::stdout().flush();
            match scenario::run(&shared, &a, &host, &shared.battery, &sc, &mode) {
                Ok(mut r) => {
                    r["round"] = json!(round);
                    r["paired_spec"] = sc["paired"].clone();
                    let verdict = if r["judged"] != true { "recorded" } else if r["pass"] == true { "PASS" } else { "FAIL" };
                    println!("  -> {verdict} ({})", r["session"].as_str().unwrap_or(""));
                    results.push(r);
                }
                Err(e) => {
                    println!("  -> ERROR: {e}");
                    results.push(json!({"name": sc["name"], "mode": mode, "round":round, "error": e, "pass": false, "paired_spec": sc["paired"]}));
                }
            }
            let _ = std::io::stdout().flush();
            thread::sleep(Duration::from_secs(2));
        }
    }
    let pairs = experiment::paired(&results);
    let mut md = scenario::markdown(&results);
    for r in results.iter().filter(|r| r["summary"]["ota_ram"].is_object()) {
        let ram = &r["summary"]["ota_ram"];
        md.push_str(&format!("\nOTA round {}: whole {} B / streamed {} B = {:.2}x private RAM, {:.2}% saved.\n",
            r["round"], ram["whole"]["private_bytes"], ram["stream"]["private_bytes"],
            ram["private_factor"].as_f64().unwrap(), ram["saved_percent"].as_f64().unwrap()));
    }
    md.push_str(&experiment::markdown(&pairs));
    println!("\n{md}");
    let dir = a.sessions.join(format!("{}-battery", session::utc_stamp(session::now_unix())));
    let saved = (|| -> std::io::Result<()> {
        std::fs::create_dir_all(&dir)?;
        std::fs::write(dir.join("battery.md"), &md)?;
        let slim: Vec<Value> = results.iter().map(|r| json!({"name": r["name"], "mode": r["mode"], "judged": r["judged"], "round":r["round"], "pass": r["pass"], "error": r.get("error"),
            "total_bytes": r["summary"]["total_bytes"], "ram_scale": r["ram_scale"], "results": r["results"], "session": r["session"]})).collect();
        std::fs::write(dir.join("battery.json"), serde_json::to_vec_pretty(&slim)?)?;
        std::fs::write(dir.join("paired.json"), serde_json::to_vec_pretty(&pairs)?)?;
        println!("memgov-studio: battery results in {}", dir.display());
        Ok(())
    })();
    if let Err(e) = &saved { eprintln!("failed to save battery results: {e}"); }
    let names = scenario::all_names(&shared.battery);
    let _ = ssh_run(&a, "root", &host, &format!("for p in memgov-guard memgov {}; do slay -s TERM $p >/dev/null 2>&1; done; sleep 1; rm -f /dev/shmem/memgov.state", names.join(" ")), Duration::from_secs(30));
    finish(&shared, json!({"stopped": "battery"}));
    let failed = results.iter().any(|r| r["pass"] != true) || pairs.iter().any(|g| g["pass"] == false);
    std::process::exit(if failed || saved.is_err() { 1 } else { 0 });
}

fn replay(a: Arc<Args>) {
    let dir = PathBuf::from(a.pos.clone().unwrap_or_else(|| usage()));
    let status = Status { mode: "replay".into(), target: dir.display().to_string(), optimizer: a.optimizer, ..Default::default() };
    let battery = load_battery(&a);
    let shared = new_shared(status, a.clone(), battery);
    {
        let s = shared.clone();
        let speed = a.speed.max(0.01);
        thread::spawn(move || {
            let mut last_t = 0u64;
            let result = (|| -> std::io::Result<()> {
                let mut reader = session::Reader::open(&dir)?;
                while !s.stop.load(Ordering::Relaxed) {
                    let Some((line, t)) = reader.next()? else { break };
                    let delay = unsafe { native::mgs_replay_delay(last_t, t, speed) };
                    thread::sleep(Duration::from_millis(delay));
                    last_t = last_t.max(t);
                    s.ingest(&line);
                }
                Ok(())
            })();
            if let Err(e) = result { s.store.lock().unwrap().status.last_error = Some(format!("replay failed: {e}")); }
            s.store.lock().unwrap().status.replay_done = true;
        });
    }
    if a.optimizer {
        spawn_controller(&shared);
    }
    let ui = start_ui(&shared, &a.http, a.open);
    if let Some(d) = a.duration_s {
        thread::sleep(Duration::from_secs_f64(d));
        std::process::exit(0);
    }
    let _ = ui.join();
}

/// Runs the planners over a recording, as if live, and prints one line per cycle.
fn optimize_offline(a: Arc<Args>) {
    let dir = PathBuf::from(a.pos.clone().unwrap_or_else(|| usage()));
    let lines = session::read_stream(&dir).unwrap_or_else(|e| {
        eprintln!("memgov-studio: cannot read {}: {e}", dir.display());
        std::process::exit(1)
    });
    let battery = load_battery(&a);
    let shared = new_shared(Status { mode: "offline".into(), ..Default::default() }, a.clone(), battery);
    let mut guards = Guards::new();
    let mut next_t = 0u64;
    let mut first_t = 0u64;
    let mut cycles = 0;
    for line in lines {
        let Ok(v) = serde_json::from_str::<Value>(&line) else { continue };
        if matches!(v.get("type").and_then(Value::as_str), Some("optimizer" | "command" | "control" | "fault")) {
            continue; // re-decide, do not reuse the recorded decisions
        }
        if let Err(e) = shared.store.lock().unwrap().push(&line, &v) {
            eprintln!("memgov-studio: {e}"); std::process::exit(1);
        }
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
        let started = Instant::now() - Duration::from_secs_f64((t - first_t) as f64 / 1e9);
        if let Some(rec) = cycle(&shared, &mut guards, started) {
            cycles += 1;
            let p = &rec["predicted"];
            let props: Vec<String> = rec["proposals"].as_array().into_iter().flatten().map(|x| format!("{} [{}]", x["command"].as_str().unwrap_or(""), x["verdict"].as_str().unwrap_or(""))).collect();
            println!(
                "t={:7.1}s {} | tiers {}/{} -> {}/{} caps {} | min_free {} -> {} MiB | cost {} -> {} | {}{}",
                (t - first_t) as f64 / 1e9,
                rec["planner"].as_str().unwrap_or(""),
                rec["current"]["tier_normal"], rec["current"]["tier_background"],
                rec["best"]["tier_normal"], rec["best"]["tier_background"], rec["best"]["caps"],
                p["current"]["min_free"].as_u64().unwrap_or(0) / (1 << 20), p["best"]["min_free"].as_u64().unwrap_or(0) / (1 << 20),
                p["current"]["cost"], p["best"]["cost"],
                rec["stats"]["solve_ms"].as_f64().map(|m| format!("MILP {m} ms")).unwrap_or_default(),
                if props.is_empty() { String::new() } else { format!(" | {}", props.join("; ")) }
            );
        }
    }
    println!("{cycles} planning cycles");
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
        "battery" => battery(a),
        "replay" => replay(a),
        "optimize" => optimize_offline(a),
        "bench" => {
            let r = bench::run();
            if a.json {
                println!("{}", serde_json::to_string_pretty(&r).unwrap_or_default());
            } else {
                bench::print(&r);
            }
            if r.iter().flat_map(|c| c["rows"].as_array().into_iter().flatten()).any(|r| r.get("error").is_some()) {
                std::process::exit(1);
            }
        }
        "plms" => plms(&a),
        "advisor-mock" => advisor::run_mock(),
        "capacity" => std::process::exit(capacity::command(&a.raw)),
        "report" | "verify" => {
            let dirs: Vec<String> = a.raw.iter().skip(2).filter(|x| *x != "--json").cloned().collect();
            if dirs.is_empty() || dirs.iter().any(|d| d.starts_with("--")) {
                usage();
            }
            let as_json = a.raw.iter().any(|x| x == "--json");
            let ok = if a.cmd == "verify" {
                let rows: Vec<_> = dirs.iter().map(|d| scenario::verify(std::path::Path::new(d))
                    .unwrap_or_else(|e| json!({"name":d,"session":d,"error":e,"pass":false}))).collect();
                if as_json { println!("{}", serde_json::to_string_pretty(&rows).unwrap()); }
                else { print!("{}", scenario::markdown(&rows)); }
                rows.iter().all(|r| r["pass"] == true)
            } else { report::print_report(&dirs, as_json) };
            if !ok { std::process::exit(1); }
        }
        _ => usage(),
    }
}

#[cfg(test)]
mod connection_tests {
    use super::*;
    #[test]
    fn ssh_keeps_port_identity_and_pinned_host_file_as_arguments() {
        let a=parse_args_from(vec!["studio","live","--port","2232","--identity","C:/manual keys/id_ed25519","--known-hosts","C:/manual keys/known_hosts"]
            .into_iter().map(str::to_string).collect());
        let c=ssh_command(&a,"root","127.0.0.1","/tmp/manual/memgovctl stream --commands");
        let args:Vec<String>=c.get_args().map(|s| s.to_string_lossy().into_owned()).collect();
        assert!(args.windows(2).any(|p| p==["-i","C:/manual keys/id_ed25519"]));
        assert!(args.windows(2).any(|p| p==["-p","2232"]));
        assert!(args.contains(&"UserKnownHostsFile=\"C:/manual keys/known_hosts\"".into()));
        assert!(args.contains(&"StrictHostKeyChecking=yes".into()));
        assert!(!args.iter().any(|s| s.contains("StrictHostKeyChecking=no")));
        assert!(c.get_envs().any(|(k,v)| k=="OPENAI_API_KEY" && v.is_none()));
    }
    #[test]
    fn external_command_preserves_spaces_and_stays_off_the_probe_ladder() {
        let a=parse_args_from(vec!["studio".into(),"live".into(),"--advisor-command".into(),r#"["C:/Program Files/Python/python.exe","C:/my adapter/run.py"]"#.into()]);
        assert_eq!(a.advisor_command.as_ref().unwrap()[0],"C:/Program Files/Python/python.exe");
        assert_eq!(a.advisor_deadline_ms,30000);
        assert_eq!(lease_holder(&a),"ai-live");
        let s=new_shared(Status::default(),Arc::new(a),json!({}));
        assert!(s.ctl.lock().unwrap().advisor.is_none());
        assert_eq!(s.control_json()["external_advisor"]["requests"],0);
        assert_eq!(s.control_json()["external_advisor"]["status"],"paused");
    }
}
