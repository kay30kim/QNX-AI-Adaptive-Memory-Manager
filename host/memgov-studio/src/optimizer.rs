//! Policy optimizer: a deterministic, model-predictive search over policy sets.
//!
//! From the recent samples it fits a small model of every managed process (current usage, recent
//! growth rate, recurring peak, cap), then simulates the next `horizon_s` seconds under every
//! candidate policy set and keeps the cheapest one. A policy set is:
//!   - the RLIMIT_FREEMEM tier of the normal class and of the background class, and
//!   - which growing background processes to freeze at their current usage.
//! The simulation grants memory in priority order (critical, normal, background), each class up to
//! its tier, and integrates the memory each class wanted but could not get.
//!
//! Cost (lower is better):
//!   1000 x critical deficit (MiB*s) + 10 x normal deficit + 1 x background deficit
//!   + 50 x reserve shortfall (MiB*s spent with less than `reserve_bytes` free)
//!   + 2 per changed setting + 0.05 per tier tenth-percent below its class maximum
//! so the optimizer protects the critical process first, then picks the loosest tiers that keep the
//! reserve. It only proposes; memgov applies its own guards, and the host guards below run first.
//! An AI advisor can replace `optimize()` behind the same `Proposal` output (docs/architecture.md).

use serde_json::Value;

pub const MIB: f64 = 1024.0 * 1024.0;

#[derive(Clone, Copy, Debug, PartialEq, Eq, PartialOrd, Ord)]
pub enum Class {
    Critical = 0,
    Normal = 1,
    Background = 2,
    Unmanaged = 3,
}

impl Class {
    pub fn parse(s: &str) -> Class {
        match s {
            "critical" => Class::Critical,
            "normal" => Class::Normal,
            "background" => Class::Background,
            _ => Class::Unmanaged,
        }
    }
}

#[derive(Clone, Debug)]
pub struct ProcObs {
    pub pid: i64,
    pub name: String,
    pub class: Class,
    pub protected: bool,
    pub cap: u64,
    pub leak: bool,
    /// (seconds since the window start, private bytes)
    pub series: Vec<(f64, u64)>,
}

#[derive(Clone, Debug)]
pub struct Observation {
    pub t_ns: u64,
    pub total: u64,
    pub free: u64,
    pub tier_normal: u32,
    pub tier_background: u32,
    pub bounds_normal: (u32, u32),
    pub bounds_background: (u32, u32),
    /// memgov itself runs in dry-run (nothing it receives is applied)
    #[allow(dead_code)]
    pub dry_run: bool,
    pub procs: Vec<ProcObs>,
}

fn u(v: &Value, k: &str) -> u64 {
    v.get(k).and_then(Value::as_u64).unwrap_or(0)
}

fn bounds(start: Option<&Value>, class: &str, default: (u32, u32)) -> (u32, u32) {
    start
        .and_then(|s| s.pointer(&format!("/config/tier_bounds/{class}")))
        .and_then(Value::as_array)
        .and_then(|a| Some((a.first()?.as_u64()? as u32, a.get(1)?.as_u64()? as u32)))
        .unwrap_or(default)
}

/// Builds an observation from the samples of the last `window_s` seconds.
pub fn observe(samples: &[&Value], start: Option<&Value>, window_s: f64) -> Option<Observation> {
    let last = *samples.last()?;
    let t_last = u(last, "t_ns");
    let t_first = t_last.saturating_sub((window_s * 1e9) as u64);
    let window: Vec<&Value> = samples.iter().copied().filter(|s| u(s, "t_ns") >= t_first).collect();
    let t0 = u(window.first()?, "t_ns");
    let mut procs = Vec::new();
    for p in last.get("procs")?.as_array()? {
        let pid = p.get("pid").and_then(Value::as_i64).unwrap_or(0);
        let mut series = Vec::new();
        for s in &window {
            let t = (u(s, "t_ns") - t0) as f64 / 1e9;
            if let Some(q) = s.get("procs").and_then(Value::as_array).and_then(|a| a.iter().find(|q| q.get("pid").and_then(Value::as_i64) == Some(pid))) {
                series.push((t, u(q, "private")));
            }
        }
        procs.push(ProcObs {
            pid,
            name: p.get("name").and_then(Value::as_str).unwrap_or("?").to_string(),
            class: Class::parse(p.get("class").and_then(Value::as_str).unwrap_or("")),
            protected: p.get("protected").and_then(Value::as_i64).unwrap_or(0) != 0,
            cap: u(p, "cap"),
            leak: p.get("leak").and_then(Value::as_i64).unwrap_or(0) != 0,
            series,
        });
    }
    let tiers = last.get("tiers");
    Some(Observation {
        t_ns: t_last,
        total: u(last, "total"),
        free: u(last, "free"),
        tier_normal: tiers.map(|t| u(t, "normal")).unwrap_or(900) as u32,
        tier_background: tiers.map(|t| u(t, "background")).unwrap_or(750) as u32,
        bounds_normal: bounds(start, "normal", (850, 950)),
        bounds_background: bounds(start, "background", (600, 850)),
        dry_run: last.get("dry_run").and_then(Value::as_bool).unwrap_or(false),
        procs,
    })
}

