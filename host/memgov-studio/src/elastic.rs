//! The minimum-RAM experiment's numbers: what each elastic tile service delivered (its own terminal
//! line, the service contract) and what memgov's admission and reclaim protocol did (its telemetry
//! events), including the checks that the protocol never credited more than it could verify.

use serde_json::{json, Map, Value};
use std::fs;
use std::io;
use std::path::Path;

fn invalid(msg: &str) -> io::Error {
    io::Error::new(io::ErrorKind::InvalidData, msg.to_string())
}

fn pct(sorted: &[f64], p: f64) -> Option<f64> {
    if sorted.is_empty() {
        return None;
    }
    let idx = ((sorted.len() as f64 * p).ceil() as usize).clamp(1, sorted.len()) - 1;
    Some(sorted[idx])
}

/// The last `{"service":...}` line of every workload log in the session, keyed by service name.
pub fn read_services(dir: &Path) -> io::Result<Map<String, Value>> {
    let mut out = Map::new();
    if !dir.is_dir() {
        return Ok(out);
    }
    let mut logs: Vec<_> = fs::read_dir(dir)?.filter_map(Result::ok).map(|e| e.path()).filter(|p| p.extension().is_some_and(|x| x == "log")).collect();
    logs.sort();
    for path in logs {
        let text = fs::read_to_string(&path)?;
        let Some(line) = text.lines().rev().find(|l| l.starts_with("{\"service\":")) else { continue };
        let v: Value = serde_json::from_str(line).map_err(|e| invalid(&format!("{}: bad service line: {e}", path.display())))?;
        let name = v["service"].as_str().ok_or_else(|| invalid("service line without a name"))?.to_string();
        for key in ["requests", "expected_requests", "on_time", "late", "checksum", "peak_cache_bytes"] {
            if !v[key].is_u64() {
                return Err(invalid(&format!("{}: service line misses {key}", path.display())));
            }
        }
        out.insert(name, v);
    }
    Ok(out)
}

