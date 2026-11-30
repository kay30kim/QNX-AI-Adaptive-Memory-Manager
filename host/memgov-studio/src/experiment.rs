//! Counterbalanced scenario runs and within-round comparisons.
//!
//! Each round runs every mode of a scenario once, and the mode order rotates from round to round.
//! `paired()` compares each reference run (baseline or rules) with the managed run of the same
//! round on one metric of the recorded summary. The metric comes from the scenario's `paired`
//! block (default: the share of cluster frames delivered on time, higher is better):
//!   "paired": {"metric": "ota_adaptive.private_bytes", "better": "lower", "min_factor": 3}
//! For every complete pair it reports the difference (managed - reference, in the metric's unit)
//! and the improvement factor (reference / managed when lower is better, managed / reference when
//! higher is better). An optional criterion (`min_factor` or `min_delta`) must hold in every round,
//! and every attempted round must have produced a complete pair. `"also": ["metric", ...]` lists
//! companion metrics (for example the time a RAM saving costs) that are reported, not judged.
use crate::scenario::lookup;
use serde_json::{json, Value};

pub fn schedule(
    sc: &Value,
    requested: Option<&[String]>,
    repeats: usize,
) -> Result<Vec<(usize, String)>, String> {
    let mut modes = match requested {
        Some(m) => m.to_vec(),
        None if sc["modes"].is_array() => sc["modes"]
            .as_array()
            .unwrap()
            .iter()
            .map(|v| v.as_str().unwrap_or("").to_owned())
            .collect(),
        None if sc["ab"] == true => vec!["baseline".into(), "managed".into()],
        None => vec!["managed".into()],
    };
    if modes.is_empty()
        || modes.iter().enumerate().any(|(i, m)| {
            (!matches!(m.as_str(), "baseline" | "rules" | "managed") && sc["variants"].get(m.as_str()).is_none()) || modes[..i].contains(m)
        })
    {
        return Err(format!("invalid or duplicate scenario modes: {modes:?}"));
    }
    let mut jobs = Vec::new();
    for round in 1..=repeats {
        jobs.extend(modes.iter().cloned().map(|mode| (round, mode)));
        modes.rotate_left(1);
    }
    Ok(jobs)
}

struct Spec {
    metric: String,
    lower_is_better: bool,
    min_factor: Option<f64>,
    min_delta: Option<f64>,
}

fn spec(v: &Value) -> Result<Spec, String> {
    if v.is_null() {
        return Ok(Spec { metric: "cluster_on_time_percent".into(), lower_is_better: false, min_factor: None, min_delta: None });
    }
    let metric = v["metric"].as_str().filter(|m| !m.is_empty()).ok_or("paired block without a metric")?.to_string();
    let lower_is_better = match v["better"].as_str() {
        Some("lower") => true,
        Some("higher") | None => false,
        Some(other) => return Err(format!("paired.better must be lower or higher, not {other}")),
    };
    Ok(Spec { metric, lower_is_better, min_factor: v["min_factor"].as_f64(), min_delta: v["min_delta"].as_f64() })
}

fn median(sorted: &[f64]) -> Option<f64> {
    let n = sorted.len();
    (n > 0).then(|| (sorted[(n - 1) / 2] + sorted[n / 2]) / 2.0)
}

