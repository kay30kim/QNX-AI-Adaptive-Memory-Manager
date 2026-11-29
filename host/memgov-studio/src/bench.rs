//! `memgov-studio bench`: the planners side by side on preloaded synthetic cases (no VM needed).
//! Every plan is scored by the same simulation; times are wall clock on this machine.

use crate::optimizer::{self, Class, Observation, Outcome, ProcObs, Settings, MIB};
use crate::solver::{self, SolverConfig};
use serde_json::{json, Value};
use std::time::Instant;

fn series(f: impl Fn(f64) -> f64) -> Vec<(f64, u64)> {
    (0..32).map(|i| (i as f64 * 0.5, (f(i as f64 * 0.5).max(0.0) * MIB) as u64)).collect()
}

fn p(pid: i64, name: &str, class: Class, s: Vec<(f64, u64)>) -> ProcObs {
    ProcObs { pid, name: name.into(), class, protected: false, cap: 0, cap_reason: "none".into(), leak: false, series: s }
}

fn case(free_mib: f64, tiers: (u32, u32), procs: Vec<ProcObs>) -> Observation {
    Observation {
        t_ns: 0,
        total: (1024.0 * MIB) as u64,
        free: (free_mib * MIB) as u64,
        tier_normal: tiers.0,
        tier_background: tiers.1,
        bounds_normal: (850, 950),
        bounds_background: (600, 850),
        dry_run: false,
        crit_exit_pct: None,
        procs,
    }
}

/// The preloaded cases: (name, what it is, observation). Free RAM is 1024 MiB minus 220 MiB of
/// system memory minus what the listed processes hold.
pub fn cases() -> Vec<(&'static str, &'static str, Observation)> {
    let free = |procs: &[ProcObs]| 1024.0 - 220.0 - procs.iter().map(|q| q.series.last().unwrap().1 as f64 / MIB).sum::<f64>();
    let mk = |procs: Vec<ProcObs>, tiers| {
        let f = free(&procs);
        case(f, tiers, procs)
    };
    let cluster = || p(1, "cluster", Class::Critical, series(|_| 6.0));
    let camera = || p(2, "camera-pipeline", Class::Critical, series(|_| 48.0));
    let nav = || p(3, "nav-cache", Class::Normal, series(|t| if (t as i64 / 4) % 2 == 0 { 161.0 } else { 1.0 }));
    let mut many = vec![cluster()];
    for i in 0..40 {
        let class = if i % 3 == 0 { Class::Normal } else { Class::Background };
        let (base, rate) = (4.0 + (i % 7) as f64, (i % 4) as f64 * 0.6);
        many.push(p(100 + i, &format!("app-{i:02}"), class, series(move |t| base + rate * t)));
    }
    let mut ten = vec![cluster(), camera()];
    for i in 0..10 {
        let class = if i % 2 == 0 { Class::Normal } else { Class::Background };
        let (base, rate) = (10.0 + 6.0 * i as f64, if i % 3 == 0 { 3.0 } else { 0.5 });
        ten.push(p(200 + i, &format!("svc-{i}"), class, series(move |t| base + rate * t)));
    }
    vec![
        ("quiet", "nothing grows", mk(vec![cluster(), camera(), p(3, "nav-cache", Class::Normal, series(|_| 20.0))], (900, 750))),
        ("fast-leak", "a background leak at 20 MiB/s", mk(vec![cluster(), p(4, "media-indexer", Class::Background, series(|t| 30.0 + 20.0 * t))], (900, 750))),
        ("slow-leak", "a 5 MiB/s leak, below the rules' detector", mk(vec![cluster(), camera(), p(5, "plugin-host", Class::Background, series(|t| 220.0 + 5.0 * t))], (900, 750))),
        ("leak-and-ota", "a leak while an OTA buffer holds 420 MiB", mk(vec![cluster(), p(4, "media-indexer", Class::Background, series(|t| 20.0 + 20.0 * t)), p(6, "ota-update", Class::Background, series(|_| 420.0))], (900, 750))),
        ("two-growers", "map update and browser grow 8 MiB/s each", mk(vec![cluster(), camera(), p(7, "map-updater", Class::Background, series(|t| 120.0 + 8.0 * t)), p(8, "browser", Class::Background, series(|t| 140.0 + 8.0 * t))], (900, 850))),
        ("spike-full-bg", "nav-cache spikes 160 MiB, background holds 480 MiB", mk(vec![cluster(), nav(), p(6, "ota-update", Class::Background, series(|_| 480.0))], (950, 850))),
        ("twelve-apps", "12 processes, some growing", mk(ten, (900, 750))),
        ("forty-apps", "41 processes, many growing", mk(many, (900, 750))),
    ]
}