/// Summary fields: per-service maps for the scenario expectations, plus the protocol ledger.
pub fn summarize(dir: &Path, recs: &[Value]) -> io::Result<Map<String, Value>> {
    let services = read_services(dir)?;
    let mut m = Map::new();
    let maps = [
        ("tile_requests", "requests"), ("tile_expected_requests", "expected_requests"), ("tile_on_time_percent", "on_time_percent"),
        ("tile_late", "late"), ("tile_checksum", "checksum"), ("tile_p99_us", "p99_us"), ("tile_max_us", "max_us"),
        ("tile_peak_cache_bytes", "peak_cache_bytes"), ("tile_alloc_fails", "alloc_fails"), ("tile_grants", "grants"),
        ("tile_denied", "denied"), ("tile_reclaims", "reclaims"), ("tile_released_bytes", "released_bytes"),
        ("tile_service_mean_us", "service_mean_us"), ("tile_warm_short", "warm_short"),
    ];
    for (map, key) in maps {
        let mut v = Map::new();
        for (name, s) in &services {
            v.insert(name.clone(), s[key].clone());
        }
        m.insert(map.to_string(), Value::Object(v));
    }
    // every service did exactly the work it was given (0 = all complete)
    let incomplete = services.values().filter(|s| s["requests"] != s["expected_requests"]).count();
    m.insert("tile_services".into(), json!(services.len()));
    m.insert("tile_services_incomplete".into(), json!(incomplete));
    let min_on_time = services.values().filter_map(|s| s["on_time_percent"].as_f64()).fold(None, |a: Option<f64>, x| Some(a.map_or(x, |a| a.min(x))));
    m.insert("tile_min_on_time_percent".into(), json!(min_on_time));
    m.insert("tile".into(), Value::Object(services));

    fn events<'a>(recs: &'a [Value], k: &'a str) -> impl Iterator<Item = &'a Value> + 'a {
        recs.iter().filter(move |r| r["type"] == "event" && r["kind"] == k)
    }
    let sum = |k: &str, f: &str| events(recs, k).filter_map(|r| r[f].as_u64()).sum::<u64>();
    let acks: Vec<&Value> = events(recs, "reclaim_ack").filter(|r| r["stale"] != true).collect();
    let mut ack_ms: Vec<f64> = acks.iter().filter_map(|r| r["ms"].as_f64()).collect();
    ack_ms.sort_by(f64::total_cmp);
    let mut wait: Vec<f64> = events(recs, "grant").filter_map(|r| r["wait_ms"].as_f64()).collect();
    wait.sort_by(f64::total_cmp);
    // invariant: memgov never credits more than the donor acknowledged or than its private memory dropped
    let over_credit = acks.iter().filter(|r| {
        let c = r["credited"].as_u64().unwrap_or(0);
        c > r["acked"].as_u64().unwrap_or(0) || c > r["observed"].as_u64().unwrap_or(0)
    }).count();
    for (k, v) in [
        ("grant_requests", json!(events(recs, "grant_request").count())),
        ("grants", json!(events(recs, "grant").count())),
        ("grants_denied", json!(events(recs, "grant_denied").count())),
        ("granted_bytes", json!(sum("grant", "granted"))),
        ("grants_after_reclaim", json!(events(recs, "grant").filter(|r| r["credited"].as_u64().unwrap_or(0) > 0).count())),
        ("reclaim_requests", json!(events(recs, "reclaim_request").count())),
        ("reclaim_acks", json!(acks.len())),
        ("reclaim_refusals", json!(acks.iter().filter(|r| r["refused"] == true).count())),
        ("reclaim_stale_acks", json!(events(recs, "reclaim_ack").filter(|r| r["stale"] == true).count())),
        ("reclaim_timeouts", json!(events(recs, "reclaim_timeout").count())),
        ("reclaim_asked_bytes", json!(sum("reclaim_request", "asked"))),
        ("reclaim_acked_bytes", json!(acks.iter().filter_map(|r| r["acked"].as_u64()).sum::<u64>())),
        ("reclaim_observed_bytes", json!(acks.iter().filter_map(|r| r["observed"].as_u64()).sum::<u64>())),
        ("reclaim_credited_bytes", json!(acks.iter().filter_map(|r| r["credited"].as_u64()).sum::<u64>())),
        ("reclaim_over_credit", json!(over_credit)),
        ("reclaim_ack_ms_p50", json!(pct(&ack_ms, 0.5))),
        ("reclaim_ack_ms_max", json!(ack_ms.last())),
        ("grant_wait_ms_p50", json!(pct(&wait, 0.5))),
        ("grant_wait_ms_max", json!(wait.last())),
    ] {
        m.insert(k.to_string(), v);
    }
    Ok(m)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn services_and_the_reclaim_ledger_are_read_and_checked() {
        let dir = std::env::temp_dir().join(format!("memgov-elastic-test-{}", std::process::id()));
        let _ = fs::remove_dir_all(&dir);
        fs::create_dir_all(&dir).unwrap();
        let line = |name: &str, req: u64, on: f64| format!(
            "@@S t_ns=1\n{{\"service\":\"{name}\",\"requests\":{req},\"expected_requests\":450,\"on_time\":{req},\"late\":0,\"on_time_percent\":{on},\"checksum\":77,\"peak_cache_bytes\":201326592,\"p99_us\":900,\"max_us\":1200,\"alloc_fails\":0,\"grants\":6,\"denied\":0,\"reclaims\":5,\"released_bytes\":100}}\n");
        fs::write(dir.join("map-tiles.log"), line("map-tiles", 450, 100.0)).unwrap();
        fs::write(dir.join("media-thumbs.log"), line("media-thumbs", 449, 98.5)).unwrap();
        fs::write(dir.join("cluster.log"), "cluster: done frames=1\n").unwrap();
        let recs = vec![
            json!({"type":"event","kind":"grant_request","id":1}),
            json!({"type":"event","kind":"reclaim_request","id":1,"asked":100}),
            json!({"type":"event","kind":"reclaim_ack","id":1,"asked":100,"acked":100,"observed":90,"credited":90,"refused":false,"ms":1.5}),
            json!({"type":"event","kind":"reclaim_ack","id":2,"released":5,"stale":true}),
            json!({"type":"event","kind":"grant","id":1,"granted":90,"credited":90,"wait_ms":2}),
            json!({"type":"event","kind":"grant_denied","id":3}),
        ];
        let m = summarize(&dir, &recs).unwrap();
        assert_eq!(m["tile_services"], 2);
        assert_eq!(m["tile_services_incomplete"], 1);          // media-thumbs served 449 of 450
        assert_eq!(m["tile_min_on_time_percent"], 98.5);
        assert_eq!(m["tile_on_time_percent"]["map-tiles"], 100.0);
        assert_eq!(m["reclaim_acks"], 1);                      // the stale one is counted apart
        assert_eq!(m["reclaim_stale_acks"], 1);
        assert_eq!(m["reclaim_credited_bytes"], 90);
        assert_eq!(m["reclaim_over_credit"], 0);
        assert_eq!(m["grants_after_reclaim"], 1);
        assert_eq!(m["grants_denied"], 1);
        let bad = vec![json!({"type":"event","kind":"reclaim_ack","id":1,"acked":50,"observed":90,"credited":60})];
        assert_eq!(summarize(&dir, &bad).unwrap()["reclaim_over_credit"], 1);
        fs::write(dir.join("broken.log"), "{\"service\":\"x\",\"requests\":1}\n").unwrap();
        assert!(summarize(&dir, &recs).is_err(), "a service line without its counters is an error, not a zero");
        let _ = fs::remove_dir_all(&dir);
    }
}
