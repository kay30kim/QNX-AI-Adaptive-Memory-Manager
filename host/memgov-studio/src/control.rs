//! The fallback ladder: who is in control of memgov's policies right now.
//!
//!   1. AI advisor    an external program (an AI model, later) proposes plans; the solver checks them
//!   2. Solver        the MILP solver (solver.rs) plans alone
//!   3. memgov rules  no host control: the studio releases its lease, memgov undoes the controller's
//!                    tiers and caps and its own rules decide (also what happens when the studio
//!                    hangs or the link drops: the lease simply expires)
//!   4. plain QNX     memgov itself died or hung: memgov-guard clears every limit it left behind and
//!                    restarts it (target side; the studio only reports it)
//!
//! A failure at one level (no answer before the deadline, an error, a panic, an invalid plan) moves
//! control one level down at once. After `retry_s` the level above is probed once; if it answers,
//! control moves back up, otherwise the next probe waits twice as long (at most 8 x retry_s).

use serde_json::{json, Value};
use std::sync::atomic::{AtomicUsize, Ordering};
use std::sync::mpsc;
use std::thread;
use std::time::Duration;

#[derive(Clone, Copy, Debug, PartialEq, Eq, PartialOrd, Ord)]
pub enum Level {
    Advisor = 0,
    Solver = 1,
    Rules = 2,
    Plain = 3,
}

impl Level {
    pub fn name(self) -> &'static str {
        match self {
            Level::Advisor => "advisor",
            Level::Solver => "solver",
            Level::Rules => "rules",
            Level::Plain => "plain",
        }
    }

    pub fn label(self) -> &'static str {
        match self {
            Level::Advisor => "AI advisor",
            Level::Solver => "Solver (MILP)",
            Level::Rules => "memgov rules",
            Level::Plain => "plain QNX",
        }
    }

    fn below(self) -> Level {
        match self {
            Level::Advisor => Level::Solver,
            _ => Level::Rules,
        }
    }

    fn above(self) -> Level {
        match self {
            Level::Rules | Level::Plain => Level::Solver,
            _ => Level::Advisor,
        }
    }
}

#[derive(Clone, Debug)]
pub struct Ladder {
    /// the highest level configured (Advisor only with --advisor)
    pub top: Level,
    pub active: Level,
    pub retry_s: f64,
    wait_s: f64,
    retry_at: Option<f64>,
    pub last_reason: String,
}

impl Ladder {
    pub fn new(top: Level, retry_s: f64) -> Ladder {
        Ladder { top, active: top, retry_s, wait_s: retry_s, retry_at: None, last_reason: String::new() }
    }

    /// The active level failed: move one level down (never below memgov rules; plain QNX is a
    /// target-side state). Returns (from, to).
    pub fn fail(&mut self, now_s: f64, reason: &str) -> (Level, Level) {
        let from = self.active;
        self.active = from.below();
        self.last_reason = reason.to_string();
        self.wait_s = self.retry_s;
        self.retry_at = Some(now_s + self.wait_s);
        (from, self.active)
    }

    /// The level to probe now, if a retry is due.
    pub fn probe_due(&self, now_s: f64) -> Option<Level> {
        match self.retry_at {
            Some(at) if now_s >= at && self.active > self.top => Some(self.active.above().max(self.top)),
            _ => None,
        }
    }

    /// A probe of `to` succeeded: control moves up. Further retries continue towards the top.
    pub fn recover(&mut self, now_s: f64, to: Level) -> (Level, Level) {
        let from = self.active;
        self.active = to;
        self.wait_s = self.retry_s;
        self.retry_at = if to > self.top { Some(now_s + self.retry_s) } else { None };
        (from, to)
    }

    /// A probe failed: wait twice as long before the next one.
    pub fn probe_failed(&mut self, now_s: f64, reason: &str) {
        self.wait_s = (self.wait_s * 2.0).min(8.0 * self.retry_s);
        self.retry_at = Some(now_s + self.wait_s);
        self.last_reason = reason.to_string();
    }

    pub fn next_probe_in(&self, now_s: f64) -> Option<f64> {
        self.retry_at.map(|at| (at - now_s).max(0.0))
    }

    /// Whether the studio should hold memgov's control lease.
    pub fn holds_lease(&self) -> bool {
        self.active <= Level::Solver
    }

    pub fn to_json(&self, now_s: f64) -> Value {
        json!({"active": self.active.name(), "label": self.active.label(), "top": self.top.name(),
               "next_probe_s": self.next_probe_in(now_s).map(|s| (s * 10.0).round() / 10.0), "last_reason": self.last_reason})
    }
}

/// How many planner threads may run at once, counting the ones that missed their deadline and
/// were left to finish alone. A planner that keeps hanging cannot pile up threads: once the limit is
/// reached the call fails at once (and the ladder moves down) until one of them ends.
pub struct Limiter {
    in_flight: AtomicUsize,
    max: usize,
}

impl Limiter {
    pub const fn new(max: usize) -> Limiter {
        Limiter { in_flight: AtomicUsize::new(0), max }
    }

    #[cfg(test)]
    pub fn in_flight(&self) -> usize {
        self.in_flight.load(Ordering::SeqCst)
    }
}

pub static PLANNERS: Limiter = Limiter::new(2);

