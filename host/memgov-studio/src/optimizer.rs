//! Policy model, simulator and the grid-search planner.
//!
//! From the recent samples it fits a small model of every managed process (current usage, recent
//! growth rate, recurring peak, cap) and simulates the next `horizon_s` seconds under a policy set.
//! A policy set (`Plan`) is:
//!   - the RLIMIT_FREEMEM tier of the normal class and of the background class, and
//!   - RLIMIT_DATA caps for some normal or background processes (a freeze is a cap at the current
//!     usage; cap 0 removes a cap a controller set before).
//! `simulate()` is the single judge: the MILP solver (solver.rs), this grid search and any external
//! advisor all propose plans, and every plan is scored by the same simulation before it is sent.
//! The grid search tries every tier pair and every subset of up to 3 growing background processes
//! to freeze; it is the fast heuristic baseline and what the mock advisor answers with.
//!
//! The simulation grants memory in priority order (critical, normal, background), each class up to
//! its tier, and integrates the memory each class wanted but could not get.
//!
//! Cost (lower is better):
//!   1000 x critical deficit (MiB*s) + 10 x normal deficit + 1 x background deficit
//!   + 0.25 x the same class weights for memory a planned cap denies (a budget the process knows
//!     about is cheaper than an allocation failing at random, but it is not free)
//!   + 50 x reserve shortfall (MiB*s spent with less than `reserve_bytes` free)
//!   + 2 per changed setting + 0.05 per tier tenth-percent below its class maximum
//! so a planner protects the critical process first, then keeps the reserve, then picks the loosest
//! policy with the fewest changes. Planners only propose; the host guards below and memgov's own
//! guards decide what is applied.

use serde_json::{json, Value};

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

    pub fn name(self) -> &'static str {
        match self {
            Class::Critical => "critical",
            Class::Normal => "normal",
            Class::Background => "background",
            Class::Unmanaged => "unmanaged",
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
    /// who set the cap: "remote" (a controller), "leak" or "pressure" (memgov's rules), "none"
    pub cap_reason: String,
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
    /// memgov's CRITICAL exit level, % of RAM free (from its start event), if known
    pub crit_exit_pct: Option<f64>,
    pub procs: Vec<ProcObs>,
}

impl Observation {
    /// The reserve planners keep free: at least `floor`, and never less than memgov's CRITICAL exit
    /// level plus 16 MiB, so that a forecast error of a few MiB does not land the system in CRITICAL.
    pub fn reserve(&self, floor: f64) -> f64 {
        let crit = self.crit_exit_pct.map(|p| self.total as f64 * p / 100.0 + 16.0 * MIB).unwrap_or(0.0);
        floor.max(crit)
    }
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
            cap_reason: p.get("cap_reason").and_then(Value::as_str).unwrap_or(if u(p, "cap") > 0 { "remote" } else { "none" }).to_string(),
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
        crit_exit_pct: start.and_then(|s| s.pointer("/config/levels_pct_free/critical_exit")).and_then(Value::as_f64),
        procs,
    })
}

/// What a planner expects one process to want.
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
    /// "remote" caps may be changed by a planner; "leak" and "pressure" caps belong to memgov
    pub cap_reason: String,
    pub freezable: bool,
}

impl Model {
    /// What the process would hold at time t with no cap at all.
    pub fn want(&self, t: f64) -> f64 {
        let ramp = self.current + self.slope * t;
        let spiky = self.peak - self.current > 32.0 * MIB;
        if spiky {
            ramp.max(self.peak)
        } else {
            ramp
        }
    }

    /// What it would hold under `cap` (0 = no cap).
    pub fn demand(&self, t: f64, cap: f64) -> f64 {
        let d = self.want(t);
        if cap > 0.0 {
            d.min(cap)
        } else {
            d
        }
    }

    /// Usage is at its cap: what it would take without the cap cannot be observed any more.
    pub fn pinned(&self) -> bool {
        self.cap > 0.0 && self.current >= self.cap - 2.0 * MIB
    }

    /// A planner may set or remove this process's cap (memgov's own leak and pressure caps stay).
    pub fn cappable(&self) -> bool {
        (self.class == Class::Normal || self.class == Class::Background) && (self.cap == 0.0 || self.cap_reason == "remote")
    }

    pub fn to_json(&self) -> Value {
        json!({"pid": self.pid, "name": self.name, "class": self.class.name(), "current": self.current as u64, "slope_bps": self.slope as u64,
               "peak": self.peak as u64, "cap": self.cap as u64, "cap_reason": self.cap_reason})
    }

