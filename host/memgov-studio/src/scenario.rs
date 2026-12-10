//! Preloaded scenario battery (scenarios/battery.json, embedded in the executable).
//!
//! Running one scenario on the VM: stop leftovers, start memgov under memgov-guard with the
//! scenario's config (dry-run for a baseline), wait for the live link to see the new memgov, record
//! a session, start the workloads as qnxuser (each with its own start delay), inject the listed
//! faults on time, stop everything, copy the workload logs into the session and check the
//! expectations against the recorded numbers (report::summarize). The result goes into
//! scenario.json in the session and into the live view.
//!
//! RAM scaling: battery sizes are written for ram_scaling.reference_mib (1 GiB). On a target with
//! more RAM, a scenario marked scale_with_ram runs with its size arguments, the listed memgov
//! config keys and its expectations marked "scale" multiplied by total RAM / reference, so every
//! load is the same share of RAM as on the reference VM. The factor is recorded with the session.

use crate::{report, session, ssh_run, Args, Shared};
use serde_json::{json, Value};
use std::path::{Path, PathBuf};
use std::sync::atomic::Ordering;
use std::sync::Arc;
use std::thread;
use std::time::{Duration, Instant};

pub const EMBEDDED: &str = include_str!("../../../scenarios/battery.json");
const ROOT_DIR: &str = "/data/home/root/memgov";
const DEMO_DIR: &str = "memgov-demo"; // in qnxuser's home

pub fn load(path: Option<&Path>) -> Result<Value, String> {
    let text = match path {
        Some(p) => std::fs::read_to_string(p).map_err(|e| format!("cannot read {}: {e}", p.display()))?,
        None => EMBEDDED.to_string(),
    };
    let v: Value = serde_json::from_str(&text).map_err(|e| format!("bad battery file: {e}"))?;
    if !v["scenarios"].is_array() {
        return Err("battery file has no scenarios".into());
    }
    Ok(v)
}

pub fn find<'a>(battery: &'a Value, name: &str) -> Option<&'a Value> {
    battery["scenarios"].as_array()?.iter().find(|s| s["name"] == name)
}

/// Every workload name in the battery (to stop leftovers of any scenario).
pub fn all_names(battery: &Value) -> Vec<String> {
    let mut v: Vec<String> = battery["scenarios"]
        .as_array()
        .into_iter()
        .flatten()
        .flat_map(|s| s["workloads"].as_array().into_iter().flatten().filter_map(|w| w["name"].as_str().map(str::to_string)))
        .collect();
    v.sort();
    v.dedup();
    v
}

const MIB: f64 = 1024.0 * 1024.0;

/// Size factor for `sc` on a target with `total_bytes` of RAM: total / ram_scaling.reference_mib,
/// rounded down to 1/100, for scenarios marked scale_with_ram; 1 at or below the reference and
/// for scenarios with fixed sizes.
pub fn ram_scale(battery: &Value, sc: &Value, total_bytes: u64) -> f64 {
    if sc["scale_with_ram"] != true {
        return 1.0;
    }
    let reference = battery["ram_scaling"]["reference_mib"].as_f64().filter(|r| *r > 0.0).unwrap_or(1024.0) * MIB;
    let k = (total_bytes as f64 / reference * 100.0).floor() / 100.0;
    if k > 1.0 { k } else { 1.0 }
}

/// `sc` with its sizes multiplied by `k`: the value after each flag in ram_scaling.args and every
/// expectation marked "scale". The factor is kept as "ram_scale".
pub fn scale_scenario(battery: &Value, sc: &Value, k: f64) -> Value {
    let mut sc = sc.clone();
    if k == 1.0 {
        return sc;
    }
    let flags: Vec<&str> = battery["ram_scaling"]["args"].as_array().into_iter().flatten().filter_map(Value::as_str).collect();
    for w in sc["workloads"].as_array_mut().into_iter().flatten() {
        if let Some(args) = w["args"].as_array_mut() {
            for i in 1..args.len() {
                let is_size = args[i - 1].as_str().is_some_and(|f| flags.contains(&f));
                if let (true, Some(n)) = (is_size, args[i].as_str().and_then(|s| s.parse::<f64>().ok())) {
                    args[i] = json!(format!("{:.0}", (n * k).round()));
                }
            }
        }
    }
    for e in sc["expect"].as_array_mut().into_iter().flatten() {
        if e["scale"] == true {
            if let Some(v) = e["value"].as_f64() {
                e["value"] = json!((v * k).round() as u64);
            }
        }
    }
    sc["ram_scale"] = json!(k);
    sc
}

