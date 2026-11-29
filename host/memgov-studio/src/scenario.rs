//! Preloaded scenario battery (scenarios/battery.json, embedded in the executable).
//!
//! Running one scenario on the VM: stop leftovers, start memgov under memgov-guard with the
//! scenario's config (dry-run for a baseline), wait for the live link to see the new memgov, record
//! a session, start the workloads as qnxuser (each with its own start delay), inject the listed
//! faults on time, stop everything, copy the workload logs into the session and check the
//! expectations against the recorded numbers (report::summarize). The result goes into
//! scenario.json in the session and into the live view.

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

/// Value at a dotted path of a summary. Inside an existing map a missing key counts as 0 (no caps,
/// no failures recorded); a missing top-level metric is None.
pub fn lookup(summary: &Value, path: &str) -> Option<f64> {
    let mut cur = summary;
    let parts: Vec<&str> = path.split('.').collect();
    for (i, p) in parts.iter().enumerate() {
        match cur.get(*p) {
            Some(v) if !v.is_null() => cur = v,
            _ => return if i > 0 && cur.is_object() { Some(0.0) } else { None },
        }
    }
    cur.as_f64()
}

pub fn evaluate(summary: &Value, expect: &[Value]) -> (bool, Vec<Value>) {
    let mut all = true;
    let rows = expect
        .iter()
        .map(|e| {
            let metric = e["metric"].as_str().unwrap_or("");
            let want = e["value"].as_f64().unwrap_or(0.0);
            let op = e["op"].as_str().unwrap_or("==");
            let actual = lookup(summary, metric);
            let pass = match actual {
                None => false,
                Some(a) => match op {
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

fn workload_command(sc: &Value) -> String {
    let seconds = format!("{:.0}", sc["seconds"].as_f64().unwrap_or(60.0));
    let mut cmd = format!("cd {DEMO_DIR}; ");
    for w in sc["workloads"].as_array().into_iter().flatten() {
        let name = w["name"].as_str().unwrap_or("");
        let args: Vec<String> = w["args"].as_array().into_iter().flatten().filter_map(Value::as_str).map(|a| a.replace("{seconds}", &seconds)).collect();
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
    let config = sc["config"].as_str().unwrap_or("memgov-battery.conf");
    let baseline = mode == "baseline";
    let judged = mode == "managed";
    let planning_before = shared.optimizer_on.load(Ordering::Relaxed);
    let names = all_names(battery);
    let to = Duration::from_secs(40);
    shared.scenario_running.store(true, Ordering::Relaxed);
    let result = (|| -> Result<Value, String> {
        note(shared, "preparing", json!({"name": name, "mode": mode, "title": sc["title"], "description": sc["description"], "seconds": seconds, "expect": sc["expect"], "faults": sc["faults"]}));
        crate::apply_fault(shared, "clear")?;
        crate::set_advisor(shared, if sc["advisor"] == true { Some("mock") } else { None }, true);
        ssh_run(a, "root", host, &stop_command(&names), to)?;
        shared.dry_run.store(baseline, Ordering::Relaxed);
        shared.optimizer_on.store(mode != "rules", Ordering::Relaxed);
        let start = format!("cd {ROOT_DIR}; (nohup ./memgov-guard -- ./memgov -c {config}{} > /tmp/memgov-guard.log 2>&1 < /dev/null &); sleep 1; ./memgovctl status",
                            if baseline { " -n" } else { "" });
        let out = ssh_run(a, "root", host, &start, to)?;
        let hello: Value = out.lines().find(|l| l.contains("\"hello\"")).and_then(|l| serde_json::from_str(l).ok()).ok_or_else(|| format!("memgov did not start: {out}"))?;
        let pid = hello["memgov_pid"].as_i64().unwrap_or(0);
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
        }
        note(shared, "running", json!({"name": name, "mode": mode, "title": sc["title"], "description": sc["description"], "seconds": seconds, "expect": sc["expect"], "faults": sc["faults"], "session": dir.display().to_string()}));
        let started = Instant::now();
        ssh_run(a, "qnxuser", host, &workload_command(sc), to)?;
        // faults on time (relative to the workload start)
        let mut faults: Vec<(f64, String)> = sc["faults"].as_array().into_iter().flatten().filter_map(|f| Some((f["at_s"].as_f64()?, f["fault"].as_str()?.to_string()))).collect();
        faults.sort_by(|x, y| x.0.partial_cmp(&y.0).unwrap_or(std::cmp::Ordering::Equal));
        for (at, fault) in faults {
            let wait = at - started.elapsed().as_secs_f64();
            if wait > 0.0 {
                thread::sleep(Duration::from_secs_f64(wait));
            }
            if judged {
                let r = crate::apply_fault(shared, &fault);
                note(shared, "fault", json!({"name": name, "fault": fault, "result": r.as_ref().map(|s| s.clone()).unwrap_or_else(|e| e.clone())}));
            }
        }
        let left = seconds + 2.0 - started.elapsed().as_secs_f64();
        if left > 0.0 {
            thread::sleep(Duration::from_secs_f64(left));
        }
        crate::apply_fault(shared, "clear")?;
        let logs = ssh_run(a, "root", host, &stop_command(&names), to).unwrap_or_default();
        for w in sc["workloads"].as_array().into_iter().flatten().filter_map(|w| w["name"].as_str()) {
            if let Ok(text) = ssh_run(a, "qnxuser", host, &format!("cat /tmp/memgov-sc-{w}.log"), to) {
                let _ = std::fs::write(dir.join(format!("{w}.log")), text);
            }
        }
        if let Ok(text) = ssh_run(a, "root", host, "cat /tmp/memgov-guard.log", to) {
            let _ = std::fs::write(dir.join("memgov-guard.log"), text);
        }
        let mut rec = shared.recorder.lock().unwrap().take().ok_or("recording vanished")?;
        shared.store.lock().unwrap().status.recording = None;
        let summary = report::summarize(&dir).map_err(|e| format!("cannot read the session: {e}"))?;
        let expect: Vec<Value> = sc["expect"].as_array().cloned().unwrap_or_default();
        let (pass, rows) = if judged { evaluate(&summary, &expect) } else { (true, vec![]) };
        let result = json!({"name": name, "mode": mode, "title": sc["title"], "pass": pass, "results": rows, "session": dir.display().to_string(),
                            "summary": summary, "vm_after": logs.trim()});
        rec.finish(json!({"stopped": "scenario", "scenario": name, "mode": mode, "pass": pass}))
            .map_err(|e| format!("cannot finish the session: {e}"))?;
        let _ = std::fs::write(dir.join("scenario.json"), serde_json::to_string_pretty(&result).unwrap_or_default());
        Ok(result)
    })();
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
    let mut s = String::from("| Scenario | Mode | Result | Checks |\n|---|---|---|---|\n");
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
        } else if r["mode"] != "managed" {
            format!("recorded ({})", r["mode"].as_str().unwrap_or(""))
        } else if r["pass"] == true {
            "PASS".to_string()
        } else {
            "FAIL".to_string()
        };
        s.push_str(&format!("| {} | {} | {} | {} |\n", r["name"].as_str().unwrap_or(""), r["mode"].as_str().unwrap_or(""), verdict, checks.join("<br>")));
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
    fn lookup_and_evaluate_follow_dotted_paths() {
        let s = json!({"cluster_frames_lost_to_memory": 0, "caps_by_process": {"plugin-host": 2}, "failed_allocations": {}, "min_free_bytes": 100});
        assert_eq!(lookup(&s, "caps_by_process.plugin-host"), Some(2.0));
        assert_eq!(lookup(&s, "caps_by_process.browser"), Some(0.0)); // missing inside a map: none happened
        assert_eq!(lookup(&s, "no_such_metric"), None);
        let (pass, rows) = evaluate(&s, &[json!({"metric": "cluster_frames_lost_to_memory", "op": "==", "value": 0}), json!({"metric": "min_free_bytes", "op": ">=", "value": 200})]);
        assert!(!pass);
        assert_eq!(rows[0]["pass"], true);
        assert_eq!(rows[1]["pass"], false);
    }

    #[test]
    fn workload_commands_detach_and_substitute_seconds() {
        let sc = json!({"seconds": 45, "workloads": [{"name": "browser", "args": ["--pattern", "randomwalk", "--seconds", "{seconds}"], "start_s": 5}]});
        let c = workload_command(&sc);
        assert!(c.contains("(nohup sh -c 'sleep 5; exec ./browser --pattern randomwalk --seconds 45' > /tmp/memgov-sc-browser.log 2>&1 < /dev/null &)"), "{c}");
    }
}
