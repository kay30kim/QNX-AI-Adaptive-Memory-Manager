//! Read-only JSON bridge to the SAME model, MILP and simulator used by Studio.
//! No SSH, control lease, policy commands or API credentials in this executable.
#![allow(dead_code)]
mod optimizer;
mod solver;
mod advisor;

use optimizer::{Observation, Plan, Settings, SimResult, MIB};
use serde_json::{json, Value};
use std::collections::{HashMap, HashSet};
use std::io::{Read, Write};
use std::time::Instant;

fn err<T>(s: &str) -> Result<T, String> { Err(s.into()) }
fn number(v: &Value, k: &str) -> Result<u64, String> {
    v.get(k).and_then(Value::as_u64).ok_or_else(|| format!("invalid {k}"))
}

fn checked_sample(v: &Value) -> Result<(), String> {
    if v["dry_run"].as_bool() != Some(false) { return err("need enforced-limit telemetry: dry-run counters are intended, not applied limits"); }
    let total = number(v, "total")?;
    if total == 0 || number(v, "free")? > total { return err("invalid sample memory"); }
    number(v, "t_ns")?;
    for c in ["normal", "background"] {
        if number(&v["tiers"], c)? > 1000 { return err("invalid sample tier"); }
    }
    let ps = v["procs"].as_array().ok_or("missing processes")?;
    if ps.len() > 1024 { return err("too many processes"); }
    let mut seen = HashSet::new();
    for p in ps {
        let pid = number(p, "pid")?;
        if pid == 0 || pid > i32::MAX as u64 || !seen.insert(pid) { return err("invalid/duplicate PID"); }
        number(p, "private")?;
        number(p, "cap")?;
        if !matches!(p["protected"].as_u64(), Some(0 | 1)) { return err("invalid protection flag"); }
        if !matches!(p["class"].as_str(), Some("normal" | "background" | "critical" | "unmanaged")) {
            return err("invalid process class");
        }
        if p["name"].as_str().filter(|s| !s.is_empty() && s.len() <= 256).is_none() {
            return err("invalid process name");
        }
    }
    Ok(())
}

/// Select only past samples, from one governor lifetime. Never use future samples to fit a model.
fn select(records: &[Value], at: Option<f64>) -> Result<(Value, Vec<Value>, f64), String> {
    let mut start = None;
    let mut samples = Vec::new();
    let mut first: Option<u64> = None;
    let mut previous = None;
    let mut boundaries = HashMap::new();
    if at.is_some_and(|s| !s.is_finite() || !(0.0..=86400.0).contains(&s)) { return err("invalid snapshot offset"); }
    for v in records {
        if let (Some(t0), Some(offset), Some(t)) = (first, at, v["t_ns"].as_u64()) {
            if t > t0.saturating_add((offset * 1e9) as u64) { continue; }
        }
        if v["type"] == "event" && v["kind"] == "start" {
            start = Some(v.clone()); samples.clear(); first = None; previous = None; boundaries.clear();
        }
        if v["type"] == "event" && matches!(v["kind"].as_str(), Some("process_exec" | "process_exit" | "process_death")) {
            if let (Some(pid), Some(t)) = (v["pid"].as_u64(), v["t_ns"].as_u64()) { boundaries.insert(pid, t); }
        }
        if v["type"] != "sample" { continue; }
        checked_sample(v)?;
        let t = number(v, "t_ns")?;
        let t0 = *first.get_or_insert(t);
        if at.is_some_and(|s| t > t0.saturating_add((s * 1e9) as u64)) { break; }
        if previous.is_some_and(|p| t <= p) { return err("non-increasing sample time"); }
        previous = Some(t);
        samples.push(v.clone());
    }
    let start = start.ok_or("start event required: use a complete memgov stream")?;
    let last = samples.last().ok_or("no samples")?;
    let t = number(last, "t_ns")?;
    let total = number(last, "total")?;
    let offset = (t - first.unwrap()) as f64 / 1e9;
    if at.is_some_and(|s| s - offset > 2.0) { return err("requested snapshot is past the recording"); }
    samples.retain(|s| s["t_ns"].as_u64().unwrap() >= t.saturating_sub(60_000_000_000));
    if samples.len() < 6 || t - number(&samples[0], "t_ns")? < 5_000_000_000 {
        return err("need at least 6 samples spanning 5 seconds");
    }
    if samples.iter().any(|s| s["total"].as_u64() != Some(total)) { return err("RAM size changed within snapshot"); }
    // Avoid fitting through a PID's exit/exec boundary (including PID reuse).
    for s in &mut samples {
        let st = s["t_ns"].as_u64().unwrap();
        s["procs"].as_array_mut().unwrap().retain(|p| {
            boundaries.get(&p["pid"].as_u64().unwrap()).is_none_or(|b| st >= *b)
        });
    }
    Ok((start, samples, offset))
}

