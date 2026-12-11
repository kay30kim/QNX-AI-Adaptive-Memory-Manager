//! Minimum viable RAM. Reads the battery results of a capacity sweep (tools\experiments\ram-sweep.ps1: one
//! directory per guest RAM size, each with a vm.json saying the configured size and what QNX
//! reported) and finds, per strategy, the lowest tested RAM at which every run met the scenario's
//! service contract. A run that ended in an infrastructure error is kept and shown, and makes its
//! capacity unproven for that strategy (it is neither a pass nor a policy failure).
//!
//!   saving % = 100 x (B_reference,min - B_target,min) / B_reference,min

use serde_json::{json, Map, Value};
use std::path::{Path, PathBuf};

fn find(dir: &Path, name: &str, out: &mut Vec<PathBuf>) {
    let Ok(entries) = std::fs::read_dir(dir) else { return };
    let mut entries: Vec<_> = entries.filter_map(Result::ok).map(|e| e.path()).collect();
    entries.sort();
    for p in entries {
        if p.is_dir() {
            find(&p, name, out);
        } else if p.file_name().is_some_and(|n| n == name) {
            out.push(p);
        }
    }
}

/// The capacity a battery result belongs to: the nearest vm.json above it.
fn vm_info(path: &Path) -> Option<Value> {
    let mut d = path.parent();
    while let Some(dir) = d {
        if let Ok(b) = std::fs::read(dir.join("vm.json")) {
            return serde_json::from_slice(&b).ok();
        }
        d = dir.parent();
    }
    None
}

/// Every run of `scenario` found under the directories, with its capacity.
pub fn collect(dirs: &[PathBuf], scenario: &str) -> Result<Vec<Value>, String> {
    let mut files = Vec::new();
    for d in dirs {
        find(d, "battery.json", &mut files);
    }
    let mut runs = Vec::new();
    for f in &files {
        let rows: Value = serde_json::from_slice(&std::fs::read(f).map_err(|e| format!("{}: {e}", f.display()))?)
            .map_err(|e| format!("{}: {e}", f.display()))?;
        let vm = vm_info(f);
        for r in rows.as_array().into_iter().flatten().filter(|r| r["name"] == scenario) {
            let configured = vm.as_ref().and_then(|v| v["configured_mib"].as_u64());
            let reported = r["total_bytes"].as_u64().or_else(|| vm.as_ref().and_then(|v| v["qnx_total_bytes"].as_u64()));
            let Some(capacity) = configured.or_else(|| reported.map(|b| (b as f64 / 1048576.0).round() as u64)) else {
                return Err(format!("{}: a run without a known RAM size (no vm.json and no total_bytes)", f.display()));
            };
            runs.push(json!({"capacity_mib": capacity, "qnx_total_bytes": reported, "mode": r["mode"], "round": r["round"], "pass": r["pass"] == true,
                             "error": r.get("error").cloned().unwrap_or(Value::Null), "failed_checks": r["results"].as_array().into_iter().flatten()
                                 .filter(|c| c["pass"] != true).map(|c| c["metric"].clone()).collect::<Vec<_>>(), "session": r["session"], "file": f.display().to_string()}));
        }
    }
    Ok(runs)
}