/// What the optimizer expects one process to want.
#[derive(Clone, Debug)]
pub struct Model {
    pub pid: i64,
    pub name: String,
    pub class: Class,
    pub current: f64,
    /// bytes per second over the last 10 s (never negative)
    pub slope: f64,
    /// highest usage in the window
    pub peak: f64,
    pub cap: f64,
    pub freezable: bool,
}

impl Model {
    pub fn demand(&self, t: f64, frozen: bool) -> f64 {
        let ramp = self.current + self.slope * t;
        let spiky = self.peak - self.current > 32.0 * MIB;
        let mut d = if spiky { ramp.max(self.peak) } else { ramp };
        if frozen {
            d = d.min(self.current + MIB);
        }
        if self.cap > 0.0 {
            d = d.min(self.cap);
        }
        d
    }
}

fn slope(series: &[(f64, u64)], last_s: f64) -> f64 {
    let end = series.last().map(|p| p.0).unwrap_or(0.0);
    let pts: Vec<(f64, f64)> = series.iter().filter(|p| p.0 >= end - last_s).map(|p| (p.0, p.1 as f64)).collect();
    if pts.len() < 3 {
        return 0.0;
    }
    let n = pts.len() as f64;
    let mx = pts.iter().map(|p| p.0).sum::<f64>() / n;
    let my = pts.iter().map(|p| p.1).sum::<f64>() / n;
    let sxx: f64 = pts.iter().map(|p| (p.0 - mx).powi(2)).sum();
    let sxy: f64 = pts.iter().map(|p| (p.0 - mx) * (p.1 - my)).sum();
    if sxx <= 0.0 {
        0.0
    } else {
        (sxy / sxx).max(0.0)
    }
}

pub fn models(obs: &Observation) -> Vec<Model> {
    obs.procs
        .iter()
        .filter(|p| !p.protected && p.class != Class::Unmanaged && !p.series.is_empty())
        .map(|p| {
            let current = p.series.last().unwrap().1 as f64;
            let peak = p.series.iter().map(|s| s.1).max().unwrap_or(0) as f64;
            let s = slope(&p.series, 10.0);
            Model {
                pid: p.pid,
                name: p.name.clone(),
                class: p.class,
                current,
                slope: s,
                peak,
                cap: p.cap as f64,
                freezable: p.class == Class::Background && p.cap == 0 && !p.leak && s > MIB,
            }
        })
        .collect()
}

#[derive(Clone, Debug, PartialEq)]
pub struct Plan {
    pub tier_normal: u32,
    pub tier_background: u32,
    pub freeze: Vec<i64>,
}

#[derive(Clone, Debug)]
pub struct SimResult {
    pub deficit_mib_s: [f64; 3],
    pub min_free: f64,
    pub cost: f64,
}

pub struct Settings {
    pub horizon_s: u32,
    pub reserve_bytes: f64,
}

impl Default for Settings {
    fn default() -> Self {
        Settings { horizon_s: 30, reserve_bytes: 128.0 * MIB }
    }
}

