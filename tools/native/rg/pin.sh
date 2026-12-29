# The ripgrep release and Rust toolchain that Rg.framework is built from.
# Sourced by build.sh. Change all of them together, and only to releases
# published at least 7 days earlier.

# ripgrep 15.1.0, tagged 2025-10-22: the version of Alpine 3.24's ripgrep
# package (15.1.0-r0), so the native and the guest's rg can be compared
# output for output.
RG_TAG=15.1.0
RG_COMMIT=af60c2de9d85e7f3d81c78601669468cf02dabab
RG_URL=https://github.com/BurntSushi/ripgrep/archive/refs/tags/15.1.0.tar.gz
RG_SHA256=046fa01a216793b8bd2750f9d68d4ad43986eb9c0d6122600f993906012972e8

# Rust 1.100.0, released 2026-11-12, installed with the runner's rustup.
RUST_TOOLCHAIN=1.100.0
