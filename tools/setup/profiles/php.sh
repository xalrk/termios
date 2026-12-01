# termios-setup profile
# name: php
# summary: PHP 8.5 command line with common extensions, and Composer
# packages: php85 php85-phar php85-openssl php85-mbstring php85-curl php85-iconv php85-ctype php85-tokenizer
# optional: composer

profile_plan() {
    ts_info "also install composer when the repositories offer it"
}

profile_apply() {
    ts_apk_add_optional composer
}

profile_test() {
    php85 -r 'echo "php ", PHP_VERSION, " ", strtoupper("ok"), "\n";' || return 1
    if ts_have composer; then
        composer --version --no-interaction || return 1
    fi
    return 0
}
