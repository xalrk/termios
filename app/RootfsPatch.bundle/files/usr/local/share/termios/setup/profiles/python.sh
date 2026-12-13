# termios setup profile
# name: python
# summary: Python 3, pip inside a virtual environment, and uv from Alpine
# packages: python3 py3-pip
# optional: uv
#
# Questions (environment variable, default):
#   TERMIOS_SETUP_PY_VENV  virtual environment to create (empty for none)  ~/.venv
#   TERMIOS_SETUP_PY_UV    install uv                                      yes
#
# Alpine marks its Python as externally managed, so pip refuses to install
# into the system; install into the virtual environment instead.

python_questions() {
    [ -n "${TS_PY_ASKED-}" ] && return 0
    TS_PY_ASKED=1
    ts_ask PY_VENV "Virtual environment to create (empty for none)" "$TS_HOME/.venv"
    ts_yesno PY_UV "Install uv" yes
}

profile_plan() {
    python_questions
    [ -n "$TS_PY_VENV" ] && ts_info "virtual environment $TS_PY_VENV (activate: . $TS_PY_VENV/bin/activate, or the alias venv)"
    [ "$TS_PY_UV" = yes ] && ts_info "uv from Alpine; UV_PYTHON_DOWNLOADS=never keeps uv on Alpine's Python"
    return 0
}

profile_apply() {
    python_questions
    [ "$TS_PY_UV" = yes ] && ts_apk_add_optional uv
    if [ -n "$TS_PY_VENV" ]; then
        if [ -x "$TS_PY_VENV/bin/python" ]; then
            ts_info "virtual environment exists: $TS_PY_VENV"
        else
            ts_user_do "$TS_PY_VENV" python3 -m venv "$TS_PY_VENV" || return 1
            ts_own "$TS_PY_VENV"
        fi
        ts_block "$TS_HOME/.shrc" python <<EOF
alias venv='. "$TS_PY_VENV/bin/activate"'
EOF
    fi
    ts_block "$TS_HOME/.profile" python <<'EOF'
# uv: use Alpine's Python; prebuilt CPython downloads target glibc.
export UV_PYTHON_DOWNLOADS=never
EOF
    [ "$TS_DRY" = 1 ] || ts_own "$TS_HOME/.profile" "$TS_HOME/.shrc"
    return 0
}

profile_test() {
    python3 -c 'import ssl, sqlite3, json, ctypes; print("python", __import__("sys").version.split()[0], ssl.OPENSSL_VERSION)' || return 1
    _venv=${TERMIOS_SETUP_PY_VENV-$TS_HOME/.venv}
    if [ -n "$_venv" ]; then
        "$_venv/bin/python" -m pip --version || return 1
    fi
    if ts_have uv; then
        uv --version || return 1
    fi
    return 0
}
