//! The advisor slot: the top of the fallback ladder, where an AI model will plug in.
//!
//! An advisor is any program that speaks NDJSON on stdin/stdout. Each cycle the studio writes one
//! {"type":"observation", ...} line (fitted models, tiers, bounds, reserve, horizon, cost weights)
//! and expects one {"type":"plan","plan":{...},"explanation":"..."} line back before a deadline.
//! The plan is validated and scored by the same simulation as the solver's, and the solver's plan
//! overrules it when the solver's is clearly cheaper. A late, missing or invalid answer is a
//! failure: the advisor process is killed and the ladder falls back to the solver.
//!
//! `memgov-studio advisor-mock` is a stand-in, not a real model. It
//! answers with the grid-search heuristic and can be told to hang, so the fallback path can be
//! shown and tested end to end.

use crate::optimizer::{self, Class, Model, Observation, Plan, Settings, MIB};
use serde_json::{json, Value};
use std::io::{BufRead, BufReader, Write};
use std::process::{Child, ChildStdin, Command, Stdio};
use std::sync::mpsc::{self, Receiver};
use std::thread;
use std::time::Duration;

pub struct Advisor {
    pub command: Vec<String>,
    pub label: String,
    child: Option<Child>,
    stdin: Option<ChildStdin>,
    rx: Option<Receiver<String>>,
    /// tell every new advisor process to hang (fault injection that survives restarts)
    pub hang: bool,
}

impl Advisor {
    pub fn from_command(command: Vec<String>) -> Advisor {
        Advisor { command, label: "external AI advisor (manual requests)".into(), child: None, stdin: None, rx: None, hang: false }
    }
    /// `spec` is "mock" (the built-in stand-in) or a command line.
    pub fn new(spec: &str) -> Advisor {
        let (command, label) = if spec == "mock" {
            let exe = std::env::current_exe().map(|p| p.display().to_string()).unwrap_or_else(|_| "memgov-studio".into());
            (vec![exe, "advisor-mock".into()], "mock advisor (grid heuristic standing in for the AI model)".to_string())
        } else {
            (spec.split_whitespace().map(str::to_string).collect(), format!("external advisor: {spec}"))
        };
        Advisor { command, label, child: None, stdin: None, rx: None, hang: false }
    }

    fn spawn(&mut self) -> Result<(), String> {
        let (prog, args) = self.command.split_first().ok_or("empty advisor command")?;
        let mut child = Command::new(prog).args(args).stdin(Stdio::piped()).stdout(Stdio::piped()).stderr(Stdio::null()).spawn().map_err(|e| format!("cannot start the advisor: {e}"))?;
        let stdout = child.stdout.take().ok_or("advisor has no stdout")?;
        let (tx, rx) = mpsc::channel();
        thread::spawn(move || {
            for line in BufReader::new(stdout).lines().map_while(Result::ok) {
                if tx.send(line).is_err() {
                    break;
                }
            }
        });
        self.stdin = child.stdin.take();
        self.child = Some(child);
        self.rx = Some(rx);
        if self.hang {
            self.send(&json!({"type": "fault", "kind": "hang"}))?;
        }
        Ok(())
    }

    fn send(&mut self, v: &Value) -> Result<(), String> {
        let stdin = self.stdin.as_mut().ok_or("advisor not running")?;
        writeln!(stdin, "{v}").and_then(|_| stdin.flush()).map_err(|e| format!("advisor input closed: {e}"))
    }

    pub fn stop(&mut self) {
        if let Some(mut c) = self.child.take() {
            let _ = c.kill();
            let _ = c.wait();
        }
        self.stdin = None;
        self.rx = None;
    }

    /// Makes the running advisor (and any restarted one) hang, or clears that.
    pub fn set_hang(&mut self, hang: bool) {
        self.hang = hang;
        if hang && self.child.is_some() {
            let _ = self.send(&json!({"type": "fault", "kind": "hang"}));
        }
    }

    /// Sends one observation and waits for the plan. On any failure the process is stopped, so the
    /// next call (a probe) starts a fresh one.
    pub fn ask(&mut self, observation: &Value, deadline: Duration) -> Result<(Plan, String), String> {
        if self.child.is_none() {
            self.spawn()?;
        }
        let r = self.ask_inner(observation, deadline);
        if r.is_err() {
            self.stop();
        }
        r
    }