/// Pass counts per (mode, capacity), the lowest proven capacity per mode, and the saving.
pub fn analyze(runs: &[Value], reference: &str, target: &str) -> Value {
    let mut caps: Vec<u64> = runs.iter().filter_map(|r| r["capacity_mib"].as_u64()).collect();
    caps.sort_unstable_by(|a, b| b.cmp(a));
    caps.dedup();
    let mut modes: Vec<String> = Vec::new();
    for r in runs {
        let m = r["mode"].as_str().unwrap_or("?").to_string();
        if !modes.contains(&m) {
            modes.push(m);
        }
    }
    let mut cells = Map::new();
    let mut minima = Map::new();
    for m in &modes {
        let mut row = Map::new();
        let mut lowest: Option<u64> = None;
        let mut monotonic = true;
        let mut failed_above = false;
        for c in &caps {
            let these: Vec<&Value> = runs.iter().filter(|r| r["mode"] == m.as_str() && r["capacity_mib"] == *c).collect();
            if these.is_empty() {
                continue;
            }
            let errors = these.iter().filter(|r| !r["error"].is_null()).count();
            let passes = these.iter().filter(|r| r["pass"] == true).count();
            let proven = errors == 0 && passes == these.len();
            if proven {
                if failed_above {
                    monotonic = false;
                }
                lowest = Some(lowest.map_or(*c, |l| l.min(*c)));
            } else if errors == 0 {
                failed_above = true;
            }
            let mut failed: Vec<String> = these.iter().flat_map(|r| r["failed_checks"].as_array().into_iter().flatten().filter_map(|x| x.as_str().map(str::to_string))).collect();
            failed.sort();
            failed.dedup();
            row.insert(c.to_string(), json!({"runs": these.len(), "passes": passes, "errors": errors, "proven": proven, "failed_checks": failed}));
        }
        cells.insert(m.clone(), Value::Object(row));
        minima.insert(m.clone(), json!({"lowest_proven_mib": lowest, "monotonic": monotonic}));
    }
    let lo = |m: &str| minima.get(m).and_then(|v| v["lowest_proven_mib"].as_u64());
    let saving = lo(reference).zip(lo(target)).map(|(r, t)| 100.0 * (r as f64 - t as f64) / r as f64);
    json!({"capacities_mib": caps, "modes": modes, "cells": cells, "minima": minima, "reference": reference, "target": target, "saving_percent": saving,
           "runs": runs.len()})
}

pub fn markdown(a: &Value) -> String {
    let modes: Vec<&str> = a["modes"].as_array().into_iter().flatten().filter_map(Value::as_str).collect();
    let mut s = format!("| Guest RAM | {} |\n|---|{}\n", modes.join(" | "), "---|".repeat(modes.len()));
    for c in a["capacities_mib"].as_array().into_iter().flatten().filter_map(Value::as_u64) {
        let cells: Vec<String> = modes.iter().map(|m| {
            let x = &a["cells"][*m][c.to_string()];
            if x.is_null() {
                return "not run".to_string();
            }
            let mut t = format!("{} {}/{}", if x["proven"] == true { "PASS" } else { "FAIL" }, x["passes"], x["runs"]);
            if x["errors"].as_u64().unwrap_or(0) > 0 {
                t.push_str(&format!(", {} error(s)", x["errors"]));
            }
            let failed: Vec<&str> = x["failed_checks"].as_array().into_iter().flatten().filter_map(Value::as_str).collect();
            if !failed.is_empty() {
                t.push_str(&format!(" ({})", failed.join(", ")));
            }
            t
        }).collect();
        s.push_str(&format!("| {c} MiB | {} |\n", cells.join(" | ")));
    }
    s.push_str("\nLowest guest RAM at which every run met the contract:\n\n");
    for m in &modes {
        let v = &a["minima"][*m];
        s.push_str(&format!("- {m}: {}{}\n", v["lowest_proven_mib"].as_u64().map(|n| format!("{n} MiB")).unwrap_or_else(|| "none of the tested sizes".into()),
                            if v["monotonic"] == false { " (not monotonic: a larger size failed)" } else { "" }));
    }
    if let Some(p) = a["saving_percent"].as_f64() {
        s.push_str(&format!("\nRAM saving, {} vs {}: {p:.1}% less guest RAM for the same contract.\n", a["target"].as_str().unwrap_or(""), a["reference"].as_str().unwrap_or("")));
    }
    s
}

