//! Session recording and replay.
//!
//! A session is a directory:
//!   meta.json       who/what/when (target, arguments, git commit, memgov hello)
//!   stream.ndjson   every record, byte-for-byte as received, plus the studio's own records
//!   system.csv      one row per sample: exact integers (bytes, ns)
//!   processes.csv   one row per process per sample: exact integers
//!   summary.json    written when the session ends

use serde_json::{json, Value};
use std::fs::{self, File};
use std::io::{self, BufRead, BufReader, BufWriter, LineWriter, Write};
use std::path::{Path, PathBuf};
use std::time::{SystemTime, UNIX_EPOCH};

/// UTC "YYYYMMDD-HHMMSS" without external crates (civil-from-days algorithm).
pub fn utc_stamp(unix_s: u64) -> String {
    let days = (unix_s / 86_400) as i64;
    let rem = unix_s % 86_400;
    let z = days + 719_468;
    let era = z.div_euclid(146_097);
    let doe = z - era * 146_097;
    let yoe = (doe - doe / 1460 + doe / 36_524 - doe / 146_096) / 365;
    let y = yoe + era * 400;
    let doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    let mp = (5 * doy + 2) / 153;
    let d = doy - (153 * mp + 2) / 5 + 1;
    let m = if mp < 10 { mp + 3 } else { mp - 9 };
    let y = if m <= 2 { y + 1 } else { y };
    format!("{:04}{:02}{:02}-{:02}{:02}{:02}", y, m, d, rem / 3600, rem % 3600 / 60, rem % 60)
}

pub fn now_unix() -> u64 {
    SystemTime::now().duration_since(UNIX_EPOCH).map(|d| d.as_secs()).unwrap_or(0)
}

fn safe_name(name: &str) -> String {
    name.chars().map(|c| if c.is_ascii_alphanumeric() || c == '-' || c == '_' { c } else { '-' }).collect()
}

pub struct Recorder {
    pub dir: PathBuf,
    stream: LineWriter<File>,
    system: BufWriter<File>,
    processes: BufWriter<File>,
    records: u64,
    samples: u64,
    decisions: u64,
    first_t_ns: u64,
    last_t_ns: u64,
}

fn u(v: &Value, k: &str) -> u64 {
    v.get(k).and_then(Value::as_u64).unwrap_or(0)
}

fn csv_field(s: &str) -> String {
    if s.contains(',') || s.contains('"') {
        format!("\"{}\"", s.replace('"', "\"\""))
    } else {
        s.to_string()
    }
}

impl Recorder {
    pub fn create(base: &Path, name: &str, meta: Value) -> io::Result<Recorder> {
        let dir = base.join(format!("{}-{}", utc_stamp(now_unix()), safe_name(name)));
        fs::create_dir_all(&dir)?;
        fs::write(dir.join("meta.json"), serde_json::to_string_pretty(&meta).unwrap_or_default())?;
        let mut system = BufWriter::new(File::create(dir.join("system.csv"))?);
        writeln!(system, "t_ns,seq,total_bytes,free_bytes,level,dry_run,tier_normal,tier_background,memgov_cpu_ns,memgov_private_bytes")?;
        let mut processes = BufWriter::new(File::create(dir.join("processes.csv"))?);
        writeln!(processes, "t_ns,seq,pid,name,class,private_bytes,cap_bytes,tier,leak,protected")?;
        Ok(Recorder {
            stream: LineWriter::new(File::create(dir.join("stream.ndjson"))?),
            dir,
            system,
            processes,
            records: 0,
            samples: 0,
            decisions: 0,
            first_t_ns: 0,
            last_t_ns: 0,
        })
    }

