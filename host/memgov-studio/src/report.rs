//! `memgov-studio report <session>...`: compares recorded sessions (for example baseline vs
//! managed) with exact numbers taken from the recorded stream.

use serde_json::{json, Value};
use std::path::Path;
use std::{fs, io};
use std::io::BufRead;

fn invalid(message: &str) -> io::Error {
    io::Error::new(io::ErrorKind::InvalidData, message)
}

/// After a controller restart the workload can outlive its telemetry subscription.
/// The workload's terminal counters cover that tail. Keep the stream count for audit.
fn cluster_counters(dir: &Path, streamed: &Value) -> io::Result<(Value, &'static str)> {
    let log = match fs::read_to_string(dir.join("cluster.log")) {
        Ok(log) => log,
        Err(e) if !dir.is_dir() || e.kind() == io::ErrorKind::NotFound => return Ok((streamed.clone(), "stream")),
        Err(e) => return Err(e),
    };
    Ok((terminal_counters(&log, streamed)?, "cluster.log"))
}

fn terminal_counters(log: &str, streamed: &Value) -> io::Result<Value> {
    let line = log.lines().rev().find(|s| !s.trim().is_empty()).unwrap_or("");
    let fields = line.strip_prefix("cluster: done ").ok_or_else(|| invalid("cluster.log is missing its terminal counters"))?;
    let mut items = json!({});
    for key in ["frames", "missed", "alloc_fail", "late"] {
        let n = fields.split_whitespace().filter_map(|f| f.split_once('=')).find(|(k, _)| *k == key)
            .and_then(|(_, v)| v.parse::<u64>().ok()).ok_or_else(|| invalid("invalid cluster terminal counters"))?;
        if streamed[key].as_u64().is_some_and(|previous| previous > n) {
            return Err(invalid("cluster terminal counters precede stream counters"));
        }
        items[key] = json!(n);
    }
    let missed = items["missed"].as_u64().unwrap();
    if items["alloc_fail"].as_u64().unwrap().checked_add(items["late"].as_u64().unwrap()) != Some(missed)
        || missed > items["frames"].as_u64().unwrap() || items["frames"] == 0 {
        return Err(invalid("inconsistent cluster terminal counters"));
    }
    if let (Some(previous), Some(previous_missed)) = (streamed["frames"].as_u64(), streamed["missed"].as_u64()) {
        if missed - previous_missed > items["frames"].as_u64().unwrap() - previous {
            return Err(invalid("cluster has more new misses than additional attempts"));
        }
    }
    // @@C reports once per second on the target's monotonic clock. The first and
    // last partial seconds lie outside this observed span, even on a complete run.
    let mut times = log.lines().filter_map(|l| l.strip_prefix("@@C t_ns="))
        .filter_map(|s| s.split_whitespace().next()?.parse::<u64>().ok());
    if let Some(first) = times.next() {
        let last = times.last().unwrap_or(first);
        items["report_span_ns"] = json!(last.checked_sub(first).ok_or_else(|| invalid("cluster report clock went backwards"))?);
    }
    Ok(items)
}

fn u(v: &Value, k: &str) -> u64 {
    v.get(k).and_then(Value::as_u64).unwrap_or(0)
}

fn pct(sorted: &[u64], p: f64) -> Option<u64> {
    if sorted.is_empty() {
        return None;
    }
    let idx = ((sorted.len() as f64 * p).ceil() as usize).clamp(1, sorted.len()) - 1; // nearest rank
    Some(sorted[idx])
}

