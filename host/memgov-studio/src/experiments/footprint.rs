//! Match completed OTA work to independent, time-aligned QNX private-memory samples.
use serde_json::{json, Value};
use std::{fs, io, path::Path};

fn invalid(reason: &str) -> io::Error { io::Error::new(io::ErrorKind::InvalidData, reason) }

fn arm(log: &Value, strategy: &str, samples: &[&Value]) -> io::Result<Value> {
    let number = |key: &str| log[key].as_u64().ok_or_else(|| invalid(&format!("OTA {strategy}: missing {key}")));
    let pid = number("pid")?;
    let start = number("resident_from_ns")?;
    let end = number("resident_until_ns")?;
    let bytes = number("bytes")?;
    let capacity = number("buffer_bytes")?;
    let capacity_ok = match strategy {
        "whole" => capacity == bytes,
        "stream" => capacity == bytes.min(256 * 1024),
        "adaptive" => capacity > 0 && capacity <= bytes,
        _ => false,
    };
    if log["strategy"] != strategy || bytes == 0 || pid == 0 || start >= end || !capacity_ok {
        return Err(invalid("invalid OTA verifier result"));
    }
    let name = format!("ota-{strategy}");
    let mut readings = std::collections::BTreeMap::new();
    for sample in samples {
        let t = sample["t_ns"].as_u64().unwrap_or(0);
        if t < start || t >= end { continue; }
        for p in sample["procs"].as_array().into_iter().flatten() {
            if p["pid"].as_u64() == Some(pid) && p["name"] == name && p["class"] == "background" {
                let private = p["private"].as_u64().ok_or_else(|| invalid("missing QNX private bytes"))?;
                let used = sample["total"].as_u64().and_then(|total| total.checked_sub(sample["free"].as_u64()?))
                    .ok_or_else(|| invalid("invalid system RAM sample"))?;
                readings.insert(t, (private, used));
            }
        }
    }
    if readings.len() < 2 || readings.values().any(|(private, used)| *private < capacity || private > used) {
        return Err(invalid(&format!("OTA {strategy}: insufficient resident-buffer samples for PID {pid}")));
    }
    Ok(json!({"bytes":bytes, "crc32":number("crc32")?, "buffer_bytes":capacity,
              "private_bytes":readings.values().map(|r| r.0).max(), "system_used_bytes":readings.values().map(|r| r.1).max(),
              "samples":readings.len(), "service_ns":number("service_ns")?,
              "memgov":log["memgov"], "limit_bytes":log["limit_bytes"]}))
}

fn compare(whole: &Value, stream: &Value, samples: &[&Value]) -> io::Result<Value> {
    let a = arm(whole, "whole", samples)?;
    let b = arm(stream, "stream", samples)?;
    if a["bytes"] != b["bytes"] || a["crc32"] != b["crc32"] || whole["pid"] == stream["pid"] {
        return Err(invalid("OTA runs must finish identical work in separate processes"));
    }
    let before = a["private_bytes"].as_u64().unwrap();
    let after = b["private_bytes"].as_u64().unwrap();
    Ok(json!({"bytes":a["bytes"], "crc32":a["crc32"], "whole":a, "stream":b,
        "private_factor":before as f64 / after as f64, "saved_bytes":i128::from(before)-i128::from(after),
        "saved_percent":100.0*(1.0-after as f64/before as f64)}))
}

/// The workload log ends with its JSON result; anything before it (diagnostics) is ignored.
fn last_json(path: &Path) -> io::Result<Value> {
    let text = fs::read_to_string(path)?;
    let line = text.lines().rev().find(|l| l.trim_start().starts_with('{')).ok_or_else(|| invalid("no JSON result in the workload log"))?;
    Ok(serde_json::from_str(line)?)
}

/// The budget-aware verifier (ota-adaptive): what it was allowed, what it used, measured by QNX.
pub fn read_adaptive(dir: &Path, samples: &[&Value]) -> io::Result<Value> {
    let path = dir.join("ota-adaptive.log");
    if !path.exists() {
        return Ok(Value::Null);
    }
    let log = last_json(&path)?;
    let mut arm = arm(&log, "adaptive", samples)?;
    let limit = log["limit_bytes"].as_u64().unwrap_or(0);
    if limit > 0 && arm["private_bytes"].as_u64().is_some_and(|p| p > limit) {
        return Err(invalid("ota-adaptive exceeded the limit it reported"));
    }
    arm["within_limit"] = json!(limit == 0 || arm["private_bytes"].as_u64().is_some_and(|p| p <= limit));
    Ok(arm)
}

pub fn read(dir: &Path, samples: &[&Value]) -> io::Result<Value> {
    let whole = dir.join("ota-whole.log");
    let stream = dir.join("ota-stream.log");
    if !whole.exists() && !stream.exists() { return Ok(Value::Null); }
    compare(&serde_json::from_slice(&fs::read(whole)?)?, &serde_json::from_slice(&fs::read(stream)?)?, samples)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn private_ratio_needs_equal_work_and_independent_pid_samples_inside_each_hold() {
        let log = |strategy, pid, capacity| json!({"strategy":strategy,"pid":pid,"bytes":1048576,
            "crc32":123,"buffer_bytes":capacity,"resident_from_ns":10,"resident_until_ns":20,"service_ns":5});
        let whole = log("whole", 1, 1048576);
        let stream = log("stream", 2, 262144);
        let s = |t, private| json!({"t_ns":t,"total":16777216,"free":4194304,"procs":[
            {"name":"ota-whole","class":"background","pid":1,"private":2097152},
            {"name":"ota-stream","class":"background","pid":2,"private":private}]});
        let a = s(10, 524288);
        let b = s(19, 524288);
        let outside = s(20, 8388608);
        let samples = [&a,&b,&outside];
        let result = compare(&whole, &stream, &samples).unwrap();
        assert_eq!(result["private_factor"], 4.0);
        assert_eq!(result["saved_percent"], 75.0);
        assert_eq!(result["saved_bytes"], 1572864);
        for (k,v) in [("bytes",json!(1048575)),("crc32",json!(124)),("pid",json!(1)),("strategy",json!("whole"))] {
            let mut broken = stream.clone();
            broken[k] = v;
            assert!(compare(&whole,&broken,&samples).is_err(), "{k}");
        }
        assert!(compare(&whole,&stream,&[&a,&a,&outside]).is_err());
        assert!(compare(&whole,&stream,&[&a,&s(19,0)]).is_err());
    }

    #[test]
    fn adaptive_arm_reports_its_limit_and_rejects_impossible_buffers() {
        let log = |capacity: u64| json!({"strategy":"adaptive","pid":3,"bytes":1048576,"crc32":7,"buffer_bytes":capacity,
            "resident_from_ns":10,"resident_until_ns":20,"service_ns":5,"memgov":"enforcing","limit_bytes":2097152});
        let s = |t, private| json!({"t_ns":t,"total":16777216,"free":4194304,"procs":[
            {"name":"ota-adaptive","class":"background","pid":3,"private":private}]});
        let (a, b) = (s(11, 1_300_000), s(18, 1_310_000));
        let arm = arm(&log(655360), "adaptive", &[&a, &b]).unwrap();
        assert_eq!(arm["private_bytes"], 1_310_000);
        assert_eq!(arm["limit_bytes"], 2097152);
        assert!(super::arm(&log(0), "adaptive", &[&a, &b]).is_err());
        assert!(super::arm(&log(2_000_000), "adaptive", &[&a, &b]).is_err()); // larger than the image
    }
}
