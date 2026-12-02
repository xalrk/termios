// [T-ish-offload-path-scope] OpenMinis#288 — unit test for native_offload_policy.
//
// Imported from OpenMinis 72dd6aaa. Run: make test-arm64-upstream.
//
// Compiles the header-only policy — no kernel, no emulator — so it runs on
// the host in well under a second.

#include "kernel/native_offload_policy.h"

#include <stdio.h>
#include <string.h>

static int failures = 0;
static void check(const char *label, bool actual, bool expected) {
    if (actual == expected) {
        printf("  ✅ %s\n", label);
    } else {
        printf("  ❌ %s — expected %s, got %s\n", label,
               expected ? "true" : "false", actual ? "true" : "false");
        failures++;
    }
}

// Build a packed exec envp ("A=1\0B=2\0\0") from a NULL-terminated list.
static const char *packed(char *buf, size_t cap, const char *const *vars) {
    size_t off = 0;
    for (; *vars; vars++) {
        size_t n = strlen(*vars) + 1;
        if (off + n + 1 > cap) break;
        memcpy(buf + off, *vars, n);
        off += n;
    }
    buf[off] = '\0';
    return buf;
}

int main(void) {
    printf("▶️  1. system bin paths are still offloaded (VideoToolbox keeps working)\n");
    check("/usr/bin/ffmpeg",        native_offload_path_allowed("ffmpeg", "/usr/bin/ffmpeg"), true);
    check("/usr/local/bin/ffmpeg",  native_offload_path_allowed("ffmpeg", "/usr/local/bin/ffmpeg"), true);
    check("/bin/ffmpeg",            native_offload_path_allowed("ffmpeg", "/bin/ffmpeg"), true);
    check("/usr/bin/ffprobe",       native_offload_path_allowed("ffprobe", "/usr/bin/ffprobe"), true);

    printf("\n▶️  2. the reported bug: user-supplied ffmpeg is no longer hijacked\n");
    check("./ffmpeg",               native_offload_path_allowed("ffmpeg", "./ffmpeg"), false);
    check("../ffmpeg",              native_offload_path_allowed("ffmpeg", "../ffmpeg"), false);
    check("bare ffmpeg (relative)", native_offload_path_allowed("ffmpeg", "ffmpeg"), false);
    check("bin/ffmpeg (relative)",  native_offload_path_allowed("ffmpeg", "bin/ffmpeg"), false);
    check("/tmp/ffmpeg",            native_offload_path_allowed("ffmpeg", "/tmp/ffmpeg"), false);
    check("/tmp/build/ffmpeg",      native_offload_path_allowed("ffmpeg", "/tmp/build/ffmpeg"), false);
    check("/root/ffmpeg",           native_offload_path_allowed("ffmpeg", "/root/ffmpeg"), false);
    check("/var/minis/workspace/x/ffmpeg",
          native_offload_path_allowed("ffmpeg", "/var/minis/workspace/x/ffmpeg"), false);
    check("/opt/bin/ffmpeg",        native_offload_path_allowed("ffmpeg", "/opt/bin/ffmpeg"), false);

    printf("\n▶️  3. near-misses must not match\n");
    // sbin is deliberately excluded (see native_offload_policy.c).
    check("/usr/local/sbin/ffmpeg", native_offload_path_allowed("ffmpeg", "/usr/local/sbin/ffmpeg"), false);
    check("/usr/sbin/ffmpeg",       native_offload_path_allowed("ffmpeg", "/usr/sbin/ffmpeg"), false);
    // No normalisation: these run the user's file, the safe direction.
    check("/usr/bin/../../tmp/ffmpeg",
          native_offload_path_allowed("ffmpeg", "/usr/bin/../../tmp/ffmpeg"), false);
    check("/usr//bin/ffmpeg",       native_offload_path_allowed("ffmpeg", "/usr//bin/ffmpeg"), false);
    check("/usr/bin/sub/ffmpeg",    native_offload_path_allowed("ffmpeg", "/usr/bin/sub/ffmpeg"), false);
    // Prefix/suffix collisions on the name itself.
    check("/usr/bin/ffmpeg2",       native_offload_path_allowed("ffmpeg", "/usr/bin/ffmpeg2"), false);
    check("/usr/bin/xffmpeg",       native_offload_path_allowed("ffmpeg", "/usr/bin/xffmpeg"), false);
    check("/usr/binffmpeg",         native_offload_path_allowed("ffmpeg", "/usr/binffmpeg"), false);
    // A generic name claimed at the OTHER generic name's path.
    check("ffprobe at /usr/bin/ffmpeg",
          native_offload_path_allowed("ffprobe", "/usr/bin/ffmpeg"), false);

    printf("\n▶️  4. Minis-only offloads are unchanged (no real binary to protect)\n");
    check("apple-photos from anywhere",
          native_offload_path_allowed("apple-photos", "/tmp/apple-photos"), true);
    check("minis-open relative",
          native_offload_path_allowed("minis-open", "./minis-open"), true);
    check("apple-* is not generic", native_offload_name_is_generic("apple-photos"), false);
    check("ffmpeg IS generic",      native_offload_name_is_generic("ffmpeg"), true);
    check("ffprobe IS generic",     native_offload_name_is_generic("ffprobe"), true);

    printf("\n▶️  5. env escape hatch\n");
    char buf[512];
    const char *none[] = {"PATH=/usr/bin", "HOME=/root", NULL};
    const char *minis[] = {"PATH=/usr/bin", "MINIS_NO_FFMPEG_OFFLOAD=1", NULL};
    const char *generic[] = {"NO_OFFLOAD=1", "PATH=/usr/bin", NULL};
    const char *zero[] = {"MINIS_NO_FFMPEG_OFFLOAD=0", NULL};
    const char *prefix[] = {"MINIS_NO_FFMPEG_OFFLOAD=10", "XNO_OFFLOAD=1", NULL};
    check("no flag -> offload stays on",
          native_offload_env_disabled("ffmpeg", packed(buf, sizeof buf, none)), false);
    check("MINIS_NO_FFMPEG_OFFLOAD=1 disables ffmpeg",
          native_offload_env_disabled("ffmpeg", packed(buf, sizeof buf, minis)), true);
    check("NO_OFFLOAD=1 disables ffmpeg",
          native_offload_env_disabled("ffmpeg", packed(buf, sizeof buf, generic)), true);
    check("…and ffprobe",
          native_offload_env_disabled("ffprobe", packed(buf, sizeof buf, minis)), true);
    check("=0 does NOT disable",
          native_offload_env_disabled("ffmpeg", packed(buf, sizeof buf, zero)), false);
    check("=10 / XNO_OFFLOAD do NOT disable (exact match only)",
          native_offload_env_disabled("ffmpeg", packed(buf, sizeof buf, prefix)), false);
    // Minis-only offloads ARE the command; turning them off would break them.
    check("NO_OFFLOAD=1 leaves apple-photos alone",
          native_offload_env_disabled("apple-photos", packed(buf, sizeof buf, generic)), false);
    check("NULL envp is safe",      native_offload_env_disabled("ffmpeg", NULL), false);
    char empty[1] = {'\0'};
    check("empty envp is safe",     native_offload_env_disabled("ffmpeg", empty), false);

    printf("\n▶️  6. defensive inputs\n");
    check("NULL path",              native_offload_path_allowed("ffmpeg", NULL), false);
    check("NULL name",              native_offload_path_allowed(NULL, "/usr/bin/ffmpeg"), false);
    check("NULL name not generic",  native_offload_name_is_generic(NULL), false);

    printf("\n▶️  7. guest paths handed to native programs\n");
    size_t at = 0;
#define KIND(arg, kind, pre) (native_offload_split_arg(arg, &at) == (kind) && at == (pre))
    check("option kept",            KIND("-i", NATIVE_ARG_KEEP, 0), true);
    check("flags kept",             KIND("-vvv", NATIVE_ARG_KEEP, 0), true);
    check("-o4 kept",               KIND("-o4", NATIVE_ARG_KEEP, 0), true);
    check("long option kept",       KIND("--threads", NATIVE_ARG_KEEP, 0), true);
    check("URL kept",               KIND("https://x/y", NATIVE_ARG_KEEP, 0), true);
    check("empty kept",             KIND("", NATIVE_ARG_KEEP, 0), true);
    check("word",                   KIND("in.mp4", NATIVE_ARG_WORD, 0), true);
    check("absolute",               KIND("/mnt/a", NATIVE_ARG_ABSOLUTE, 0), true);
    check("relative",               KIND("a/b", NATIVE_ARG_RELATIVE, 0), true);
    check(".. is a path",           KIND("..", NATIVE_ARG_RELATIVE, 0), true);
    check("not a scheme: a path",   KIND("/x://y", NATIVE_ARG_ABSOLUTE, 0), true);
    check("-o/abs",                 KIND("-o/private/x", NATIVE_ARG_ABSOLUTE, 2), true);
    check("-o../rel",               KIND("-o../../x", NATIVE_ARG_RELATIVE, 2), true);
    check("-o..",                   KIND("-o..", NATIVE_ARG_RELATIVE, 2), true);
    check("-ifile..: kept whole",   KIND("-ifile", NATIVE_ARG_KEEP, 0), true);
    check("--out=/abs",             KIND("--out=/x", NATIVE_ARG_ABSOLUTE, 6), true);
    check("-k=rel",                 KIND("-k=a/b", NATIVE_ARG_RELATIVE, 3), true);
    check("--k=4: a word",          KIND("--threads=4", NATIVE_ARG_WORD, 10), true);
    check("--url=https://",         KIND("--url=https://x", NATIVE_ARG_KEEP, 6), true);
    check("--in=file:///abs",       KIND("--in=file:///x", NATIVE_ARG_ABSOLUTE, 12), true);
    check("file:///abs",            KIND("file:///x", NATIVE_ARG_ABSOLUTE, 7), true);
    check("FILE:/abs",              KIND("FILE:/x", NATIVE_ARG_ABSOLUTE, 5), true);
    check("file://localhost/abs",   KIND("file://localhost/x", NATIVE_ARG_ABSOLUTE, 16), true);
    check("file:rel",               KIND("file:a", NATIVE_ARG_RELATIVE, 5), true);
    check("file://host refused",    KIND("file://server/x", NATIVE_ARG_REFUSE, 0), true);
    check("file: alone refused",    KIND("file:", NATIVE_ARG_REFUSE, 5), true);
    check("movie=../x is a path",   KIND("movie=../../x", NATIVE_ARG_RELATIVE, 0), true);
    check("concat:/abs is a path",  KIND("concat:/private/x", NATIVE_ARG_RELATIVE, 0), true);
    check("subtitles=/x is a path", KIND("subtitles=/x", NATIVE_ARG_RELATIVE, 0), true);
    check("fps=30000/1001 a path",  KIND("fps=30000/1001", NATIVE_ARG_RELATIVE, 0), true);
    check("dot dot component",      native_offload_has_dot_dot("a/../b"), true);
    check("leading dot dot",        native_offload_has_dot_dot("../b"), true);
    check("trailing dot dot",       native_offload_has_dot_dot("a/.."), true);
    check("dots in a name",         native_offload_has_dot_dot("a..b/c..."), false);
    check("resolved: host path",    native_offload_path_action(NATIVE_ARG_RELATIVE, 0) == NATIVE_ARG_HOST_PATH, true);
    check("a word to nothing: text", native_offload_path_action(NATIVE_ARG_WORD, -2) == NATIVE_ARG_PASS, true);
    check("a path to nothing: refused", native_offload_path_action(NATIVE_ARG_RELATIVE, -2) == NATIVE_ARG_REFUSE_RUN, true);
    check("absolute to nothing: refused", native_offload_path_action(NATIVE_ARG_ABSOLUTE, -2) == NATIVE_ARG_REFUSE_RUN, true);
    char parent[64];
    const char *leaf = NULL;
    check("split /a/b",             native_offload_split_leaf("/a/b", parent, sizeof parent, &leaf) &&
                                    !strcmp(parent, "/a") && !strcmp(leaf, "b"), true);
    check("split /b",               native_offload_split_leaf("/b", parent, sizeof parent, &leaf) &&
                                    !strcmp(parent, "/") && !strcmp(leaf, "b"), true);
    check("split refuses /a/..",    native_offload_split_leaf("/a/..", parent, sizeof parent, &leaf), false);
    check("split refuses /a/",      native_offload_split_leaf("/a/", parent, sizeof parent, &leaf), false);
    check("split refuses relative", native_offload_split_leaf("a", parent, sizeof parent, &leaf), false);
    check("split refuses too long", native_offload_split_leaf("/aaaaaaaa/b", parent, 4, &leaf), false);
    char out[16];
    check("join",                   native_offload_join(out, sizeof out, "/h/d", "f") && !strcmp(out, "/h/d/f"), true);
    check("join at /",              native_offload_join(out, sizeof out, "/", "f") && !strcmp(out, "/f"), true);
    check("join too long",          native_offload_join(out, 6, "/h/d", "f"), false);

    printf("\n▶️  programs that declare their path arguments\n");
    check("text: ratio",            native_offload_text_allowed("30000/1001"), true);
    check("text: scale filter",     native_offload_text_allowed("scale=iw/2:ih/2"), true);
    check("text: fps filter",       native_offload_text_allowed("fps=30000/1001"), true);
    check("text: a word",           native_offload_text_allowed("copy"), true);
    check("text: an option",        native_offload_text_allowed("-c:v"), true);
    check("text: a URL",            native_offload_text_allowed("https://example.invalid/a/../b"), true);
    check("text: dots in a name",   native_offload_text_allowed("a..b"), true);
    check("text: absolute",         native_offload_text_allowed("/etc/x"), false);
    check("text: movie=/abs",       native_offload_text_allowed("movie=/etc/x"), false);
    check("text: concat:/abs",      native_offload_text_allowed("concat:/etc/x"), false);
    check("text: movie=../x",       native_offload_text_allowed("movie=../x"), false);
    check("text: a/../b",           native_offload_text_allowed("a/../b"), false);
    check("text: ..",               native_offload_text_allowed(".."), false);
    check("text: -o/abs",           native_offload_text_allowed("-o/etc/x"), false);
    check("text: -o../x",           native_offload_text_allowed("-o../x"), false);
    check("text: --k=/abs",         native_offload_text_allowed("--k=/x"), false);
    check("text: file:x",           native_offload_text_allowed("file:x"), false);
    check("text: quoted abs",       native_offload_text_allowed("drawtext=fontfile='/x'"), false);
    {
        const char *const options[] = {"-i", "--out", NULL};
        const int positions[] = {-1, 2};
        const char *const av[] = {"prog", "-i", "in", "x", "--out=o", "--outer=z", "last"};
        int ac = 7;
        size_t pre;
#define DECL(i) native_offload_arg_declared(options, positions, 2, ac, av, i, &pre)
        check("decl: -i itself is not", DECL(1), false);
        check("decl: after -i",         DECL(2) && pre == 0, true);
        check("decl: position 2",       DECL(2), true);
        check("decl: plain value",      DECL(3), false);
        check("decl: --out=",           DECL(4) && pre == 6, true);
        check("decl: --outer= is not",  DECL(5), false);
        check("decl: the last",         DECL(6) && pre == 0, true);
#undef DECL
    }

    printf("\n▶️  URLs naming the phone's device services\n");
    check("tcp loopback",           native_offload_arg_names_device("tcp://127.0.0.1:9000", NULL, 0), true);
    check("127.1 shorthand",        native_offload_arg_names_device("http://127.1/", NULL, 0), true);
    check("hex loopback",           native_offload_arg_names_device("http://0x7f000001/x", NULL, 0), true);
    check("localhost",              native_offload_arg_names_device("http://LocalHost./x", NULL, 0), true);
    check("user@localhost",         native_offload_arg_names_device("rtsp://u:p@localhost:554/s", NULL, 0), true);
    check("v6 loopback",            native_offload_arg_names_device("http://[::1]:8080/", NULL, 0), true);
    check("v4-mapped loopback",     native_offload_arg_names_device("http://[::ffff:127.0.0.1]/", NULL, 0), true);
    check("link-local v6 scope",    native_offload_arg_names_device("http://[fe80::1%25lo0]/", NULL, 0), true);
    check("link-local v4",          native_offload_arg_names_device("http://169.254.1.2/", NULL, 0), true);
    check("VPN subnet",             native_offload_arg_names_device("tcp://10.7.0.1:1234", NULL, 0), true);
    check("device port any host",   native_offload_arg_names_device("tcp://example.invalid:62078", NULL, 0), true);
    check("inside a filter",        native_offload_arg_names_device("movie=tcp\\://127.0.0.1\\:62078", NULL, 0), true);
    check("in an option value",     native_offload_arg_names_device("--url=http://127.0.0.1/x", NULL, 0), true);
    check("LAN host",               native_offload_arg_names_device("http://192.168.1.5:8000/x", NULL, 0), false);
    check("public host",            native_offload_arg_names_device("https://example.invalid/a", NULL, 0), false);
    check("other 10.x",             native_offload_arg_names_device("http://10.8.0.1/", NULL, 0), false);
    check("no URL",                 native_offload_arg_names_device("scale=iw/2:ih/2", NULL, 0), false);
    check("@ is a separator",       native_offload_text_allowed("@/etc/list"), false);
    check("port with a plus",       native_offload_arg_names_device("tcp://192.168.1.23:+62078", NULL, 0), true);
    check("port with spaces",       native_offload_arg_names_device("tcp://192.168.1.23: 62078", NULL, 0), true);
    check("port with zeros, junk",  native_offload_arg_names_device("tcp://h:0062078x", NULL, 0), true);
    check("port past 16 bits",      native_offload_arg_names_device("tcp://h:127614", NULL, 0), true);
    check("negative port",          native_offload_arg_names_device("tcp://h:-3458", NULL, 0), true);
    {
        struct net_policy_addr wifi = {.family = AF_INET, .bytes = {192, 168, 1, 23}};
        check("the phone's own address", native_offload_arg_names_device("http://192.168.1.23:8000/", &wifi, 1), true);
        check("another LAN host",       native_offload_arg_names_device("http://192.168.1.24:8000/", &wifi, 1), false);
    }

    printf("\n%s\n", failures == 0 ? "✅ ALL PASSED" : "❌ FAILURES");
    return failures == 0 ? 0 : 1;
}