    pub fn from_json(v: &Value) -> Option<Model> {
        let cap = v.get("cap").and_then(Value::as_f64).unwrap_or(0.0);
        let class = Class::parse(v.get("class")?.as_str()?);
        let slope = v.get("slope_bps").and_then(Value::as_f64).unwrap_or(0.0);
        Some(Model {
            pid: v.get("pid")?.as_i64()?,
            name: v.get("name").and_then(Value::as_str).unwrap_or("?").to_string(),
            class,
            current: v.get("current")?.as_f64()?,
            slope,
            peak: v.get("peak").and_then(Value::as_f64).unwrap_or(0.0),
            cap,
            cap_reason: v.get("cap_reason").and_then(Value::as_str).unwrap_or("none").to_string(),
            freezable: class == Class::Background && cap == 0.0 && slope > MIB,
        })
    }
}

/// Growth rate over the last `last_s` seconds (least squares, never negative). Only sustained growth
/// counts, as in memgov's leak rule: every third of the window must grow by at least a sixth of the
/// total. A cache filled in one second (a step) or a spike is not a trend; `peak` covers it.
fn slope(series: &[(f64, u64)], last_s: f64) -> f64 {
    let end = series.last().map(|p| p.0).unwrap_or(0.0);
    let pts: Vec<(f64, f64)> = series.iter().filter(|p| p.0 >= end - last_s).map(|p| (p.0, p.1 as f64)).collect();
    if pts.len() < 3 {
        return 0.0;
    }
    let (t0, t1) = (pts[0].0, pts[pts.len() - 1].0);
    let at = |t: f64| pts.iter().take_while(|p| p.0 <= t).last().map(|p| p.1).unwrap_or(pts[0].1);
    let edges = [pts[0].1, at(t0 + (t1 - t0) / 3.0), at(t0 + 2.0 * (t1 - t0) / 3.0), pts[pts.len() - 1].1];
    let growth = edges[3] - edges[0];
    if growth > 0.0 && edges.windows(2).any(|w| w[1] - w[0] < growth / 6.0) {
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
            // A process held at its cap stops growing because of the cap, not because it stopped
            // wanting memory (censored demand): use its trend from before it reached the cap.
            let pinned_at = if p.cap > 0 && current >= p.cap as f64 - 2.0 * MIB {
                p.series.iter().position(|q| q.1 as f64 >= p.cap as f64 - 2.0 * MIB)
            } else {
                None
            };
            let s = match pinned_at {
                Some(i) => slope(&p.series[..=i.min(p.series.len() - 1)], 10.0),
                None => slope(&p.series, 10.0),
            };
            Model {
                pid: p.pid,
                name: p.name.clone(),
                class: p.class,
                current,
                slope: s,
                peak,
                cap: p.cap as f64,
                cap_reason: p.cap_reason.clone(),
                freezable: p.class == Class::Background && p.cap == 0 && !p.leak && s > MIB,
            }
        })
        .collect()
}

#[derive(Clone, Debug, PartialEq)]
pub struct Plan {
    pub tier_normal: u32,
    pub tier_background: u32,
    /// (pid, new RLIMIT_DATA cap in bytes); 0 removes the cap. Processes not listed keep theirs.
    pub caps: Vec<(i64, u64)>,
}

impl Plan {
    pub fn keep(tier_normal: u32, tier_background: u32) -> Plan {
        Plan { tier_normal, tier_background, caps: vec![] }
    }

    pub fn cap_for(&self, pid: i64) -> Option<u64> {
        self.caps.iter().find(|(p, _)| *p == pid).map(|(_, c)| *c)
    }

    /// The cap a model ends up with under this plan (0 = none).
    pub fn effective_cap(&self, m: &Model) -> f64 {
        match self.cap_for(m.pid) {
            Some(c) => c as f64,
            None => m.cap,
        }
    }

    pub fn to_json(&self) -> Value {
        json!({
            "tier_normal": self.tier_normal, "tier_background": self.tier_background,
            "caps": self.caps.iter().map(|(p, c)| json!({"pid": p, "cap": c})).collect::<Vec<_>>(),
        })
    }

