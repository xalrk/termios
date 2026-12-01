# termios-setup profile
# name: ruby
# summary: Ruby and Bundler from Alpine; gems install into the home directory
# packages: ruby ruby-bundler

profile_plan() {
    ts_info "~/.profile block: GEM_HOME=~/.local/share/gem and its bin directory on PATH"
}

profile_apply() {
    ts_block "$TS_HOME/.profile" ruby <<'EOF'
export GEM_HOME="$HOME/.local/share/gem"
case ":$PATH:" in *":$GEM_HOME/bin:"*) ;; *) PATH="$PATH:$GEM_HOME/bin" ;; esac
EOF
    [ "$TS_DRY" = 1 ] || ts_own "$TS_HOME/.profile"
}

profile_test() {
    ruby -e 'puts "ruby #{RUBY_VERSION} #{[1, 2, 3].sum}"' || return 1
    gem --version || return 1
    bundle --version || return 1
}
