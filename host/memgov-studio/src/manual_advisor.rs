//! External advisors receive one observation per explicit user request. Solver
//! planning and lease renewal continue while the separate worker waits for it.
use crate::{advisor, optimizer, Advisor, Outcome, Plan, Shared};
use serde_json::{json, Value};
use std::collections::BTreeMap;
use std::sync::{Arc, atomic::Ordering};
use std::thread;
use std::time::{Duration, Instant};

struct Answer {
    generation: u64,
    result: Result<(Plan, String), String>,
    identity: Value,
    started: Instant,
    elapsed_ms: f64,
}

struct Sent {
    request_id: u64,
    identity: Value,
    plan: Plan,
    at: Instant,
    acknowledged: bool,
    matched: bool,
    sample_ns: u64,
}

#[derive(Clone)]
struct Health {
    requests: u64, failures: u64, p99_us: u64, rps_milli: u64, count: u64, at: Instant,
}

struct Trial {
    identity: Value,
    reserve: u64,
    health: BTreeMap<i64, Health>,
    bad_windows: BTreeMap<i64, u32>,
}

#[derive(Default)]
pub struct ManualAdvisor {
    pending: bool,
    busy: bool,
    generation: u64,
    requests: u64,
    status: String,
    detail: String,
    answer: Option<Answer>,
    validated: Option<(u64, Value)>,
    sent: Option<Sent>,
    health: BTreeMap<i64, Health>,
    sample: Option<Value>,
    trial: Option<Trial>,
    rollback_reason: Option<String>,
}

impl ManualAdvisor {
    pub fn to_json(&self, configured: bool) -> Value {
        json!({"configured":configured, "pending":self.pending, "busy":self.busy,
            "requests":self.requests, "status":if self.status.is_empty() {"paused"} else {&self.status},
            "detail":self.detail, "automatic_requests":false, "health_reporting_apps":self.health.len(), "guarding_applied_plan":self.trial.is_some()})
    }
    fn status(&mut self, state: &str, detail: &str) {
        self.status = state.into();
        self.detail = detail.into();
    }
    fn expire_readback(&mut self) {
        if self.sent.as_ref().map(|s| s.at.elapsed() > Duration::from_secs(2)).unwrap_or(false) {
            self.sent = None;
            self.rollback_reason = Some("application_not_confirmed".into());
            self.status("unconfirmed", "Target readback deadline exceeded; no AI savings claimed");
        }
    }
    fn healthy(&self, sample: &Value) -> bool {
        let Some(procs) = sample["procs"].as_array() else { return false };
        let ids: Vec<i64> = procs.iter().filter(|p| p["protected"] == 0 && p["class"] != "unmanaged")
            .filter_map(|p| p["pid"].as_i64()).collect();
        !ids.is_empty() && ids.iter().all(|pid| self.health.get(pid).map(|h|
            h.at.elapsed() < Duration::from_secs(2) && h.count >= 5 && h.failures == 0 && h.rps_milli > 0).unwrap_or(false))
    }
}

fn fresh(shared: &Shared) -> bool {
    shared.latest_sample_at.lock().unwrap().map(|t| t.elapsed() < Duration::from_secs(2)).unwrap_or(false)
}

fn latest(shared: &Shared) -> Option<Value> { shared.store.lock().unwrap().samples.back().cloned() }

fn identity(sample: &Value, ownership: bool) -> Result<Value, String> {
    let governor = sample["governor_start_ns"].as_u64().filter(|v| *v > 0).ok_or("missing_governor_identity")?;
    let mut processes = Vec::new();
    for p in sample["procs"].as_array().ok_or("missing_processes")? {
        if p["class"] == "unmanaged" { continue; }
        let pid = p["pid"].as_i64().filter(|v| *v > 0).ok_or("missing_process_identity")?;
        let start = p["start_ns"].as_u64().filter(|v| *v > 0).ok_or("missing_process_identity")?;
        let mut item = json!({"pid":pid,"start_ns":start,"name":p["name"],"class":p["class"],"protected":p["protected"]});
        if ownership { item["cap"] = p["cap"].clone(); item["cap_reason"] = p["cap_reason"].clone(); }
        processes.push(item);
    }
    if processes.is_empty() { return Err("no_managed_applications".into()); }
    processes.sort_by_key(|p| p["pid"].as_i64().unwrap());
    Ok(json!({"governor":governor,"processes":processes}))
}