/// Failed policy expectations are still legitimate measured outcomes. Missing data never form a
/// pair, and a criterion fails unless every attempted round produced a complete pair that meets it.
pub fn paired(results: &[Value]) -> Vec<Value> {
    let mut groups = std::collections::BTreeMap::<(&str, &str), (Value, Vec<Value>)>::new();
    // Every other mode is compared with the scenario's "against" mode (default "managed").
    let against = |r: &Value| r["paired_spec"]["against"].as_str().unwrap_or("managed").to_string();
    for reference in results.iter().filter(|r| r["mode"] != against(r).as_str()) {
        let scenario = reference["name"].as_str().unwrap_or("?");
        let mode = reference["mode"].as_str().unwrap_or("?");
        let target = against(reference);
        let managed = results.iter().find(|r| r["mode"] == target.as_str() && r["name"] == scenario && r["round"] == reference["round"]);
        let spec_value = managed.map(|m| m["paired_spec"].clone()).filter(|v| !v.is_null()).unwrap_or_else(|| reference["paired_spec"].clone());
        let entry = groups.entry((scenario, mode)).or_insert_with(|| (spec_value.clone(), Vec::new()));
        let s = match spec(&spec_value) {
            Ok(s) => s,
            Err(e) => {
                entry.1.push(json!({"round": reference["round"], "error": e}));
                continue;
            }
        };
        let value = |r: &Value| lookup(&r["summary"], &s.metric);
        let a = value(reference);
        let b = managed.and_then(value);
        let delta = a.zip(b).map(|(a, b)| b - a);
        let factor = a.zip(b).and_then(|(a, b)| {
            let (num, den) = if s.lower_is_better { (a, b) } else { (b, a) };
            (den > 0.0).then(|| num / den)
        });
        let also: Vec<Value> = spec_value["also"].as_array().into_iter().flatten().filter_map(Value::as_str).map(|m| {
            json!({"metric": m, "reference_value": lookup(&reference["summary"], m), "managed_value": managed.and_then(|r| lookup(&r["summary"], m))})
        }).collect();
        entry.1.push(json!({
            "round": reference["round"], "reference_session": reference["session"], "managed_session": managed.map(|m| m["session"].clone()),
            "reference_value": a, "managed_value": b, "delta": delta, "factor": factor, "also": also,
        }));
    }
    groups
        .into_iter()
        .map(|((scenario, mode), (spec_value, rounds))| {
            let s = spec(&spec_value);
            let collect = |key: &str| {
                let mut v: Vec<f64> = rounds.iter().filter_map(|r| r[key].as_f64()).collect();
                v.sort_by(f64::total_cmp);
                v
            };
            let deltas = collect("delta");
            let factors = collect("factor");
            let complete = rounds.iter().filter(|r| r["delta"].is_number()).count();
            let (metric, better, criterion, pass) = match &s {
                Ok(s) => {
                    let all = complete == rounds.len() && complete > 0;
                    let pass = match (s.min_factor, s.min_delta) {
                        (None, None) => Value::Null,
                        (f, d) => json!(all
                            && f.map_or(true, |f| factors.len() == complete && factors.first().is_some_and(|x| *x >= f))
                            && d.map_or(true, |d| deltas.first().is_some_and(|x| *x >= d))),
                    };
                    let criterion = json!({"min_factor": s.min_factor, "min_delta": s.min_delta});
                    (json!(s.metric), json!(if s.lower_is_better { "lower" } else { "higher" }), criterion, pass)
                }
                Err(e) => (Value::Null, Value::Null, json!({"error": e}), json!(false)),
            };
            // companion metrics: medians of each side over the complete rounds
            let also: Vec<Value> = spec_value["also"].as_array().into_iter().flatten().filter_map(Value::as_str).map(|m| {
                let side = |k: &str| {
                    let mut v: Vec<f64> = rounds.iter().flat_map(|r| r["also"].as_array().into_iter().flatten())
                        .filter(|x| x["metric"] == m).filter_map(|x| x[k].as_f64()).collect();
                    v.sort_by(f64::total_cmp);
                    median(&v)
                };
                json!({"metric": m, "reference_median": side("reference_value"), "managed_median": side("managed_value")})
            }).collect();
            json!({
                "scenario": scenario, "reference": mode, "metric": metric, "better": better, "also": also,
                "complete": complete, "attempted": rounds.len(),
                "median_delta": median(&deltas), "min_delta": deltas.first(), "max_delta": deltas.last(),
                "median_factor": median(&factors), "min_factor": factors.first(), "max_factor": factors.last(),
                "criterion": criterion, "pass": pass, "rounds": rounds,
            })
        })
        .collect()
}

