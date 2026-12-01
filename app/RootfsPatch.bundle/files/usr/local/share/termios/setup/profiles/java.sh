# termios setup profile
# name: java
# summary: OpenJDK 21 (LTS) JDK from Alpine
# packages: openjdk21-jdk
#
# Other releases are packaged as openjdk17-jdk and openjdk25-jdk.

profile_plan() {
    ts_info "~/.profile block: JAVA_HOME=/usr/lib/jvm/default-jvm"
}

profile_apply() {
    ts_block "$TS_HOME/.profile" java <<'EOF'
export JAVA_HOME=/usr/lib/jvm/default-jvm
case ":$PATH:" in *":$JAVA_HOME/bin:"*) ;; *) PATH="$PATH:$JAVA_HOME/bin" ;; esac
EOF
    [ "$TS_DRY" = 1 ] || ts_own "$TS_HOME/.profile"
}

profile_test() {
    _bin=/usr/lib/jvm/default-jvm/bin
    "$_bin/java" -version || return 1
    _d=$(mktemp -d) || return 1
    printf 'public class Hello { public static void main(String[] a) { System.out.println("hello from Java " + Runtime.version()); } }\n' > "$_d/Hello.java"
    "$_bin/javac" -d "$_d" "$_d/Hello.java" && "$_bin/java" -cp "$_d" Hello
    _rc=$?
    rm -rf "$_d"
    return $_rc
}
