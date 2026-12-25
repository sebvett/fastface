//! Turns the C headers into Rust constants (see abi_probe.c) and links libpam as the Makefile does.

use std::path::PathBuf;
use std::process::Command;
use std::{env, fs};

fn main() {
    for f in [
        "abi_probe.c",
        "../src/proto.h",
        "../src/enhanced.h",
        "../src/face_pipe.h",
        "../third_party/pam_abi.h",
    ] {
        println!("cargo:rerun-if-changed={f}");
    }
    println!("cargo:rerun-if-env-changed=CC");
    println!("cargo:rerun-if-env-changed=PAM_LIB");

    let out = PathBuf::from(env::var_os("OUT_DIR").expect("set by cargo"));
    let probe = out.join("abi_probe");
    let cc = env::var("CC").unwrap_or_else(|_| "cc".into());
    let status = Command::new(&cc)
        .args(["-std=gnu11", "-Wall", "-Wextra", "-Werror", "abi_probe.c", "-o"])
        .arg(&probe)
        .status()
        .unwrap_or_else(|e| panic!("cannot run {cc}: {e}"));
    assert!(status.success(), "abi_probe.c: src/sys.rs or src/proto.rs no longer fits the C headers");
    let printed = Command::new(&probe).output().expect("run abi_probe");
    assert!(printed.status.success(), "abi_probe failed");
    fs::write(out.join("abi.rs"), printed.stdout).expect("write abi.rs");

    let pam = env::var("PAM_LIB").unwrap_or_else(|_| "-lpam".into());
    println!("cargo:rustc-link-arg={pam}");
}