/// Summary of one session as JSON (exact integers wherever the source is exact).
pub fn summarize(dir: &Path) -> std::io::Result<Value> {
    let file = if dir.is_dir() { dir.join("stream.ndjson") } else { dir.to_owned() };
    let mut recs = Vec::new();
    for (i, line) in io::BufReader::new(fs::File::open(file)?).lines().enumerate() {
        let line = line?;
        if line.trim().is_empty() { continue; }
        let record: Value = serde_json::from_str(&line).map_err(|e| invalid(&format!("stream line {}: {e}", i + 1)))?;
        if !record["type"].is_string() { return Err(invalid(&format!("stream line {}: missing record type", i + 1))); }
        recs.push(record);
    }
    let samples: Vec<&Value> = recs.iter().filter(|r| r["type"] == "sample").collect();
    if samples.is_empty() { return Err(invalid("recording has no system samples")); }
    for s in &samples {
        if !s["t_ns"].is_u64() || !s["free"].is_u64() || !matches!(s["level"].as_str(), Some("ok" | "low" | "critical")) {
            return Err(invalid("system sample has invalid time, free memory or pressure level"));
        }
    }
    let decisions: Vec<&Value> = recs.iter().filter(|r| r["type"] == "decision").collect();
    let t_first = samples.first().map(|s| u(s, "t_ns")).unwrap_or(0);
    let t_last = samples.last().map(|s| u(s, "t_ns")).unwrap_or(0);
    let dry_run = samples.iter().any(|s| s["dry_run"] == true);
    let observed_mode = samples.first().and_then(|s| s["dry_run"].as_bool())
        .filter(|mode| samples.iter().all(|s| s["dry_run"].as_bool() == Some(*mode)));

    let mut min_free = u64::MAX;
    let mut level_ns = [0u64; 3];
    let interval_ns = recs.iter().find(|r| r["type"] == "hello")
        .and_then(|r| r["interval_ms"].as_u64()).and_then(|ms| ms.checked_mul(1_000_000)).filter(|n| *n > 0);
    let mut unobserved_ns = 0u64;
    for w in samples.windows(2) {
        let dt = u(w[1], "t_ns").checked_sub(u(w[0], "t_ns")).ok_or_else(|| invalid("system sample time went backwards"))?;
        if interval_ns.is_some_and(|n| dt > n.saturating_mul(3)) {
            unobserved_ns += dt;
            continue;
        }
        let k = match w[0]["level"].as_str() { Some("low") => 1, Some("critical") => 2, _ => 0 };
        level_ns[k] += dt;
    }
    for s in &samples {
        min_free = min_free.min(u(s, "free"));
    }
    let peak_private = |name: &str| -> u64 {
        samples.iter().flat_map(|s| s["procs"].as_array().into_iter().flatten()).filter(|p| p["name"] == name).map(|p| u(p, "private")).max().unwrap_or(0)
    };

    // The critical renderer reports cumulative counters once per second.
    let cluster = recs.iter().filter(|r| r["type"] == "event" && r["kind"] == "report" && (r["subscriber"] == "cluster" || r["name"] == "cluster")).last();
    let streamed = cluster.map(|r| &r["items"]).unwrap_or(&Value::Null);
    let (items, source) = cluster_counters(dir, streamed)?;
    let frames = items["frames"].as_u64();
    let on_time = frames.and_then(|n| n.checked_sub(items["alloc_fail"].as_u64()?)?.checked_sub(items["late"].as_u64()?));
    let frame_pct = on_time.zip(frames).filter(|(_, n)| *n > 0).map(|(k, n)| 100.0 * k as f64 / n as f64);
    let nav_released: u64 = recs.iter().filter(|r| r["kind"] == "report" && r["subscriber"] == "nav-cache").map(|r| u(r, "released")).sum();
    let nav_drops = recs.iter().filter(|r| r["kind"] == "report" && r["subscriber"] == "nav-cache").filter_map(|r| r["items"]["drops"].as_u64()).max().unwrap_or(0);
    let ota_fails = recs.iter().filter(|r| r["kind"] == "report" && r["subscriber"] == "ota-update").filter_map(|r| r["items"]["fails"].as_u64()).max().unwrap_or(0);
    let leak_fails = recs.iter().filter(|r| r["kind"] == "report" && r["subscriber"] == "media-indexer").filter_map(|r| r["items"]["fails"].as_u64()).max().unwrap_or(0);

    // Leak containment: time from the leaker appearing to its freeze.
    let leaker_seen = recs.iter().filter(|r| r["type"] == "event" && r["name"] == "media-indexer").map(|r| u(r, "t_ns")).min();
    let leak_cap = decisions.iter().find(|d| d["name"] == "media-indexer" && d["action"] == "cap");
    let freeze_after_ns = match (leaker_seen, leak_cap) {
        (Some(a), Some(d)) => Some(u(d, "t_ns").saturating_sub(a)),
        _ => None,
    };

    let mut lat: Vec<u64> = decisions.iter().filter(|d| d["trigger"] != "request" && d.get("latency_ns").is_some()).map(|d| u(d, "latency_ns")).collect();
    lat.sort_unstable();
    let mut free_lat: Vec<u64> = decisions.iter().filter(|d| d["trigger"] == "free_trigger").map(|d| u(d, "latency_ns")).collect();
    free_lat.sort_unstable();
    // Reaction latency: only decisions a kernel trigger started (free-memory level crossed, a
    // process grew 16 MiB), measured from the trigger to the limit applied. Tick decisions, such as
    // the tier assignments when workloads appear, wait for the 500 ms sampling tick and would hide
    // how fast memgov reacts.
    let mut react: Vec<u64> = decisions.iter().filter(|d| matches!(d["trigger"].as_str(), Some("free_trigger" | "growth_trigger")))
        .filter_map(|d| d["latency_ns"].as_u64()).collect();
    react.sort_unstable();
    let count = |pred: &dyn Fn(&Value) -> bool| decisions.iter().filter(|d| pred(d)).count();

    // Each restart creates a fresh cumulative CPU counter: add up each memgov lifetime separately.
    let mut cpu_total: Option<u64> = Some(0);
    let mut lifetimes = 0u64;
    let mut segment: Option<(u64, u64, u64)> = None; // (pid, first cpu, last cpu)
    for s in &samples {
        let (Some(pid), Some(cpu)) = (s["memgov"]["pid"].as_u64(), s["memgov"]["cpu_ns"].as_u64()) else { cpu_total = None; break };
        match segment {
            Some((p, first, _)) if p == pid => segment = Some((p, first, cpu)),
            _ => {
                if let Some((_, first, last)) = segment {
                    cpu_total = cpu_total.and_then(|t| t.checked_add(last.checked_sub(first)?));
                }
                lifetimes += 1;
                segment = Some((pid, cpu, cpu));
            }
        }
    }
    if let Some((_, first, last)) = segment {
        cpu_total = cpu_total.and_then(|t| t.checked_add(last.checked_sub(first)?));
    }
    let cpu_delta = cpu_total;

    // RAM economy: the most RAM in use at once, and the most held by non-critical managed processes
    // together (what a policy can actually take back or deny).
    let total_bytes = samples.iter().filter_map(|s| s["total"].as_u64()).max();
    let peak_used = total_bytes.zip((min_free != u64::MAX).then_some(min_free)).map(|(t, f)| t.saturating_sub(f));
    let peak_noncritical = samples.iter().map(|s| {
        s["procs"].as_array().into_iter().flatten()
            .filter(|p| p["protected"].as_i64().unwrap_or(0) == 0 && matches!(p["class"].as_str(), Some("normal" | "background")))
            .filter_map(|p| p["private"].as_u64()).sum::<u64>()
    }).max();
    let mg_private = samples.iter().map(|s| u(&s["memgov"], "private")).max().unwrap_or(0);
    let span = t_last.saturating_sub(t_first);

    let opt: Vec<&Value> = recs.iter().filter(|r| r["type"] == "optimizer").collect();
    let mut opt_us: Vec<u64> = opt.iter().map(|o| u(o, "elapsed_us")).collect();
    opt_us.sort_unstable();
    let proposals: Vec<&Value> = opt.iter().flat_map(|o| o["proposals"].as_array().into_iter().flatten()).collect();

    // Planner forecast check on real data: the lowest free RAM the planner predicted for the next
    // horizon (for the plan that was in force: its best plan if a proposal was sent, else the
    // current one) against the lowest free RAM actually sampled in that window. Positive error =
    // the planner expected more free RAM than there was (optimistic). Windows that run past the end
    // of the recording are skipped.
    let mut forecast: Vec<i64> = Vec::new();
    for o in &opt {
        let t = u(o, "t_ns");
        let horizon = o["horizon_s"].as_u64().unwrap_or(30).saturating_mul(1_000_000_000);
        if t == 0 || t.saturating_add(horizon) > t_last {
            continue;
        }
        let sent = o["proposals"].as_array().into_iter().flatten().any(|p| p["verdict"] == "sent");
        let Some(predicted) = o["predicted"][if sent { "best" } else { "current" }]["min_free"].as_u64() else { continue };
        let actual = samples.iter().map(|s| (u(s, "t_ns"), u(s, "free"))).filter(|(ts, _)| *ts > t && *ts <= t + horizon).map(|(_, f)| f).min();
        if let Some(actual) = actual {
            forecast.push(predicted as i64 - actual as i64);
        }
    }
    let mut abs_err: Vec<u64> = forecast.iter().map(|e| e.unsigned_abs()).collect();
    abs_err.sort_unstable();
    let mut signed = forecast.clone();
    signed.sort_unstable();
    let bias = (!signed.is_empty()).then(|| signed[(signed.len() - 1) / 2]);

    // Per-process numbers for the scenario expectations (maps keyed by process name).
    let mut peak = serde_json::Map::new();
    for p in samples.iter().flat_map(|s| s["procs"].as_array().into_iter().flatten()) {
        if p["protected"].as_i64().unwrap_or(0) != 0 || p["class"] == "unmanaged" {
            continue;
        }
        let name = p["name"].as_str().unwrap_or("?").to_string();
        let Some(private) = p["private"].as_u64() else { continue };
        let v = private.max(peak.get(&name).and_then(Value::as_u64).unwrap_or(0));
        peak.insert(name, json!(v));
    }
    let mut fails = serde_json::Map::new();
    let mut held = serde_json::Map::new();
    for r in recs.iter().filter(|r| r["type"] == "event" && r["kind"] == "report") {
        let name = r["subscriber"].as_str().or_else(|| r["name"].as_str()).unwrap_or("?").to_string();
        if let Some(bytes) = r["items"]["held_bytes"].as_u64() {
            let previous = held.get(&name).and_then(Value::as_u64).unwrap_or(0);
            held.insert(name.clone(), json!(bytes.max(previous)));
        }
        let f = r["items"]["fails"].as_u64().or_else(|| r["items"]["alloc_fail"].as_u64());
        if let Some(f) = f {
            let v = f.max(fails.get(&name).and_then(Value::as_u64).unwrap_or(0));
            fails.insert(name, json!(v));
        }
    }
    let mut caps_by_process = serde_json::Map::new();
    let mut caps_by_class = serde_json::Map::new();
    let mut caps_by_source = serde_json::Map::new();
    let applied_caps = decisions.iter().filter(|d| d["action"] == "cap" && (d["applied"] == true || d["dry_run"] == true) && d["rejected"] != true);
    for d in applied_caps {
        for (map, key) in [(&mut caps_by_process, "name"), (&mut caps_by_class, "class"), (&mut caps_by_source, "source")] {
            let k = d[key].as_str().unwrap_or("?").to_string();
            let n = map.get(&k).and_then(Value::as_u64).unwrap_or(0) + 1;
            map.insert(k, json!(n));
        }
    }
    let control: Vec<&Value> = recs.iter().filter(|r| r["type"] == "control").collect();
    let event_kind = |k: &str| recs.iter().filter(|r| r["type"] == "event" && r["kind"] == k).count();
    let restarts = recs.iter().filter(|r| r["type"] == "event" && r["kind"] == "start" && r.get("restart_note").is_some()).count();
    let stale_cleared: u64 = recs.iter().filter(|r| r["type"] == "event" && r["kind"] == "stale_limits_cleared").map(|r| u(r, "cleared")).sum();

    let (platform, target_profile) = platform_of(dir, &recs);
    Ok(json!({
        "session": dir.file_name().map(|n| n.to_string_lossy().to_string()).unwrap_or_default(),
        "platform": platform, "target_profile": target_profile,
        "observed_dry_run": observed_mode,
        "ota_ram": crate::experiments::footprint::read(dir, &samples)?,
        "ota_adaptive": crate::experiments::footprint::read_adaptive(dir, &samples)?,
        "peak_used_bytes": peak_used, "peak_noncritical_private_bytes": peak_noncritical,
        "reaction_latency_p50_ns": pct(&react, 0.5), "reaction_latency_p99_ns": pct(&react, 0.99), "reaction_latency_max_ns": react.last(),
        "reaction_decisions": react.len(),
        "forecast_checks": forecast.len(), "forecast_abs_error_median_bytes": pct(&abs_err, 0.5),
        "forecast_abs_error_p90_bytes": pct(&abs_err, 0.9), "forecast_bias_median_bytes": bias,
        "memgov_lifetimes": lifetimes,
        "memgov_mode": if dry_run { "dry-run (observe only)" } else { "enforcing" },
        "duration_ns": span,
        "samples": samples.len(),
        "cluster_frames": items["frames"], "cluster_frames_lost_to_memory": items["alloc_fail"], "cluster_frames_late": items["late"],
        "cluster_frames_on_time": on_time, "cluster_on_time_percent": frame_pct, "cluster_counter_source": source,
        "cluster_stream_frames": streamed["frames"],
        "cluster_report_span_ns": items["report_span_ns"],
        "min_free_bytes": if min_free == u64::MAX { Value::Null } else { json!(min_free) },
        "time_unobserved_ns": interval_ns.map(|_| unobserved_ns),
        "time_low_ns": level_ns[1], "time_critical_ns": level_ns[2],
        "peak_private_media_indexer": peak_private("media-indexer"), "media_indexer_failed_allocations": leak_fails,
        "leak_frozen_after_ns": freeze_after_ns,
        "peak_private_ota_update": peak_private("ota-update"), "ota_update_failed_allocations": ota_fails,
        "peak_private_nav_cache": peak_private("nav-cache"), "nav_cache_drops": nav_drops, "nav_cache_released_bytes": nav_released,
        "decisions": decisions.len(),
        "decisions_applied": count(&|d| d["applied"] == true),
        "decisions_refused": count(&|d| d["rejected"] == true),
        "tier_assignments": count(&|d| d["action"] == "tier"), "caps": count(&|d| d["action"] == "cap"), "uncaps": count(&|d| d["action"] == "uncap"),
        "terminations": count(&|d| d["action"] == "terminate"), "level_changes": count(&|d| d["action"] == "level"),
        "tier_changes_by_request": count(&|d| d["action"] == "class_tier"),
        "decision_latency_p50_ns": pct(&lat, 0.5), "decision_latency_p99_ns": pct(&lat, 0.99), "decision_latency_max_ns": lat.last(),
        "free_trigger_latency_max_ns": free_lat.last(),
        "memgov_cpu_ns": cpu_delta,
        "memgov_cpu_percent_x1000": cpu_delta.filter(|_| span > 0).map(|n| u128::from(n) * 100_000 / u128::from(span)),
        "memgov_private_bytes_max": mg_private,
        "optimizer_cycles": opt.len(), "optimizer_median_us": pct(&opt_us, 0.5),
        "optimizer_proposals": proposals.len(), "optimizer_sent": proposals.iter().filter(|p| p["verdict"] == "sent").count(),
        "planners": opt.iter().fold(serde_json::Map::new(), |mut m, o| {
            let k = o["planner"].as_str().unwrap_or("grid").to_string();
            let n = m.get(&k).and_then(Value::as_u64).unwrap_or(0) + 1;
            m.insert(k, json!(n));
            m
        }),
        "peak_private": peak, "peak_reported_held":held, "failed_allocations": fails,
        "caps_by_process": caps_by_process, "caps_by_class": caps_by_class, "caps_by_source": caps_by_source,
        "control_fallbacks": control.iter().filter(|c| c["event"] == "fallback").count(),
        "control_recoveries": control.iter().filter(|c| c["event"] == "recovered").count(),
        "lease_fallbacks": event_kind("fallback"),
        "memgov_restarts": restarts, "stale_limits_cleared": stale_cleared,
        "total_bytes": total_bytes,
        "cluster_prealloc_failed": u8::from(dir.is_dir() && fs::read_to_string(dir.join("cluster.log")).map(|t| t.contains("preallocated FAILED")).unwrap_or(false)),
    }))
    .map(|mut v| {
        if let (Some(o), Ok(e)) = (v.as_object_mut(), crate::experiments::elastic::summarize(dir, &recs)) {
            o.extend(e);
        }
        v
    })
    .and_then(|v| match crate::experiments::elastic::read_services(dir) {
        Ok(_) => Ok(v),
        Err(e) => Err(e),
    })
}