pub fn request(shared: &Arc<Shared>) -> Result<(), String> {
    let _action = shared.planning_action.lock().unwrap();
    if shared.args.cmd != "live" { return Err("AI requests require a live session".into()); }
    if shared.scenario_running.load(Ordering::Relaxed) { return Err("Finish the scenario before asking AI for the manually started apps".into()); }
    if !shared.optimizer_on.load(Ordering::Relaxed) { return Err("Turn Planning on before asking AI".into()); }
    if shared.args.advisor_command.is_none() { return Err("No external AI command configured".into()); }
    if !fresh(shared) { return Err("Wait for fresh QNX telemetry".into()); }
    let sample = latest(shared).ok_or("No sample")?;
    identity(&sample, true)?;
    let mut m = shared.manual_advisor.lock().unwrap();
    if sample["level"] == "critical" || !m.healthy(&sample) { return Err("Wait for five fresh, successful health reports from every managed app".into()); }
    m.expire_readback();
    if m.trial.is_some() { return Err("Cancel the active AI trial before asking again; its policy will be released".into()); }
    if m.pending || m.busy || m.answer.is_some() || m.validated.is_some() || m.sent.is_some() { return Err("An AI request is already pending".into()); }
    m.pending = true;
    m.generation += 1;
    m.status("queued", "One request; no automatic retry");
    drop(m);
    // The external worker never occupies the fallback ladder, whose automatic
    // recovery probes remain limited to the free solver.
    let mut c = shared.ctl.lock().unwrap();
    c.advisor = None;
    c.ladder = crate::control::Ladder::new(crate::control::Level::Solver, shared.args.retry_s);
    Ok(())
}

pub fn cancel(shared: &Shared) {
    let mut m = shared.manual_advisor.lock().unwrap();
    m.generation += 1;
    m.pending = false;
    m.answer = None;
    m.validated = None;
    m.sent = None;
    m.trial = None;
    m.rollback_reason = None;
    m.status("paused", "Late answers are discarded; no automatic requests");
}

/// Caller holds planning_action, ordering this release after any in-flight apply.
pub fn withdraw(shared: &Shared) {
    let applied = {
        let m = shared.manual_advisor.lock().unwrap();
        m.trial.is_some() || m.sent.is_some()
    };
    cancel(shared);
    if applied { let _ = shared.send_line("lease 0 holder=ai-live mode=solver", true); }
}

fn improves(candidate: f64, solver: f64) -> bool {
    candidate.is_finite() && solver.is_finite() && solver - candidate >= (solver.abs() * 0.05).max(10.0)
}

fn service_preserved(candidate: &optimizer::SimResult, baseline: &optimizer::SimResult) -> bool {
    candidate.min_free + 1.0 >= baseline.min_free
        && candidate.deficit_mib_s.iter().zip(baseline.deficit_mib_s.iter()).all(|(a,b)| *a <= *b + 1e-6)
        && candidate.budget_mib_s.iter().zip(baseline.budget_mib_s.iter()).all(|(a,b)| *a <= *b + 1e-6)
}