/// Target command that writes `scaled` next to `config` (in ROOT_DIR) with the memgov keys of
/// ram_scaling.config multiplied by `k`; a key the config does not set is added from its listed default.
fn scaled_config_command(battery: &Value, config: &str, scaled: &str, k: f64) -> Result<String, String> {
    let (mut prog, mut end) = (String::new(), String::new());
    for (i, (key, default)) in battery["ram_scaling"]["config"].as_object().into_iter().flatten().enumerate() {
        let default = default.as_f64().filter(|d| d.is_finite() && *d > 0.0);
        let Some(default) = default.filter(|_| shell_safe(key)) else { return Err(format!("invalid ram_scaling.config entry {key}")) };
        prog.push_str(&format!("$1==\"{key}\" {{ printf \"%s=%.0f\\n\", $1, $2*{k}; s{i}=1; next }} "));
        end.push_str(&format!("if (!s{i}) printf \"{key}=%.0f\\n\", {default}*{k}; "));
    }
    Ok(format!("cd {ROOT_DIR} && awk -F= '{prog}{{ print }} END {{ {end}}}' {config} > {scaled} && cat {scaled}"))
}

/// Total RAM of the target in bytes (/proc/vm/stats page_count times the page size).
fn target_ram(a: &Args, host: &str, to: Duration) -> Result<u64, String> {
    let out = ssh_run(a, "root", host, "grep page_count= /proc/vm/stats; getconf PAGESIZE 2>/dev/null || echo 4096", to)?;
    let mut lines = out.lines().map(str::trim).filter(|l| !l.is_empty());
    let pages = lines.next().and_then(|l| l.strip_prefix("page_count=")).and_then(|v| v.split_whitespace().next()).and_then(|v| match v.strip_prefix("0x") {
        Some(hex) => u64::from_str_radix(hex, 16).ok(),
        None => v.parse().ok(),
    });
    let page = lines.next().and_then(|l| l.parse::<u64>().ok()).filter(|p| *p > 0);
    match (pages, page) {
        (Some(n), Some(p)) if n > 0 => Ok(n * p),
        _ => Err(format!("cannot read the target's RAM size: {out}")),
    }
}

/// How one scenario mode runs. The three base modes are
///   baseline  memgov in dry-run: nothing is enforced
///   rules     memgov enforcing, host planning off
///   managed   memgov enforcing with host planning on the ladder (judged by default)
/// and a scenario may define its own modes as variants of a base mode, with their own memgov
/// configuration, workload variables ({name} in workload arguments) and whether the expectations
/// judge them:
///   "variants": {"static": {"as": "rules", "config": "memgov-static.conf", "vars": {"policy": "static"}, "judged": true}}
pub struct ModeSpec {
    pub base: String,
    pub config: String,
    pub vars: serde_json::Map<String, Value>,
    pub judged: bool,
}

fn shell_safe(s: &str) -> bool {
    !s.is_empty() && s.chars().all(|c| c.is_ascii_alphanumeric() || matches!(c, '.' | '_' | '-' | '/'))
}

pub fn mode_spec(sc: &Value, mode: &str) -> Result<ModeSpec, String> {
    let default_config = sc["config"].as_str().unwrap_or("memgov-battery.conf");
    let (base, config, vars, judged) = match sc["variants"].get(mode) {
        Some(v) => {
            let base = v["as"].as_str().ok_or_else(|| format!("scenario variant {mode} names no base mode (\"as\")"))?;
            let vars = v["vars"].as_object().cloned().unwrap_or_default();
            (base, v["config"].as_str().unwrap_or(default_config), vars, v["judged"].as_bool().unwrap_or(base == "managed"))
        }
        None => (mode, default_config, serde_json::Map::new(), mode == "managed"),
    };
    if !matches!(base, "baseline" | "rules" | "managed") {
        return Err(format!("unknown scenario mode: {mode}"));
    }
    if !shell_safe(config) {
        return Err(format!("invalid memgov config name for {mode}: {config}"));
    }
    for (k, v) in &vars {
        if !shell_safe(k) || !v.as_str().is_some_and(shell_safe) {
            return Err(format!("invalid workload variable {k} for {mode}"));
        }
    }
    Ok(ModeSpec { base: base.to_string(), config: config.to_string(), vars, judged })
}