/// Where the recording was made: memgov's own report (the "platform" event or the hello), and the
/// target the caller asked for (meta.json). Sessions recorded before memgov reported its platform
/// carry neither; they read "not recorded", never a guess.
fn platform_of(dir: &Path, recs: &[Value]) -> (Value, Value) {
    let meta: Value = if dir.is_dir() { fs::read_to_string(dir.join("meta.json")).ok().and_then(|t| serde_json::from_str(&t).ok()).unwrap_or(Value::Null) } else { Value::Null };
    let reported = recs.iter().rev().find(|r| r["type"] == "event" && r["kind"] == "platform").map(|r| &r["platform"])
        .or_else(|| recs.iter().rev().find(|r| r["type"] == "hello" && r["platform"].is_object()).map(|r| &r["platform"]))
        .or_else(|| Some(&meta["platform"]).filter(|p| p.is_object()));
    let platform = match reported {
        Some(p) => json!({
            "detected": p["detected"].as_str().unwrap_or("unknown"),
            "reasons": p["reasons"],
            "indicators": p["indicators"].as_array().map(|a| a.iter().filter_map(|i| i["text"].as_str()).collect::<Vec<_>>()),
            "cpu": p["evidence"]["cpuid"]["brand"], "cpus": p["evidence"]["syspage"]["cpus"],
        }),
        None => json!({"detected": "not recorded"}),
    };
    let profile = meta["target_profile"].as_str().map(|s| json!(s)).unwrap_or(json!("not recorded"));
    (platform, profile)
}