pub fn cycle(shared: &Arc<Shared>, obs: &optimizer::Observation, sample: &Value, baseline: &mut Outcome) {
    if shared.args.advisor_command.is_none() { return; }
    let Some(current_sample) = latest(shared) else { return };
    if !shared.optimizer_on.load(Ordering::Relaxed) { return; }
    shared.manual_advisor.lock().unwrap().expire_readback();
    let answer = shared.manual_advisor.lock().unwrap().answer.take();
    if let Some(answer) = answer {
        let accepted = (|| -> Result<Outcome, String> {
            if !fresh(shared) || answer.started.elapsed() > Duration::from_millis(shared.args.advisor_deadline_ms)
                || current_sample["t_ns"].as_u64().unwrap_or(0).saturating_sub(obs.t_ns) >= 2_000_000_000 {
                return Err("stale_observation".into());
            }
            if identity(sample, true)? != answer.identity || identity(&current_sample, true)? != answer.identity {
                return Err("process_identity_or_ownership_changed".into());
            }
            let (plan, explanation) = answer.result?;
            let settings = crate::settings(&shared.args, obs);
            let models = optimizer::models(obs);
            advisor::validate(obs, &models, &plan)?;
            // The target's atomic preflight also checks current usage and identity.
            command(&current_sample, &plan, settings.reserve_bytes as u64, 1)?;
            let current = Plan::keep(obs.tier_normal, obs.tier_background);
            let predicted = optimizer::simulate(obs, &models, &plan, &settings, &current);
            if !improves(predicted.cost, baseline.best_result.cost) { return Err("no_meaningful_improvement".into()); }
            if !service_preserved(&predicted, &baseline.best_result) { return Err("worse_predicted_service_or_reserve".into()); }
            if predicted.min_free < settings.reserve_bytes { return Err("predicted_reserve_violation".into()); }
            Ok(Outcome { current, best:plan, current_result:baseline.current_result.clone(), best_result:predicted,
                models, candidates:1, planner:"advisor-external".into(),
                stats:json!({"explanation":explanation,"advisor_ms":answer.elapsed_ms,"advisor_kind":"external",
                    "solver_check":{"solver_cost":baseline.best_result.cost,"overruled":false},"milp":baseline.stats}) })
        })();
        match accepted {
            Ok(out) => {
                let mut m = shared.manual_advisor.lock().unwrap();
                if m.generation == answer.generation && shared.optimizer_on.load(Ordering::Relaxed) {
                    *baseline = out;
                    m.validated = Some((answer.generation, answer.identity));
                    m.status("validated", "Forecast improves on the current solver; awaiting target checks");
                }
            }
            Err(reason) => {
                let mut m = shared.manual_advisor.lock().unwrap();
                if m.generation == answer.generation {
                    m.status("rejected", &reason);
                    drop(m);
                    shared.host_record(json!({"type":"manual_advisor","t_ns":obs.t_ns,"event":"rejected","reason":reason}));
                }
            }
        }
    }
    let mut m = shared.manual_advisor.lock().unwrap();
    if !m.pending || !shared.optimizer_on.load(Ordering::Relaxed) || !fresh(shared) || baseline.planner == "advisor-external" { return; }
    if current_sample["level"] == "critical" || !m.healthy(&current_sample) {
        m.pending=false; m.status("rejected", "health_missing_or_unhealthy"); return;
    }
    let id = match identity(sample, true) { Ok(v) => v, Err(e) => { m.pending=false; m.status("rejected", &e); return; } };
    let generation = m.generation;
    m.pending = false;
    m.busy = true;
    m.requests += 1;
    m.status("requesting", "Solver remains active while one AI request runs");
    drop(m);
    let settings = crate::settings(&shared.args, obs);
    let mut message = advisor::observation_message(obs, &optimizer::models(obs), &settings);
    message["solver_plan"] = baseline.best.to_json();
    message["solver_cost"] = json!(baseline.best_result.cost);
    let shared = shared.clone();
    thread::spawn(move || {
        let started = Instant::now();
        let mut advisor = Advisor::from_command(shared.args.advisor_command.clone().unwrap());
        let result = advisor.ask(&message, Duration::from_millis(shared.args.advisor_deadline_ms));
        let elapsed_ms = started.elapsed().as_secs_f64() * 1000.0;
        let mut m = shared.manual_advisor.lock().unwrap();
        m.busy = false;
        if m.generation == generation && shared.optimizer_on.load(Ordering::Relaxed) && !shared.stop.load(Ordering::Relaxed) {
            m.answer = Some(Answer { generation, result, identity:id, started, elapsed_ms });
            m.status("received", "Rechecking against fresh QNX state and solver");
        }
    });
}