/// Only cap event histograms are sparse. A missing measurement is unknown.
pub fn lookup(summary: &Value, path: &str) -> Option<f64> {
    let Some((map, key)) = path.split_once('.') else { return summary.get(path)?.as_f64() };
    let values = summary.get(map)?.as_object()?;
    match values.get(key) {
        Some(v) => v.as_f64(),
        None if matches!(map, "caps_by_class" | "caps_by_source") => Some(0.0),
        None if map == "caps_by_process" && summary["peak_private"].get(key)?.is_number() => Some(0.0),
        _ => None,
    }
}

pub fn evaluate(summary: &Value, expect: &[Value]) -> (bool, Vec<Value>) {
    let mut all = !expect.is_empty();
    let rows = expect
        .iter()
        .map(|e| {
            let metric = e["metric"].as_str().unwrap_or("");
            let want = e["value"].as_f64();
            let op = e.get("op").map(|v| v.as_str().unwrap_or("")).unwrap_or("==");
            let actual = lookup(summary, metric);
            let pass = match actual.zip(want) {
                None => false,
                Some((a, want)) => match op {
                    "==" => (a - want).abs() < 1e-9,
                    ">=" => a >= want,
                    "<=" => a <= want,
                    ">" => a > want,
                    "<" => a < want,
                    _ => false,
                },
            };
            all &= pass;
            json!({"metric": metric, "op": op, "value": want, "actual": actual, "pass": pass, "why": e["why"]})
        })
        .collect();
    (all, rows)
}

/// Both online judging and offline verification use the scenario definition saved with the run.
pub fn assess(sc: &Value, mode: &str, summary: &Value) -> Result<(bool, Vec<Value>), String> {
    let spec = mode_spec(sc, mode)?;
    let seconds = sc["seconds"].as_f64().filter(|s| s.is_finite() && *s > 0.0).ok_or("invalid scenario duration")?;
    if summary["samples"].as_u64().unwrap_or(0) < 2 || summary["duration_ns"].as_f64().unwrap_or(0.0) < seconds * 1e9 {
        return Err(format!("system samples do not span the requested {seconds} seconds"));
    }
    if summary["observed_dry_run"].as_bool() != Some(spec.base == "baseline") {
        return Err(format!("recorded enforcement does not match {mode} mode"));
    }
    let workloads = sc["workloads"].as_array().filter(|ws| !ws.is_empty()).ok_or("missing workloads")?;
    for w in workloads {
        let name = w["name"].as_str().ok_or("workload without a name")?;
        if summary["peak_private"].get(name).is_none() {
            return Err(format!("workload {name} was never observed"));
        }
        if name == "cluster" && summary["cluster_counter_source"] != "cluster.log" {
            return Err("missing terminal cluster.log for scenario".into());
        }
        if name == "cluster" {
            let available = (seconds - w["start_s"].as_f64().unwrap_or(0.0)).max(0.0);
            let args = w["args"].as_array().map(Vec::as_slice).unwrap_or_default();
            let seconds_arg = args.windows(2).find(|p| p[0] == "--seconds").and_then(|p| p[1].as_str());
            let requested = seconds_arg.and_then(|s| s.parse::<f64>().ok()).filter(|n| *n > 0.0).unwrap_or(seconds);
            // Two partial one-second reporting intervals and one interval of scheduling jitter.
            let expected_span = (available.min(requested) - 3.0).max(0.0);
            if summary["cluster_report_span_ns"].as_f64().unwrap_or(0.0) < expected_span * 1e9 {
                return Err("cluster reports ended before the requested workload duration".into());
            }
        }
    }
    if spec.judged {
        let expect = sc["expect"].as_array().filter(|v| !v.is_empty()).ok_or("missing expectations for a judged mode")?;
        if expect.iter().any(|e| matches!(e["metric"].as_str(), Some("time_critical_ns" | "time_low_ns")))
            && summary["time_unobserved_ns"].as_u64() != Some(0) {
            return Err("pressure duration needs a known sampling interval and continuous system samples".into());
        }
        Ok(evaluate(summary, expect))
    } else {
        Ok((true, vec![]))
    }
}