struct Slot(&'static Limiter);

impl Drop for Slot {
    fn drop(&mut self) {
        self.0.in_flight.fetch_sub(1, Ordering::SeqCst);
    }
}

/// Runs `f` on its own thread and waits at most `deadline`. A panic, an error or a missed deadline
/// all come back as Err with a reason. A thread that misses its deadline is left to finish alone,
/// and at most PLANNERS.max such threads exist at once.
pub fn run_with_deadline<T: Send + 'static>(deadline: Duration, f: impl FnOnce() -> Result<T, String> + Send + 'static) -> Result<T, String> {
    run_limited(&PLANNERS, deadline, f)
}

pub fn run_limited<T: Send + 'static>(limiter: &'static Limiter, deadline: Duration, f: impl FnOnce() -> Result<T, String> + Send + 'static) -> Result<T, String> {
    let n = limiter.in_flight.fetch_add(1, Ordering::SeqCst);
    if n >= limiter.max {
        limiter.in_flight.fetch_sub(1, Ordering::SeqCst);
        return Err(format!("{n} planner threads still running after missed deadlines: not starting another"));
    }
    let (tx, rx) = mpsc::channel();
    let spawned = thread::Builder::new().name("planner".into()).spawn(move || {
        let slot = Slot(limiter);
        let r = std::panic::catch_unwind(std::panic::AssertUnwindSafe(f));
        drop(slot); // the slot is free before the caller sees the answer
        let _ = tx.send(r);
    });
    if let Err(e) = spawned {
        limiter.in_flight.fetch_sub(1, Ordering::SeqCst);
        return Err(format!("cannot start the planner thread: {e}"));
    }
    match rx.recv_timeout(deadline) {
        Ok(Ok(r)) => r,
        Ok(Err(p)) => {
            let what = p.downcast_ref::<&str>().map(|s| s.to_string()).or_else(|| p.downcast_ref::<String>().cloned()).unwrap_or_else(|| "unknown".into());
            Err(format!("planner panicked: {what}"))
        }
        Err(mpsc::RecvTimeoutError::Timeout) => Err(format!("no answer within {} ms", deadline.as_millis())),
        Err(mpsc::RecvTimeoutError::Disconnected) => Err("planner thread died".into()),
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn failures_walk_down_one_level_at_a_time() {
        let mut l = Ladder::new(Level::Advisor, 20.0);
        assert!(l.holds_lease());
        assert_eq!(l.fail(1.0, "advisor timeout"), (Level::Advisor, Level::Solver));
        assert!(l.holds_lease());
        assert_eq!(l.fail(2.0, "solver timeout"), (Level::Solver, Level::Rules));
        assert!(!l.holds_lease());
        assert_eq!(l.fail(3.0, "again"), (Level::Rules, Level::Rules)); // never below rules
    }

    #[test]
    fn probes_climb_back_one_level_and_back_off_when_they_fail() {
        let mut l = Ladder::new(Level::Advisor, 20.0);
        l.fail(0.0, "a");
        l.fail(1.0, "b");
        assert_eq!(l.probe_due(20.0), None);
        assert_eq!(l.probe_due(21.0), Some(Level::Solver));
        l.probe_failed(21.0, "still hung");
        assert_eq!(l.probe_due(60.0), None); // waits 40 s now
        assert_eq!(l.probe_due(61.0), Some(Level::Solver));
        assert_eq!(l.recover(61.0, Level::Solver), (Level::Rules, Level::Solver));
        assert_eq!(l.probe_due(80.0), None);
        assert_eq!(l.probe_due(81.0), Some(Level::Advisor));
        l.recover(81.0, Level::Advisor);
        assert_eq!(l.probe_due(1000.0), None); // at the top: nothing to probe
    }

    #[test]
    fn without_an_advisor_the_solver_is_the_top() {
        let mut l = Ladder::new(Level::Solver, 10.0);
        l.fail(0.0, "x");
        assert_eq!(l.probe_due(10.0), Some(Level::Solver));
        l.recover(10.0, Level::Solver);
        assert_eq!(l.probe_due(100.0), None);
    }

    #[test]
    fn deadline_turns_hangs_panics_and_errors_into_reasons() {
        assert_eq!(run_with_deadline(Duration::from_millis(500), || Ok(7)), Ok(7));
        let hang = run_with_deadline(Duration::from_millis(50), || {
            thread::sleep(Duration::from_millis(400));
            Ok(1)
        });
        assert!(hang.unwrap_err().contains("no answer within 50 ms"));
        let boom: Result<i32, String> = run_with_deadline(Duration::from_millis(500), || panic!("bad model"));
        assert!(boom.unwrap_err().contains("panicked: bad model"));
        let err: Result<i32, String> = run_with_deadline(Duration::from_millis(500), || Err("infeasible".into()));
        assert_eq!(err.unwrap_err(), "infeasible");
    }

    #[test]
    fn hung_planners_cannot_pile_up_threads() {
        static L: Limiter = Limiter::new(2);
        let hang = || run_limited(&L, Duration::from_millis(10), || { thread::sleep(Duration::from_millis(300)); Ok(1) });
        assert!(hang().unwrap_err().contains("no answer"));
        assert!(hang().unwrap_err().contains("no answer"));
        assert_eq!(L.in_flight(), 2);
        let refused = run_limited(&L, Duration::from_millis(500), || Ok(2));
        assert!(refused.unwrap_err().contains("still running"), "a third thread is not started");
        for _ in 0..100 {
            if L.in_flight() == 0 { break; }
            thread::sleep(Duration::from_millis(10));
        }
        assert_eq!(L.in_flight(), 0, "the hung threads ended and gave their slots back");
        assert_eq!(run_limited(&L, Duration::from_millis(500), || Ok(3)), Ok(3));
        assert_eq!(L.in_flight(), 0);
    }
}
