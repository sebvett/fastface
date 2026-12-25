# Part of run.sh: the table with the host process under valgrind, and the Rust module unstripped.
gcc -O1 -g -DFOR_VALGRIND -Wall -Wextra -std=gnu11 -rdynamic -o "$T/pam_diff_v" tests/pam_diff/pam_diff.c -ldl
(cd pam-rs && CARGO_TARGET_DIR="$T/unstripped" CARGO_PROFILE_RELEASE_STRIP=none CARGO_PROFILE_RELEASE_DEBUG=1 \
    cargo build -q --release --offline --locked)
FF_VALGRIND="$T/pam_diff_v" "$T/pam_diff" "$C" "$T/unstripped/release/libpam_fastface_rs.so" table 4