pub fn verify(dir: &Path) -> Result<Value, String> {
    let meta: Value = serde_json::from_slice(&std::fs::read(dir.join("meta.json")).map_err(|e| e.to_string())?)
        .map_err(|e| format!("invalid meta.json: {e}"))?;
    let sc = &meta["scenario"];
    let mode = meta["scenario_mode"].as_str().ok_or("missing scenario_mode")?;
    let summary = report::summarize(dir).map_err(|e| e.to_string())?;
    let (pass, rows) = assess(sc, mode, &summary)?;
    Ok(json!({"session":dir, "name":sc["name"], "mode":mode, "pass":pass, "results":rows, "ram_scale":sc["ram_scale"]}))
}

fn note(shared: &Shared, state: &str, extra: Value) {
    let t = shared.store.lock().unwrap().latest_t_ns();
    let mut v = json!({"type": "scenario", "t_ns": t, "state": state});
    if let (Some(o), Some(e)) = (v.as_object_mut(), extra.as_object()) {
        for (k, x) in e {
            o.insert(k.clone(), x.clone());
        }
    }
    shared.host_record(v);
}

fn workload_command(sc: &Value, vars: &serde_json::Map<String, Value>) -> String {
    let seconds = format!("{:.0}", sc["seconds"].as_f64().unwrap_or(60.0));
    let fill = |a: &str| {
        let mut a = a.replace("{seconds}", &seconds);
        for (k, v) in vars {
            a = a.replace(&format!("{{{k}}}"), v.as_str().unwrap_or(""));
        }
        a
    };
    let mut cmd = format!("cd {DEMO_DIR} || exit 1; ");
    for w in sc["workloads"].as_array().into_iter().flatten() {
        let name = w["name"].as_str().unwrap_or("");
        let args: Vec<String> = w["args"].as_array().into_iter().flatten().filter_map(Value::as_str).map(fill).collect();
        let start = w["start_s"].as_f64().unwrap_or(0.0);
        // each workload detached from the ssh session, logging to /tmp (on disk on this VM)
        cmd.push_str(&format!("(nohup sh -c 'sleep {start}; exec ./{name} {}' > /tmp/memgov-sc-{name}.log 2>&1 < /dev/null &); ", args.join(" ")));
    }
    cmd.push_str("echo started");
    cmd
}

fn stop_command(names: &[String]) -> String {
    format!("for p in memgov-guard memgov {}; do slay -s TERM $p >/dev/null 2>&1; done; sleep 1; i=0; while [ $i -lt 15 ] && pidin -F %N | grep -qE '^({})$'; do sleep 1; i=$((i+1)); done; rm -f /dev/shmem/memgov.state; grep pages_free /proc/vm/stats",
            names.join(" "), names.join("|"))
}