pub fn simulate(obs: &Observation, ms: &[Model], plan: &Plan, cfg: &Settings, current: &Plan) -> SimResult {
    let total = obs.total as f64;
    let used = (obs.total - obs.free.min(obs.total)) as f64;
    let managed: f64 = ms.iter().map(|m| m.current).sum();
    let other = (used - managed).max(0.0);
    let mut order: Vec<&Model> = ms.iter().collect();
    order.sort_by(|a, b| a.class.cmp(&b.class).then(a.name.cmp(&b.name)));
    let mut held: Vec<f64> = order.iter().map(|m| m.current).collect();
    let mut deficit = [0.0f64; 3];
    let mut min_free = total - used;
    let mut shortfall = 0.0f64; // MiB*s below the reserve
    for step in 1..=cfg.horizon_s {
        let t = step as f64;
        for (i, m) in order.iter().enumerate() {
            let want = m.demand(t, plan.freeze.contains(&m.pid));
            if want <= held[i] {
                held[i] = want;
                continue;
            }
            let used_now = other + held.iter().sum::<f64>();
            let limit = match m.class {
                Class::Critical => total,
                Class::Normal => plan.tier_normal as f64 * total / 1000.0,
                _ => plan.tier_background as f64 * total / 1000.0,
            };
            let room = (limit.min(total) - used_now).max(0.0);
            let grant = (want - held[i]).min(room);
            held[i] += grant;
            let k = (m.class as usize).min(2);
            deficit[k] += (want - held[i]) / MIB;
        }
        let free = total - other - held.iter().sum::<f64>();
        min_free = min_free.min(free);
        shortfall += ((cfg.reserve_bytes - free) / MIB).max(0.0);
    }
    let changes = (plan.tier_normal != current.tier_normal) as u32 + (plan.tier_background != current.tier_background) as u32 + plan.freeze.len() as u32;
    let slack = (obs.bounds_normal.1.saturating_sub(plan.tier_normal) + obs.bounds_background.1.saturating_sub(plan.tier_background)) as f64;
    let cost = 1000.0 * deficit[0] + 10.0 * deficit[1] + deficit[2] + 50.0 * shortfall + 2.0 * changes as f64 + 0.05 * slack;
    SimResult { deficit_mib_s: deficit, min_free, cost }
}

fn grid(bounds: (u32, u32), current: u32, step: u32) -> Vec<u32> {
    let mut v: Vec<u32> = (0..)
        .map(|k| bounds.0 + k * step)
        .take_while(|t| *t <= bounds.1)
        .collect();
    if !v.contains(&bounds.1) {
        v.push(bounds.1);
    }
    if current >= bounds.0 && current <= bounds.1 && !v.contains(&current) {
        v.push(current);
    }
    v
}

#[derive(Clone, Debug)]
pub struct Outcome {
    pub current: Plan,
    pub best: Plan,
    pub current_result: SimResult,
    pub best_result: SimResult,
    pub candidates: usize,
    pub models: Vec<Model>,
}

/// Searches every policy set and returns the current one and the best one with their predictions.
pub fn optimize(obs: &Observation, cfg: &Settings) -> Outcome {
    let ms = models(obs);
    let current = Plan { tier_normal: obs.tier_normal, tier_background: obs.tier_background, freeze: vec![] };
    let current_result = simulate(obs, &ms, &current, cfg, &current);
    let freezable: Vec<i64> = ms.iter().filter(|m| m.freezable).map(|m| m.pid).take(3).collect();
    let mut best = current.clone();
    let mut best_result = current_result.clone();
    let mut candidates = 0;
    for tn in grid(obs.bounds_normal, obs.tier_normal, 25) {
        for tb in grid(obs.bounds_background, obs.tier_background, 50) {
            for mask in 0..(1u32 << freezable.len()) {
                let freeze: Vec<i64> = freezable.iter().enumerate().filter(|(i, _)| mask & (1 << i) != 0).map(|(_, p)| *p).collect();
                let plan = Plan { tier_normal: tn, tier_background: tb, freeze };
                let r = simulate(obs, &ms, &plan, cfg, &current);
                candidates += 1;
                if r.cost + 1e-9 < best_result.cost {
                    best = plan;
                    best_result = r;
                }
            }
        }
    }
    Outcome { current, best, current_result, best_result, candidates, models: ms }
}

/// One change for memgov, as a memgovctl command line plus a human-readable reason.
#[derive(Clone, Debug, PartialEq)]
pub struct Proposal {
    pub target: String,
    pub command: String,
    pub reason: String,
}

