use std::{env, path::PathBuf, process::Command};

fn main() {
    let source = "../../src/session/memgov_session.c";
    for path in [source, "../../src/session/memgov_session.h", "../../src/common/mg_json.h"] {
        println!("cargo:rerun-if-changed={path}");
    }
    println!("cargo:rerun-if-env-changed=CC");
    println!("cargo:rerun-if-env-changed=AR");
    let msvc = env::var("CARGO_CFG_TARGET_ENV").unwrap_or_default() == "msvc";
    let object = PathBuf::from(env::var_os("OUT_DIR").unwrap()).join("memgov_session.o");
    let compiler = env::var("CC").unwrap_or_else(|_| if msvc { "cl" } else { "gcc" }.into());
    let mut command = Command::new(&compiler);
    if msvc {
        command.args(["/nologo", "/c", "/std:c11", "/O2", "/Gy", "/D_CRT_SECURE_NO_WARNINGS", source])
            .arg(format!("/Fo{}", object.display()));
        if env::var("CARGO_CFG_TARGET_FEATURE").unwrap_or_default().contains("crt-static") { command.arg("/MT"); }
    } else {
        command.args(["-std=c11", "-O2", "-ffunction-sections", "-D_POSIX_C_SOURCE=200809L", "-c", source, "-o"]).arg(&object);
        // Rust's windows-gnu target uses MSVCRT, including with LLVM-MinGW.
        if env::var("CARGO_CFG_TARGET_OS").unwrap_or_default() == "windows" { command.arg("-D__MSVCRT_VERSION__=0x700"); }
    }
    let status = command.status().unwrap_or_else(|e| panic!("C compiler {compiler}: {e}. Install a C compiler or set CC to its path."));
    assert!(status.success(), "C session build failed");
    let directory = object.parent().unwrap();
    let archive = directory.join(if msvc { "memgov_session.lib" } else { "libmemgov_session.a" });
    let llvm_ar = PathBuf::from(&compiler).with_file_name("llvm-ar.exe");
    let archiver = env::var("AR").unwrap_or_else(|_| if msvc { "lib".into() }
        else if llvm_ar.is_file() { llvm_ar.to_string_lossy().into_owned() } else { "ar".into() });
    let mut command = Command::new(archiver);
    if msvc { command.arg("/nologo").arg(format!("/OUT:{}", archive.display())).arg(&object); }
    else { command.arg("crs").arg(&archive).arg(&object); }
    assert!(command.status().expect("C archiver is required (set AR)").success(), "C session archive failed");
    println!("cargo:rustc-link-search=native={}", directory.display());
    println!("cargo:rustc-link-lib=static=memgov_session");
}
