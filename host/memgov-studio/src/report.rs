//! C report metrics, with PC-only experiment extensions and presentation.
use crate::{native as c, session};
use serde_json::{json, Value};
use std::{io, path::Path};

pub fn summarize(dir: &Path) -> io::Result<Value> {
    let path = c::text(&dir.to_string_lossy())?; let mut error = [0; 256];
    let output = unsafe { c::mgs_report(path.as_ptr(), error.as_mut_ptr()) };
    c::check(if output.is_null() { -1 } else { 0 }, &error)?;
    let result = serde_json::from_str::<Value>(unsafe { c::borrowed(output) });
    unsafe { c::mgs_free(output.cast()) };
    let mut summary = result?;
    // Scenario-specific OTA and elastic-service checks remain PC experiment tools.
    let records: Vec<Value> = session::read_stream(dir)?.iter().map(|s| serde_json::from_str(s)).collect::<Result<_, _>>()?;
    let samples: Vec<&Value> = records.iter().filter(|r| r["type"] == "sample").collect();
    summary["ota_ram"] = crate::experiments::footprint::read(dir, &samples)?;
    summary["ota_adaptive"] = crate::experiments::footprint::read_adaptive(dir, &samples)?;
    summary.as_object_mut().unwrap().extend(crate::experiments::elastic::summarize(dir, &records)?);
    Ok(summary)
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