    pub fn write(&mut self, line: &str, v: &Value) -> io::Result<()> {
        self.stream.write_all(line.trim_end().as_bytes())?;
        self.stream.write_all(b"\n")?;
        self.records += 1;
        let t = u(v, "t_ns");
        if t > 0 {
            if self.first_t_ns == 0 {
                self.first_t_ns = t;
            }
            self.last_t_ns = self.last_t_ns.max(t);
        }
        match v.get("type").and_then(Value::as_str) {
            Some("decision") => self.decisions += 1,
            Some("sample") => {
                self.samples += 1;
                let seq = u(v, "seq");
                let tiers = v.get("tiers");
                let mg = v.get("memgov");
                writeln!(
                    self.system,
                    "{},{},{},{},{},{},{},{},{},{}",
                    t,
                    seq,
                    u(v, "total"),
                    u(v, "free"),
                    v.get("level").and_then(Value::as_str).unwrap_or(""),
                    v.get("dry_run").and_then(Value::as_bool).map(|b| b as u8).unwrap_or(0),
                    tiers.map(|x| u(x, "normal")).unwrap_or(0),
                    tiers.map(|x| u(x, "background")).unwrap_or(0),
                    mg.map(|x| u(x, "cpu_ns")).unwrap_or(0),
                    mg.map(|x| u(x, "private")).unwrap_or(0)
                )?;
                for p in v.get("procs").and_then(Value::as_array).into_iter().flatten() {
                    writeln!(
                        self.processes,
                        "{},{},{},{},{},{},{},{},{},{}",
                        t,
                        seq,
                        p.get("pid").and_then(Value::as_i64).unwrap_or(0),
                        csv_field(p.get("name").and_then(Value::as_str).unwrap_or("")),
                        p.get("class").and_then(Value::as_str).unwrap_or(""),
                        u(p, "private"),
                        u(p, "cap"),
                        u(p, "tier"),
                        p.get("leak").and_then(Value::as_i64).unwrap_or(0),
                        p.get("protected").and_then(Value::as_i64).unwrap_or(0)
                    )?;
                }
            }
            _ => {}
        }
        Ok(())
    }

    pub fn finish(&mut self, extra: Value) -> io::Result<()> {
        self.system.flush()?;
        self.processes.flush()?;
        self.stream.flush()?;
        let summary = json!({
            "records": self.records,
            "samples": self.samples,
            "decisions": self.decisions,
            "first_t_ns": self.first_t_ns,
            "last_t_ns": self.last_t_ns,
            "duration_ns": self.last_t_ns.saturating_sub(self.first_t_ns),
            "ended_utc": utc_stamp(now_unix()),
            "extra": extra,
        });
        fs::write(self.dir.join("summary.json"), serde_json::to_string_pretty(&summary).unwrap_or_default())
    }
}

/// Reads the recorded stream of a session directory (or a stream.ndjson file directly).
pub fn read_stream(path: &Path) -> io::Result<Vec<String>> {
    let file = if path.is_dir() { path.join("stream.ndjson") } else { path.to_path_buf() };
    let reader = BufReader::new(File::open(&file)?);
    let mut lines = Vec::new();
    for line in reader.lines() {
        let line = line?;
        if line.trim_start().starts_with('{') {
            lines.push(line);
        }
    }
    Ok(lines)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn utc_stamp_matches_known_dates() {
        assert_eq!(utc_stamp(0), "19700101-000000");
        assert_eq!(utc_stamp(1_798_502_400), "20261229-000000");
        assert_eq!(utc_stamp(951_782_400 + 3_723), "20000229-010203"); // leap day
    }

    #[test]
    fn records_stream_and_exact_csv() {
        let base = std::env::temp_dir().join(format!("memgov-studio-test-{}", std::process::id()));
        let mut r = Recorder::create(&base, "unit test", json!({"tool": "test"})).unwrap();
        let line = r#"{"type":"sample","seq":5,"t_ns":123456789012,"total":1073278976,"free":885141504,"level":"ok","dry_run":false,"tiers":{"normal":900,"background":750},"memgov":{"cpu_ns":42,"private":3047424},"procs":[{"pid":7,"name":"a,b","class":"background","private":10485761,"cap":0,"tier":750,"leak":0,"protected":0}]}"#;
        let v: Value = serde_json::from_str(line).unwrap();
        r.write(line, &v).unwrap();
        r.finish(json!({})).unwrap();
        let sys = fs::read_to_string(r.dir.join("system.csv")).unwrap();
        assert!(sys.ends_with("123456789012,5,1073278976,885141504,ok,0,900,750,42,3047424\n"), "{sys}");
        let procs = fs::read_to_string(r.dir.join("processes.csv")).unwrap();
        assert!(procs.contains("123456789012,5,7,\"a,b\",background,10485761,0,750,0,0\n"), "{procs}");
        let back = read_stream(&r.dir).unwrap();
        assert_eq!(back, vec![line.to_string()]);
        assert!(r.dir.file_name().unwrap().to_string_lossy().ends_with("-unit-test"));
        fs::remove_dir_all(&base).ok();
    }
}