fn mib(x: f64) -> String {
    format!("{:.0}", x / MIB)
}

/// Turns an outcome into proposals. Nothing is proposed unless the best plan is clearly better
/// (at least 10 cost units and 5%), so small fluctuations do not cause churn.
pub fn proposals(obs: &Observation, out: &Outcome) -> Vec<Proposal> {
    let gain = out.current_result.cost - out.best_result.cost;
    if gain < 10.0 || gain < 0.05 * out.current_result.cost {
        return vec![];
    }
    let why = format!(
        "next 30 s: min free {} -> {} MiB, deficit normal {:.0} -> {:.0} MiB*s, background {:.0} -> {:.0} MiB*s, cost {:.0} -> {:.0}",
        mib(out.current_result.min_free),
        mib(out.best_result.min_free),
        out.current_result.deficit_mib_s[1],
        out.best_result.deficit_mib_s[1],
        out.current_result.deficit_mib_s[2],
        out.best_result.deficit_mib_s[2],
        out.current_result.cost,
        out.best_result.cost
    );
    // Order matters because the guards allow only a few changes per cycle: contain growth first,
    // then tighten tiers, and relax tiers last (never relax without the tightening that pays for it).
    let mut v = Vec::new();
    let mut tiers: Vec<(i64, Proposal)> = Vec::new();
    if out.best.tier_normal != out.current.tier_normal {
        tiers.push((out.best.tier_normal as i64 - out.current.tier_normal as i64,
            Proposal { target: "tier:normal".into(), command: format!("set-tier normal {}", out.best.tier_normal), reason: why.clone() }));
    }
    if out.best.tier_background != out.current.tier_background {
        tiers.push((out.best.tier_background as i64 - out.current.tier_background as i64,
            Proposal { target: "tier:background".into(), command: format!("set-tier background {}", out.best.tier_background), reason: why.clone() }));
    }
    tiers.sort_by_key(|(delta, _)| *delta);
    for pid in &out.best.freeze {
        if let Some(m) = out.models.iter().find(|m| m.pid == *pid) {
            let cap = (m.current + MIB) as u64;
            v.push(Proposal {
                target: format!("pid:{pid}"),
                command: format!("set-proc {pid} cap={cap}"),
                reason: format!("{} grows {:.1} MiB/s; freeze at {} MiB | {}", m.name, m.slope / MIB, mib(m.current), why),
            });
        }
    }
    v.extend(tiers.into_iter().map(|(_, p)| p));
    let _ = obs;
    v
}

/// Host-side guards, applied before anything is sent (memgov applies its own as well).
pub struct Guards {
    pub max_per_cycle: usize,
    pub cooldown_s: f64,
    last: Vec<(String, f64)>,
}

#[derive(Clone, Debug, PartialEq)]
pub enum Verdict {
    Send,
    Reject(String),
}

impl Guards {
    pub fn new() -> Self {
        Guards { max_per_cycle: 2, cooldown_s: 15.0, last: vec![] }
    }

