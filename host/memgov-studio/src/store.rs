//! Bounded C record store. Status is PC UI state; record data is owned by C.
use crate::native as c;
use serde_json::Value;
use std::io;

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

pub struct Store { handle: c::Handle, pub status: Status }
// All accesses are protected by Shared.store's mutex; there is no C global state.
unsafe impl Send for Store {}
impl Store {
    pub fn new(status: Status) -> Self {
        let handle = unsafe { c::mgs_store_new() };
        assert!(!handle.is_null(), "cannot allocate C record store");
        Self { handle, status }
    }
    pub fn push(&mut self, line: &str, _value: &Value) -> io::Result<()> {
        let line = c::text(line)?; let mut error = [0; 256];
        c::check(unsafe { c::mgs_store_push(self.handle, line.as_ptr(), error.as_mut_ptr()) }, &error)
    }
    pub fn after(&self, after: usize, limit: usize) -> (Vec<&str>, usize) {
        let end = self.len();
        let start = after.max(unsafe { c::mgs_store_base(self.handle) } as usize).min(end);
        let next = start.saturating_add(limit).min(end);
        ((start..next).map(|i| unsafe { c::borrowed(c::mgs_store_at(self.handle, i as u64)) }).collect(), next)
    }
    pub fn len(&self) -> usize { unsafe { c::mgs_store_end(self.handle) as usize } }
    pub fn latest_t_ns(&self) -> u64 { unsafe { c::mgs_store_time(self.handle) } }
    fn value(&self, p: *const std::ffi::c_char) -> Option<Value> {
        if p.is_null() { None } else { serde_json::from_str(unsafe { c::borrowed(p) }).ok() }
    }
    pub fn samples(&self) -> Vec<Value> {
        (0..unsafe { c::mgs_store_samples(self.handle) }).filter_map(|i| self.value(unsafe { c::mgs_store_sample(self.handle, i) })).collect()
    }
    pub fn latest_sample(&self) -> Option<Value> {
        let n = unsafe { c::mgs_store_samples(self.handle) };
        n.checked_sub(1).and_then(|i| self.value(unsafe { c::mgs_store_sample(self.handle, i) }))
    }
    pub fn hello(&self) -> Option<Value> { self.value(unsafe { c::mgs_store_hello(self.handle) }) }
    pub fn start_event(&self) -> Option<Value> { self.value(unsafe { c::mgs_store_start(self.handle) }) }
}
impl Drop for Store { fn drop(&mut self) { unsafe { c::mgs_store_free(self.handle) } } }

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn keeps_exact_lines_and_pages_by_index() {
        let mut s = Store::new(Status::default());
        for i in 0..5 {
            let line = format!("{{\"type\":\"sample\",\"seq\":{},\"t_ns\":{}}}\n", i, 1000 + i);
            let v: Value = serde_json::from_str(&line).unwrap();
            s.push(&line, &v).unwrap();
        }
        let (recs, next) = s.after(2, 2);
        assert_eq!(recs, vec!["{\"type\":\"sample\",\"seq\":2,\"t_ns\":1002}", "{\"type\":\"sample\",\"seq\":3,\"t_ns\":1003}"]);
        assert_eq!(next, 4);
        assert_eq!(s.latest_t_ns(), 1004);
        assert_eq!(s.samples().len(), 5);
        let (rest, next) = s.after(next, 100);
        assert_eq!(rest.len(), 1);
        assert_eq!(next, 5);
    }
}
