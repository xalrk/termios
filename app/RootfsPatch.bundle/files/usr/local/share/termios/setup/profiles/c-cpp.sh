# termios-setup profile
# name: c-cpp
# summary: GCC, Clang, make, CMake, Ninja (samurai), pkg-config and gdb; LLDB optional
# packages: build-base clang cmake samurai pkgconf gdb
# optional: lldb
#
# Questions (environment variable, default):
#   TERMIOS_SETUP_LLDB  install LLDB as well as gdb  no

ccpp_questions() {
    [ -n "${TS_CC_ASKED-}" ] && return 0
    TS_CC_ASKED=1
    ts_yesno LLDB "Install LLDB as well as gdb" no
}

profile_plan() {
    ccpp_questions
    [ "$TS_LLDB" = yes ] && ts_info "also install lldb"
    return 0
}

profile_apply() {
    ccpp_questions
    [ "$TS_LLDB" = yes ] && ts_apk_add_optional lldb
    return 0
}

profile_test() {
    _d=$(mktemp -d) || return 1
    printf '#include <stdio.h>\nint main(void) { printf("hello from C\\n"); return 0; }\n' > "$_d/hello.c"
    printf '#include <iostream>\nint main() { std::cout << "hello from C++" << std::endl; }\n' > "$_d/hello.cpp"
    _rc=0
    { gcc -O2 -o "$_d/hello-gcc" "$_d/hello.c" && "$_d/hello-gcc"; } || _rc=1
    { clang -O2 -o "$_d/hello-clang" "$_d/hello.c" && "$_d/hello-clang"; } || _rc=1
    { g++ -O2 -o "$_d/hello-cpp" "$_d/hello.cpp" && "$_d/hello-cpp"; } || _rc=1
    cmake --version | head -n 1 || _rc=1
    ninja --version || _rc=1
    gdb --version | head -n 1 || _rc=1
    rm -rf "$_d"
    return $_rc
}