    pub fn from_json(v: &Value) -> Option<Plan> {
        let caps = v
            .get("caps")
            .and_then(Value::as_array)
            .map(|a| a.iter().filter_map(|c| Some((c.get("pid")?.as_i64()?, c.get("cap")?.as_u64()?))).collect())
            .unwrap_or_default();
        Some(Plan { tier_normal: v.get("tier_normal")?.as_u64()? as u32, tier_background: v.get("tier_background")?.as_u64()? as u32, caps })
    }
}

#[derive(Clone, Debug)]
pub struct SimResult {
    /// memory refused by the system (tiers, exhaustion), per class
    pub deficit_mib_s: [f64; 3],
    /// memory a planned cap holds back, per class
    pub budget_mib_s: [f64; 3],
    pub min_free: f64,
    pub cost: f64,
}

impl SimResult {
    pub fn to_json(&self) -> Value {
        let r = |a: &[f64; 3]| a.iter().map(|d| (d * 10.0).round() / 10.0).collect::<Vec<_>>();
        json!({"min_free": self.min_free.max(0.0) as u64, "cost": (self.cost * 100.0).round() / 100.0,
               "deficit_mib_s": r(&self.deficit_mib_s), "budget_mib_s": r(&self.budget_mib_s)})
    }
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

/// Cost weights, shared with the MILP so both optimize the same thing.
pub const W_CRITICAL: f64 = 1000.0;
pub const W_NORMAL: f64 = 10.0;
pub const W_BACKGROUND: f64 = 1.0;
pub const W_RESERVE: f64 = 50.0;
pub const W_CHANGE: f64 = 2.0;
pub const W_SLACK: f64 = 0.05;
/// Fraction of the class weight charged for memory a planned cap holds back.
pub const W_BUDGET: f64 = 0.25;

pub fn class_weight(c: Class) -> f64 {
    match c {
        Class::Critical => W_CRITICAL,
        Class::Normal => W_NORMAL,
        _ => W_BACKGROUND,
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
    let mut budget = [0.0f64; 3];
    let mut min_free = total - used;
    let mut shortfall = 0.0f64; // MiB*s below the reserve
    for step in 1..=cfg.horizon_s {
        let t = step as f64;
        for (i, m) in order.iter().enumerate() {
            let want = m.demand(t, plan.effective_cap(m));
            budget[(m.class as usize).min(2)] += (m.want(t) - want).max(0.0) / MIB;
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
    // Changes a planner would make. Caps that also cut the process below what it wants count as
    // deficit already, so a cap pays only W_CHANGE here.
    let changes = (plan.tier_normal != current.tier_normal) as u32
        + (plan.tier_background != current.tier_background) as u32
        + plan.caps.iter().filter(|(pid, c)| ms.iter().find(|m| m.pid == *pid).map(|m| m.cap != *c as f64).unwrap_or(false)).count() as u32;
    let slack = (obs.bounds_normal.1.saturating_sub(plan.tier_normal) + obs.bounds_background.1.saturating_sub(plan.tier_background)) as f64;
    let held_back = W_BUDGET * (W_CRITICAL * budget[0] + W_NORMAL * budget[1] + W_BACKGROUND * budget[2]);
    let cost = W_CRITICAL * deficit[0] + W_NORMAL * deficit[1] + W_BACKGROUND * deficit[2] + held_back + W_RESERVE * shortfall + W_CHANGE * changes as f64 + W_SLACK * slack;
    SimResult { deficit_mib_s: deficit, budget_mib_s: budget, min_free, cost }
}

pub fn grid(bounds: (u32, u32), current: u32, step: u32) -> Vec<u32> {
    let mut v: Vec<u32> = (0..).map(|k| bounds.0 + k * step).take_while(|t| *t <= bounds.1).collect();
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
    /// which planner produced `best`: "grid", "milp", "advisor"
    pub planner: String,
    /// planner-specific numbers (MILP size, solve time, objective, ...)
    pub stats: Value,
}

/// Grid search over every tier pair and freeze subset, with the models fitted from `obs`.
pub fn optimize(obs: &Observation, cfg: &Settings) -> Outcome {
    let ms = models(obs);
    optimize_models(obs, ms, cfg)
}

/// Grid search with given models (the mock advisor builds them from an observation message).
pub fn optimize_models(obs: &Observation, ms: Vec<Model>, cfg: &Settings) -> Outcome {
    let current = Plan::keep(obs.tier_normal, obs.tier_background);
    let current_result = simulate(obs, &ms, &current, cfg, &current);
    let freezable: Vec<&Model> = ms.iter().filter(|m| m.freezable).take(3).collect();
    let mut best = current.clone();
    let mut best_result = current_result.clone();
    let mut candidates = 0;
    for tn in grid(obs.bounds_normal, obs.tier_normal, 25) {
        for tb in grid(obs.bounds_background, obs.tier_background, 50) {
            for mask in 0..(1u32 << freezable.len()) {
                let caps: Vec<(i64, u64)> =
                    freezable.iter().enumerate().filter(|(i, _)| mask & (1 << i) != 0).map(|(_, m)| (m.pid, (m.current + MIB) as u64)).collect();
                let plan = Plan { tier_normal: tn, tier_background: tb, caps };
                let r = simulate(obs, &ms, &plan, cfg, &current);
                candidates += 1;
                if r.cost + 1e-9 < best_result.cost {
                    best = plan;
                    best_result = r;
                }
            }
        }
    }
    Outcome { current, best, current_result, best_result, candidates, models: ms, planner: "grid".into(), stats: json!({}) }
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
        "{}: next 30 s min free {} -> {} MiB, deficit normal {:.0} -> {:.0} MiB*s, background {:.0} -> {:.0} MiB*s, cost {:.0} -> {:.0}",
        out.planner,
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
    // then tighten tiers, then relax tiers, and remove caps last (never relax without the
    // tightening that pays for it).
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
    let mut caps: Vec<(f64, Proposal)> = Vec::new();
    let mut removals = Vec::new();
    for (pid, cap) in &out.best.caps {
        let Some(m) = out.models.iter().find(|m| m.pid == *pid) else { continue };
        if m.cap == *cap as f64 {
            continue; // already in force
        }
        if *cap == 0 {
            removals.push(Proposal {
                target: format!("pid:{pid}"),
                command: format!("set-proc {pid} cap=none"),
                reason: format!("{} no longer needs its cap of {} MiB | {}", m.name, mib(m.cap), why),
            });
            continue;
        }
        let headroom = *cap as f64 - m.current;
        let what = if headroom <= 1.5 * MIB {
            format!("freeze at {} MiB", mib(m.current))
        } else {
            format!("budget {} MiB ({} MiB above now)", mib(*cap as f64), mib(headroom))
        };
        // say what the model saw: a trend, a recurring peak, or neither
        let seen = if m.slope > 0.5 * MIB {
            format!("{} grows {:.1} MiB/s", m.name, m.slope / MIB)
        } else if m.peak - m.current > 32.0 * MIB {
            format!("{} peaks at {} MiB", m.name, mib(m.peak))
        } else {
            m.name.clone()
        };
        caps.push((headroom, Proposal {
            target: format!("pid:{pid}"),
            command: format!("set-proc {pid} cap={cap}"),
            reason: format!("{seen}; {what} | {why}"),
        }));
    }
    caps.sort_by(|a, b| a.0.partial_cmp(&b.0).unwrap_or(std::cmp::Ordering::Equal));
    let mut v: Vec<Proposal> = caps.into_iter().map(|(_, p)| p).collect();
    v.extend(tiers.into_iter().map(|(_, p)| p));
    v.extend(removals);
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
                            return Verdict::Reject(format!("{} is {:?}/protected; never changed by a planner", q.name, q.class))
                        }
                        Some(q) if q.cap > 0 && q.cap_reason != "remote" && q.cap_reason != "none" => {
                            return Verdict::Reject(format!("{} has a {} cap from memgov's rules; planners leave it alone", q.name, q.cap_reason))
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
pub mod tests {
    use super::*;

    pub fn proc_(pid: i64, name: &str, class: Class, series: Vec<(f64, f64)>) -> ProcObs {
        ProcObs {
            pid,
            name: name.into(),
            class,
            protected: false,
            cap: 0,
            cap_reason: "none".into(),
            leak: false,
            series: series.into_iter().map(|(t, m)| (t, (m * MIB) as u64)).collect(),
        }
    }

    pub fn obs(free_mib: f64, tn: u32, tb: u32, procs: Vec<ProcObs>) -> Observation {
        Observation {
            t_ns: 0,
            total: (1024.0 * MIB) as u64,
            free: (free_mib * MIB) as u64,
            tier_normal: tn,
            tier_background: tb,
            bounds_normal: (850, 950),
            bounds_background: (600, 850),
            dry_run: false,
            crit_exit_pct: None,
            procs,
        }
    }

    pub fn flat(mib: f64) -> Vec<(f64, f64)> {
        (0..20).map(|i| (i as f64 * 0.5, mib)).collect()
    }

    #[test]
    fn quiet_system_relaxes_tiers_to_their_maximum() {
        let o = obs(800.0, 900, 750, vec![proc_(1, "cluster", Class::Critical, flat(6.0)), proc_(2, "nav-cache", Class::Normal, flat(1.0)), proc_(3, "media-indexer", Class::Background, flat(20.0))]);
        let out = optimize(&o, &Settings::default());
        assert_eq!(out.best.tier_normal, 950);
        assert_eq!(out.best.tier_background, 850);
        assert!(out.best.caps.is_empty());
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
    fn freezes_come_first_then_tightening_then_relaxing_then_removals() {
        let o = obs(600.0, 900, 750, vec![]);
        let m = Model { pid: 9, name: "media-indexer".into(), class: Class::Background, current: 40.0 * MIB, slope: 20.0 * MIB, peak: 40.0 * MIB, cap: 0.0, cap_reason: "none".into(), freezable: true };
        let n = Model { pid: 7, name: "browser".into(), class: Class::Background, current: 90.0 * MIB, slope: 0.0, peak: 90.0 * MIB, cap: 120.0 * MIB, cap_reason: "remote".into(), freezable: false };
        let r = |c| SimResult { deficit_mib_s: [0.0; 3], budget_mib_s: [0.0; 3], min_free: 0.0, cost: c };
        let out = Outcome {
            current: Plan::keep(900, 750),
            best: Plan { tier_normal: 875, tier_background: 850, caps: vec![(7, 0), (9, (41.0 * MIB) as u64)] },
            current_result: r(1000.0),
            best_result: r(10.0),
            candidates: 1,
            models: vec![m, n],
            planner: "grid".into(),
            stats: json!({}),
        };
        let p = proposals(&o, &out);
        let targets: Vec<&str> = p.iter().map(|x| x.target.as_str()).collect();
        assert_eq!(targets, vec!["pid:9", "tier:normal", "tier:background", "pid:7"]);
        assert!(p[0].reason.contains("freeze at 40 MiB"));
        assert_eq!(p[3].command, "set-proc 7 cap=none");
    }

    #[test]
    fn critical_demand_is_never_traded_away() {
        let crit: Vec<(f64, f64)> = (0..20).map(|i| (i as f64 * 0.5, 100.0 + 4.0 * i as f64)).collect();
        let o = obs(300.0, 950, 850, vec![proc_(1, "cluster", Class::Critical, crit), proc_(4, "ota-update", Class::Background, flat(400.0))]);
        let out = optimize(&o, &Settings::default());
        assert_eq!(out.best_result.deficit_mib_s[0], 0.0);
    }

    #[test]
    fn guards_reject_protected_critical_out_of_bounds_rule_caps_and_repeats() {
        let mut crit = proc_(1, "cluster", Class::Critical, flat(6.0));
        crit.protected = false;
        let mut leaker = proc_(5, "plugin-host", Class::Background, flat(80.0));
        leaker.cap = (81.0 * MIB) as u64;
        leaker.cap_reason = "leak".into();
        let o = obs(800.0, 900, 750, vec![crit, proc_(3, "media-indexer", Class::Background, flat(20.0)), leaker]);
        let mut g = Guards::new();
        let props = vec![
            Proposal { target: "pid:1".into(), command: "set-proc 1 cap=1000".into(), reason: String::new() },
            Proposal { target: "tier:background".into(), command: "set-tier background 500".into(), reason: String::new() },
            Proposal { target: "tier:normal".into(), command: "set-tier normal 925".into(), reason: String::new() },
            Proposal { target: "pid:3".into(), command: "set-proc 3 cap=30000000".into(), reason: String::new() },
            Proposal { target: "pid:9".into(), command: "set-proc 9 cap=30000000".into(), reason: String::new() },
            Proposal { target: "pid:5".into(), command: "set-proc 5 cap=none".into(), reason: String::new() },
        ];
        let v = g.check(&o, &props, 100.0);
        assert!(matches!(v[0], Verdict::Reject(_)));
        assert!(matches!(v[1], Verdict::Reject(_)));
        assert_eq!(v[2], Verdict::Send);
        assert_eq!(v[3], Verdict::Send);
        assert!(matches!(v[4], Verdict::Reject(_)));
        assert!(matches!(&v[5], Verdict::Reject(w) if w.contains("leak cap")));
        let again = g.check(&o, &props[2..3], 105.0);
        assert!(matches!(again[0], Verdict::Reject(_))); // cooldown
        let later = g.check(&o, &props[2..3], 120.0);
        assert_eq!(later[0], Verdict::Send);
    }

    #[test]
    fn a_cache_fill_is_not_a_trend_but_a_leak_is() {
        // nav-cache filling 160 MiB within the last second: seen live as "65 MiB/s" before this rule
        let step: Vec<(f64, u64)> = (0..20).map(|i| (i as f64 * 0.5, if i < 17 { MIB as u64 } else { (161.0 * MIB) as u64 })).collect();
        assert_eq!(slope(&step, 10.0), 0.0);
        let leak: Vec<(f64, u64)> = (0..20).map(|i| (i as f64 * 0.5, ((10.0 + 10.0 * i as f64) * MIB) as u64)).collect();
        assert!((slope(&leak, 10.0) / MIB - 20.0).abs() < 0.5, "{}", slope(&leak, 10.0) / MIB);
        let slow: Vec<(f64, u64)> = (0..20).map(|i| (i as f64 * 0.5, ((200.0 + 2.5 * i as f64) * MIB) as u64)).collect();
        assert!((slope(&slow, 10.0) / MIB - 5.0).abs() < 0.2);
    }

    #[test]
    fn a_process_held_at_its_cap_keeps_its_trend() {
        // grew 5 MiB/s for 10 s, then held at its 300 MiB cap for 6 s: it still wants 5 MiB/s
        let s: Vec<(f64, f64)> = (0..32).map(|i| { let t = i as f64 * 0.5; (t, (250.0 + 5.0 * t).min(300.0)) }).collect();
        let mut p = proc_(7, "hmi-app", Class::Normal, s);
        p.cap = (300.0 * MIB) as u64;
        p.cap_reason = "remote".into();
        let o = obs(300.0, 900, 750, vec![p]);
        let m = &models(&o)[0];
        assert!(m.pinned());
        assert!((m.slope / MIB - 5.0).abs() < 0.3, "{}", m.slope / MIB);
        let mut o2 = o.clone();
        o2.crit_exit_pct = Some(15.0);
        assert!((o2.reserve(128.0 * MIB) / MIB - (1024.0 * 0.15 + 16.0)).abs() < 0.01);
        assert_eq!(o.reserve(128.0 * MIB), 128.0 * MIB);
    }

    #[test]
    fn plans_and_models_round_trip_through_json() {
        let p = Plan { tier_normal: 925, tier_background: 700, caps: vec![(3, 1 << 26), (4, 0)] };
        assert_eq!(Plan::from_json(&p.to_json()), Some(p));
        let m = Model { pid: 9, name: "x".into(), class: Class::Background, current: 4.0 * MIB, slope: 2.0 * MIB, peak: 5.0 * MIB, cap: 0.0, cap_reason: "none".into(), freezable: true };
        let back = Model::from_json(&m.to_json()).unwrap();
        assert_eq!((back.pid, back.class, back.current, back.slope, back.freezable), (9, Class::Background, 4.0 * MIB, 2.0 * MIB, true));
    }

    #[test]
    fn observe_parses_memgov_samples() {
        let a: Value = serde_json::from_str(r#"{"type":"sample","t_ns":1000000000,"total":1073741824,"free":536870912,"tiers":{"normal":900,"background":750},"dry_run":false,
            "procs":[{"pid":7,"name":"media-indexer","class":"background","private":10485760,"cap":0,"tier":750,"leak":0,"protected":0}]}"#).unwrap();
        let b: Value = serde_json::from_str(r#"{"type":"sample","t_ns":1500000000,"total":1073741824,"free":526385152,"tiers":{"normal":900,"background":750},"dry_run":false,
            "procs":[{"pid":7,"name":"media-indexer","class":"background","private":20971520,"cap":20000000,"cap_reason":"leak","tier":750,"leak":1,"protected":0}]}"#).unwrap();
        let start: Value = serde_json::from_str(r#"{"type":"event","kind":"start","config":{"tier_bounds":{"normal":[860,940],"background":[610,840]}}}"#).unwrap();
        let o = observe(&[&a, &b], Some(&start), 60.0).unwrap();
        assert_eq!(o.free, 526385152);
        assert_eq!(o.bounds_normal, (860, 940));
        assert_eq!(o.procs[0].series, vec![(0.0, 10485760), (0.5, 20971520)]);
        assert_eq!(o.procs[0].class, Class::Background);
        assert_eq!(o.procs[0].cap_reason, "leak");
    }
}
