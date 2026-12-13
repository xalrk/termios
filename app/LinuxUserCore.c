// Pure parts of the first-launch setup and of sudo (see LinuxUserCore.h).

#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "LinuxUserCore.h"

// --- User names ---

// Names of Alpine's system users and groups, and names that tools treat as
// special, which the new user may not take even when /etc/passwd lacks them.
static const char *const reserved_names[] = {
    "root", "bin", "daemon", "adm", "lp", "sync", "shutdown", "halt", "mail", "news", "uucp", "operator",
    "man", "postmaster", "cron", "ftp", "sshd", "at", "squid", "xfs", "games", "cyrus", "vpopmail", "ntp",
    "smmsp", "guest", "nobody", "nogroup", "wheel", "sys", "tty", "disk", "kmem", "floppy", "audio", "cdrom",
    "dialout", "tape", "video", "netdev", "kvm", "input", "users", "utmp", "abuild", "shadow", "ping",
    "sudo", "admin", "doas", "termios", NULL,
};

const char *linux_user_password_problem(const char *password) {
    if (password == NULL || password[0] == '\0')
        return "Choose a password: login asks for it, and doas when Administrator commands is Off.";
    size_t bytes = strlen(password);
    if (bytes > LINUX_PASSWORD_MAX_BYTES || strpbrk(password, "\r\n") != NULL)
        return "A password has at most 200 bytes and no line breaks.";
    size_t characters = 0;
    for (const unsigned char *c = (const unsigned char *) password; *c != '\0'; c++)
        if ((*c & 0xc0) != 0x80)
            characters++;
    if (characters < LINUX_PASSWORD_MIN)
        return "A password has at least 8 characters.";
    return NULL;
}