fn context(start: &Value, samples: &[Value], reserve: f64) -> Result<(Observation, Settings), String> {
    if !reserve.is_finite() || reserve < 0.0 { return err("invalid reserve"); }
    for class in ["normal", "background"] {
        let b = start["config"]["tier_bounds"][class].as_array().ok_or("missing configured tier bounds")?;
        if b.len() != 2 || b[0].as_u64().is_none() || b[1].as_u64().is_none()
            || b[0].as_u64() > b[1].as_u64() || b[1].as_u64().unwrap() > 1000 { return err("invalid tier bounds"); }
    }
    let refs: Vec<&Value> = samples.iter().collect();
    let obs = optimizer::observe(&refs, Some(start), 60.0).ok_or("cannot fit observation")?;
    let settings = Settings { horizon_s: 30, reserve_bytes: obs.reserve(reserve * MIB) };
    if settings.reserve_bytes > obs.total as f64 { return err("reserve exceeds total RAM"); }
    advisor::validate(&obs, &[], &Plan::keep(obs.tier_normal, obs.tier_background))?;
    Ok((obs, settings))
}

fn strict_plan(v: &Value, obs: &Observation) -> Result<Plan, String> {
    if v.as_object().is_none_or(|o| o.len() != 3) { return err("invalid plan fields"); }
    let tn = number(v, "tier_normal")?;
    let tb = number(v, "tier_background")?;
    if tn > 1000 || tb > 1000 { return err("tier out of range"); }
    let caps = v["caps"].as_array().ok_or("invalid caps")?;
    let ms = optimizer::models(obs);
    let mut seen = HashSet::new();
    let mut out = Vec::new();
    for c in caps {
        if c.as_object().is_none_or(|o| o.len() != 2) { return err("invalid cap fields"); }
        let pid = number(c, "pid")?;
        let cap = number(c, "cap")?;
        if pid == 0 || pid > i32::MAX as u64 || !seen.insert(pid) || cap > obs.total {
            return err("invalid cap/PID");
        }
        if cap > 0 && ms.iter().any(|m| m.pid == pid as i64 && (cap as f64) < m.current) {
            return err("new cap below current usage: lowering RLIMIT_DATA does not reclaim held memory");
        }
        out.push((pid as i64, cap));
    }
    let p = Plan { tier_normal: tn as u32, tier_background: tb as u32, caps: out };
    advisor::validate(obs, &ms, &p)?;
    Ok(p)
}

fn prepare(v: &Value) -> Result<Value, String> {
    let records = v["records"].as_array().ok_or("records required")?;
    let at = if v["at_seconds"].is_null() { None } else { Some(v["at_seconds"].as_f64().ok_or("invalid offset")?) };
    let reserve = v["reserve_mib"].as_f64().unwrap_or(128.0);
    let (start, samples, offset) = select(records, at)?;
    let (obs, cfg) = context(&start, &samples, reserve)?;
    let ms = optimizer::models(&obs);
    if ms.is_empty() { return err("no managed processes in snapshot"); }
    let started = Instant::now();
    let grid = optimizer::optimize(&obs, &cfg);
    let out = solver::solve(&obs, &cfg, &solver::SolverConfig::default(), Some(&grid.best))?;
    strict_plan(&out.best.to_json(), &obs)?;
    Ok(json!({"type":"shadow_snapshot", "version":1, "start":start, "samples":samples,
        "reserve_mib":reserve, "snapshot_offset_s":offset,
        "observation":advisor::observation_message(&obs, &ms, &cfg),
        "solver_plan":out.best.to_json(), "solver_stats":out.stats,
        "solver_elapsed_ms":started.elapsed().as_secs_f64() * 1000.0,
        "solver_engine":solver::ENGINE, "applied":false}))
}