/// Runs one scenario in `mode`. Needs the live link (`live` or `battery`).
///   managed   memgov enforcing, host planning on the ladder (expectations are checked)
///   rules     memgov enforcing, host planning off: what memgov's own rules achieve (recorded)
///   baseline  memgov in dry-run: nothing is enforced (recorded)
pub fn run(shared: &Arc<Shared>, a: &Args, host: &str, battery: &Value, sc: &Value, mode: &str) -> Result<Value, String> {
    let name = sc["name"].as_str().ok_or("scenario without a name")?.to_string();
    let mut sc = sc.clone();
    if let Some(s) = a.seconds {
        sc["seconds"] = json!(s); // the command line overrides the scenario's duration
    }
    let sc = &sc;
    let seconds = sc["seconds"].as_f64().unwrap_or(60.0);
    let spec = mode_spec(sc, mode)?;
    let config = spec.config.as_str();
    let baseline = spec.base == "baseline";
    let judged = spec.judged;
    let planning_before = {
        let _action = shared.planning_action.lock().unwrap();
        shared.scenario_running.store(true, Ordering::Relaxed);
        crate::manual_advisor::withdraw(shared);
        shared.optimizer_on.swap(false, Ordering::Relaxed)
    };
    let names = all_names(battery);
    let to = Duration::from_secs(40);
    let mut owns_recorder = false;
    let result = (|| -> Result<Value, String> {
        let total = target_ram(a, host, to)?;
        let ram_k = ram_scale(battery, sc, total);
        let scaled = scale_scenario(battery, sc, ram_k);
        let sc = &scaled;
        note(shared, "preparing", json!({"name": name, "mode": mode, "title": sc["title"], "description": sc["description"], "seconds": seconds, "expect": sc["expect"], "faults": sc["faults"]}));
        crate::apply_fault(shared, "clear")?;
        crate::set_advisor(shared, if sc["advisor"] == true { Some("mock") } else { None }, true);
        ssh_run(a, "root", host, &stop_command(&names), to)?;
        let ram_config = format!("ram-{config}");
        let config = if ram_k > 1.0 && battery["ram_scaling"]["config"].as_object().is_some_and(|m| !m.is_empty()) {
            ssh_run(a, "root", host, &scaled_config_command(battery, config, &ram_config, ram_k)?, to)?;
            ram_config.as_str()
        } else {
            config
        };
        shared.dry_run.store(baseline, Ordering::Relaxed);
        shared.optimizer_on.store(spec.base != "rules", Ordering::Relaxed);
        let start = format!("cd {ROOT_DIR}; (nohup ./memgov-guard -- ./memgov -c {config}{} > /tmp/memgov-guard.log 2>&1 < /dev/null &); sleep 1; ./memgovctl status",
                            if baseline { " -n" } else { "" });
        let out = ssh_run(a, "root", host, &start, to)?;
        let hello: Value = out.lines().find(|l| l.contains("\"hello\"")).and_then(|l| serde_json::from_str(l).ok()).ok_or_else(|| format!("memgov did not start: {out}"))?;
        let pid = hello["memgov_pid"].as_i64().unwrap_or(0);
        if hello["total"].as_u64().is_some_and(|t| t != total) {
            return Err(format!("memgov reports {} bytes of RAM, /proc/vm/stats {total}", hello["total"]));
        }
        // the link reconnects by itself; wait until it streams from this memgov
        let t0 = Instant::now();
        loop {
            {
                let st = shared.store.lock().unwrap();
                let streaming = st.hello.as_ref().and_then(|h| h["memgov_pid"].as_i64()) == Some(pid);
                let started = st.start_event.as_ref().and_then(|e| e["pid"].as_i64()) == Some(pid);
                if st.status.connected && streaming && (started || t0.elapsed() > Duration::from_secs(8)) {
                    break; // normally the start event (config) arrives with the backlog; do not wait forever for it
                }
            }
            if t0.elapsed() > Duration::from_secs(20) {
                return Err("the live link did not pick up the new memgov within 20 s".into());
            }
            thread::sleep(Duration::from_millis(200));
        }
        crate::reset_ladder(shared);
        let meta = json!({
            "tool": "memgov-studio", "version": env!("CARGO_PKG_VERSION"), "mode": "scenario", "scenario": sc, "scenario_mode": mode,
            "target": format!("{}@{}:{}", a.user, host, a.port), "created_utc": session::utc_stamp(session::now_unix()), "git_commit": crate::git_commit(),
            // what the caller asked for, and what memgov found itself running on (memgov-identify)
            "target_profile": a.target_profile, "platform": hello.get("platform").cloned().unwrap_or(Value::Null),
            "working_tree_dirty": std::process::Command::new("git").args(["status", "--porcelain"]).output().ok()
                .filter(|out| out.status.success()).map(|out| !out.stdout.is_empty()),
            "planning": {"engine": crate::solver::ENGINE, "interval_s": a.interval_s, "reserve_mib": a.reserve_mib},
            "ram": {"total_bytes": total, "reference_mib": battery["ram_scaling"]["reference_mib"], "scale": ram_k, "memgov_config": config},
        });
        let rec = session::Recorder::create(&a.sessions, &format!("{name}-{mode}"), meta).map_err(|e| format!("cannot create the session: {e}"))?;
        let dir: PathBuf = rec.dir.clone();
        {
            let st = shared.store.lock().unwrap();
            let mut rec = rec;
            for v in [st.start_event.clone(), st.hello.clone()].into_iter().flatten() {
                let _ = rec.write(&v.to_string(), &v);
            }
            drop(st);
            shared.store.lock().unwrap().status.recording = Some(dir.display().to_string());
            *shared.recorder.lock().unwrap() = Some(rec);
            owns_recorder = true;
        }
        note(shared, "running", json!({"name": name, "mode": mode, "title": sc["title"], "description": sc["description"], "seconds": seconds, "expect": sc["expect"], "faults": sc["faults"], "session": dir.display().to_string()}));
        let started = Instant::now();
        ssh_run(a, "qnxuser", host, &workload_command(sc, &spec.vars), to)?;
        // faults on time (relative to the workload start)
        let mut faults: Vec<(f64, String)> = sc["faults"].as_array().into_iter().flatten().filter_map(|f| Some((f["at_s"].as_f64()?, f["fault"].as_str()?.to_string()))).collect();
        faults.sort_by(|x, y| x.0.partial_cmp(&y.0).unwrap_or(std::cmp::Ordering::Equal));
        for (at, fault) in faults {
            let wait = at - started.elapsed().as_secs_f64();
            if wait > 0.0 {
                thread::sleep(Duration::from_secs_f64(wait));
            }
            if judged {
                let r = crate::apply_fault(shared, &fault).map_err(|e| format!("fault {fault} failed: {e}"))?;
                note(shared, "fault", json!({"name": name, "fault": fault, "result": r}));
            }
        }
        let left = seconds + 2.0 - started.elapsed().as_secs_f64();
        if left > 0.0 {
            thread::sleep(Duration::from_secs_f64(left));
        }
        crate::apply_fault(shared, "clear")?;
        let logs = ssh_run(a, "root", host, &stop_command(&names), to)?;
        for w in sc["workloads"].as_array().into_iter().flatten().filter_map(|w| w["name"].as_str()) {
            let text = ssh_run(a, "qnxuser", host, &format!("cat /tmp/memgov-sc-{w}.log"), to)?;
            std::fs::write(dir.join(format!("{w}.log")), text).map_err(|e| e.to_string())?;
        }
        if let Ok(text) = ssh_run(a, "root", host, "cat /tmp/memgov-guard.log", to) {
            let _ = std::fs::write(dir.join("memgov-guard.log"), text);
        }
        let mut rec = shared.recorder.lock().unwrap().take().ok_or("recording vanished")?;
        shared.store.lock().unwrap().status.recording = None;
        let assessed = report::summarize(&dir).map_err(|e| e.to_string()).and_then(|summary| {
            let (pass, rows) = assess(sc, mode, &summary)?;
            Ok((summary, pass, rows))
        });
        let (summary, pass, rows) = assessed.map_err(|e| {
            let _ = rec.finish(json!({"stopped":"error", "error":e}));
            format!("{}: {e}", dir.display())
        })?;
        let result = json!({"name": name, "mode": mode, "judged": judged, "title": sc["title"], "pass": pass, "results": rows, "session": dir.display().to_string(),
                            "summary": summary, "vm_after": logs.trim(), "ram_scale": ram_k});
        rec.finish(json!({"stopped": "scenario", "scenario": name, "mode": mode, "pass": pass}))
            .map_err(|e| format!("cannot finish the session: {e}"))?;
        std::fs::write(dir.join("scenario.json"), serde_json::to_vec_pretty(&result).unwrap()).map_err(|e| e.to_string())?;
        Ok(result)
    })();
    if result.is_err() && owns_recorder {
        if let Some(mut r) = shared.recorder.lock().unwrap().take() {
            let _ = r.finish(json!({"stopped": "error"}));
        }
        shared.store.lock().unwrap().status.recording = None;
        let _ = crate::apply_fault(shared, "clear");
        let _ = ssh_run(a, "root", host, &stop_command(&names), to);
    }
    shared.dry_run.store(a.dry_run, Ordering::Relaxed);
    shared.optimizer_on.store(planning_before, Ordering::Relaxed);
    shared.scenario_running.store(false, Ordering::Relaxed);
    match &result {
        Ok(r) => note(shared, "done", json!({"name": name, "mode": mode, "pass": r["pass"], "results": r["results"], "session": r["session"]})),
        Err(e) => note(shared, "error", json!({"name": name, "mode": mode, "error": e})),
    }
    result
}