/// `memgov-studio capacity <dir>... [--scenario ram-contract] [--reference static] [--target adaptive] [--json]`
pub fn command(raw: &[String]) -> i32 {
    let mut dirs = Vec::new();
    let (mut scenario, mut reference, mut target, mut as_json) = ("ram-contract".to_string(), "static".to_string(), "adaptive".to_string(), false);
    let mut i = 2;
    while i < raw.len() {
        match raw[i].as_str() {
            "--scenario" => { i += 1; scenario = raw.get(i).cloned().unwrap_or_default(); }
            "--reference" => { i += 1; reference = raw.get(i).cloned().unwrap_or_default(); }
            "--target" => { i += 1; target = raw.get(i).cloned().unwrap_or_default(); }
            "--json" => as_json = true,
            d => dirs.push(PathBuf::from(d)),
        }
        i += 1;
    }
    if dirs.is_empty() {
        eprintln!("usage: memgov-studio capacity <sweep-dir>... [--scenario ram-contract] [--reference static] [--target adaptive] [--json]");
        return 2;
    }
    let runs = match collect(&dirs, &scenario) {
        Ok(r) if !r.is_empty() => r,
        Ok(_) => { eprintln!("memgov-studio: no {scenario} runs found"); return 1; }
        Err(e) => { eprintln!("memgov-studio: {e}"); return 1; }
    };
    let a = analyze(&runs, &reference, &target);
    let md = markdown(&a);
    let _ = std::fs::write(dirs[0].join("capacity.md"), &md);
    let _ = std::fs::write(dirs[0].join("capacity.json"), serde_json::to_vec_pretty(&a).unwrap_or_default());
    if as_json { println!("{}", serde_json::to_string_pretty(&a).unwrap_or_default()); } else { print!("{md}"); }
    0
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn lowest_proven_capacity_and_saving_with_errors_kept_apart() {
        let root = std::env::temp_dir().join(format!("memgov-capacity-test-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&root);
        let run = |mode: &str, pass: bool, error: Option<&str>| {
            let mut r = json!({"name":"ram-contract","mode":mode,"round":1,"pass":pass,"total_bytes":null,
                               "results":[{"metric":"tile_on_time_percent.map-tiles","pass":pass}]});
            if let Some(e) = error { r["error"] = json!(e); }
            r
        };
        let write = |cap: u64, rows: Vec<Value>| {
            let d = root.join(format!("{cap}-mib")).join("20261130-battery");
            std::fs::create_dir_all(&d).unwrap();
            std::fs::write(root.join(format!("{cap}-mib")).join("vm.json"), json!({"configured_mib":cap,"qnx_total_bytes":cap*1048576-400000}).to_string()).unwrap();
            std::fs::write(d.join("battery.json"), Value::Array(rows).to_string()).unwrap();
        };
        write(1024, vec![run("static", true, None), run("adaptive", true, None), run("static", true, None), run("adaptive", true, None)]);
        write(768, vec![run("static", true, None), run("adaptive", true, None)]);
        write(640, vec![run("static", false, None), run("adaptive", true, None), run("adaptive", true, None)]);
        write(512, vec![run("static", false, None), run("adaptive", true, None), run("adaptive", false, Some("ssh timed out"))]);
        let runs = collect(&[root.clone()], "ram-contract").unwrap();
        assert_eq!(runs.len(), 12);
        let a = analyze(&runs, "static", "adaptive");
        assert_eq!(a["minima"]["static"]["lowest_proven_mib"], 768);
        assert_eq!(a["minima"]["adaptive"]["lowest_proven_mib"], 640, "an infrastructure error leaves 512 MiB unproven");
        assert_eq!(a["cells"]["adaptive"]["512"]["errors"], 1);
        assert_eq!(a["cells"]["static"]["640"]["failed_checks"][0], "tile_on_time_percent.map-tiles");
        assert!((a["saving_percent"].as_f64().unwrap() - 16.666).abs() < 0.01);
        let md = markdown(&a);
        assert!(md.contains("| 640 MiB | FAIL 0/1 (tile_on_time_percent.map-tiles) | PASS 2/2 |"), "{md}");
        assert!(md.contains("16.7% less guest RAM"), "{md}");
        let _ = std::fs::remove_dir_all(&root);
    }
}