fn metric(r: &SimResult) -> Value {
    json!({"cost":r.cost, "min_free_bytes":r.min_free, "deficit_mib_s":r.deficit_mib_s, "budget_mib_s":r.budget_mib_s})
}

fn compare_metrics(reference: &SimResult, candidate: &SimResult) -> Value {
    let delta = reference.cost - candidate.cost;
    let tolerance = (reference.cost.abs().max(candidate.cost.abs()) * 1e-9).max(1e-6);
    let verdict = if delta.abs() <= tolerance { "tie" } else if delta > 0.0 { "ai_lower_predicted_cost" } else { "solver_lower_predicted_cost" };
    let clear = delta >= (reference.cost * 0.05).max(10.0);
    json!({"verdict":verdict, "predicted_better_than_solver":delta > tolerance,
        "meaningful_predicted_improvement":clear,
        "required_improvement_cost":(reference.cost * 0.05).max(10.0),
        "solver_minus_ai_cost":delta,
        "predicted_improvement_pct":if reference.cost > tolerance { Some(100.0 * delta / reference.cost) } else { None },
        "actual_performance_evaluated":false, "measured_memory_savings_bytes":Value::Null,
        "eligible_for_application":false})
}

fn evaluate(v: &Value) -> Result<Value, String> {
    let s = &v["snapshot"];
    if s["type"] != "shadow_snapshot" || s["version"] != 1 { return err("invalid snapshot version"); }
    let samples = s["samples"].as_array().ok_or("snapshot samples missing")?;
    for sample in samples { checked_sample(sample)?; }
    let (obs, cfg) = context(&s["start"], samples, s["reserve_mib"].as_f64().ok_or("missing reserve")?)?;
    let ms = optimizer::models(&obs);
    if advisor::observation_message(&obs, &ms, &cfg) != s["observation"] { return err("snapshot observation mismatch"); }
    let solver = strict_plan(&s["solver_plan"], &obs)?;
    let ai = strict_plan(&v["candidate_plan"], &obs)?;
    let current = Plan::keep(obs.tier_normal, obs.tier_background);
    let score = |p: &Plan| optimizer::simulate(&obs, &ms, p, &cfg, &current);
    let (cr, sr, ar) = (score(&current), score(&solver), score(&ai));
    let mut comparison = compare_metrics(&sr, &ar);
    comparison["kind"] = json!("studio_simulation_same_snapshot");
    comparison["evaluator"] = json!("optimizer::simulate");
    comparison["horizon_s"] = json!(cfg.horizon_s);
    comparison["weights"] = s["observation"]["weights"].clone();
    comparison["tier_slack_weight"] = json!(optimizer::W_SLACK);
    comparison["current"] = metric(&cr); comparison["solver"] = metric(&sr); comparison["ai"] = metric(&ar);
    comparison["applied"] = json!(false);
    Ok(comparison)
}

fn execute(v: &Value) -> Result<Value, String> {
    match v["operation"].as_str() { Some("prepare") => prepare(v), Some("evaluate") => evaluate(v), _ => err("unknown operation") }
}