    fn ask_inner(&mut self, observation: &Value, deadline: Duration) -> Result<(Plan, String), String> {
        self.send(observation)?;
        let rx = self.rx.as_ref().ok_or("advisor not running")?;
        let line = rx.recv_timeout(deadline).map_err(|e| match e {
            mpsc::RecvTimeoutError::Timeout => format!("advisor gave no answer within {} ms", deadline.as_millis()),
            mpsc::RecvTimeoutError::Disconnected => "advisor exited".to_string(),
        })?;
        let v: Value = serde_json::from_str(&line).map_err(|e| format!("advisor answer is not JSON: {e}"))?;
        parse_answer(&v)
    }
}

fn parse_answer(v: &Value) -> Result<(Plan, String), String> {
        if v["type"] == "error" {
            let reason = v["reason"].as_str().unwrap_or("advisor_failed");
            let safe = !reason.is_empty() && reason.len() <= 80 && reason.chars().all(|c| c.is_ascii_lowercase() || c.is_ascii_digit() || c == '_');
            return Err(if safe { reason.into() } else { "advisor_failed".into() });
        }
        let p = &v["plan"];
        if v["type"] != "plan" || !["tier_normal", "tier_background"].iter().all(|k| p[*k].as_u64().map(|n| n <= 1000).unwrap_or(false)) {
            return Err("invalid_advisor_plan".into());
        }
        let caps = p["caps"].as_array().ok_or("invalid_advisor_caps")?;
        let mut ids = std::collections::HashSet::new();
        if caps.len() > 4 || caps.iter().any(|c| !c["pid"].as_i64().map(|pid| pid > 0 && ids.insert(pid)).unwrap_or(false) || c["cap"].as_u64().is_none()) {
            return Err("invalid_advisor_caps".into());
        }
        let plan = v.get("plan").and_then(Plan::from_json).ok_or("advisor answer has no valid plan")?;
        Ok((plan, v.get("explanation").and_then(Value::as_str).unwrap_or("").to_string()))
}

impl Drop for Advisor {
    fn drop(&mut self) {
        self.stop();
    }
}

/// The observation message an advisor receives.
pub fn observation_message(obs: &Observation, ms: &[Model], cfg: &Settings) -> Value {
    json!({
        "type": "observation", "t_ns": obs.t_ns, "total": obs.total, "free": obs.free,
        "tiers": {"normal": obs.tier_normal, "background": obs.tier_background},
        "bounds": {"normal": [obs.bounds_normal.0, obs.bounds_normal.1], "background": [obs.bounds_background.0, obs.bounds_background.1]},
        "reserve": cfg.reserve_bytes as u64, "horizon_s": cfg.horizon_s,
        "weights": {"critical": optimizer::W_CRITICAL, "normal": optimizer::W_NORMAL, "background": optimizer::W_BACKGROUND,
                    "reserve": optimizer::W_RESERVE, "change": optimizer::W_CHANGE, "budget_fraction": optimizer::W_BUDGET},
        "models": ms.iter().map(Model::to_json).collect::<Vec<_>>(),
        "rules": "caps only for normal/background processes without a leak or pressure cap from memgov; tiers within bounds; critical processes are never capped",
    })
}

/// Checks a plan against what a planner may change. Returns the reason it is invalid.
pub fn validate(obs: &Observation, ms: &[Model], plan: &Plan) -> Result<(), String> {
    let inside = |t: u32, b: (u32, u32)| t >= b.0 && t <= b.1;
    if !inside(plan.tier_normal, obs.bounds_normal) || !inside(plan.tier_background, obs.bounds_background) {
        return Err(format!("tiers {}/{} outside their bounds", plan.tier_normal, plan.tier_background));
    }
    for (pid, cap) in &plan.caps {
        let m = ms.iter().find(|m| m.pid == *pid).ok_or_else(|| format!("pid {pid} is not a managed process"))?;
        if !m.cappable() {
            return Err(format!("{} ({}) may not be capped by a planner", m.name, m.class.name()));
        }
        if *cap > 0 && (*cap as f64) < 4.0 * MIB {
            return Err(format!("cap {cap} for {} is below 4 MiB", m.name));
        }
    }
    Ok(())
}