fn command(sample: &Value, plan: &Plan, reserve: u64, request_id: u64) -> Result<String, String> {
    if sample["dry_run"] != false || plan.caps.len() > 4 { return Err("invalid_live_plan".into()); }
    identity(sample, false)?;
    let mut line = format!("live-plan {} {} {} {} {} {} {} {}", request_id,
        sample["t_ns"].as_u64().ok_or("missing_sample_time")?, sample["governor_start_ns"].as_u64().unwrap(),
        reserve, sample["tiers"]["normal"].as_u64().ok_or("missing_tiers")?,
        sample["tiers"]["background"].as_u64().ok_or("missing_tiers")?, plan.tier_normal, plan.tier_background);
    for (pid, cap) in &plan.caps {
        let p = sample["procs"].as_array().unwrap().iter().find(|p| p["pid"].as_i64() == Some(*pid)).ok_or("process_gone")?;
        let class = match p["class"].as_str() { Some("normal") => 1, Some("background") => 2, _ => return Err("protected_process".into()) };
        if p["protected"].as_i64().unwrap_or(1) != 0 || (p["cap"].as_u64().unwrap_or(0)>0 && p["cap_reason"] != "remote") {
            return Err("rule_owned_or_protected_process".into());
        }
        if *cap>0 && *cap < p["private"].as_u64().ok_or("missing_private_memory")? { return Err("cap_below_current_usage".into()); }
        line += &format!(" {}:{}:{}:{}:{}",pid,p["start_ns"].as_u64().unwrap(),p["cap"].as_u64().unwrap_or(0),cap,class);
    }
    Ok(line)
}

pub fn apply(shared: &Shared, obs: &optimizer::Observation, out: &Outcome, dry: bool) -> String {
    if dry { let mut m=shared.manual_advisor.lock().unwrap(); m.validated=None; m.status("preview", "Validated proposal only; dry-run sends nothing"); return "dry-run: not sent".into(); }
    let Some(sample) = latest(shared) else { return "not sent: no sample".into() };
    let mut m = shared.manual_advisor.lock().unwrap();
    let Some((generation, validated_identity)) = m.validated.take() else { return "not sent: request cancelled".into() };
    if generation != m.generation || !shared.optimizer_on.load(Ordering::Relaxed) || !fresh(shared)
        || sample["t_ns"].as_u64().unwrap_or(0).saturating_sub(obs.t_ns) >= 2_000_000_000
        || identity(&sample,true).ok().as_ref() != Some(&validated_identity) {
        m.status("rejected", "Planning paused, stale sample, or process ownership changed");
        return "not sent: current-state validation failed".into();
    }
    let reserve = crate::settings(&shared.args, obs).reserve_bytes as u64;
    if !m.healthy(&sample) || sample["level"] == "critical" || sample["free"].as_u64().unwrap_or(0) < reserve {
        m.status("rejected", "health_missing_or_memory_below_safety_floor");
        return "not sent: health or memory guard failed".into();
    }
    let request_id = 1_000_000 + m.requests;
    let line = match command(&sample, &out.best, crate::settings(&shared.args, obs).reserve_bytes as u64, request_id) {
        Ok(v) => v, Err(e) => { m.status("rejected", &e); return format!("not sent: {e}"); }
    };
    m.trial = Some(Trial { identity:identity(&sample,false).unwrap(), reserve, health:m.health.clone(), bad_windows:BTreeMap::new() });
    m.sent = Some(Sent { request_id, identity:identity(&sample,false).unwrap(), plan:out.best.clone(), at:Instant::now(), acknowledged:false, matched:false, sample_ns:sample["t_ns"].as_u64().unwrap() });
    m.status("sent", "Awaiting target reply and matching enforcement sample");
    drop(m);
    match shared.send_command(&line) {
        Ok(()) => "sent; target confirmation pending".into(),
        Err(e) => { let mut m=shared.manual_advisor.lock().unwrap(); m.sent=None; m.trial=None; m.status("failed", &e); format!("not sent: {e}") }
    }
}