/// Markdown table of battery results.
pub fn markdown(results: &[Value]) -> String {
    let mut s = String::from("| Scenario | Round | Mode | Result | Checks |\n|---|---|---|---|---|\n");
    for r in results {
        let checks: Vec<String> = r["results"]
            .as_array()
            .into_iter()
            .flatten()
            .map(|c| {
                let actual = c["actual"].as_f64().map(|a| if a.fract() == 0.0 { format!("{a:.0}") } else { format!("{a:.3}") }).unwrap_or_else(|| "no data".into());
                format!("{} {} {} {}: {}", if c["pass"] == true { "PASS" } else { "FAIL" }, c["metric"].as_str().unwrap_or(""), c["op"].as_str().unwrap_or(""), c["value"], actual)
            })
            .collect();
        let verdict = if r.get("error").is_some() {
            format!("ERROR: {}", r["error"].as_str().unwrap_or(""))
        } else if r["judged"] != true && r["mode"] != "managed" {
            format!("recorded ({})", r["mode"].as_str().unwrap_or(""))
        } else if r["pass"] == true {
            "PASS".to_string()
        } else {
            "FAIL".to_string()
        };
        let mode = match r["ram_scale"].as_f64().filter(|k| *k > 1.0) {
            Some(k) => format!("{} (sizes x{k})", r["mode"].as_str().unwrap_or("")),
            None => r["mode"].as_str().unwrap_or("").to_string(),
        };
        s.push_str(&format!("| {} | {} | {} | {} | {} |\n", r["name"].as_str().unwrap_or(""), r["round"].as_u64().map(|n| n.to_string()).unwrap_or_else(|| "-".into()), mode, verdict, checks.join("<br>")));
    }
    s
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn embedded_battery_parses_and_every_scenario_is_complete() {
        let b = load(None).unwrap();
        let list = b["scenarios"].as_array().unwrap();
        assert!(list.len() >= 7);
        for s in list {
            assert!(s["name"].is_string() && s["title"].is_string() && s["seconds"].as_f64().unwrap() > 0.0, "{s}");
            assert!(!s["workloads"].as_array().unwrap().is_empty());
            assert!(!s["expect"].as_array().unwrap().is_empty());
        }
        assert!(all_names(&b).contains(&"camera-pipeline".to_string()));
    }

    #[test]
    fn ram_scaling_keeps_the_reference_vm_unchanged_and_scales_marked_sizes() {
        let b = load(None).unwrap();
        let cockpit = find(&b, "cockpit").unwrap();
        let mib = 1024 * 1024u64;
        // the 1 GiB VM (QNX reports 1023.6 MiB) and smaller VMs of the capacity sweep: no change
        for total in [1023 * mib + 600 * 1024, 512 * mib, 1024 * mib] {
            assert_eq!(ram_scale(&b, cockpit, total), 1.0);
        }
        assert_eq!(scale_scenario(&b, cockpit, 1.0), *cockpit);
        // fixed-size scenarios never scale
        for name in ["ota-footprint", "ota-budget", "ram-contract"] {
            assert_eq!(ram_scale(&b, find(&b, name).unwrap(), 7122 * mib), 1.0, "{name}");
        }
        // the bare-metal AMD laptop: 7122 MiB
        let k = ram_scale(&b, cockpit, 7122 * mib);
        assert_eq!(k, 6.95);
        let s = scale_scenario(&b, cockpit, k);
        let args = |w: &str| -> Vec<String> {
            s["workloads"].as_array().unwrap().iter().find(|x| x["name"] == w).unwrap()["args"].as_array().unwrap().iter().map(|v| v.as_str().unwrap().to_string()).collect()
        };
        assert_eq!(args("media-indexer"), ["--rate-mib", "139", "--seconds", "{seconds}"]);
        assert_eq!(args("ota-update"), ["--start-s", "25", "--burst-mib", "4170", "--hold-s", "20", "--seconds", "{seconds}"]);
        assert_eq!(args("nav-cache")[..4], ["--spike-mib", "1112", "--degraded-mib", "111"]);
        assert_eq!(args("cluster"), ["--seconds", "{seconds}"]); // the critical frame buffer keeps its size
        let expect = |m: &str| s["expect"].as_array().unwrap().iter().find(|e| e["metric"] == m).unwrap()["value"].clone();
        assert_eq!(expect("min_free_bytes"), json!(466_406_605u64));
        assert_eq!(expect("cluster_frames_lost_to_memory"), json!(0));
        assert_eq!(s["ram_scale"], json!(6.95));
        let cmd = scaled_config_command(&b, "memgov-battery.conf", "ram-memgov-battery.conf", k).unwrap();
        assert!(cmd.contains(r#"$1=="leak.growth_mib" { printf "%s=%.0f\n", $1, $2*6.95; s0=1; next }"#), "{cmd}");
        assert!(cmd.contains(r#"if (!s0) printf "leak.growth_mib=%.0f\n", 32*6.95;"#), "{cmd}");
        assert!(cmd.ends_with("memgov-battery.conf > ram-memgov-battery.conf && cat ram-memgov-battery.conf"), "{cmd}");
    }

    #[test]
    fn lookup_and_evaluate_follow_dotted_paths() {
        let s = json!({"cluster_frames_lost_to_memory": 0, "peak_private": {"browser": 128}, "caps_by_process": {"plugin-host": 2}, "failed_allocations": {}, "min_free_bytes": 100});
        assert_eq!(lookup(&s, "caps_by_process.plugin-host"), Some(2.0));
        assert_eq!(lookup(&s, "caps_by_process.browser"), Some(0.0)); // missing inside a map: none happened
        assert_eq!(lookup(&s, "no_such_metric"), None);
        for key in ["failed_allocations.browser", "peak_private.absent", "caps_by_process.absent"] {
            assert!(!evaluate(&s, &[json!({"metric":key,"op":"==","value":0})]).0);
        }
        assert!(!evaluate(&s, &[]).0);
        assert!(!evaluate(&s, &[json!({"metric":"cluster_frames_lost_to_memory","op":"=="})]).0);
        let (pass, rows) = evaluate(&s, &[json!({"metric": "cluster_frames_lost_to_memory", "op": "==", "value": 0}), json!({"metric": "min_free_bytes", "op": ">=", "value": 200})]);
        assert!(!pass);
        assert_eq!(rows[0]["pass"], true);
        assert_eq!(rows[1]["pass"], false);
    }

    #[test]
    fn workload_commands_detach_and_substitute_seconds() {
        let sc = json!({"seconds": 45, "workloads": [{"name": "browser", "args": ["--pattern", "randomwalk", "--seconds", "{seconds}"], "start_s": 5}]});
        let c = workload_command(&sc, &serde_json::Map::new());
        assert!(c.contains("(nohup sh -c 'sleep 5; exec ./browser --pattern randomwalk --seconds 45' > /tmp/memgov-sc-browser.log 2>&1 < /dev/null &)"), "{c}");
    }

    #[test]
    fn a_green_counter_requires_the_right_mode_workload_and_duration() {
        let sc = json!({"seconds":60,"workloads":[{"name":"cluster"}],
            "expect":[{"metric":"cluster_frames_lost_to_memory","value":0}]});
        let good = json!({"samples":120,"duration_ns":60_000_000_000_u64, "observed_dry_run":false,
            "cluster_report_span_ns":58_000_000_000_u64,"cluster_counter_source":"cluster.log",
            "peak_private":{"cluster":40},"cluster_frames_lost_to_memory":0});
        assert!(assess(&sc, "managed", &good).unwrap().0);
        for (key, value) in [("observed_dry_run",json!(true)), ("duration_ns", json!(100)),
            ("cluster_report_span_ns",json!(1_000_000_000)), ("cluster_counter_source",json!("stream")), ("peak_private",json!({}))] {
            let mut bad = good.clone();
            bad[key] = value;
            assert!(assess(&sc, "managed", &bad).is_err(), "{key}");
        }
    }

    #[test]
    fn rejudges_every_archived_scenario_from_raw_evidence() {
        let docs = Path::new(env!("CARGO_MANIFEST_DIR")).join("../../docs/sessions");
        let mut roots = vec![docs.join("battery")];
        roots.extend(std::fs::read_dir(docs.join("ram")).unwrap().map(|e| e.unwrap().path()).filter(|p| p.is_dir()));
        let mut judged = 0;
        for root in roots {
            for entry in std::fs::read_dir(root).unwrap() {
                let dir = entry.unwrap().path();
                if !dir.is_dir() { continue; }
                let r = verify(&dir).unwrap_or_else(|e| panic!("{}: {e}", dir.display()));
                assert_eq!(r["pass"], true, "{r}");
                judged += 1;
            }
        }
        assert!(judged >= 21, "only {judged} archived sessions found");
    }
}
