//! MILP policy solver: picks the class tiers and a RAM budget (RLIMIT_DATA cap) for every normal
//! and background process at once, by solving a mixed-integer linear program with HiGHS.
//!
//! Why a MILP: the decision is discrete (one budget level per process, one tier per class) and the
//! effects add up linearly (memory held, deficits, reserve shortfall), so it is a time-indexed,
//! multiple-choice knapsack. The grid search in optimizer.rs enumerates 2^k freeze subsets with
//! k <= 3; the MILP prices a budget level for every process at once (see `memgov-studio bench`).
//!
//! Model, over the same horizon and with the same cost weights as `optimizer::simulate()`
//! (memory in MiB, 1 s steps t = 1..H):
//!   y[p,k]  binary, process p gets budget option k (keep what it has, no cap, or current +
//!           1/8/32/64/128/256 MiB); exactly one per process. a[p,k,t] = min(wanted[p,t], budget_k)
//!           is precomputed, so what p holds is linear in y.
//!   x[c,j]  binary, class c (normal, background) gets tier option j; exactly one per class.
//!   For each t, with U_n = other + critical + normal held and U = U_n + background held:
//!     o_c[t] = min(G_c[t], max(0, U_c[t] - tier_c * total))   memory class c is refused because
//!              the system is above its tier (G_c = growth class c asks for above what it holds
//!              now); encoded exactly with two binaries and big-M bounds computed per step.
//!     A[t]   = U[t] - o_n[t] - o_b[t]                          what is actually in use
//!     u[t] >= reserve - (total - A[t])                         reserve shortfall
//!     z[t] >= A[t] - total                                     memory nobody can get: critical
//!   minimise   sum W_class * o_c + W_BUDGET * W_class * (memory a budget holds back)
//!            + W_RESERVE * u + W_CRITICAL * z + W_CHANGE per changed setting + W_SLACK * slack.
//! HiGHS is warm-started with a known plan (the grid search's best), so it always has a feasible
//! answer and the time limit can only cut improvements, never the answer itself. The result is
//! then scored by `simulate()` like every other plan; the solver never sends anything itself.

use crate::optimizer::{self, class_weight, Model, Observation, Outcome, Plan, Settings, MIB, W_BACKGROUND, W_BUDGET, W_CHANGE, W_CRITICAL, W_NORMAL, W_RESERVE, W_SLACK};
use good_lp::{variable, Constraint, Expression, ProblemVariables, Solution, SolutionStatus, SolverModel, Variable, WithTimeLimit};
use serde_json::json;
use std::time::Instant;

pub struct SolverConfig {
    /// Wall-clock limit given to HiGHS; it returns the best plan found so far when it is reached.
    pub time_limit_s: f64,
    /// Budget options above the current usage, in MiB (1 MiB is a freeze).
    pub budget_steps_mib: Vec<f64>,
    pub tier_step: u32,
    /// The MILP looks at the horizon every `step_s` seconds (costs are scaled by it); the plan it
    /// returns is then scored second by second by the simulation.
    pub step_s: u32,
    /// Relative MIP gap at which HiGHS may stop.
    pub mip_gap: f64,
}

impl Default for SolverConfig {
    fn default() -> Self {
        SolverConfig { time_limit_s: 0.8, budget_steps_mib: vec![1.0, 8.0, 32.0, 64.0, 128.0, 256.0], tier_step: 25, step_s: 3, mip_gap: 0.005 }
    }
}

struct Opt {
    cap: u64,
    current: bool,
    /// MiB held at each MILP time point under this budget
    held: Vec<f64>,
    /// MiB*s held back by the budget over the horizon
    held_back: f64,
}