fn mib(v: &Value) -> String {
    v.as_u64().map(|b| format!("{:.1} MiB ({} B)", b as f64 / 1048576.0, b)).unwrap_or_else(|| "-".into())
}
fn ms(v: &Value) -> String {
    v.as_u64().map(|n| format!("{:.1} s", n as f64 / 1e9)).unwrap_or_else(|| "-".into())
}
fn us(v: &Value) -> String {
    v.as_u64().map(|n| format!("{:.0} us", n as f64 / 1e3)).unwrap_or_else(|| "-".into())
}
fn plain(v: &Value) -> String {
    match v {
        Value::Null => "-".into(),
        Value::String(s) => s.clone(),
        other => other.to_string(),
    }
}

pub fn print_report(dirs: &[String], as_json: bool) -> bool {
    let sums: Vec<Value> = dirs
        .iter()
        .map(|d| summarize(Path::new(d)).unwrap_or_else(|e| json!({"session": d, "error": e.to_string()})))
        .collect();
    let ok = sums.iter().all(|s| s.get("error").is_none());
    if as_json {
        println!("{}", serde_json::to_string_pretty(&sums).unwrap_or_default());
        return ok;
    }
    for s in sums.iter().filter(|s| s.get("error").is_some()) {
        eprintln!("{}: {}", s["session"], s["error"]);
    }
    let rows: Vec<(&str, &str, fn(&Value) -> String)> = vec![
        ("Target (detected by memgov-identify)", "platform", |v| plain(&v["detected"])),
        ("Target profile (requested)", "target_profile", plain),
        ("memgov", "memgov_mode", plain),
        ("Duration", "duration_ns", ms),
        ("Cluster frames attempted", "cluster_frames", plain),
        ("Time in system sampling gaps", "time_unobserved_ns", ms),
        ("Cluster frames on time", "cluster_frames_on_time", plain),
        ("Cluster attempts on time", "cluster_on_time_percent", |v| v.as_f64().map(|x| format!("{x:.2}%")).unwrap_or("-".into())),
        ("Cluster counter source", "cluster_counter_source", plain),
        ("Last cluster frame count in stream", "cluster_stream_frames", plain),
        ("Cluster frames lost to memory", "cluster_frames_lost_to_memory", plain),
        ("Cluster frames late (timing)", "cluster_frames_late", plain),
        ("Minimum free RAM", "min_free_bytes", mib),
        ("Peak RAM in use", "peak_used_bytes", mib),
        ("Peak private RAM of normal + background processes", "peak_noncritical_private_bytes", mib),
        ("Time at LOW", "time_low_ns", ms),
        ("Time at CRITICAL", "time_critical_ns", ms),
        ("Leak (media-indexer) peak", "peak_private_media_indexer", mib),
        ("Leak frozen after", "leak_frozen_after_ns", ms),
        ("OTA buffer peak", "peak_private_ota_update", mib),
        ("OTA failed allocations", "ota_update_failed_allocations", plain),
        ("nav-cache peak", "peak_private_nav_cache", mib),
        ("nav-cache cache drops on warning", "nav_cache_drops", plain),
        ("Decisions (applied / refused)", "decisions", plain),
        ("Tier assignments", "tier_assignments", plain),
        ("Caps (freezes)", "caps", plain),
        ("Terminations", "terminations", plain),
        ("Level changes", "level_changes", plain),
        ("Tier changes requested (optimizer)", "tier_changes_by_request", plain),
        ("Decision latency p50", "decision_latency_p50_ns", us),
        ("Decision latency p99", "decision_latency_p99_ns", us),
        ("Decision latency max", "decision_latency_max_ns", us),
        ("Reaction latency (kernel trigger to limit) p50", "reaction_latency_p50_ns", us),
        ("Reaction latency p99", "reaction_latency_p99_ns", us),
        ("Planner forecast checks (30 s windows)", "forecast_checks", plain),
        ("Forecast error of min free, median |err|", "forecast_abs_error_median_bytes", mib),
        ("Forecast error of min free, p90 |err|", "forecast_abs_error_p90_bytes", mib),
        ("Forecast bias, median (+ = optimistic)", "forecast_bias_median_bytes", |v| v.as_i64().map(|b| format!("{:+.1} MiB", b as f64 / 1048576.0)).unwrap_or("-".into())),
        ("memgov CPU time", "memgov_cpu_ns", |v| v.as_u64().map(|n| format!("{:.3} s", n as f64 / 1e9)).unwrap_or("-".into())),
        ("memgov CPU (% of one core)", "memgov_cpu_percent_x1000", |v| v.as_u64().map(|n| format!("{:.3}%", n as f64 / 1000.0)).unwrap_or("-".into())),
        ("memgov private memory (max)", "memgov_private_bytes_max", mib),
        ("memgov lifetimes in the recording", "memgov_lifetimes", plain),
        ("Optimizer cycles", "optimizer_cycles", plain),
        ("Optimizer median run", "optimizer_median_us", |v| v.as_u64().map(|n| format!("{n} us")).unwrap_or("-".into())),
        ("Optimizer proposals (sent)", "optimizer_proposals", plain),
    ];
    print!("| Metric |");
    for s in &sums {
        print!(" {} |", plain(&s["session"]));
    }
    println!();
    print!("|---|");
    for _ in &sums {
        print!("---|");
    }
    println!();
    for (label, key, f) in rows {
        print!("| {label} |");
        for s in &sums {
            let mut cell = f(&s[key]);
            if key == "decisions" {
                cell = format!("{} ({} / {})", plain(&s["decisions"]), plain(&s["decisions_applied"]), plain(&s["decisions_refused"]));
            }
            if key == "optimizer_proposals" {
                cell = format!("{} ({})", plain(&s["optimizer_proposals"]), plain(&s["optimizer_sent"]));
            }
            let would = ["leak_frozen_after_ns", "tier_assignments", "caps", "terminations", "tier_changes_by_request"];
            if would.contains(&key) && s["memgov_mode"].as_str().unwrap_or("").starts_with("dry-run") && cell != "0" && cell != "-" {
                cell.push_str(" (dry-run: not applied)");
            }
            print!(" {cell} |");
        }
        println!();
    }
    for s in sums.iter().filter(|s| s["platform"]["reasons"].is_array()) {
        let why: Vec<&str> = s["platform"]["reasons"].as_array().into_iter().flatten().filter_map(Value::as_str).collect();
        println!("\n{} target: {} because {}.", plain(&s["session"]), plain(&s["platform"]["detected"]), why.join("; "));
    }
    for s in sums.iter().filter(|s| s["ota_adaptive"].is_object()) {
        let a = &s["ota_adaptive"];
        println!("\n{} budget-aware OTA verifier: memgov {}, limit {}, buffer {}, private RAM {} ({} bytes verified, CRC {}).",
            plain(&s["session"]), plain(&a["memgov"]), mib(&a["limit_bytes"]), mib(&a["buffer_bytes"]), mib(&a["private_bytes"]), a["bytes"], a["crc32"]);
    }
    for s in sums.iter().filter(|s| s["ota_ram"].is_object()) {
        let ram = &s["ota_ram"];
        println!("\n{} OTA private RAM: whole {}, streamed {}, {:.2}x ({:.2}% saved).",
            plain(&s["session"]), mib(&ram["whole"]["private_bytes"]), mib(&ram["stream"]["private_bytes"]),
            ram["private_factor"].as_f64().unwrap(), ram["saved_percent"].as_f64().unwrap());
    }
    ok
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn nearest_rank_percentiles() {
        let v = vec![10, 20, 30, 40, 50, 60, 70, 80, 90, 100];
        assert_eq!(pct(&v, 0.5), Some(50));
        assert_eq!(pct(&v, 0.99), Some(100));
        assert_eq!(pct(&[], 0.5), None);
    }

    #[test]
    fn platform_comes_from_memgov_and_legacy_sessions_read_not_recorded() {
        let dir = std::env::temp_dir().join(format!("memgov-report-platform-{}", std::process::id()));
        std::fs::create_dir_all(&dir).unwrap();
        let sample = json!({"type":"sample","t_ns":1_000_000_000u64,"total":1000,"free":600,"level":"ok","dry_run":false,"procs":[]});
        // a session recorded before memgov reported its platform: no platform anywhere, no profile
        std::fs::write(dir.join("stream.ndjson"), format!("{}\n{}\n", json!({"type":"hello","interval_ms":500}), sample)).unwrap();
        std::fs::write(dir.join("meta.json"), r#"{"tool":"memgov-studio","target":"root@192.168.56.101:22"}"#).unwrap();
        let s = summarize(&dir).unwrap();
        assert_eq!(s["platform"]["detected"], "not recorded");
        assert_eq!(s["target_profile"], "not recorded");
        // a current session: the live QEMU capture as memgov publishes it, and the requested profile
        let probe: Value = serde_json::from_str(include_str!("../../../tests/fixtures/platform/live-qemu-tcg-epyc-2026-12-09.json")).unwrap();
        let hello = json!({"type":"hello","interval_ms":500,"platform":probe});
        std::fs::write(dir.join("stream.ndjson"), format!("{hello}\n{sample}\n")).unwrap();
        std::fs::write(dir.join("meta.json"), r#"{"tool":"memgov-studio","target_profile":"qemu"}"#).unwrap();
        let s = summarize(&dir).unwrap();
        assert_eq!(s["platform"]["detected"], "qemu");
        assert_eq!(s["platform"]["cpu"], "AMD EPYC Processor");
        assert_eq!(s["target_profile"], "qemu");
        assert!(s["platform"]["reasons"][0].as_str().unwrap().contains("two independent sources"));
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn reaction_latency_counts_only_kernel_triggers_and_cpu_adds_up_each_lifetime() {
        let dir = std::env::temp_dir().join(format!("memgov-report-test-{}", std::process::id()));
        std::fs::create_dir_all(&dir).unwrap();
        let sample = |t: u64, pid: u64, cpu: u64, free: u64| json!({"type":"sample","t_ns":t,"total":1000,"free":free,"level":"ok","dry_run":false,
            "memgov":{"pid":pid,"cpu_ns":cpu,"private":1},"procs":[
                {"pid":7,"name":"a","class":"background","private":300,"protected":0},
                {"pid":8,"name":"b","class":"critical","private":100,"protected":0}]});
        let lines = [
            json!({"type":"hello","interval_ms":500}),
            sample(1_000_000_000, 1, 100, 600), sample(1_500_000_000, 1, 300, 500),
            sample(2_000_000_000, 2, 50, 450), sample(2_500_000_000, 2, 90, 550),   // memgov restarted
            json!({"type":"decision","t_ns":1,"trigger":"tick","action":"tier","latency_ns":9_000_000}),
            json!({"type":"decision","t_ns":2,"trigger":"free_trigger","action":"cap","latency_ns":40_000}),
            json!({"type":"decision","t_ns":3,"trigger":"growth_trigger","action":"cap","latency_ns":60_000}),
        ];
        std::fs::write(dir.join("stream.ndjson"), lines.iter().map(|l| l.to_string() + "\n").collect::<String>()).unwrap();
        let s = summarize(&dir).unwrap();
        assert_eq!(s["reaction_decisions"], 2);
        assert_eq!(s["reaction_latency_max_ns"], 60_000);
        assert_eq!(s["decision_latency_max_ns"], 9_000_000);
        assert_eq!(s["memgov_cpu_ns"], 200 + 40);
        assert_eq!(s["memgov_lifetimes"], 2);
        assert_eq!(s["peak_used_bytes"], 550);
        assert_eq!(s["peak_noncritical_private_bytes"], 300);
        std::fs::remove_dir_all(&dir).ok();
    }

    #[test]
    fn forecast_error_compares_the_prediction_with_the_window_that_followed() {
        let dir = std::env::temp_dir().join(format!("memgov-forecast-test-{}", std::process::id()));
        std::fs::create_dir_all(&dir).unwrap();
        let s = 1_000_000_000u64;
        let mut lines = vec![json!({"type":"hello","interval_ms":500})];
        for i in 0..80u64 {
            lines.push(json!({"type":"sample","t_ns":s * i,"total":1000,"free": if i == 20 { 300 } else { 500 },"level":"ok","dry_run":false,
                "memgov":{"pid":1,"cpu_ns":i},"procs":[]}));
        }
        // at t=10 s it predicted 400 free at worst; the next 30 s went down to 300 -> +100 optimistic
        lines.push(json!({"type":"optimizer","t_ns":10 * s,"horizon_s":30,"predicted":{"current":{"min_free":400},"best":{"min_free":450}},"proposals":[]}));
        // at t=40 s a proposal was sent, so the best plan counts: 450 predicted vs 500 measured -> -50
        lines.push(json!({"type":"optimizer","t_ns":40 * s,"horizon_s":30,"predicted":{"current":{"min_free":100},"best":{"min_free":450}},"proposals":[{"verdict":"sent"}]}));
        // too close to the end: skipped
        lines.push(json!({"type":"optimizer","t_ns":70 * s,"horizon_s":30,"predicted":{"current":{"min_free":1}},"proposals":[]}));
        std::fs::write(dir.join("stream.ndjson"), lines.iter().map(|l| l.to_string() + "\n").collect::<String>()).unwrap();
        let sum = summarize(&dir).unwrap();
        assert_eq!(sum["forecast_checks"], 2);
        assert_eq!(sum["forecast_abs_error_median_bytes"], 50);
        assert_eq!(sum["forecast_abs_error_p90_bytes"], 100);
        assert_eq!(sum["forecast_bias_median_bytes"], -50);
        std::fs::remove_dir_all(&dir).ok();
    }

    #[test]
    fn incomplete_or_contradictory_counters_cannot_be_scored() {
        let stream = json!({"frames":10, "alloc_fail":0, "late":1, "missed":1});
        for log in [
            "@@C frames=10", "cluster: done frames=11 missed=0 alloc_fail=0 late=0",
            "cluster: done frames=11 missed=3 alloc_fail=0 late=3",
            "cluster: done frames=11 missed=2 alloc_fail=0 late=1",
            "cluster: done frames=11 missed=0 alloc_fail=0",
        ] { assert!(terminal_counters(log, &stream).is_err(), "{log}"); }
    }

    #[test]
    fn recorded_cockpit_and_controller_restart_match_the_workload() {
        let battery = Path::new(env!("CARGO_MANIFEST_DIR")).join("../../docs/sessions/battery");
        for (dir, attempted, on_time, streamed) in [
            ("cockpit-baseline", 3570, 1742, 3570), ("cockpit-managed", 3574, 3450, 3574),
            ("fallback-drill-managed", 5250, 5065, 4214),
        ] {
            let s = summarize(&battery.join(dir)).unwrap();
            assert_eq!(s["cluster_frames"], attempted);
            assert_eq!(s["cluster_frames_on_time"], on_time);
            assert_eq!(s["cluster_stream_frames"], streamed);
            assert_eq!(s["cluster_counter_source"], "cluster.log");
        }
    }
}