    pub fn check(&mut self, obs: &Observation, props: &[Proposal], now_s: f64) -> Vec<Verdict> {
        let mut sent = 0;
        props
            .iter()
            .map(|p| {
                if let Some(pid) = p.target.strip_prefix("pid:").and_then(|s| s.parse::<i64>().ok()) {
                    match obs.procs.iter().find(|q| q.pid == pid) {
                        None => return Verdict::Reject("process is gone".into()),
                        Some(q) if q.protected || q.class == Class::Critical || q.class == Class::Unmanaged => {
                            return Verdict::Reject(format!("{} is {:?}/protected; never changed by the optimizer", q.name, q.class))
                        }
                        _ => {}
                    }
                }
                if let Some(t) = p.command.strip_prefix("set-tier ").and_then(|s| s.split_whitespace().nth(1)).and_then(|s| s.parse::<u32>().ok()) {
                    let b = if p.target == "tier:normal" { obs.bounds_normal } else { obs.bounds_background };
                    if t < b.0 || t > b.1 {
                        return Verdict::Reject(format!("tier {t} outside [{}, {}]", b.0, b.1));
                    }
                }
                if let Some((_, at)) = self.last.iter().find(|(k, _)| *k == p.target) {
                    if now_s - at < self.cooldown_s {
                        return Verdict::Reject(format!("cooldown: {} changed {:.0} s ago", p.target, now_s - at));
                    }
                }
                if sent >= self.max_per_cycle {
                    return Verdict::Reject(format!("rate limit: {} changes per cycle", self.max_per_cycle));
                }
                sent += 1;
                self.last.retain(|(k, _)| *k != p.target);
                self.last.push((p.target.clone(), now_s));
                Verdict::Send
            })
            .collect()
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn proc_(pid: i64, name: &str, class: Class, series: Vec<(f64, f64)>) -> ProcObs {
        ProcObs { pid, name: name.into(), class, protected: false, cap: 0, leak: false, series: series.into_iter().map(|(t, m)| (t, (m * MIB) as u64)).collect() }
    }

    fn obs(free_mib: f64, tn: u32, tb: u32, procs: Vec<ProcObs>) -> Observation {
        Observation {
            t_ns: 0,
            total: (1024.0 * MIB) as u64,
            free: (free_mib * MIB) as u64,
            tier_normal: tn,
            tier_background: tb,
            bounds_normal: (850, 950),
            bounds_background: (600, 850),
            dry_run: false,
            procs,
        }
    }

    fn flat(mib: f64) -> Vec<(f64, f64)> {
        (0..20).map(|i| (i as f64 * 0.5, mib)).collect()
    }

    #[test]
    fn quiet_system_relaxes_tiers_to_their_maximum() {
        let o = obs(800.0, 900, 750, vec![proc_(1, "cluster", Class::Critical, flat(6.0)), proc_(2, "nav-cache", Class::Normal, flat(1.0)), proc_(3, "media-indexer", Class::Background, flat(20.0))]);
        let out = optimize(&o, &Settings::default());
        assert_eq!(out.best.tier_normal, 950);
        assert_eq!(out.best.tier_background, 850);
        assert!(out.best.freeze.is_empty());
        assert_eq!(out.best_result.deficit_mib_s, [0.0, 0.0, 0.0]);
    }

    #[test]
    fn growing_background_process_is_contained_to_keep_the_reserve() {
        // 300 MiB used, a background process growing 20 MiB/s: in 30 s it would take 600 MiB more.
        let leak: Vec<(f64, f64)> = (0..20).map(|i| (i as f64 * 0.5, 50.0 + 10.0 * i as f64)).collect();
        let o = obs(724.0, 900, 750, vec![proc_(1, "cluster", Class::Critical, flat(6.0)), proc_(3, "media-indexer", Class::Background, leak)]);
        let out = optimize(&o, &Settings::default());
        // keeping >= 128 MiB free needs the background class held well below 85%
        assert!(out.best_result.min_free >= 128.0 * MIB, "min free {}", out.best_result.min_free / MIB);
        assert!(out.best.tier_background <= 850);
        let props = proposals(&o, &out);
        assert!(!props.is_empty());
    }

    #[test]
    fn recurring_normal_peak_lowers_the_normal_tier_when_background_holds_a_lot() {
        // background holds 560 MiB, other usage 200 MiB; nav-cache peaks at 160 MiB every few seconds.
        // 4 s high, 4 s low, ...; 32 samples end in a low phase (i = 24..31), so a peak is coming.
        let series: Vec<(f64, f64)> = (0..32).map(|i| (i as f64 * 0.5, if (i / 8) % 2 == 0 { 161.0 } else { 1.0 })).collect();
        let o = obs(1024.0 - 200.0 - 560.0 - 1.0 - 6.0, 950, 850,
            vec![proc_(1, "cluster", Class::Critical, flat(6.0)), proc_(2, "nav-cache", Class::Normal, series), proc_(4, "ota-update", Class::Background, flat(560.0))]);
        let out = optimize(&o, &Settings::default());
        // with tier 950 the nav peak would leave < 128 MiB free; the optimizer trades some normal deficit for the reserve
        assert!(out.current_result.min_free < 128.0 * MIB);
        assert!(out.best.tier_normal < 950);
        assert!(out.best_result.min_free > out.current_result.min_free);
    }

    #[test]
    fn freezes_come_first_then_tightening_then_relaxing() {
        let o = obs(600.0, 900, 750, vec![]);
        let m = Model { pid: 9, name: "media-indexer".into(), class: Class::Background, current: 40.0 * MIB, slope: 20.0 * MIB, peak: 40.0 * MIB, cap: 0.0, freezable: true };
        let r = |c| SimResult { deficit_mib_s: [0.0; 3], min_free: 0.0, cost: c };
        let out = Outcome {
            current: Plan { tier_normal: 900, tier_background: 750, freeze: vec![] },
            best: Plan { tier_normal: 875, tier_background: 850, freeze: vec![9] },
            current_result: r(1000.0),
            best_result: r(10.0),
            candidates: 1,
            models: vec![m],
        };
        let p = proposals(&o, &out);
        let targets: Vec<&str> = p.iter().map(|x| x.target.as_str()).collect();
        assert_eq!(targets, vec!["pid:9", "tier:normal", "tier:background"]);
    }

    #[test]
    fn critical_demand_is_never_traded_away() {
        let crit: Vec<(f64, f64)> = (0..20).map(|i| (i as f64 * 0.5, 100.0 + 4.0 * i as f64)).collect();
        let o = obs(300.0, 950, 850, vec![proc_(1, "cluster", Class::Critical, crit), proc_(4, "ota-update", Class::Background, flat(400.0))]);
        let out = optimize(&o, &Settings::default());
        assert_eq!(out.best_result.deficit_mib_s[0], 0.0);
    }

    #[test]
    fn guards_reject_protected_critical_out_of_bounds_and_repeats() {
        let mut crit = proc_(1, "cluster", Class::Critical, flat(6.0));
        crit.protected = false;
        let o = obs(800.0, 900, 750, vec![crit, proc_(3, "media-indexer", Class::Background, flat(20.0))]);
        let mut g = Guards::new();
        let props = vec![
            Proposal { target: "pid:1".into(), command: "set-proc 1 cap=1000".into(), reason: String::new() },
            Proposal { target: "tier:background".into(), command: "set-tier background 500".into(), reason: String::new() },
            Proposal { target: "tier:normal".into(), command: "set-tier normal 925".into(), reason: String::new() },
            Proposal { target: "pid:3".into(), command: "set-proc 3 cap=30000000".into(), reason: String::new() },
            Proposal { target: "pid:9".into(), command: "set-proc 9 cap=30000000".into(), reason: String::new() },
        ];
        let v = g.check(&o, &props, 100.0);
        assert!(matches!(v[0], Verdict::Reject(_)));
        assert!(matches!(v[1], Verdict::Reject(_)));
        assert_eq!(v[2], Verdict::Send);
        assert_eq!(v[3], Verdict::Send);
        assert!(matches!(v[4], Verdict::Reject(_)));
        let again = g.check(&o, &props[2..3], 105.0);
        assert!(matches!(again[0], Verdict::Reject(_))); // cooldown
        let later = g.check(&o, &props[2..3], 120.0);
        assert_eq!(later[0], Verdict::Send);
    }

    #[test]
    fn observe_parses_memgov_samples() {
        let a: Value = serde_json::from_str(r#"{"type":"sample","t_ns":1000000000,"total":1073741824,"free":536870912,"tiers":{"normal":900,"background":750},"dry_run":false,
            "procs":[{"pid":7,"name":"media-indexer","class":"background","private":10485760,"cap":0,"tier":750,"leak":0,"protected":0}]}"#).unwrap();
        let b: Value = serde_json::from_str(r#"{"type":"sample","t_ns":1500000000,"total":1073741824,"free":526385152,"tiers":{"normal":900,"background":750},"dry_run":false,
            "procs":[{"pid":7,"name":"media-indexer","class":"background","private":20971520,"cap":0,"tier":750,"leak":0,"protected":0}]}"#).unwrap();
        let start: Value = serde_json::from_str(r#"{"type":"event","kind":"start","config":{"tier_bounds":{"normal":[860,940],"background":[610,840]}}}"#).unwrap();
        let o = observe(&[&a, &b], Some(&start), 60.0).unwrap();
        assert_eq!(o.free, 526385152);
        assert_eq!(o.bounds_normal, (860, 940));
        assert_eq!(o.procs[0].series, vec![(0.0, 10485760), (0.5, 20971520)]);
        assert_eq!(o.procs[0].class, Class::Background);
    }
}