/// Budget options for one process. The first option is always "what it has now". `points` are
/// the MILP time points; the held-back cost is integrated second by second over `h` seconds.
fn options(m: &Model, h: usize, points: &[f64], steps: &[f64]) -> Vec<Opt> {
    let want_s: Vec<f64> = (1..=h).map(|t| m.want(t as f64) / MIB).collect();
    let want_p: Vec<f64> = points.iter().map(|t| m.want(*t) / MIB).collect();
    let max_want = want_s.iter().cloned().fold(0.0, f64::max);
    let make = |cap: u64, current: bool| -> Opt {
        let clip = |w: f64| if cap > 0 { w.min(cap as f64 / MIB) } else { w };
        let held: Vec<f64> = want_p.iter().map(|w| clip(*w)).collect();
        let held_back = want_s.iter().map(|w| (w - clip(*w)).max(0.0)).sum();
        Opt { cap, current, held, held_back }
    };
    let mut v = vec![make(m.cap as u64, true)];
    let push = |cap: u64, v: &mut Vec<Opt>| {
        if !v.iter().any(|o| (o.cap as f64 - cap as f64).abs() < 0.5 * MIB) {
            v.push(make(cap, false));
        }
    };
    if m.cap > 0.0 && !m.pinned() {
        push(0, &mut v); // remove the cap the controller set earlier, once the process is below it
    }
    for s in steps {
        let cap = m.current + s * MIB;
        if cap / MIB < max_want - 0.25 {
            push(cap as u64, &mut v); // only budgets that actually bind within the horizon
        }
    }
    v
}

/// A linear expression with its value under the warm start and its bounds, tracked while the model
/// is built (the bounds give tight big-M values, the warm values a complete initial solution).
#[derive(Clone)]
struct Tracked {
    e: Expression,
    warm: f64,
    lo: f64,
    hi: f64,
}

impl Tracked {
    fn constant(c: f64) -> Tracked {
        Tracked { e: Expression::from(c), warm: c, lo: c, hi: c }
    }
}

fn add(a: &Tracked, b: &Tracked) -> Tracked {
    Tracked { e: a.e.clone() + b.e.clone(), warm: a.warm + b.warm, lo: a.lo + b.lo, hi: a.hi + b.hi }
}

fn sub(a: &Tracked, b: &Tracked) -> Tracked {
    Tracked { e: a.e.clone() - b.e.clone(), warm: a.warm - b.warm, lo: a.lo - b.hi, hi: a.hi - b.lo }
}

struct Builder {
    vars: ProblemVariables,
    cons: Vec<Constraint>,
    initial: Vec<(Variable, f64)>,
    binaries: usize,
}

impl Builder {
    /// o = min(g, max(0, e)), which equals max(0, min(g, e)) because g >= 0. When the bounds already
    /// decide it (never above the tier, nothing to refuse, or always far above it) no binary is needed.
    fn refused(&mut self, g: &Tracked, e: &Tracked) -> Tracked {
        if g.hi <= 0.0 || e.hi <= 0.0 {
            return Tracked::constant(0.0);
        }
        if e.lo >= g.hi {
            return g.clone();
        }
        let big_m = (g.hi.max(0.0) + (-e.lo).max(0.0)).max(e.hi.max(0.0)) + 1.0;
        let mn = self.vars.add(variable().min(e.lo.min(0.0) - 1.0).max(g.hi.max(0.0) + 1.0));
        let o = self.vars.add(variable().min(0.0).max(g.hi.max(0.0) + 1.0));
        let d = self.vars.add(variable().binary());
        let gm = self.vars.add(variable().binary());
        self.binaries += 2;
        self.cons.push(Expression::from(mn).leq(g.e.clone()));
        self.cons.push(Expression::from(mn).leq(e.e.clone()));
        self.cons.push(Expression::from(mn).geq(g.e.clone() - big_m * d));
        self.cons.push(Expression::from(mn).geq(e.e.clone() - big_m * (1.0 - Expression::from(d))));
        self.cons.push(Expression::from(o).geq(mn));
        self.cons.push(Expression::from(o).leq(Expression::from(mn) + big_m * (1.0 - Expression::from(gm))));
        self.cons.push(Expression::from(o).leq(big_m * gm));
        let mn_v = g.warm.min(e.warm);
        let o_v = mn_v.max(0.0);
        self.initial.extend([(mn, mn_v), (o, o_v), (d, if g.warm <= e.warm { 0.0 } else { 1.0 }), (gm, if mn_v > 0.0 { 1.0 } else { 0.0 })]);
        Tracked { e: Expression::from(o), warm: o_v, lo: 0.0, hi: g.hi.max(0.0) }
    }
}

