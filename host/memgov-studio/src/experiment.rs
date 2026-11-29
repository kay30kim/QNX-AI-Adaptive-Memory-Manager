//! Counterbalanced scenario runs and within-round differences in cockpit deadline success.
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
            !matches!(m.as_str(), "baseline" | "rules" | "managed") || modes[..i].contains(m)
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

/// Failed policy expectations are still legitimate measured outcomes. Missing data never form a pair.
pub fn paired(results: &[Value]) -> Vec<Value> {
    let mut groups = std::collections::BTreeMap::<(&str, &str), Vec<Value>>::new();
    for reference in results.iter().filter(|r| r["mode"] != "managed") {
        let scenario = reference["name"].as_str().unwrap();
        let mode = reference["mode"].as_str().unwrap();
        let managed = results.iter().find(|r| {
            r["mode"] == "managed" && r["name"] == scenario && r["round"] == reference["round"]
        });
        let Some(managed) = managed else { continue };
        let percent = |r: &Value| r["summary"]["cluster_on_time_percent"].as_f64();
        let delta = percent(reference).zip(percent(managed)).map(|(a, b)| b - a);
        groups.entry((scenario, mode)).or_default().push(json!({
            "round": reference["round"], "reference_session": reference["session"], "managed_session": managed["session"],
            "reference_percent": percent(reference), "managed_percent": percent(managed), "delta_pp": delta,
        }));
    }
    groups.into_iter().map(|((scenario, mode), rounds)| {
        let mut deltas: Vec<f64> = rounds.iter().filter_map(|r| r["delta_pp"].as_f64()).collect();
        deltas.sort_by(f64::total_cmp);
        let n = deltas.len();
        let median = (n > 0).then(|| (deltas[(n-1)/2] + deltas[n/2])/2.0);
        json!({"scenario":scenario, "reference":mode, "complete":n, "attempted":rounds.len(),
            "median_delta_pp":median, "min_delta_pp":deltas.first(), "max_delta_pp":deltas.last(), "rounds":rounds})
    }).collect()
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn runs_every_mode_once_per_round_and_balances_start_position() {
        let sc = json!({"ab":true});
        let jobs = schedule(&sc, None, 2).unwrap();
        assert_eq!(
            jobs,
            [
                (1, "baseline".into()),
                (1, "managed".into()),
                (2, "managed".into()),
                (2, "baseline".into())
            ]
        );
        for bad in [
            vec![],
            vec!["basline".into()],
            vec!["managed".into(), "managed".into()],
        ] {
            assert!(schedule(&sc, Some(&bad), 2).is_err());
        }
    }

    #[test]
    fn pairs_within_scenario_and_round_even_after_failed_expectations() {
        let run = |name, round, mode, pct: Option<f64>| {
            json!({"name":name,"round":round,"mode":mode,
            "pass":false, "summary":{"cluster_on_time_percent":pct}})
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
        assert_eq!(groups[0]["median_delta_pp"], 5.0);
        assert_eq!(groups[0]["min_delta_pp"], -10.0);
    }
}
