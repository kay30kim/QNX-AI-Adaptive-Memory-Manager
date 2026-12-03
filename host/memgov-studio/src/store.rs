//! In-memory record store shared by the link, the optimizer and the web server.
//!
//! Every record is kept as the exact NDJSON line received from memgov (or written by the studio),
//! so what the browser sees and what is recorded are byte-for-byte the same data.

use serde_json::Value;
use std::collections::VecDeque;

const MAX_RECORDS: usize = 200_000;
const MAX_SAMPLES: usize = 360; // 3 minutes at 2 Hz, enough for the optimizer window

#[derive(Default, Clone)]
pub struct Status {
    pub mode: String,
    pub connected: bool,
    pub target: String,
    pub recording: Option<String>,
    pub optimizer: bool,
    pub dry_run: bool,
    pub last_error: Option<String>,
    pub replay_done: bool,
}

pub struct Store {
    records: VecDeque<String>,
    base: usize,
    pub samples: VecDeque<Value>,
    pub start_event: Option<Value>,
    pub hello: Option<Value>,
    pub status: Status,
}

impl Store {
    pub fn new(status: Status) -> Self {
        Store { records: VecDeque::new(), base: 0, samples: VecDeque::new(), start_event: None, hello: None, status }
    }

    /// Adds one record (the raw line and its parsed form).
    pub fn push(&mut self, line: &str, v: &Value) {
        match v.get("type").and_then(Value::as_str) {
            Some("sample") => {
                self.samples.push_back(v.clone());
                if self.samples.len() > MAX_SAMPLES {
                    self.samples.pop_front();
                }
            }
            Some("hello") => self.hello = Some(v.clone()),
            Some("event") if v.get("kind").and_then(Value::as_str) == Some("start") => self.start_event = Some(v.clone()),
            _ => {}
        }
        self.records.push_back(line.trim_end().to_string());
        if self.records.len() > MAX_RECORDS {
            self.records.pop_front();
            self.base += 1;
        }
    }

    /// Records with index >= after (at most limit), and the index to ask for next.
    pub fn after(&self, after: usize, limit: usize) -> (Vec<&str>, usize) {
        let start = after.max(self.base);
        let end = (self.base + self.records.len()).min(start + limit);
        let out = (start..end).map(|i| self.records[i - self.base].as_str()).collect();
        (out, end)
    }

    pub fn len(&self) -> usize {
        self.base + self.records.len()
    }

    pub fn latest_t_ns(&self) -> u64 {
        self.samples.back().and_then(|s| s.get("t_ns")).and_then(Value::as_u64).unwrap_or(0)
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn keeps_exact_lines_and_pages_by_index() {
        let mut s = Store::new(Status::default());
        for i in 0..5 {
            let line = format!("{{\"type\":\"sample\",\"seq\":{},\"t_ns\":{}}}\n", i, 1000 + i);
            let v: Value = serde_json::from_str(&line).unwrap();
            s.push(&line, &v);
        }
        let (recs, next) = s.after(2, 2);
        assert_eq!(recs, vec!["{\"type\":\"sample\",\"seq\":2,\"t_ns\":1002}", "{\"type\":\"sample\",\"seq\":3,\"t_ns\":1003}"]);
        assert_eq!(next, 4);
        assert_eq!(s.latest_t_ns(), 1004);
        assert_eq!(s.samples.len(), 5);
        let (rest, next) = s.after(next, 100);
        assert_eq!(rest.len(), 1);
        assert_eq!(next, 5);
    }
}