/// One line per comparison for the battery's markdown output.
pub fn markdown(groups: &[Value]) -> String {
    let mut s = String::new();
    for g in groups {
        let metric = g["metric"].as_str().unwrap_or("?");
        let fmt = |v: &Value| v.as_f64().map(|x| if x.abs() >= 1000.0 { format!("{x:.0}") } else { format!("{x:.2}") }).unwrap_or_else(|| "-".into());
        let verdict = match g["pass"].as_bool() {
            Some(true) => " PASS",
            Some(false) => " FAIL",
            None => "",
        };
        // a factor needs a nonzero denominator (a managed value of 0 when lower is better has none)
        let factor = if g["median_factor"].is_number() {
            format!("Factor median {}x (min {}x); ", fmt(&g["median_factor"]), fmt(&g["min_factor"]))
        } else {
            String::new()
        };
        s.push_str(&format!(
            "\n{} ({} vs {}): {metric}, {} is better. {factor}difference median {} (min {}, max {}); {}/{} complete pairs.{verdict}\n",
            g["scenario"].as_str().unwrap_or("?"), "managed", g["reference"].as_str().unwrap_or("?"), g["better"].as_str().unwrap_or("?"),
            fmt(&g["median_delta"]), fmt(&g["min_delta"]), fmt(&g["max_delta"]),
            g["complete"], g["attempted"],
        ));
        for a in g["also"].as_array().into_iter().flatten() {
            s.push_str(&format!("  also {}: median {} ({}) vs {} (managed)
", a["metric"].as_str().unwrap_or("?"),
                fmt(&a["reference_median"]), g["reference"].as_str().unwrap_or("?"), fmt(&a["managed_median"])));
        }
    }
    s
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn runs_every_mode_once_per_round_and_balances_start_position() {
        let sc = json!({"ab":true});
        let jobs = schedule(&sc, None, 2).unwrap();
        assert_eq!(jobs, [(1, "baseline".into()), (1, "managed".into()), (2, "managed".into()), (2, "baseline".into())]);
        for bad in [vec![], vec!["basline".into()], vec!["managed".into(), "managed".into()]] {
            assert!(schedule(&sc, Some(&bad), 2).is_err());
        }
    }

    #[test]
    fn pairs_within_scenario_and_round_even_after_failed_expectations() {
        let run = |name, round, mode, pct: Option<f64>| {
            json!({"name":name,"round":round,"mode":mode, "pass":false, "summary":{"cluster_on_time_percent":pct}})
        };
        let results = [
            run("a", 1, "baseline", Some(70.0)),
            run("b", 1, "managed", Some(100.0)),
            run("a", 1, "managed", Some(60.0)),
            run("a", 2, "managed", Some(99.0)),
            run("a", 2, "baseline", None),
            run("a", 3, "baseline", Some(30.0)),
            run("a", 3, "managed", Some(50.0)),
        ];
        let groups = paired(&results);
        assert_eq!(groups.len(), 1);
        assert_eq!(groups[0]["complete"], 2);
        assert_eq!(groups[0]["attempted"], 3);
        assert_eq!(groups[0]["median_delta"], 5.0);
        assert_eq!(groups[0]["min_delta"], -10.0);
        assert_eq!(groups[0]["pass"], Value::Null); // no criterion: reported, not judged
    }

    #[test]
    fn lower_is_better_metrics_give_a_reduction_factor_and_a_criterion() {
        let spec = json!({"metric":"ota_adaptive.private_bytes","better":"lower","min_factor":3,"also":["ota_adaptive.service_ns"]});
        let run = |round, mode, bytes: Option<u64>| {
            json!({"name":"ota-budget","round":round,"mode":mode,"paired_spec":spec,
                   "summary":{"ota_adaptive": bytes.map(|b| json!({"private_bytes":b, "service_ns": b / 1000})).unwrap_or(Value::Null)}})
        };
        let ok = [run(1, "baseline", Some(9_000_000)), run(1, "managed", Some(1_500_000)), run(2, "managed", Some(1_800_000)), run(2, "baseline", Some(9_000_000))];
        let g = &paired(&ok)[0];
        assert_eq!(g["metric"], "ota_adaptive.private_bytes");
        assert_eq!(g["min_factor"], 5.0);
        assert_eq!(g["max_factor"], 6.0);
        assert_eq!(g["min_delta"], -7_500_000.0);
        assert_eq!(g["pass"], true);
        assert_eq!(g["also"][0]["reference_median"], 9000.0);
        assert_eq!(g["also"][0]["managed_median"], 1650.0);
        // a round without a measurement fails the criterion even if the others are good
        let missing = [ok[0].clone(), ok[1].clone(), run(2, "managed", None), ok[3].clone()];
        assert_eq!(paired(&missing)[0]["pass"], false);
        // a factor below the criterion fails
        let weak = [run(1, "baseline", Some(4_000_000)), run(1, "managed", Some(2_000_000))];
        assert_eq!(paired(&weak)[0]["pass"], false);
        // a malformed spec is a failure, not a silent pass
        let mut bad = ok.clone();
        bad[1]["paired_spec"] = json!({"metric":"x","better":"smaller"});
        assert_eq!(paired(&bad[..2])[0]["pass"], false);
        assert!(markdown(&paired(&ok)).contains("Factor median 5.50x (min 5.00x)"));
    }
}
