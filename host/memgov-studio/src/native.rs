//! Narrow bridge to the same C session code used on QNX.
use std::{ffi::{c_char, c_void, CStr, CString}, io};

pub type Handle = *mut c_void;
pub type Error = [c_char; 256];
pub fn text(s: &str) -> io::Result<CString> {
    CString::new(s).map_err(|_| io::Error::new(io::ErrorKind::InvalidInput, "text contains NUL"))
}
pub fn check(code: i32, error: &Error) -> io::Result<()> {
    if code >= 0 { Ok(()) } else {
        Err(io::Error::other(unsafe { CStr::from_ptr(error.as_ptr()) }.to_string_lossy().into_owned()))
    }
}
pub unsafe fn borrowed<'a>(p: *const c_char) -> &'a str {
    // C validates UTF-8, and the caller keeps the owner alive and unchanged.
    CStr::from_ptr(p).to_str().expect("validated C session UTF-8")
}
extern "C" {
    pub fn mgs_free(p: *mut c_void);
    pub fn mgs_stamp(time: u64, out: *mut c_char);
    pub fn mgs_read_open(path: *const c_char, error: *mut c_char) -> Handle;
    pub fn mgs_read_next(r: Handle, line: *mut *const c_char, t: *mut u64, error: *mut c_char) -> i32;
    pub fn mgs_read_close(r: Handle);
    pub fn mgs_replay_delay(previous: u64, current: u64, speed: f64) -> u64;
    pub fn mgs_record_open(base: *const c_char, name: *const c_char, meta: *const c_char, error: *mut c_char) -> Handle;
    pub fn mgs_record_dir(r: Handle) -> *const c_char;
    pub fn mgs_record_write(r: Handle, line: *const c_char, error: *mut c_char) -> i32;
    pub fn mgs_record_finish(r: Handle, extra: *const c_char, error: *mut c_char) -> i32;
    pub fn mgs_record_close(r: Handle);
    pub fn mgs_report(path: *const c_char, error: *mut c_char) -> *mut c_char;
    pub fn mgs_store_new() -> Handle;
    pub fn mgs_store_free(s: Handle);
    pub fn mgs_store_push(s: Handle, line: *const c_char, error: *mut c_char) -> i32;
    pub fn mgs_store_base(s: Handle) -> u64;
    pub fn mgs_store_end(s: Handle) -> u64;
    pub fn mgs_store_at(s: Handle, index: u64) -> *const c_char;
    pub fn mgs_store_samples(s: Handle) -> usize;
    pub fn mgs_store_sample(s: Handle, index: usize) -> *const c_char;
    pub fn mgs_store_hello(s: Handle) -> *const c_char;
    pub fn mgs_store_start(s: Handle) -> *const c_char;
    pub fn mgs_store_time(s: Handle) -> u64;
}
