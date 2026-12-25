# Part of run.sh. Builds the Rust module again with an option that makes it panic.
(cd pam-rs && CARGO_TARGET_DIR="$T/panic" cargo build -q --release --offline --locked --features panic-test)
P="$T/panic/release/libpam_fastface_rs.so"
"$T/pam_diff" "$P" "$P" panic 1
