//! `memgov-studio report <session>...`: compares recorded sessions (for example baseline vs
//! managed) with exact numbers taken from the recorded stream.

use crate::session;
use serde_json::{json, Value};
use std::path::Path;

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
    let lines = session::read_stream(dir)?;
    let recs: Vec<Value> = lines.iter().filter_map(|l| serde_json::from_str(l).ok()).collect();
    let samples: Vec<&Value> = recs.iter().filter(|r| r["type"] == "sample").collect();
    let decisions: Vec<&Value> = recs.iter().filter(|r| r["type"] == "decision").collect();
    let t_first = samples.first().map(|s| u(s, "t_ns")).unwrap_or(0);
    let t_last = samples.last().map(|s| u(s, "t_ns")).unwrap_or(0);
    let dry_run = samples.iter().any(|s| s["dry_run"] == true);

    let mut min_free = u64::MAX;
    let mut level_ns = [0u64; 3];
    for w in samples.windows(2) {
        let dt = u(w[1], "t_ns").saturating_sub(u(w[0], "t_ns"));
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
    let items = cluster.map(|r| r["items"].clone()).unwrap_or(Value::Null);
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
    let count = |pred: &dyn Fn(&Value) -> bool| decisions.iter().filter(|d| pred(d)).count();

    let mg_first = samples.first().map(|s| u(&s["memgov"], "cpu_ns")).unwrap_or(0);
    let mg_last = samples.last().map(|s| u(&s["memgov"], "cpu_ns")).unwrap_or(0);
    let mg_private = samples.iter().map(|s| u(&s["memgov"], "private")).max().unwrap_or(0);
    let span = t_last.saturating_sub(t_first);

    let opt: Vec<&Value> = recs.iter().filter(|r| r["type"] == "optimizer").collect();
    let mut opt_us: Vec<u64> = opt.iter().map(|o| u(o, "elapsed_us")).collect();
    opt_us.sort_unstable();
    let proposals: Vec<&Value> = opt.iter().flat_map(|o| o["proposals"].as_array().into_iter().flatten()).collect();

    // Per-process numbers for the scenario expectations (maps keyed by process name).
    let mut peak = serde_json::Map::new();
    for p in samples.iter().flat_map(|s| s["procs"].as_array().into_iter().flatten()) {
        if p["protected"].as_i64().unwrap_or(0) != 0 || p["class"] == "unmanaged" {
            continue;
        }
        let name = p["name"].as_str().unwrap_or("?").to_string();
        let v = u(p, "private").max(peak.get(&name).and_then(Value::as_u64).unwrap_or(0));
        peak.insert(name, json!(v));
    }
    let mut fails = serde_json::Map::new();
    for r in recs.iter().filter(|r| r["type"] == "event" && r["kind"] == "report") {
        let name = r["subscriber"].as_str().or_else(|| r["name"].as_str()).unwrap_or("?").to_string();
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

    Ok(json!({
        "session": dir.file_name().map(|n| n.to_string_lossy().to_string()).unwrap_or_default(),
        "memgov_mode": if dry_run { "dry-run (observe only)" } else { "enforcing" },
        "duration_ns": span,
        "samples": samples.len(),
        "cluster_frames": items["frames"], "cluster_frames_lost_to_memory": items["alloc_fail"], "cluster_frames_late": items["late"],
        "min_free_bytes": if min_free == u64::MAX { Value::Null } else { json!(min_free) },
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
        "memgov_cpu_ns": mg_last.saturating_sub(mg_first),
        "memgov_cpu_percent_x1000": if span > 0 { json!((mg_last.saturating_sub(mg_first)) * 100_000 / span) } else { Value::Null },
        "memgov_private_bytes_max": mg_private,
        "optimizer_cycles": opt.len(), "optimizer_median_us": pct(&opt_us, 0.5),
        "optimizer_proposals": proposals.len(), "optimizer_sent": proposals.iter().filter(|p| p["verdict"] == "sent").count(),
        "planners": opt.iter().fold(serde_json::Map::new(), |mut m, o| {
            let k = o["planner"].as_str().unwrap_or("grid").to_string();
            let n = m.get(&k).and_then(Value::as_u64).unwrap_or(0) + 1;
            m.insert(k, json!(n));
            m
        }),
        "peak_private": peak, "failed_allocations": fails,
        "caps_by_process": caps_by_process, "caps_by_class": caps_by_class, "caps_by_source": caps_by_source,
        "control_fallbacks": control.iter().filter(|c| c["event"] == "fallback").count(),
        "control_recoveries": control.iter().filter(|c| c["event"] == "recovered").count(),
        "lease_fallbacks": event_kind("fallback"),
        "memgov_restarts": restarts, "stale_limits_cleared": stale_cleared,
    }))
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

pub fn print_report(dirs: &[String], as_json: bool) {
    let sums: Vec<Value> = dirs
        .iter()
        .map(|d| summarize(Path::new(d)).unwrap_or_else(|e| json!({"session": d, "error": e.to_string()})))
        .collect();
    if as_json {
        println!("{}", serde_json::to_string_pretty(&sums).unwrap_or_default());
        return;
    }
    let rows: Vec<(&str, &str, fn(&Value) -> String)> = vec![
        ("memgov", "memgov_mode", plain),
        ("Duration", "duration_ns", ms),
        ("Cluster frames drawn", "cluster_frames", plain),
        ("Cluster frames lost to memory", "cluster_frames_lost_to_memory", plain),
        ("Cluster frames late (timing)", "cluster_frames_late", plain),
        ("Minimum free RAM", "min_free_bytes", mib),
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
        ("memgov CPU time", "memgov_cpu_ns", |v| v.as_u64().map(|n| format!("{:.3} s", n as f64 / 1e9)).unwrap_or("-".into())),
        ("memgov CPU (% of one core)", "memgov_cpu_percent_x1000", |v| v.as_u64().map(|n| format!("{:.3}%", n as f64 / 1000.0)).unwrap_or("-".into())),
        ("memgov private memory (max)", "memgov_private_bytes_max", mib),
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
}