/// Solves one planning problem. `warm` is a plan to start from (usually the grid search's best);
/// without one HiGHS starts from the current policy. Errors (solver failure) are returned, never
/// hidden: the controller treats them as a failed solver and falls back.
pub fn solve(obs: &Observation, cfg: &Settings, sc: &SolverConfig, warm: Option<&Plan>) -> Result<Outcome, String> {
    let started = Instant::now();
    let ms = optimizer::models(obs);
    let h = cfg.horizon_s as usize;
    // Time points: the middle second of each `step_s` block of seconds 1..H, standing for `width` s.
    let step = sc.step_s.max(1) as usize;
    let blocks: Vec<(f64, f64)> = (0..h.div_ceil(step))
        .map(|k| {
            let (lo, hi) = (k * step + 1, ((k + 1) * step).min(h));
            ((lo + hi) as f64 / 2.0, (hi - lo + 1) as f64)
        })
        .collect();
    let points: Vec<f64> = blocks.iter().map(|b| b.0).collect();
    let np = points.len();
    let total = obs.total as f64 / MIB;
    let used = (obs.total - obs.free.min(obs.total)) as f64 / MIB;
    let other = (used - ms.iter().map(|m| m.current / MIB).sum::<f64>()).max(0.0);
    let reserve = cfg.reserve_bytes / MIB;
    let current = Plan::keep(obs.tier_normal, obs.tier_background);
    let warm = warm.cloned().unwrap_or_else(|| current.clone());

    let mut b = Builder { vars: ProblemVariables::new(), cons: Vec::new(), initial: Vec::new(), binaries: 0 };
    let mut objective = Expression::from(0.0);

    // Per-class held and growth for every t: [critical, normal, background].
    let zero = Tracked::constant(0.0);
    let mut held: Vec<[Tracked; 3]> = (0..np).map(|_| [zero.clone(), zero.clone(), zero.clone()]).collect();
    let mut growth: Vec<[Tracked; 3]> = (0..np).map(|_| [zero.clone(), zero.clone(), zero.clone()]).collect();
    let mut choice: Vec<(usize, Vec<(Variable, Opt)>)> = Vec::new();
    for (i, m) in ms.iter().enumerate() {
        let k = (m.class as usize).min(2);
        let h0 = m.current / MIB;
        let w = class_weight(m.class);
        if m.cappable() {
            let opts = options(m, h, &points, &sc.budget_steps_mib);
            // the warm-start option: the warm plan's cap for this pid, if it is one of the options
            let pick = warm.cap_for(m.pid).and_then(|c| opts.iter().position(|o| (o.cap as f64 - c as f64).abs() < 0.5 * MIB)).unwrap_or(0);
            for t in 0..np {
                let hv: Vec<f64> = opts.iter().map(|o| o.held[t]).collect();
                let gv: Vec<f64> = hv.iter().map(|x| (x - h0).max(0.0)).collect();
                held[t][k].lo += hv.iter().cloned().fold(f64::MAX, f64::min);
                held[t][k].hi += hv.iter().cloned().fold(f64::MIN, f64::max);
                held[t][k].warm += hv[pick];
                growth[t][k].lo += gv.iter().cloned().fold(f64::MAX, f64::min);
                growth[t][k].hi += gv.iter().cloned().fold(f64::MIN, f64::max);
                growth[t][k].warm += gv[pick];
            }
            let mut one = Expression::from(0.0);
            let mut chosen = Vec::new();
            for (idx, o) in opts.into_iter().enumerate() {
                let y = b.vars.add(variable().binary());
                b.binaries += 1;
                b.initial.push((y, if idx == pick { 1.0 } else { 0.0 }));
                one += y;
                objective += y * (W_BUDGET * w * o.held_back + if o.current { 0.0 } else { W_CHANGE });
                for t in 0..np {
                    held[t][k].e += y * o.held[t];
                    growth[t][k].e += y * (o.held[t] - h0).max(0.0);
                }
                chosen.push((y, o));
            }
            b.cons.push(one.eq(1.0));
            choice.push((i, chosen));
        } else {
            let back: f64 = (1..=h).map(|t| (m.want(t as f64) / MIB - m.demand(t as f64, m.cap) / MIB).max(0.0)).sum();
            for (t, tp) in points.iter().enumerate() {
                let d = m.demand(*tp, m.cap) / MIB;
                let g = (d - h0).max(0.0);
                for (tr, v) in [(&mut held[t][k], d), (&mut growth[t][k], g)] {
                    tr.e += v;
                    tr.warm += v;
                    tr.lo += v;
                    tr.hi += v;
                }
            }
            objective += W_BUDGET * w * back; // constant: memgov's own caps, kept by every plan
        }
    }

    // Tier choice per class, as MiB of system use allowed.
    let mut tier_vars: Vec<Vec<(Variable, u32)>> = Vec::new();
    let mut tier_mib: Vec<Tracked> = Vec::new();
    for (bounds, cur, warm_tier) in [(obs.bounds_normal, obs.tier_normal, warm.tier_normal), (obs.bounds_background, obs.tier_background, warm.tier_background)] {
        let mut one = Expression::from(0.0);
        let mut level = Tracked { e: Expression::from(0.0), warm: 0.0, lo: f64::MAX, hi: f64::MIN };
        let mut list = Vec::new();
        let taus = optimizer::grid(bounds, cur, sc.tier_step);
        let pick = taus.iter().position(|t| *t == warm_tier).or_else(|| taus.iter().position(|t| *t == cur)).unwrap_or(0);
        for (idx, tau) in taus.into_iter().enumerate() {
            let x = b.vars.add(variable().binary());
            b.binaries += 1;
            b.initial.push((x, if idx == pick { 1.0 } else { 0.0 }));
            one += x;
            let mib = tau as f64 * total / 1000.0;
            level.e += x * mib;
            level.lo = level.lo.min(mib);
            level.hi = level.hi.max(mib);
            if idx == pick {
                level.warm = mib;
            }
            objective += x * (W_SLACK * bounds.1.saturating_sub(tau) as f64 + if tau != cur { W_CHANGE } else { 0.0 });
            list.push((x, tau));
        }
        b.cons.push(one.eq(1.0));
        tier_vars.push(list);
        tier_mib.push(level);
    }

    // Per-step memory balance. Tiers are checked against the whole system's use (that is what
    // RLIMIT_FREEMEM does): normal allocations see what background held at the previous step, as in
    // the simulation, which grants in class order within a step.
    let mut bg_prev = Tracked::constant(ms.iter().filter(|m| m.class == optimizer::Class::Background).map(|m| m.current / MIB).sum());
    for t in 0..np {
        let dt = blocks[t].1; // seconds this point stands for
        let core = add(&add(&held[t][0], &held[t][1]), &Tracked::constant(other));
        let o_n = b.refused(&growth[t][1], &sub(&add(&core, &bg_prev), &tier_mib[0]));
        let u_all = add(&core, &held[t][2]);
        let o_b = b.refused(&growth[t][2], &sub(&sub(&u_all, &o_n), &tier_mib[1]));
        let in_use = sub(&sub(&u_all, &o_n), &o_b);
        bg_prev = sub(&held[t][2], &o_b);
        objective += (dt * W_NORMAL) * o_n.e.clone() + (dt * W_BACKGROUND) * o_b.e.clone();
        if in_use.hi + reserve - total > 0.0 {
            let short = b.vars.add(variable().min(0.0));
            b.initial.push((short, (in_use.warm + reserve - total).max(0.0)));
            b.cons.push(Expression::from(short).geq(in_use.e.clone() + (reserve - total)));
            objective += (dt * W_RESERVE) * short;
        }
        if in_use.hi - total > 0.0 {
            let over = b.vars.add(variable().min(0.0));
            b.initial.push((over, (in_use.warm - total).max(0.0)));
            b.cons.push(Expression::from(over).geq(in_use.e - total));
            objective += (dt * W_CRITICAL) * over;
        }
    }

    let n_vars = b.vars.len();
    let n_cons = b.cons.len();
    let binaries = b.binaries;
    let built_us = started.elapsed().as_micros() as u64;
    let solve_start = Instant::now();
    let (values, status, objective_value) = run(b, objective, sc.time_limit_s, sc.mip_gap, &choice, &tier_vars)?;
    let solve_ms = solve_start.elapsed().as_secs_f64() * 1e3;

    // Read the plan back.
    let mut plan = Plan::keep(obs.tier_normal, obs.tier_background);
    let mut vi = 0;
    for (i, opts) in &choice {
        let mut best = (f64::MIN, 0usize);
        for k in 0..opts.len() {
            if values[vi] > best.0 {
                best = (values[vi], k);
            }
            vi += 1;
        }
        let o = &opts[best.1].1;
        if !o.current {
            plan.caps.push((ms[*i].pid, o.cap));
        }
    }
    for (c, list) in tier_vars.iter().enumerate() {
        let mut best = (f64::MIN, 0u32);
        for (_, tau) in list {
            if values[vi] > best.0 {
                best = (values[vi], *tau);
            }
            vi += 1;
        }
        if c == 0 {
            plan.tier_normal = best.1;
        } else {
            plan.tier_background = best.1;
        }
    }
    let current_result = optimizer::simulate(obs, &ms, &current, cfg, &current);
    let best_result = optimizer::simulate(obs, &ms, &plan, cfg, &current);
    let combos: f64 = choice.iter().map(|(_, o)| o.len() as f64).product::<f64>() * tier_vars.iter().map(|l| l.len() as f64).product::<f64>();
    let stats = json!({
        "engine": ENGINE, "status": status, "objective": (objective_value * 100.0).round() / 100.0,
        "variables": n_vars, "binaries": binaries, "constraints": n_cons, "processes": ms.len(), "decided": choice.len(),
        "policy_sets": combos, "time_points": np, "step_s": sc.step_s, "build_us": built_us, "solve_ms": (solve_ms * 100.0).round() / 100.0, "time_limit_s": sc.time_limit_s,
        "warm_start": warm.to_json(),
    });
    let candidates = combos.min(usize::MAX as f64) as usize;
    Ok(Outcome { current, best: plan, current_result, best_result, candidates, models: ms, planner: "milp".into(), stats })
}