pub fn observe(shared: &Shared, record: &Value) {
    let mut m = shared.manual_advisor.lock().unwrap();
    if record["type"] == "sample" {
        let previous = m.sample.clone();
        m.health.retain(|pid, _| {
            let at = |s: &Value| s["procs"].as_array().and_then(|ps| ps.iter().find(|p| p["pid"].as_i64() == Some(*pid)))
                .map(|p| json!([s["governor_start_ns"],p["start_ns"],p["name"],p["class"]]));
            previous.as_ref().and_then(at).is_some() && previous.as_ref().and_then(at) == at(record)
        });
        m.sample = Some(record.clone());
    }
    if record["type"] == "event" && record["kind"] == "report" && record["items"]["health"] == 1 {
        let h = &record["items"];
        if let (Some(pid),Some(requests),Some(failures),Some(p99_us),Some(rps_milli)) =
            (record["pid"].as_i64(), h["requests"].as_u64(), h["failures"].as_u64(), h["p99_us"].as_u64(), h["rps_milli"].as_u64()) {
            let known = m.sample.as_ref().and_then(|s| s["procs"].as_array()).map(|ps| ps.iter().any(|p| p["pid"].as_i64() == Some(pid))).unwrap_or(false);
            let old = m.health.get(&pid);
            if known && old.map(|h| requests > h.requests).unwrap_or(true) {
                let count = old.map(|h| h.count + 1).unwrap_or(1);
                m.health.insert(pid, Health { requests, failures, p99_us, rps_milli, count, at:Instant::now() });
                if let Some(trial) = m.trial.as_mut() {
                    if let Some(baseline) = trial.health.get(&pid) {
                        let bad = p99_us as f64 > (baseline.p99_us as f64 * 1.25).max(baseline.p99_us as f64 + 500.0)
                            || (rps_milli as f64) < baseline.rps_milli as f64 * 0.8;
                        let windows = trial.bad_windows.entry(pid).or_insert(0);
                        *windows = if bad { *windows + 1 } else { 0 };
                        if failures > baseline.failures { m.rollback_reason = Some("request_failures".into()); }
                        else if *windows >= 3 { m.rollback_reason = Some("latency_or_throughput_regression".into()); }
                    }
                }
            }
        }
    }
    if record["type"] == "decision" && record["rejected"] != true && record["error"].as_str().map(|e| !e.is_empty()).unwrap_or(false) && m.trial.is_some() {
        m.rollback_reason = Some("target_enforcement_failed".into());
    }
    let Some(sent) = m.sent.as_mut() else { return };
    if sent.at.elapsed() > Duration::from_secs(2) {
        m.sent=None; m.rollback_reason=Some("application_not_confirmed".into()); m.status("unconfirmed", "Target readback deadline exceeded; no AI savings claimed"); return;
    }
    if record["type"] == "reply" && record["request_id"].as_u64() == Some(sent.request_id) {
        if record["result"] != 0 || record["applied"] != true {
            m.sent=None; m.trial=None; m.status("rejected", "Target rejected stale or inadmissible plan"); return;
        }
        sent.acknowledged = true;
    }
    if record["type"] == "sample" {
        sent.matched = identity(record,false).ok().as_ref() == Some(&sent.identity)
            && record["t_ns"].as_u64().unwrap_or(0) > sent.sample_ns
            && record["control"]["lease"] == true && record["control"]["holder"] == "ai-live"
            && record["tiers"]["normal"].as_u64() == Some(sent.plan.tier_normal as u64)
            && record["tiers"]["background"].as_u64() == Some(sent.plan.tier_background as u64)
            && sent.plan.caps.iter().all(|(pid,cap)| record["procs"].as_array().unwrap().iter().any(|p| p["pid"].as_i64()==Some(*pid) && p["cap"].as_u64()==Some(*cap)));
    }
    if sent.acknowledged && sent.matched { m.sent=None; m.status("confirmed", "Target policy readback confirmed; memory benefit is not yet measured"); }
}