fn row(label: &str, out: &Outcome, which: &optimizer::SimResult, us: f64, reserve: f64) -> Value {
    json!({
        "planner": label, "cost": (which.cost * 10.0).round() / 10.0, "min_free_mib": (which.min_free / MIB * 10.0).round() / 10.0,
        "critical_deficit_mib_s": (which.deficit_mib_s[0] * 10.0).round() / 10.0, "keeps_reserve": which.min_free >= reserve,
        "caps": if label == "current policy" { 0 } else { out.best.caps.iter().filter(|(_, c)| *c > 0).count() },
        "tiers": if label == "current policy" { format!("{}/{}", out.current.tier_normal, out.current.tier_background) } else { format!("{}/{}", out.best.tier_normal, out.best.tier_background) },
        "time_us": us.round(),
    })
}

/// Runs every case with every planner. Returns one JSON object per case.
pub fn run() -> Vec<Value> {
    let s = Settings::default();
    let sc = SolverConfig::default();
    cases()
        .into_iter()
        .map(|(name, what, o)| {
            let t = Instant::now();
            let grid = optimizer::optimize(&o, &s);
            let grid_us = t.elapsed().as_secs_f64() * 1e6;
            let t = Instant::now();
            let milp = solver::solve(&o, &s, &sc, Some(&grid.best));
            let milp_us = t.elapsed().as_secs_f64() * 1e6;
            let mut rows = vec![row("current policy", &grid, &grid.current_result, 0.0, s.reserve_bytes), row("grid search", &grid, &grid.best_result, grid_us, s.reserve_bytes)];
            match &milp {
                Ok(m) => {
                    let mut r = row(solver::ENGINE, m, &m.best_result, milp_us, s.reserve_bytes);
                    r["including_grid_us"] = json!((grid_us + milp_us).round());
                    r["status"] = m.stats["status"].clone();
                    r["binaries"] = m.stats["binaries"].clone();
                    r["policy_sets"] = m.stats["policy_sets"].clone();
                    rows.push(r);
                }
                Err(e) => rows.push(json!({"planner": solver::ENGINE, "error": e})),
            }
            json!({"case": name, "what": what, "processes": o.procs.len(), "grid_candidates": grid.candidates, "rows": rows})
        })
        .collect()
}

pub fn print(results: &[Value]) {
    println!("| Case | Planner | Cost | Min free (30 s) | Keeps 128 MiB reserve | Critical deficit | Caps | Tiers | Time incl. warm start |");
    println!("|---|---|---|---|---|---|---|---|---|");
    for c in results {
        for (i, r) in c["rows"].as_array().into_iter().flatten().enumerate() {
            let case = if i == 0 { format!("**{}** ({} procs): {}", c["case"].as_str().unwrap_or(""), c["processes"], c["what"].as_str().unwrap_or("")) } else { String::new() };
            if let Some(e) = r.get("error") {
                println!("| {case} | {} | error: {} | | | | | | |", r["planner"].as_str().unwrap_or(""), e.as_str().unwrap_or(""));
                continue;
            }
            let time = match r["including_grid_us"].as_f64().or_else(|| r["time_us"].as_f64()) {
                Some(t) if t == 0.0 => "-".to_string(),
                Some(t) if t < 1000.0 => format!("{t:.0} us"),
                Some(t) => format!("{:.1} ms", t / 1000.0),
                None => "-".into(),
            };
            println!("| {case} | {} | {} | {} MiB | {} | {} MiB*s | {} | {} | {}{} |", r["planner"].as_str().unwrap_or(""), r["cost"], r["min_free_mib"],
                     if r["keeps_reserve"] == true { "yes" } else { "no" }, r["critical_deficit_mib_s"], r["caps"], r["tiers"].as_str().unwrap_or(""), time,
                     r["status"].as_str().map(|s| format!(" ({s})")).unwrap_or_default());
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn milp_never_loses_to_the_grid_on_the_preloaded_cases() {
        for c in run() {
            let rows = c["rows"].as_array().unwrap();
            let grid = rows[1]["cost"].as_f64().unwrap();
            let milp = rows[2]["cost"].as_f64().unwrap_or_else(|| panic!("{}: {}", c["case"], rows[2]));
            assert!(milp <= grid, "{}: milp {milp} vs grid {grid}", c["case"]);
            assert!(rows[2]["critical_deficit_mib_s"].as_f64().unwrap() <= rows[1]["critical_deficit_mib_s"].as_f64().unwrap());
        }
    }
}