const char *linux_user_name_problem(const char *name, const char *const *existing) {
    if (name == NULL || name[0] == '\0')
        return "Enter a user name.";
    size_t length = strlen(name);
    if (length > LINUX_USER_NAME_MAX)
        return "A user name has at most 32 characters.";
    if (!((name[0] >= 'a' && name[0] <= 'z') || name[0] == '_'))
        return "A user name starts with a lower-case letter.";
    for (size_t i = 1; i < length; i++) {
        char c = name[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-'))
            return "A user name holds only lower-case letters, digits, - and _.";
    }
    if (strcmp(name, "root") == 0)
        return "root is the administrator: choose another name.";
    for (const char *const *r = reserved_names; *r != NULL; r++)
        if (strcmp(name, *r) == 0)
            return "The system uses this name: choose another one.";
    for (const char *const *e = existing; e != NULL && *e != NULL; e++)
        if (strcmp(name, *e) == 0)
            return "This system already has a user or group of this name.";
    return NULL;
}

// --- SHA-512 (FIPS 180-4) ---

struct sha512 {
    uint64_t state[8];
    uint64_t length; // bytes; enough for anything hashed here
    unsigned char block[128];
    size_t used;
};

static const uint64_t K[80] = {
    0x428a2f98d728ae22ULL, 0x7137449123ef65cdULL, 0xb5c0fbcfec4d3b2fULL, 0xe9b5dba58189dbbcULL,
    0x3956c25bf348b538ULL, 0x59f111f1b605d019ULL, 0x923f82a4af194f9bULL, 0xab1c5ed5da6d8118ULL,
    0xd807aa98a3030242ULL, 0x12835b0145706fbeULL, 0x243185be4ee4b28cULL, 0x550c7dc3d5ffb4e2ULL,
    0x72be5d74f27b896fULL, 0x80deb1fe3b1696b1ULL, 0x9bdc06a725c71235ULL, 0xc19bf174cf692694ULL,
    0xe49b69c19ef14ad2ULL, 0xefbe4786384f25e3ULL, 0x0fc19dc68b8cd5b5ULL, 0x240ca1cc77ac9c65ULL,
    0x2de92c6f592b0275ULL, 0x4a7484aa6ea6e483ULL, 0x5cb0a9dcbd41fbd4ULL, 0x76f988da831153b5ULL,
    0x983e5152ee66dfabULL, 0xa831c66d2db43210ULL, 0xb00327c898fb213fULL, 0xbf597fc7beef0ee4ULL,
    0xc6e00bf33da88fc2ULL, 0xd5a79147930aa725ULL, 0x06ca6351e003826fULL, 0x142929670a0e6e70ULL,
    0x27b70a8546d22ffcULL, 0x2e1b21385c26c926ULL, 0x4d2c6dfc5ac42aedULL, 0x53380d139d95b3dfULL,
    0x650a73548baf63deULL, 0x766a0abb3c77b2a8ULL, 0x81c2c92e47edaee6ULL, 0x92722c851482353bULL,
    0xa2bfe8a14cf10364ULL, 0xa81a664bbc423001ULL, 0xc24b8b70d0f89791ULL, 0xc76c51a30654be30ULL,
    0xd192e819d6ef5218ULL, 0xd69906245565a910ULL, 0xf40e35855771202aULL, 0x106aa07032bbd1b8ULL,
    0x19a4c116b8d2d0c8ULL, 0x1e376c085141ab53ULL, 0x2748774cdf8eeb99ULL, 0x34b0bcb5e19b48a8ULL,
    0x391c0cb3c5c95a63ULL, 0x4ed8aa4ae3418acbULL, 0x5b9cca4f7763e373ULL, 0x682e6ff3d6b2b8a3ULL,
    0x748f82ee5defb2fcULL, 0x78a5636f43172f60ULL, 0x84c87814a1f0ab72ULL, 0x8cc702081a6439ecULL,
    0x90befffa23631e28ULL, 0xa4506cebde82bde9ULL, 0xbef9a3f7b2c67915ULL, 0xc67178f2e372532bULL,
    0xca273eceea26619cULL, 0xd186b8c721c0c207ULL, 0xeada7dd6cde0eb1eULL, 0xf57d4f7fee6ed178ULL,
    0x06f067aa72176fbaULL, 0x0a637dc5a2c898a6ULL, 0x113f9804bef90daeULL, 0x1b710b35131c471bULL,
    0x28db77f523047d84ULL, 0x32caab7b40c72493ULL, 0x3c9ebe0a15c9bebcULL, 0x431d67c49c100d4cULL,
    0x4cc5d4becb3e42b6ULL, 0x597f299cfc657e2aULL, 0x5fcb6fab3ad6faecULL, 0x6c44198c4a475817ULL,
};

#define ROTR(x, n) (((x) >> (n)) | ((x) << (64 - (n))))

static void sha512_block(struct sha512 *c, const unsigned char *p) {
    uint64_t w[80];
    for (int i = 0; i < 16; i++) {
        w[i] = 0;
        for (int j = 0; j < 8; j++)
            w[i] = (w[i] << 8) | p[i * 8 + j];
    }
    for (int i = 16; i < 80; i++) {
        uint64_t s0 = ROTR(w[i - 15], 1) ^ ROTR(w[i - 15], 8) ^ (w[i - 15] >> 7);
        uint64_t s1 = ROTR(w[i - 2], 19) ^ ROTR(w[i - 2], 61) ^ (w[i - 2] >> 6);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint64_t a = c->state[0], b = c->state[1], cc = c->state[2], d = c->state[3];
    uint64_t e = c->state[4], f = c->state[5], g = c->state[6], h = c->state[7];
    for (int i = 0; i < 80; i++) {
        uint64_t t1 = h + (ROTR(e, 14) ^ ROTR(e, 18) ^ ROTR(e, 41)) + ((e & f) ^ (~e & g)) + K[i] + w[i];
        uint64_t t2 = (ROTR(a, 28) ^ ROTR(a, 34) ^ ROTR(a, 39)) + ((a & b) ^ (a & cc) ^ (b & cc));
        h = g; g = f; f = e; e = d + t1;
        d = cc; cc = b; b = a; a = t1 + t2;
    }
    c->state[0] += a; c->state[1] += b; c->state[2] += cc; c->state[3] += d;
    c->state[4] += e; c->state[5] += f; c->state[6] += g; c->state[7] += h;
}

static void sha512_init(struct sha512 *c) {
    static const uint64_t initial[8] = {
        0x6a09e667f3bcc908ULL, 0xbb67ae8584caa73bULL, 0x3c6ef372fe94f82bULL, 0xa54ff53a5f1d36f1ULL,
        0x510e527fade682d1ULL, 0x9b05688c2b3e6c1fULL, 0x1f83d9abfb41bd6bULL, 0x5be0cd19137e2179ULL,
    };
    memcpy(c->state, initial, sizeof(initial));
    c->length = 0;
    c->used = 0;
}

static void sha512_add(struct sha512 *c, const void *data, size_t length) {
    const unsigned char *p = data;
    c->length += length;
    while (length > 0) {
        size_t n = sizeof(c->block) - c->used;
        if (n > length)
            n = length;
        memcpy(c->block + c->used, p, n);
        c->used += n;
        p += n;
        length -= n;
        if (c->used == sizeof(c->block)) {
            sha512_block(c, c->block);
            c->used = 0;
        }
    }
}

static void sha512_finish(struct sha512 *c, unsigned char digest[64]) {
    uint64_t bits = c->length * 8;
    unsigned char pad = 0x80;
    sha512_add(c, &pad, 1);
    pad = 0;
    while (c->used != 112)
        sha512_add(c, &pad, 1);
    unsigned char tail[16] = {0};
    for (int i = 0; i < 8; i++)
        tail[15 - i] = (unsigned char) (bits >> (8 * i));
    sha512_add(c, tail, sizeof(tail));
    for (int i = 0; i < 8; i++)
        for (int j = 0; j < 8; j++)
            digest[i * 8 + j] = (unsigned char) (c->state[i] >> (56 - 8 * j));
    memset(c, 0, sizeof(*c));
}

void linux_sha512(const void *data, size_t length, unsigned char digest[64]) {
    struct sha512 c;
    sha512_init(&c);
    sha512_add(&c, data, length);
    sha512_finish(&c, digest);
}

// --- SHA-512 crypt (the "Unix crypt using SHA-256 and SHA-512" specification) ---

static const char crypt_alphabet[] = "./0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";

static char *b64_from_24bit(char *p, unsigned b2, unsigned b1, unsigned b0, int n) {
    unsigned w = (b2 << 16) | (b1 << 8) | b0;
    while (n-- > 0) {
        *p++ = crypt_alphabet[w & 0x3f];
        w >>= 6;
    }
    return p;
}

static bool salt_char(char c) {
    return c != '\0' && strchr(crypt_alphabet, c) != NULL;
}

char *linux_sha512_crypt(const char *password, const char *salt, unsigned rounds, char *out, size_t size) {
    if (password == NULL || salt == NULL || out == NULL || size < LINUX_CRYPT_MAX)
        return NULL;
    size_t salt_length = 0;
    while (salt_length < 16 && salt_char(salt[salt_length]))
        salt_length++;
    if (salt_length == 0)
        return NULL;
    bool custom_rounds = rounds != 0;
    if (rounds == 0)
        rounds = 5000;
    if (rounds < 1000)
        rounds = 1000;
    if (rounds > 999999999)
        rounds = 999999999;
    size_t key_length = strlen(password);
    unsigned char a[64], b[64], dp[64], ds[64];
    struct sha512 c;

    sha512_init(&c);
    sha512_add(&c, password, key_length);
    sha512_add(&c, salt, salt_length);
    sha512_add(&c, password, key_length);
    sha512_finish(&c, b);

    sha512_init(&c);
    sha512_add(&c, password, key_length);
    sha512_add(&c, salt, salt_length);
    size_t n;
    for (n = key_length; n > 64; n -= 64)
        sha512_add(&c, b, 64);
    sha512_add(&c, b, n);
    for (n = key_length; n > 0; n >>= 1) {
        if (n & 1)
            sha512_add(&c, b, 64);
        else
            sha512_add(&c, password, key_length);
    }
    sha512_finish(&c, a);

    sha512_init(&c);
    for (n = 0; n < key_length; n++)
        sha512_add(&c, password, key_length);
    sha512_finish(&c, dp);
    // P: key_length bytes of DP repeated.
    unsigned char p_bytes[256];
    unsigned char *p_seq = key_length <= sizeof(p_bytes) ? p_bytes : NULL;
    if (p_seq == NULL)
        return NULL; // passwords longer than 256 bytes are refused
    for (n = 0; n < key_length; n++)
        p_seq[n] = dp[n % 64];

    sha512_init(&c);
    for (n = 0; n < 16u + a[0]; n++)
        sha512_add(&c, salt, salt_length);
    sha512_finish(&c, ds);
    unsigned char s_seq[16];
    for (n = 0; n < salt_length; n++)
        s_seq[n] = ds[n];

    for (unsigned r = 0; r < rounds; r++) {
        sha512_init(&c);
        if (r & 1)
            sha512_add(&c, p_seq, key_length);
        else
            sha512_add(&c, a, 64);
        if (r % 3)
            sha512_add(&c, s_seq, salt_length);
        if (r % 7)
            sha512_add(&c, p_seq, key_length);
        if (r & 1)
            sha512_add(&c, a, 64);
        else
            sha512_add(&c, p_seq, key_length);
        sha512_finish(&c, a);
    }

    int written = custom_rounds ?
        snprintf(out, size, "$6$rounds=%u$%.*s$", rounds, (int) salt_length, salt) :
        snprintf(out, size, "$6$%.*s$", (int) salt_length, salt);
    if (written < 0 || (size_t) written + 87 > size)
        return NULL;
    char *p = out + written;
    static const unsigned char order[21][3] = {
        {0, 21, 42}, {22, 43, 1}, {44, 2, 23}, {3, 24, 45}, {25, 46, 4}, {47, 5, 26}, {6, 27, 48},
        {28, 49, 7}, {50, 8, 29}, {9, 30, 51}, {31, 52, 10}, {53, 11, 32}, {12, 33, 54}, {34, 55, 13},
        {56, 14, 35}, {15, 36, 57}, {37, 58, 16}, {59, 17, 38}, {18, 39, 60}, {40, 61, 19}, {62, 20, 41},
    };
    for (int i = 0; i < 21; i++)
        p = b64_from_24bit(p, a[order[i][0]], a[order[i][1]], a[order[i][2]], 4);
    p = b64_from_24bit(p, 0, 0, a[63], 2);
    *p = '\0';
    memset(a, 0, sizeof(a));
    memset(b, 0, sizeof(b));
    memset(dp, 0, sizeof(dp));
    memset(p_bytes, 0, sizeof(p_bytes));
    return out;
}

void linux_crypt_salt(const unsigned char random[12], char salt[17]) {
    char *p = salt;
    for (int i = 0; i < 12; i += 3)
        p = b64_from_24bit(p, random[i], random[i + 1], random[i + 2], 4);
    *p = '\0';
}

// --- sudo ---

static bool root_user(const char *user) {
    return strcmp(user, "root") == 0 || strcmp(user, "0") == 0 || strcmp(user, "#0") == 0;
}

struct sudo_args sudo_parse(int argc, char *const *argv) {
    struct sudo_args args = {.mode = SUDO_COMMAND, .command = argc};
    int i = 1;
    for (; i < argc; i++) {
        const char *arg = argv[i];
        if (strcmp(arg, "--") == 0) {
            i++;
            break;
        }
        if (arg[0] != '-' || arg[1] == '\0')
            break;
        if (arg[1] == '-') {
            if (strcmp(arg, "--help") == 0)
                args.mode = SUDO_HELP;
            else if (strcmp(arg, "--version") == 0)
                args.mode = SUDO_VERSION;
            else if (strcmp(arg, "--login") == 0)
                args.mode = SUDO_LOGIN;
            else if (strcmp(arg, "--shell") == 0)
                args.mode = SUDO_SHELL;
            else if (strcmp(arg, "--non-interactive") == 0)
                args.non_interactive = true;
            else if (strncmp(arg, "--user=", 7) == 0) {
                if (!root_user(arg + 7)) {
                    args.mode = SUDO_USAGE;
                    args.error = "only root is supported (-u root)";
                    return args;
                }
            } else {
                args.mode = SUDO_USAGE;
                args.error = "unknown option";
                return args;
            }
            if (args.mode == SUDO_HELP || args.mode == SUDO_VERSION)
                return args;
            continue;
        }
        for (const char *o = arg + 1; *o != '\0'; o++) {
            switch (*o) {
            case 'h': args.mode = SUDO_HELP; return args;
            case 'V': args.mode = SUDO_VERSION; return args;
            case 'i': args.mode = SUDO_LOGIN; break;
            case 's': args.mode = SUDO_SHELL; break;
            case 'n': args.non_interactive = true; break;
            case 'l': args.mode = SUDO_LIST; break;
            case 'k': case 'K': case 'v':
                if (*o != 'v')
                    args.drop_grant = true;
                if (args.mode == SUDO_COMMAND)
                    args.mode = SUDO_NOTHING;
                break;
            case 'E': case 'H': case 'P': case 'S': break;
            case 'u': {
                const char *user = o[1] != '\0' ? o + 1 : (i + 1 < argc ? argv[++i] : NULL);
                if (user == NULL) {
                    args.mode = SUDO_USAGE;
                    args.error = "option -u needs a user";
                    return args;
                }
                if (!root_user(user)) {
                    args.mode = SUDO_USAGE;
                    args.error = "only root is supported (-u root)";
                    return args;
                }
                o += strlen(o) - 1; // the rest of this word was the user
                break;
            }
            default:
                args.mode = SUDO_USAGE;
                args.error = "unknown option";
                return args;
            }
        }
    }
    args.command = i;
    if (args.mode == SUDO_NOTHING && i < argc) {
        // sudo -k COMMAND drops the stored approval, then runs COMMAND.
        args.mode = SUDO_COMMAND;
    }
    if (args.mode == SUDO_COMMAND && i >= argc) {
        args.mode = SUDO_USAGE;
        args.error = "no command given";
    }
    return args;
}

bool sudo_env_kept(const char *variable) {
    static const char *const kept[] = {
        "TERM=", "COLORTERM=", "COLORFGBG=", "LANG=", "LANGUAGE=", "TZ=", "COLUMNS=", "LINES=", "DISPLAY=",
        "TERM_PROGRAM=", "TERM_PROGRAM_VERSION=", NULL,
    };
    if (variable == NULL)
        return false;
    for (const char *const *k = kept; *k != NULL; k++)
        if (strncmp(variable, *k, strlen(*k)) == 0)
            return true;
    // LC_ALL, LC_CTYPE and the other locale categories.
    return strncmp(variable, "LC_", 3) == 0 && strchr(variable, '=') != NULL &&
            strspn(variable + 3, "ABCDEFGHIJKLMNOPQRSTUVWXYZ_") == (size_t) (strchr(variable, '=') - variable - 3);
}

static bool display_command(int argc, char *const *argv, char *out, size_t size) {
    size_t used = 0;
    bool cut = false;
#define PUT(c) do { if (used + 1 < size) out[used++] = (c); else cut = true; } while (0)
    for (int i = 0; i < argc && !cut; i++) {
        const char *arg = argv[i];
        if (i > 0)
            PUT(' ');
        bool quote = arg[0] == '\0' || strpbrk(arg, " \t'\"\\$`!*?[]{}()<>|&;#~") != NULL;
        if (quote)
            PUT('\'');
        for (const unsigned char *p = (const unsigned char *) arg; *p != '\0' && !cut; p++) {
            if (*p < 0x20 || *p == 0x7f) {
                char hex[5];
                snprintf(hex, sizeof(hex), "\\x%02x", *p);
                for (int h = 0; h < 4; h++)
                    PUT(hex[h]);
            } else if (*p == '\'' && quote) {
                PUT('\''); PUT('\\'); PUT('\''); PUT('\'');
            } else {
                PUT((char) *p);
            }
        }
        if (quote)
            PUT('\'');
    }
#undef PUT
    if (cut && size >= 4) {
        used = used < size - 4 ? used : size - 4;
        memcpy(out + used, "...", 3);
        used += 3;
    }
    out[used] = '\0';
    return !cut;
}

char *sudo_display_command(int argc, char *const *argv, char *out, size_t size) {
    if (out != NULL && size > 0)
        display_command(argc, argv, out, size);
    return out;
}

bool sudo_display_command_whole(int argc, char *const *argv, char *out, size_t size) {
    if (out == NULL || size == 0)
        return false;
    if (display_command(argc, argv, out, size))
        return true;
    out[0] = '\0';
    return false;
}