/// Called by the independent heartbeat even while the solver or API is busy.
pub fn monitor(shared: &Shared) {
    let (reason, generation) = {
        let mut m = shared.manual_advisor.lock().unwrap();
        m.expire_readback();
        let mut reason = m.rollback_reason.take();
        if let Some(trial) = m.trial.as_ref() {
            if !fresh(shared) { reason = Some("telemetry_stale".into()); }
            else if let Some(sample) = m.sample.as_ref() {
                if !m.healthy(sample) { reason = Some("health_stale_or_failed".into()); }
                else if sample["level"] == "critical" || sample["free"].as_u64().unwrap_or(0) < trial.reserve { reason = Some("memory_below_safety_floor".into()); }
                else if identity(sample,false).ok().as_ref() != Some(&trial.identity) { reason = Some("process_identity_changed".into()); }
            }
        }
        (reason, m.generation)
    };
    if let Some(reason) = reason {
        let _action = shared.planning_action.lock().unwrap();
        if shared.manual_advisor.lock().unwrap().generation != generation { return; }
        shared.optimizer_on.store(false, Ordering::Relaxed);
        cancel(shared);
        shared.manual_advisor.lock().unwrap().status("rollback_requested", &format!("{reason}; lease release requested, target recovery not yet confirmed"));
        let _ = shared.send_line("lease 0 holder=ai-live mode=solver", true);
        shared.host_record(json!({"type":"manual_advisor","t_ns":shared.t_ns(),"event":"rollback_requested","reason":reason}));
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    fn sample() -> Value { json!({"type":"sample","governor_start_ns":5,"t_ns":100,"dry_run":false,"level":"ok","free":536870912u64,"total":1073741824u64,
        "control":{"lease":true,"holder":"ai-live"},"tiers":{"normal":900,"background":750},
        "procs":[{"pid":7,"start_ns":10,"name":"cache","class":"normal","protected":0,"cap":0,"cap_reason":"none","private":4194304}]}) }
    fn shared() -> Arc<Shared> {
        let a = crate::parse_args_from(vec!["studio".into(),"live".into(),"--advisor-command".into(),r#"["unused-external-command"]"#.into()]);
        let s = crate::new_shared(crate::store::Status::default(),Arc::new(a),json!({}));
        s.ingest(&sample().to_string());
        s
    }
    fn healthy(s: &Shared) {
        for requests in 1..=5 {
            s.ingest(&json!({"type":"event","kind":"report","pid":7,"items":{"health":1,"requests":requests,"failures":0,"p99_us":100,"rps_milli":10000}}).to_string());
        }
    }
    fn pending(s: &Shared) {
        s.manual_advisor.lock().unwrap().sent=Some(Sent { request_id:9,identity:identity(&sample(),false).unwrap(),plan:Plan::keep(900,750),
            at:Instant::now(),acknowledged:false,matched:false,sample_ns:100 });
    }
    #[test] fn explicit_request_is_gated_and_never_automatically_queued() {
        let s=shared(); assert!(!s.manual_advisor.lock().unwrap().pending);
        assert!(request(&s).is_err()); healthy(&s);
        s.optimizer_on.store(false,Ordering::Relaxed);
        assert!(request(&s).unwrap_err().contains("Planning"));
        s.optimizer_on.store(true,Ordering::Relaxed);
        assert!(request(&s).is_ok()); assert!(request(&s).is_err());
        let generation=s.manual_advisor.lock().unwrap().generation;
        cancel(&s);
        let m=s.manual_advisor.lock().unwrap();
        assert!(!m.pending); assert_eq!(m.requests,0); assert!(m.generation>generation);
    }
    #[test] fn legacy_scenarios_cannot_trigger_a_paid_request() {
        let s=shared(); healthy(&s);
        s.scenario_running.store(true,Ordering::Relaxed);
        assert!(request(&s).unwrap_err().contains("scenario"));
        assert!(!s.manual_advisor.lock().unwrap().pending);
        assert_eq!(s.manual_advisor.lock().unwrap().requests,0);
    }
    #[test] fn pid_reuse_and_stale_health_block_a_new_request() {
        let s=shared(); healthy(&s);
        s.manual_advisor.lock().unwrap().health.get_mut(&7).unwrap().at=Instant::now()-Duration::from_secs(3);
        assert!(request(&s).is_err());
        let mut next=sample(); next["procs"][0]["start_ns"]=json!(11); s.ingest(&next.to_string());
        assert!(s.manual_advisor.lock().unwrap().health.is_empty()); assert!(request(&s).is_err());
    }
    #[test] fn confirmation_requires_new_matching_sample_and_reply_in_either_order() {
        for sample_first in [false,true] {
            let s=shared(); pending(&s);
            let ack=json!({"type":"reply","cmd":"live-plan","request_id":9,"result":0,"applied":true});
            let mut next=sample(); next["t_ns"]=json!(101);
            let (first,second)=if sample_first {(&next,&ack)} else {(&ack,&next)};
            observe(&s,first); assert_ne!(s.manual_advisor.lock().unwrap().status,"confirmed");
            observe(&s,second); assert_eq!(s.manual_advisor.lock().unwrap().status,"confirmed");
        }
        let s=shared(); pending(&s);
        observe(&s,&json!({"type":"reply","request_id":9,"result":0,"applied":true}));
        let mut reused=sample(); reused["t_ns"]=json!(101); reused["procs"][0]["start_ns"]=json!(11);
        observe(&s,&reused); assert_ne!(s.manual_advisor.lock().unwrap().status,"confirmed");
        observe(&s,&sample()); assert_ne!(s.manual_advisor.lock().unwrap().status,"confirmed");
    }
    #[test] fn unhealthy_trial_releases_lease_and_stops_planning() {
        let s=shared(); healthy(&s);
        let (tx,rx)=std::sync::mpsc::channel(); *s.cmd.lock().unwrap()=Some(tx);
        {
            let mut m=s.manual_advisor.lock().unwrap();
            m.trial=Some(Trial { identity:identity(&sample(),false).unwrap(),reserve:128*1024*1024,health:m.health.clone(),bad_windows:BTreeMap::new() });
            m.health.get_mut(&7).unwrap().failures=1;
        }
        monitor(&s);
        assert!(!s.optimizer_on.load(Ordering::Relaxed));
        assert_eq!(rx.try_recv().unwrap(),"lease 0 holder=ai-live mode=solver");
        assert_eq!(s.manual_advisor.lock().unwrap().status,"rollback_requested");
    }
    #[test] fn replacing_a_trial_requires_explicit_policy_withdrawal() {
        let s=shared(); healthy(&s);
        let (tx,rx)=std::sync::mpsc::channel(); *s.cmd.lock().unwrap()=Some(tx);
        {
            let mut m=s.manual_advisor.lock().unwrap();
            m.trial=Some(Trial { identity:identity(&sample(),false).unwrap(),reserve:128*1024*1024,health:m.health.clone(),bad_windows:BTreeMap::new() });
        }
        assert!(request(&s).unwrap_err().contains("Cancel"));
        { let _action=s.planning_action.lock().unwrap(); withdraw(&s); }
        assert_eq!(rx.try_recv().unwrap(),"lease 0 holder=ai-live mode=solver");
        assert!(s.manual_advisor.lock().unwrap().trial.is_none());
        assert!(request(&s).is_ok());
    }
    #[test] fn cheaper_forecast_cannot_trade_away_class_service() {
        let baseline=optimizer::SimResult {cost:100.0,min_free:1000.0,deficit_mib_s:[0.0;3],budget_mib_s:[0.0;3]};
        let mut candidate=baseline.clone(); candidate.cost=50.0;
        assert!(service_preserved(&candidate,&baseline));
        candidate.budget_mib_s[2]=1.0; assert!(!service_preserved(&candidate,&baseline));
        candidate.budget_mib_s[2]=0.0; candidate.min_free=900.0; assert!(!service_preserved(&candidate,&baseline));
    }
    #[test] fn ties_and_tiny_forecast_changes_are_rejected() { assert!(!improves(0.0,0.0)); assert!(!improves(95.0,100.0)); assert!(improves(80.0,100.0)); }
    #[test] fn identity_includes_start_time_and_ownership() {
        let before=sample(); let mut after=before.clone(); after["procs"][0]["start_ns"]=json!(11);
        assert_ne!(identity(&before,true).unwrap(),identity(&after,true).unwrap());
        after=before.clone(); after["procs"][0]["cap_reason"]=json!("pressure");
        assert_ne!(identity(&before,true).unwrap(),identity(&after,true).unwrap());
    }
    #[test] fn atomic_plan_keeps_identity_and_rejects_rule_caps_or_underflow() {
        let mut s=sample(); let mut p=Plan::keep(900,750); p.caps.push((7,4194304));
        assert!(command(&s,&p,134217728,1).unwrap().ends_with("7:10:0:4194304:1"));
        p.caps[0].1=1; assert!(command(&s,&p,1,1).is_err());
        p.caps[0].1=4194304; s["procs"][0]["cap"]=json!(5000000); s["procs"][0]["cap_reason"]=json!("pressure");
        assert!(command(&s,&p,1,1).is_err());
    }
}