fn main() {
    let mut bytes = Vec::new();
    let r = std::io::stdin().take(16 * 1024 * 1024 + 1).read_to_end(&mut bytes);
    let result = if r.is_err() || bytes.len() > 16 * 1024 * 1024 { err("input too large or unreadable") }
        else { serde_json::from_slice::<Value>(&bytes).map_err(|_| "invalid JSON".into()).and_then(|v| execute(&v)) };
    match result {
        Ok(v) => { let _ = writeln!(std::io::stdout(), "{v}"); }
        Err(e) => { eprintln!("memgov-shadow: {e}"); std::process::exit(2); }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    fn stream() -> Vec<Value> {
        let mut r = vec![json!({"type":"event","kind":"start","config":{"tier_bounds":{"normal":[850,950],"background":[600,850]}}})];
        for i in 0..12 { r.push(json!({"type":"sample","t_ns":(i+1)*1_000_000_000u64,
            "total":536870912,"free":268435456,"dry_run":false,"tiers":{"normal":900,"background":750},"procs":[
            {"pid":1,"name":"critical","class":"critical","protected":0,"private":16777216,"cap":0,"cap_reason":"none"},
            {"pid":2,"name":"cache","class":"background","protected":0,"private":33554432+i*2097152,"cap":0,"cap_reason":"none"}]})); }
        r
    }
    #[test] fn selection_has_no_future_and_rejects_short_or_reordered_history() {
        let r = stream();
        let (_, s, offset) = select(&r, Some(6.0)).unwrap();
        assert_eq!(s.len(), 7); assert_eq!(offset, 6.0);
        assert!(select(&r, Some(3.0)).is_err()); assert!(select(&r, Some(100.0)).is_err());
        let mut bad = r.clone(); bad.swap(5,6); assert!(select(&bad, None).is_err());
        assert!(select(&r[1..], None).is_err());
    }
    #[test] fn identical_policy_ties_and_tampered_or_unsafe_input_fails() {
        let s = prepare(&json!({"records":stream(),"at_seconds":6})).unwrap();
        let mut v = json!({"snapshot":s,"candidate_plan":s["solver_plan"]});
        let e = evaluate(&v).unwrap(); assert_eq!(e["verdict"], "tie");
        assert_eq!(e["actual_performance_evaluated"], false); assert_eq!(e["eligible_for_application"], false);
        v["candidate_plan"]["caps"] = json!([{"pid":1,"cap":8388608}]); assert!(evaluate(&v).is_err());
        v["candidate_plan"] = s["solver_plan"].clone();
        v["snapshot"]["observation"]["free"] = json!(1); assert!(evaluate(&v).is_err());
    }
    #[test] fn verdicts_use_unrounded_cost_and_handle_zero_reference() {
        let r = |c| SimResult {cost:c,min_free:0.0,deficit_mib_s:[0.0;3],budget_mib_s:[0.0;3]};
        assert_eq!(compare_metrics(&r(100.0), &r(80.0))["meaningful_predicted_improvement"], true);
        assert_eq!(compare_metrics(&r(100.0), &r(99.0))["meaningful_predicted_improvement"], false);
        assert_eq!(compare_metrics(&r(80.0), &r(100.0))["verdict"], "solver_lower_predicted_cost");
        assert!(compare_metrics(&r(0.0), &r(0.0))["predicted_improvement_pct"].is_null());
    }
    #[test] fn no_history_crosses_governor_restart_or_process_exec() {
        let mut r = stream(); let mut restart = stream(); r.append(&mut restart);
        assert_eq!(select(&r,None).unwrap().1.len(),12);
        let mut r = stream(); r.insert(6,json!({"type":"event","kind":"process_exec","pid":2,"t_ns":6_000_000_000u64}));
        let (_, samples, _) = select(&r,None).unwrap();
        assert_eq!(samples[0]["procs"].as_array().unwrap().len(),1);
    }
    #[test] fn future_exit_does_not_change_an_earlier_snapshot() {
        let r = stream(); let expected = select(&r,Some(6.0)).unwrap().1;
        let mut future = r.clone(); future.insert(8,json!({"type":"event","kind":"process_exit","pid":2,"t_ns":8_000_000_000u64}));
        assert_eq!(select(&future,Some(6.0)).unwrap().1,expected);
    }
    #[test] fn dry_run_intended_limits_and_instant_reclaim_caps_are_rejected() {
        let mut r = stream(); r[1]["dry_run"] = json!(true);
        assert!(select(&r,None).is_err());
        let (start,samples,_) = select(&stream(),None).unwrap();
        let (obs,_) = context(&start,&samples,128.0).unwrap();
        assert!(strict_plan(&json!({"tier_normal":900,"tier_background":750,"caps":[{"pid":2,"cap":8388608}]}),&obs).is_err());
    }
}