/// `memgov-studio advisor-mock`: answers each observation with the grid-search plan, until told to
/// hang ({"type":"fault","kind":"hang"}), after which it reads but never answers.
pub fn run_mock() {
    let stdin = std::io::stdin();
    let mut out = std::io::stdout();
    let mut hang = false;
    for line in stdin.lock().lines().map_while(Result::ok) {
        let Ok(v) = serde_json::from_str::<Value>(&line) else { continue };
        match v.get("type").and_then(Value::as_str) {
            Some("fault") => hang = v.get("kind").and_then(Value::as_str) == Some("hang"),
            Some("observation") if !hang => {
                let b = |k: &str, d: (u32, u32)| {
                    v["bounds"][k].as_array().and_then(|a| Some((a.first()?.as_u64()? as u32, a.get(1)?.as_u64()? as u32))).unwrap_or(d)
                };
                let obs = Observation {
                    t_ns: v["t_ns"].as_u64().unwrap_or(0),
                    total: v["total"].as_u64().unwrap_or(0),
                    free: v["free"].as_u64().unwrap_or(0),
                    tier_normal: v["tiers"]["normal"].as_u64().unwrap_or(900) as u32,
                    tier_background: v["tiers"]["background"].as_u64().unwrap_or(750) as u32,
                    bounds_normal: b("normal", (850, 950)),
                    bounds_background: b("background", (600, 850)),
                    dry_run: false,
                    crit_exit_pct: None,
                    procs: vec![],
                };
                let ms: Vec<Model> = v["models"].as_array().into_iter().flatten().filter_map(Model::from_json).collect();
                let cfg = Settings { horizon_s: v["horizon_s"].as_u64().unwrap_or(30) as u32, reserve_bytes: v["reserve"].as_f64().unwrap_or(128.0 * MIB) };
                let o = optimizer::optimize_models(&obs, ms, &cfg);
                let growing: Vec<String> = o.models.iter().filter(|m| m.class != Class::Critical && m.slope > MIB).map(|m| format!("{} +{:.0} MiB/s", m.name, m.slope / MIB)).collect();
                let explanation = format!(
                    "mock advisor: {} growing; best of {} tier/freeze combinations keeps {} MiB free (now {} MiB predicted)",
                    if growing.is_empty() { "nothing".to_string() } else { growing.join(", ") },
                    o.candidates,
                    (o.best_result.min_free / MIB).round(),
                    (o.current_result.min_free / MIB).round()
                );
                let _ = writeln!(out, "{}", json!({"type": "plan", "plan": o.best.to_json(), "explanation": explanation}));
                let _ = out.flush();
            }
            _ => {}
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::optimizer::tests::{flat, obs, proc_};

    #[test]
    fn adapter_errors_are_safe_and_malformed_plans_cannot_be_truncated() {
        assert_eq!(parse_answer(&json!({"type":"error","reason":"api_timeout"})).unwrap_err(), "api_timeout");
        assert_eq!(parse_answer(&json!({"type":"error","reason":"secret value"})).unwrap_err(), "advisor_failed");
        assert!(parse_answer(&json!({"type":"plan","plan":{"tier_normal":4294968196u64,"tier_background":750,"caps":[]}})).is_err());
        assert!(parse_answer(&json!({"type":"plan","plan":{"tier_normal":900,"tier_background":750,"caps":[{"pid":7,"cap":"bad"}]}})).is_err());
    }

    #[test]
    fn validation_refuses_what_planners_may_not_touch() {
        let o = obs(600.0, 900, 750, vec![proc_(1, "cluster", Class::Critical, flat(6.0)), proc_(2, "browser", Class::Background, flat(50.0))]);
        let ms = optimizer::models(&o);
        assert!(validate(&o, &ms, &Plan { tier_normal: 900, tier_background: 700, caps: vec![(2, (60.0 * MIB) as u64)] }).is_ok());
        assert!(validate(&o, &ms, &Plan { tier_normal: 990, tier_background: 700, caps: vec![] }).unwrap_err().contains("bounds"));
        assert!(validate(&o, &ms, &Plan { tier_normal: 900, tier_background: 700, caps: vec![(1, (60.0 * MIB) as u64)] }).unwrap_err().contains("may not be capped"));
        assert!(validate(&o, &ms, &Plan { tier_normal: 900, tier_background: 700, caps: vec![(99, 1)] }).unwrap_err().contains("not a managed"));
    }

    #[test]
    fn observation_message_carries_models_and_weights() {
        let o = obs(600.0, 900, 750, vec![proc_(2, "browser", Class::Background, flat(50.0))]);
        let ms = optimizer::models(&o);
        let m = observation_message(&o, &ms, &Settings::default());
        assert_eq!(m["models"][0]["name"], "browser");
        assert_eq!(m["weights"]["reserve"], optimizer::W_RESERVE);
        assert_eq!(m["bounds"]["background"][1], 850);
    }
}
