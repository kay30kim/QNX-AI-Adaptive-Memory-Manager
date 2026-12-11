//! C-backed recording and streaming replay, shared with the QNX executable.
use crate::native as c;
use serde_json::Value;
use std::{io, path::{Path, PathBuf}, ptr, time::{SystemTime, UNIX_EPOCH}};

pub fn utc_stamp(unix_s: u64) -> String {
    let mut out = [0; 32];
    unsafe { c::mgs_stamp(unix_s, out.as_mut_ptr()); c::borrowed(out.as_ptr()).to_owned() }
}
pub fn now_unix() -> u64 {
    SystemTime::now().duration_since(UNIX_EPOCH).map(|d| d.as_secs()).unwrap_or(0)
}
pub struct Recorder { pub dir: PathBuf, handle: c::Handle }
// The handle is only accessed through &mut self under Studio's recorder mutex.
unsafe impl Send for Recorder {}
impl Recorder {
    pub fn create(base: &Path, name: &str, meta: Value) -> io::Result<Self> {
        let (base, name, meta) = (c::text(&base.to_string_lossy())?, c::text(name)?, c::text(&meta.to_string())?);
        let mut error = [0; 256];
        let handle = unsafe { c::mgs_record_open(base.as_ptr(), name.as_ptr(), meta.as_ptr(), error.as_mut_ptr()) };
        c::check(if handle.is_null() { -1 } else { 0 }, &error)?;
        let dir = PathBuf::from(unsafe { c::borrowed(c::mgs_record_dir(handle)) });
        Ok(Self { dir, handle })
    }
    pub fn write(&mut self, line: &str, _value: &Value) -> io::Result<()> {
        let line = c::text(line)?; let mut error = [0; 256];
        c::check(unsafe { c::mgs_record_write(self.handle, line.as_ptr(), error.as_mut_ptr()) }, &error)
    }
    pub fn finish(&mut self, extra: Value) -> io::Result<()> {
        let extra = c::text(&extra.to_string())?; let mut error = [0; 256];
        c::check(unsafe { c::mgs_record_finish(self.handle, extra.as_ptr(), error.as_mut_ptr()) }, &error)
    }
}
impl Drop for Recorder { fn drop(&mut self) { unsafe { c::mgs_record_close(self.handle) } } }

pub struct Reader(c::Handle);
impl Reader {
    pub fn open(path: &Path) -> io::Result<Self> {
        let path = c::text(&path.to_string_lossy())?; let mut error = [0; 256];
        let handle = unsafe { c::mgs_read_open(path.as_ptr(), error.as_mut_ptr()) };
        c::check(if handle.is_null() { -1 } else { 0 }, &error)?;
        Ok(Self(handle))
    }
    pub fn next(&mut self) -> io::Result<Option<(String, u64)>> {
        let mut error = [0; 256]; let mut line = ptr::null(); let mut time = 0;
        let code = unsafe { c::mgs_read_next(self.0, &mut line, &mut time, error.as_mut_ptr()) };
        c::check(code, &error)?;
        Ok((code > 0).then(|| (unsafe { c::borrowed(line) }.to_owned(), time)))
    }
}
impl Drop for Reader { fn drop(&mut self) { unsafe { c::mgs_read_close(self.0) } } }
pub fn read_stream(path: &Path) -> io::Result<Vec<String>> {
    let mut reader = Reader::open(path)?; let mut lines = Vec::new();
    while let Some((line, _)) = reader.next()? { lines.push(line); }
    Ok(lines)
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::fs;
    use serde_json::json;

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