#[cfg(feature = "highs")]
pub const ENGINE: &str = "HiGHS (MILP, branch and cut)";
#[cfg(all(not(feature = "highs"), feature = "microlp"))]
pub const ENGINE: &str = "microlp (MILP, branch and bound)";

type Choice = Vec<(usize, Vec<(Variable, Opt)>)>;

/// Solves and returns the values of the choice variables (in `choice` order, then `tiers` order),
/// the solution status and the objective.
fn run(b: Builder, objective: Expression, limit_s: f64, gap: f64, choice: &Choice, tiers: &[Vec<(Variable, u32)>]) -> Result<(Vec<f64>, &'static str, f64), String> {
    let wanted: Vec<Variable> = choice.iter().flat_map(|(_, o)| o.iter().map(|(v, _)| *v)).chain(tiers.iter().flat_map(|l| l.iter().map(|(v, _)| *v))).collect();
    let obj = objective.clone();
    #[cfg(feature = "highs")]
    let mut problem = {
        use good_lp::WithInitialSolution;
        let mut p = b.vars.minimise(objective).using(good_lp::highs);
        p.set_verbose(false);
        p.set_option("output_flag", false).set_option("mip_rel_gap", gap).set_threads(1).with_time_limit(limit_s).with_initial_solution(b.initial)
    };
    #[cfg(all(not(feature = "highs"), feature = "microlp"))]
    let mut problem = {
        let _ = gap;
        b.vars.minimise(objective).using(good_lp::microlp).with_time_limit(limit_s)
    };
    for c in b.cons {
        problem.add_constraint(c);
    }
    let sol = problem.solve().map_err(|e| format!("MILP solver failed: {e}"))?;
    let status = match sol.status() {
        SolutionStatus::Optimal => "optimal",
        SolutionStatus::TimeLimit => "time limit (best found)",
        SolutionStatus::GapLimit => "gap limit",
    };
    let value = sol.eval(&obj);
    Ok((wanted.iter().map(|v| sol.value(*v)).collect(), status, value))
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::optimizer::tests::{flat, obs, proc_};
    use crate::optimizer::{optimize, simulate, Class};

    fn leak(start: f64, rate_per_s: f64) -> Vec<(f64, f64)> {
        (0..20).map(|i| (i as f64 * 0.5, start + rate_per_s * 0.5 * i as f64)).collect()
    }

    fn solve_with_grid(o: &Observation, s: &Settings) -> (Outcome, Outcome) {
        let grid = optimize(o, s);
        let milp = solve(o, s, &SolverConfig::default(), Some(&grid.best)).unwrap();
        (grid, milp)
    }

    #[test]
    fn quiet_system_changes_nothing_but_loosens_tiers() {
        let o = obs(800.0, 900, 750, vec![proc_(1, "cluster", Class::Critical, flat(6.0)), proc_(2, "nav-cache", Class::Normal, flat(1.0)), proc_(3, "media-indexer", Class::Background, flat(20.0))]);
        let out = solve(&o, &Settings::default(), &SolverConfig::default(), None).unwrap();
        assert!(out.best.caps.is_empty(), "{:?}", out.best);
        assert_eq!((out.best.tier_normal, out.best.tier_background), (950, 850));
        assert_eq!(out.stats["status"], "optimal");
    }

    #[test]
    fn a_leak_gets_a_budget_and_the_reserve_holds() {
        let o = obs(724.0, 900, 750, vec![proc_(1, "cluster", Class::Critical, flat(6.0)), proc_(3, "media-indexer", Class::Background, leak(50.0, 20.0))]);
        let s = Settings::default();
        let out = solve(&o, &s, &SolverConfig::default(), None).unwrap();
        assert!(out.best_result.min_free >= 128.0 * MIB, "min free {}", out.best_result.min_free / MIB);
        assert_eq!(out.best_result.deficit_mib_s[0], 0.0);
        assert!(out.best_result.cost < out.current_result.cost);
    }

    #[test]
    fn milp_is_never_worse_than_the_grid_it_starts_from() {
        // Two background processes grow at once and a normal one spikes.
        let spike: Vec<(f64, f64)> = (0..32).map(|i| (i as f64 * 0.5, if (i / 8) % 2 == 0 { 121.0 } else { 1.0 })).collect();
        let o = obs(1024.0 - 300.0 - 40.0 - 60.0 - 1.0 - 6.0, 900, 750, vec![
            proc_(1, "cluster", Class::Critical, flat(6.0)),
            proc_(2, "nav-cache", Class::Normal, spike),
            proc_(3, "media-indexer", Class::Background, leak(40.0, 12.0)),
            proc_(4, "telemetry-logger", Class::Background, leak(60.0, 6.0)),
        ]);
        let s = Settings::default();
        let (grid, milp) = solve_with_grid(&o, &s);
        assert!(milp.best_result.cost <= grid.best_result.cost + 1.0, "milp {} vs grid {}", milp.best_result.cost, grid.best_result.cost);
    }

    #[test]
    fn a_leak_held_at_its_budget_keeps_the_budget() {
        // Seen live: once frozen at its budget the leak looked flat, and the solver removed the cap.
        let s: Vec<(f64, f64)> = (0..32).map(|i| { let t = i as f64 * 0.5; (t, (600.0 + 5.0 * t).min(644.0)) }).collect();
        let mut p = proc_(7, "hmi-app", Class::Normal, s);
        p.cap = (643.75 * MIB) as u64;
        p.cap_reason = "remote".into();
        let mut o = obs(1024.0 - 220.0 - 48.0 - 644.0, 950, 850, vec![proc_(1, "cluster", Class::Critical, flat(1.0)), proc_(2, "camera-pipeline", Class::Critical, flat(48.0)), p]);
        o.crit_exit_pct = Some(15.0);
        let s = Settings { horizon_s: 30, reserve_bytes: o.reserve(128.0 * MIB) };
        let out = solve(&o, &s, &SolverConfig::default(), None).unwrap();
        assert_ne!(out.best.cap_for(7), Some(0), "{:?}", out.best);
    }

    #[test]
    fn never_caps_critical_or_rule_capped_processes() {
        let mut ruled = proc_(5, "plugin-host", Class::Background, leak(80.0, 10.0));
        ruled.cap = (81.0 * MIB) as u64;
        ruled.cap_reason = "leak".into();
        let o = obs(300.0, 900, 750, vec![proc_(1, "cluster", Class::Critical, leak(100.0, 8.0)), ruled, proc_(4, "ota-update", Class::Background, flat(400.0))]);
        let out = solve(&o, &Settings::default(), &SolverConfig::default(), None).unwrap();
        assert!(out.best.cap_for(1).is_none() && out.best.cap_for(5).is_none(), "{:?}", out.best);
    }

    #[test]
    fn milp_objective_tracks_the_simulation() {
        let o = obs(724.0, 900, 750, vec![proc_(1, "cluster", Class::Critical, flat(6.0)), proc_(3, "media-indexer", Class::Background, leak(50.0, 20.0)), proc_(2, "nav-cache", Class::Normal, flat(30.0))]);
        let s = Settings::default();
        // At full resolution (1 s points) the MILP models the simulation closely: it aggregates
        // each step instead of granting process by process.
        let fine = solve(&o, &s, &SolverConfig { step_s: 1, ..Default::default() }, None).unwrap();
        let sim = simulate(&o, &fine.models, &fine.best, &s, &fine.current).cost;
        let obj = fine.stats["objective"].as_f64().unwrap();
        assert!((obj - sim).abs() <= 0.1 * sim.max(10.0) + 5.0, "1 s points: objective {obj} vs simulated {sim}");
        // The default 3 s points trade accuracy for speed; the simulation still scores the plan.
        let coarse = solve(&o, &s, &SolverConfig::default(), None).unwrap();
        let sim = simulate(&o, &coarse.models, &coarse.best, &s, &coarse.current).cost;
        let obj = coarse.stats["objective"].as_f64().unwrap();
        assert!((obj - sim).abs() <= 0.35 * sim.max(10.0) + 5.0, "3 s points: objective {obj} vs simulated {sim}");
    }

    #[test]
    #[cfg(feature = "highs")]
    fn forty_processes_solve_within_the_time_limit_and_never_lose_to_the_warm_start() {
        let mut procs = vec![proc_(1, "cluster", Class::Critical, flat(6.0))];
        for i in 0..40 {
            let class = if i % 3 == 0 { Class::Normal } else { Class::Background };
            procs.push(proc_(100 + i, &format!("app-{i}"), class, leak(4.0 + (i % 7) as f64, (i % 4) as f64 * 0.6)));
        }
        let o = obs(1024.0 - 520.0, 900, 750, procs);
        let s = Settings::default();
        let sc = SolverConfig::default();
        let grid = optimize(&o, &s);
        let t = Instant::now();
        let out = solve(&o, &s, &sc, Some(&grid.best)).unwrap();
        assert!(t.elapsed().as_secs_f64() < sc.time_limit_s + 1.0, "{:.2}s", t.elapsed().as_secs_f64());
        assert_eq!(out.stats["decided"], 40);
        assert!(out.best_result.cost <= grid.best_result.cost + 1.0, "milp {} grid {}", out.best_result.cost, grid.best_result.cost);
    }

    // microlp does not implement HiGHS' incumbent warm start. A hard deadline
    // may expire before it finds a feasible integer solution; the public API
    // must report that failure rather than inventing a solver plan.
    #[test]
    #[cfg(all(not(feature = "highs"), feature = "microlp"))]
    fn microlp_deadline_returns_a_valid_plan_or_an_explicit_error() {
        let procs = (0..40).map(|i| proc_(100+i, &format!("app-{i}"), Class::Background,
            leak(4.0+(i%7) as f64, 0.6+(i%4) as f64))).collect();
        let o = obs(504.0,900,750,procs);
        let s = Settings::default();
        let sc = SolverConfig { time_limit_s: 0.001, ..Default::default() };
        let t = Instant::now();
        match solve(&o,&s,&sc,None) {
            Ok(out) => {
                assert!(out.best_result.cost.is_finite());
                crate::advisor::validate(&o,&out.models,&out.best).unwrap();
            }
            Err(e) => assert!(e.contains("MILP solver failed"), "{e}"),
        }
        assert!(t.elapsed().as_secs_f64() < 2.0);
    }

    #[test]
    #[ignore]
    fn print_cases() {
        let spike: Vec<(f64, f64)> = (0..32).map(|i| (i as f64 * 0.5, if (i / 8) % 2 == 0 { 121.0 } else { 1.0 })).collect();
        let o = obs(1024.0 - 300.0 - 40.0 - 60.0 - 1.0 - 6.0, 900, 750, vec![
            proc_(1, "cluster", Class::Critical, flat(6.0)),
            proc_(2, "nav-cache", Class::Normal, spike),
            proc_(3, "media-indexer", Class::Background, leak(40.0, 12.0)),
            proc_(4, "telemetry-logger", Class::Background, leak(60.0, 6.0)),
        ]);
        let s = Settings::default();
        let (grid, milp) = solve_with_grid(&o, &s);
        eprintln!("grid {:?} {:?}\nmilp {:?} {:?}\n{}", grid.best, grid.best_result, milp.best, milp.best_result, milp.stats);
    }
}
