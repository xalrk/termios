# End-to-end tests of termios jobd and termios job, run as separate processes.

import ast
import json
import os
import re
import signal
import subprocess
import time
import unittest

from helpers import DEFAULT_PATH, HERE, JOB, PY, SpoolTest, jobd_module, load_json, read_text, scaled


def alive(pid):
    try:
        os.kill(pid, 0)
        return True
    except ProcessLookupError:
        return False
    except PermissionError:
        return True


def zombie_or_gone(pid):
    if not alive(pid):
        return True
    try:
        with open("/proc/%d/stat" % pid) as f:
            return f.read().rsplit(")", 1)[1].split()[0] == "Z"
    except OSError:
        return True


class Basics(SpoolTest):
    def test_run_capture_and_result(self):
        jid = self.add("--label", "greeting", "--env", "WHO=world", "--", "sh", "-c",
                       'echo "hello $WHO"; echo oops >&2; echo "$TERMIOS_JOB_ID"; exit 3')
        self.assertEqual(self.status(jid)["state"], "submitted")
        self.once()
        res = self.result(jid)
        self.assertEqual(res["state"], "failed")
        self.assertEqual(res["exit_code"], 3)
        self.assertEqual(res["label"], "greeting")
        self.assertEqual(self.read_log(jid), ("hello world\n%s\n" % jid).encode())
        self.assertEqual(self.read_log(jid, "err"), b"oops\n")
        a = res["attempts"][0]
        self.assertEqual(a["outcome"], "failed")
        self.assertEqual(a["suspended_s"], 0)
        self.assertEqual(self.job("logs", jid, "--stderr").stdout, b"oops\n")
        events = [e["event"] for e in self.audit() if e.get("id") == jid]
        self.assertEqual(events, ["accepted", "started", "finished"])

    def test_arguments_are_never_shell_evaluated(self):
        marker = os.path.join(self.dir, "pwned")
        arg = "$(touch %s); `touch %s`; touch %s" % (marker, marker, marker)
        jid = self.add("--", "echo", arg)
        self.once()
        self.assertEqual(self.result(jid)["state"], "succeeded")
        self.assertEqual(self.read_log(jid), (arg + "\n").encode())
        self.assertFalse(os.path.exists(marker))

    def test_cwd_stdin_and_environment(self):
        data = os.path.join(self.dir, "data.txt")
        with open(data, "w") as f:
            f.write("from a file\n")
        j1 = self.add("--cwd", self.dir, "--stdin-file", data, "--", "sh", "-c", "pwd; cat; env | sort")
        j2 = self.add("--stdin-text", "typed text", "--", "cat")
        self.once()
        out = self.read_log(j1).decode()
        self.assertTrue(out.startswith(os.path.realpath(self.dir) + "\n") or out.startswith(self.dir + "\n"))
        self.assertIn("from a file\n", out)
        self.assertIn("TERM=dumb\n", out)
        self.assertNotIn("TERMIOS_JOBD_TEST_CLOCK", out)
        self.assertNotIn("TERMIOS_SPOOL=", out)
        self.assertEqual(self.read_log(j2), b"typed text")

    def test_file_name_that_is_not_utf8_is_rejected(self):
        self.once()
        fd = os.open(os.path.join(self.spool, "incoming").encode() + b"/bad\xff.job", os.O_WRONLY | os.O_CREAT, 0o600)
        os.write(fd, b"{}")
        os.close(fd)
        jid = self.add("--", "echo", "next")
        self.once()
        self.once()
        self.assertEqual(self.read_log(jid), b"next\n")
        failed = os.path.join(self.spool, "failed")
        files = [load_json(os.path.join(failed, n)).get("file") for n in os.listdir(failed) if n.endswith(".result")]
        self.assertIn("bad\ufffd.job", files)
        self.assertEqual(os.listdir(os.path.join(self.spool, "incoming")), [])

    def test_fifo_as_stdin_does_not_block_the_daemon(self):
        fifo = os.path.join(self.dir, "fifo")
        os.mkfifo(fifo)
        j1 = self.add("--stdin-file", fifo, "--", "cat")
        j2 = self.add("--", "echo", "after")
        self.once(timeout=scaled(60))
        self.assertEqual(self.result(j1)["state"], "succeeded")
        self.assertEqual(self.read_log(j2), b"after\n")

    def test_missing_command_fails_without_retry(self):
        jid = self.add("--retry", "3", "--", "no-such-command-anywhere")
        self.once()
        res = self.result(jid)
        self.assertEqual(res["state"], "failed")
        self.assertEqual(len(res["attempts"]), 1)
        self.assertIn("not found", res["reason"])

    def test_not_before_and_once(self):
        later = self.add("--not-before", "+1h", "--", "true")
        now = self.add("--", "true")
        self.once()
        self.assertEqual(self.result(now)["state"], "succeeded")
        self.assertEqual(self.place(later), "incoming")
        self.assertEqual(self.status(later)["state"], "waiting")
        self.jump(3601)
        self.once()
        self.assertEqual(self.result(later)["state"], "succeeded")

    def test_resource_limits(self):
        jid = self.add("--limit", "nofile=32", "--limit", "core=0", "--", "sh", "-c", "ulimit -n; ulimit -c")
        self.once()
        self.assertEqual(self.read_log(jid), b"32\n0\n")

    def test_leftover_processes_are_stopped(self):
        pidfile = os.path.join(self.dir, "bg.pid")
        jid = self.add("--", "sh", "-c", "sleep 300 >/dev/null 2>&1 & echo $! > %s" % pidfile)
        self.once()
        self.assertEqual(self.result(jid)["state"], "succeeded")
        with open(pidfile) as f:
            pid = int(f.read())
        self.wait_until(lambda: zombie_or_gone(pid), scaled(10), "background process survived")


class Timeouts(SpoolTest):
    def test_timeout_and_grace(self):
        quick = self.add("--timeout", "1", "--", "sleep", "60")
        stubborn = self.add("--timeout", "1", "--kill-grace", "1", "--", "sh", "-c",
                            'trap "echo ignored TERM" TERM; while :; do sleep 0.2; done')
        t0 = time.monotonic()
        self.once()
        self.assertLess(time.monotonic() - t0, scaled(20))
        r = self.result(quick)
        self.assertEqual(r["state"], "timed_out")
        self.assertIn("timed out", r["reason"])
        r = self.result(stubborn)
        self.assertEqual(r["state"], "timed_out")
        self.assertEqual(r["signal"], signal.SIGKILL)
        self.assertIn(b"ignored TERM", self.read_log(stubborn))

    def test_frozen_time_does_not_count(self):
        # The clock jumps 40 s while the job runs: a suspension. The job runs
        # 2 s of real time and has a 10 s timeout, so it must succeed.
        self.start_daemon()
        jid = self.add("--timeout", "10", "--", "sleep", "2")
        self.wait_until(lambda: self.place(jid) == "running", scaled(15), "job did not start")
        time.sleep(0.3)
        self.jump(40)
        res = self.wait_finished(jid)
        self.assertEqual(res["state"], "succeeded")
        a = res["attempts"][0]
        self.assertGreaterEqual(a["suspended_s"], 30)
        self.assertGreaterEqual(a["wall_s"], 40)
        self.assertLess(a["active_s"], 10)
        self.assertEqual(a["gaps"][0]["source"], "daemon")
        self.assertTrue(any(e["event"] == "suspension" for e in self.audit()))

    def test_real_freeze_with_sigstop(self):
        # Stop the daemon and the job, as iOS freezes the whole guest.
        p = self.start_daemon()
        jid = self.add("--timeout", "%g" % scaled(6), "--", "sleep", "%g" % scaled(3))
        self.wait_until(lambda: self.place(jid) == "running", scaled(15), "job did not start")
        owner = load_json(os.path.join(self.spool, "running", jid + ".owner"))
        os.kill(p.pid, signal.SIGSTOP)
        os.killpg(owner["pgid"], signal.SIGSTOP)
        time.sleep(scaled(8))
        os.killpg(owner["pgid"], signal.SIGCONT)
        os.kill(p.pid, signal.SIGCONT)
        res = self.wait_finished(jid)
        self.assertEqual(res["state"], "succeeded", "%s\n%s" % (res, self.daemon_output(p)))
        self.assertGreaterEqual(res["attempts"][0]["suspended_s"], scaled(4), self.daemon_output(p))

    def test_app_gap_log_is_attached(self):
        self.start_daemon()
        jid = self.add("--", "sleep", "2")
        self.wait_until(lambda: self.place(jid) == "running", scaled(15), "job did not start")
        t = time.time() + 1
        with open(self.gap_log, "w") as f:
            f.write("%s 30.0 s (asleep 12.5 s) audio\n" % time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime(t)))
        time.sleep(0.5)
        self.jump(30)
        res = self.wait_finished(jid)
        gap = res["attempts"][0]["gaps"][0]
        self.assertEqual(gap["app"]["asleep"], 12.5)
        self.assertEqual(gap["app"]["context"], "audio")


class Retries(SpoolTest):
    def test_backoff_then_success(self):
        counter = os.path.join(self.dir, "count")
        script = 'n=$(cat %s 2>/dev/null || echo 0); n=$((n+1)); echo $n > %s; date +%%s >> %s.times; [ $n -ge 3 ]' % (
            counter, counter, counter)
        # Delays of 300 s and 600 s, crossed with clock jumps, so the test does
        # not depend on how fast the interpreter runs.
        jid = self.add("--retry", "5", "--retry-delay", "300", "--retry-factor", "2", "--", "sh", "-c", script)
        self.once()
        self.assertEqual(self.place(jid), "incoming")
        self.assertEqual(self.status(jid)["state"], "waiting")
        self.jump(400)
        self.once()
        self.assertEqual(self.place(jid), "incoming")
        self.jump(400)
        self.once()
        self.assertEqual(self.place(jid), "incoming", "the second retry waits 600 s, not 300")
        self.assertEqual(self.status(jid)["state"], "waiting")
        self.jump(250)
        self.once()
        res = self.result(jid)
        self.assertEqual(res["state"], "succeeded")
        self.assertEqual([a["outcome"] for a in res["attempts"]], ["failed", "failed", "succeeded"])

    def test_retry_only_listed_exit_codes(self):
        jid = self.add("--retry", "3", "--retry-delay", "0", "--retry-exit-codes", "75", "--", "sh", "-c", "exit 1")
        tmp = self.add("--retry", "2", "--retry-delay", "0", "--retry-exit-codes", "75", "--", "sh", "-c", "exit 75")
        self.once()
        self.assertEqual(len(self.result(jid)["attempts"]), 1)
        self.assertEqual(len(self.result(tmp)["attempts"]), 3)

    def test_retry_on_timeout_only_when_listed(self):
        jid = self.add("--timeout", "1", "--retry", "2", "--retry-delay", "0", "--retry-on", "exit", "--", "sleep", "30")
        self.once()
        self.assertEqual(len(self.result(jid)["attempts"]), 1)

    def test_manual_retry_of_finished_job(self):
        flag = os.path.join(self.dir, "ok")
        jid = self.add("--", "test", "-e", flag)
        self.once()
        self.assertEqual(self.result(jid)["state"], "failed")
        open(flag, "w").close()
        self.assertEqual(self.job("retry", jid).stdout.decode().strip(), jid)
        self.once()
        res = self.result(jid)
        self.assertEqual(res["state"], "succeeded")
        self.assertEqual(res["previous"][0]["state"], "failed")


class Recovery(SpoolTest):
    def test_kill_9_mid_job(self):
        marker = os.path.join(self.dir, "first-run")
        p = self.start_daemon()
        jid = self.add("--", "sh", "-c", 'if [ -e %s ]; then echo second; exit 0; fi; touch %s; exec sleep 300' % (marker, marker))
        self.wait_until(lambda: os.path.exists(marker), scaled(15), "job did not start")
        owner = load_json(os.path.join(self.spool, "running", jid + ".owner"))
        os.kill(p.pid, signal.SIGKILL)
        p.wait()
        self.assertTrue(alive(owner["pid"]), "the orphaned job should still be running")
        self.start_daemon()
        res = self.wait_finished(jid)
        self.assertEqual(res["state"], "succeeded")
        self.assertEqual(res["interrupts"], 1)
        self.assertEqual([a["outcome"] for a in res["attempts"]], ["interrupted", "succeeded"])
        self.assertIn(b"second", self.read_log(jid))
        self.wait_until(lambda: zombie_or_gone(owner["pid"]), scaled(10), "orphan was not killed")

    def set_launch(self, text):
        with open(self.launch_file, "w") as f:
            f.write(text + "\n")

    def test_same_launch_leftover_is_killed(self):
        self.set_launch("1700000000-41")
        marker = os.path.join(self.dir, "first-run")
        p = self.start_daemon()
        jid = self.add("--", "sh", "-c", 'if [ -e %s ]; then exit 0; fi; touch %s; exec sleep 300' % (marker, marker))
        self.wait_until(lambda: os.path.exists(marker), scaled(15), "job did not start")
        owner = load_json(os.path.join(self.spool, "running", jid + ".owner"))
        self.assertEqual(owner["launch"], "1700000000-41")
        os.kill(p.pid, signal.SIGKILL)
        p.wait()
        self.start_daemon()
        self.assertEqual(self.wait_finished(jid)["state"], "succeeded")
        self.wait_until(lambda: zombie_or_gone(owner["pid"]), scaled(10), "orphan was not killed")

    def test_process_of_an_earlier_launch_is_left_alone(self):
        # After a relaunch the recorded process ID belongs to some other
        # program (here: the old job, still alive only because this is Linux).
        self.set_launch("1700000000-41")
        marker = os.path.join(self.dir, "first-run")
        p = self.start_daemon()
        jid = self.add("--", "sh", "-c", 'if [ -e %s ]; then exit 0; fi; touch %s; exec sleep 300' % (marker, marker))
        self.wait_until(lambda: os.path.exists(marker), scaled(15), "job did not start")
        owner = load_json(os.path.join(self.spool, "running", jid + ".owner"))
        os.kill(p.pid, signal.SIGKILL)
        p.wait()
        self.set_launch("1700000100-42")
        d = self.start_daemon()
        res = self.wait_finished(jid)
        self.assertEqual(res["state"], "succeeded")
        self.assertEqual([a["outcome"] for a in res["attempts"]], ["interrupted", "succeeded"])
        time.sleep(scaled(1))
        self.assertTrue(alive(owner["pid"]) and not zombie_or_gone(owner["pid"]),
                        "a process recorded in an earlier launch was killed")
        self.assertIn("before the app was relaunched", self.daemon_output(d))
        os.killpg(owner["pgid"], signal.SIGKILL)

    def test_owner_without_launch_is_left_alone(self):
        # An owner record written before launches were recorded.
        self.set_launch("1700000000-41")
        marker = os.path.join(self.dir, "first-run")
        p = self.start_daemon()
        jid = self.add("--", "sh", "-c", 'if [ -e %s ]; then exit 0; fi; touch %s; exec sleep 300' % (marker, marker))
        self.wait_until(lambda: os.path.exists(marker), scaled(15), "job did not start")
        path = os.path.join(self.spool, "running", jid + ".owner")
        owner = load_json(path)
        os.kill(p.pid, signal.SIGKILL)
        p.wait()
        del owner["launch"]
        with open(path, "w") as f:
            json.dump(owner, f)
        self.once()
        self.assertTrue(alive(owner["pid"]) and not zombie_or_gone(owner["pid"]))
        os.killpg(owner["pgid"], signal.SIGKILL)

    def test_interrupted_job_fails_when_asked(self):
        p = self.start_daemon()
        jid = self.add("--on-interrupt", "fail", "--", "sleep", "300")
        self.wait_until(lambda: self.place(jid) == "running" and
                        os.path.exists(os.path.join(self.spool, "running", jid + ".owner")), scaled(15), "not started")
        time.sleep(0.5)
        os.kill(p.pid, signal.SIGKILL)
        p.wait()
        self.once()
        self.assertEqual(self.result(jid)["state"], "interrupted")

    def test_clean_shutdown_requeues(self):
        p = self.start_daemon()
        jid = self.add("--", "sleep", "300")
        self.wait_until(lambda: self.place(jid) == "running", scaled(15), "not started")
        time.sleep(0.5)
        p.send_signal(signal.SIGTERM)
        self.assertEqual(p.wait(scaled(30)), 0)
        self.assertEqual(self.place(jid), "incoming")
        self.assertIsNone(self.status_file())
        st = self.status(jid)
        self.assertEqual(st["attempts"][-1]["outcome"], "interrupted")

    def test_single_instance(self):
        self.start_daemon()
        p = subprocess.run([PY, "-I", self.jobd_path()], env=self.env, stdout=subprocess.PIPE,
                           stderr=subprocess.PIPE, timeout=scaled(60))
        self.assertEqual(p.returncode, 3, p.stderr)
        self.assertIn(b"another termios jobd", p.stderr)

    def jobd_path(self):
        from helpers import JOBD
        return JOBD

    def simultaneous_starts(self, env):
        # Two daemons started together: exactly one keeps running, the other
        # exits with status 3, whichever wins.
        procs = [subprocess.Popen([PY, "-I", self.jobd_path()], env=env, stdout=subprocess.DEVNULL,
                                  stderr=subprocess.PIPE) for _ in range(2)]
        try:
            self.wait_until(lambda: any(p.poll() is not None for p in procs), scaled(60), "neither daemon exited")
            time.sleep(scaled(2))
            ended = [p for p in procs if p.poll() is not None]
            self.assertEqual(len(ended), 1, "both daemons exited, or both kept running")
            self.assertEqual(ended[0].returncode, 3, ended[0].stderr.read())
            alive = [p for p in procs if p.poll() is None][0]
            self.wait_until(lambda: (self.status_file() or {}).get("pid") == alive.pid, scaled(30),
                            "the running daemon did not publish its status")
        finally:
            for p in procs:
                if p.poll() is None:
                    p.terminate()
                    p.wait(scaled(30))
                p.stderr.close()

    def test_simultaneous_starts_leave_one_daemon(self):
        self.simultaneous_starts(self.env)

    def test_simultaneous_starts_without_flock(self):
        # Where flock is unsupported the daemons claim jobd.pid instead.
        env = dict(self.env, TERMIOS_JOBD_TEST_NO_FLOCK="1")
        self.simultaneous_starts(env)
        self.assertFalse(os.path.exists(os.path.join(self.spool, "jobd.pid")), "jobd.pid left after a stop")
        # A pid file left by a daemon that is gone does not block the next.
        with open(os.path.join(self.spool, "jobd.pid"), "w") as f:
            f.write("999999\n")
        self.simultaneous_starts(env)


class Concurrency(SpoolTest):
    base_config = "max_running = 3\n"

    def test_producers_and_competing_daemons(self):
        n_producers = 4
        per = int(os.environ.get("JOBSPOOL_TEST_JOBS", "15"))
        ran = os.path.join(self.dir, "ran")
        self.start_daemon()
        self.start_daemon("--no-instance-lock")
        script = ("import subprocess,sys\n"
                  "for i in range(%d):\n"
                  "    subprocess.run([%r,'-I',%r,'add','--','sh','-c','echo $TERMIOS_JOB_ID >> %s'],check=True,"
                  "stdout=subprocess.DEVNULL)\n" % (per, PY, JOB, ran))
        procs = [subprocess.Popen([PY, "-I", "-c", script], env=self.env) for _ in range(n_producers)]
        for p in procs:
            self.assertEqual(p.wait(scaled(600)), 0)
        once = subprocess.Popen([PY, "-I", self.jobd(), "--once"], env=self.env, stdout=subprocess.DEVNULL,
                                stderr=subprocess.DEVNULL)
        total = n_producers * per
        self.wait_until(lambda: len(os.listdir(os.path.join(self.spool, "done"))) == 2 * total,
                        scaled(30 + total), "not every job finished")
        once.wait(scaled(60))
        with open(ran) as f:
            lines = f.read().split()
        self.assertEqual(len(lines), total, "a job ran twice or not at all")
        self.assertEqual(len(set(lines)), total)
        starts = [e for e in self.audit() if e["event"] == "started"]
        self.assertEqual(len(starts), total)

    def test_class_limit(self):
        self.config("max_running = 4\nclass.serial.max_running = 1\n")
        log = os.path.join(self.dir, "overlap")
        body = 'echo start >> %s; sleep 0.5; echo end >> %s' % (log, log)
        for _ in range(3):
            self.add("--class", "serial", "--", "sh", "-c", body)
        self.once()
        with open(log) as f:
            self.assertEqual(f.read().split(), ["start", "end"] * 3)

    def jobd(self):
        from helpers import JOBD
        return JOBD


class Watching(SpoolTest):
    def pickup(self, mode):
        self.config("watch = %s\n" % mode, poll=60 if mode != "poll" else scaled(1))
        p = self.start_daemon()
        info = self.status_file()
        if mode == "inotify" and info["watch"] != "inotify":
            self.skipTest("inotifyd unavailable or not reporting events here")
        self.assertEqual(info["watch"], mode)
        time.sleep(0.5)
        t0 = time.monotonic()
        jid = self.add("--", "true")
        self.wait_finished(jid, 20)
        return time.monotonic() - t0

    def test_fifo_wakes_quickly(self):
        self.assertLess(self.pickup("fifo"), scaled(5))

    def test_inotify_wakes_quickly(self):
        self.assertLess(self.pickup("inotify"), scaled(5))

    def test_poll_fallback(self):
        self.assertLess(self.pickup("poll"), scaled(8))

    def test_signal_wake_in_poll_mode(self):
        self.config("watch = poll\nfallback_poll_interval = 60\n", poll=60)
        self.start_daemon()
        time.sleep(0.5)
        t0 = time.monotonic()
        jid = self.add("--", "true")
        self.wait_finished(jid, 20)
        self.assertLess(time.monotonic() - t0, scaled(5))


class CancelWait(SpoolTest):
    def test_cancel_queued(self):
        jid = self.add("--not-before", "+1h", "--", "true")
        self.once()
        self.job("cancel", jid)
        self.assertEqual(self.result(jid)["state"], "cancelled")
        self.job("cancel", jid, expect=8)
        self.assertEqual(self.job("wait", jid, expect=1).returncode, 1)

    def test_cancel_running_and_wait(self):
        self.start_daemon()
        jid = self.add("--", "sleep", "300")
        self.wait_until(lambda: self.place(jid) == "running", scaled(15), "not started")
        self.assertEqual(self.job("wait", jid, "--timeout", "1", expect=4).returncode, 4)
        t0 = time.monotonic()
        self.job("cancel", jid)
        self.job("wait", jid, "--timeout", "%g" % scaled(30), expect=1)
        self.assertLess(time.monotonic() - t0, scaled(15))
        self.assertEqual(self.result(jid)["state"], "cancelled")

    def test_wait_success_and_unknown(self):
        self.start_daemon()
        jid = self.add("--", "true")
        self.job("wait", jid, "--timeout", "%g" % scaled(30))
        self.job("wait", "no-such-job", expect=7)
        self.job("status", "no-such-job", expect=7)
        p = self.job("add", "--wait", "--", "false", expect=1)
        self.assertTrue(p.stdout.strip())

    def test_list_and_clean(self):
        a = self.add("--", "true")
        b = self.add("--", "false")
        self.once()
        rows = json.loads(self.job("list", "--json").stdout)
        self.assertEqual(sorted((r["id"], r["state"]) for r in rows), sorted([(a, "succeeded"), (b, "failed")]))
        self.assertIn(a.encode(), self.job("list", "--state", "succeeded").stdout)
        self.assertNotIn(b.encode(), self.job("list", "--state", "succeeded").stdout)
        self.job("clean", "--all")
        self.assertEqual(json.loads(self.job("list", "--json").stdout), [])
        self.assertTrue(any(e["event"] == "cleaned" for e in self.audit()))

    def test_logs_follow(self):
        self.start_daemon()
        jid = self.add("--", "sh", "-c", "echo one; sleep 1; echo two")
        p = self.job("logs", jid, "-f", timeout=scaled(30))
        self.assertEqual(p.stdout, b"one\ntwo\n")


class LogCaps(SpoolTest):
    def test_rotation_at_cap(self):
        jid = self.add("--log-max", "100000", "--", "sh", "-c",
                       "i=0; while [ $i -lt 3000 ]; do echo 0123456789012345678901234567890123456789012345678901234567890123456789012345678901234567890123456789; i=$((i+1)); done")
        self.once()
        out = os.path.join(self.spool, "logs", jid + ".out")
        self.assertLessEqual(os.path.getsize(out), 100000)
        self.assertLessEqual(os.path.getsize(out + ".1"), 100000)
        a = self.result(jid)["attempts"][0]
        self.assertEqual(a["stdout_bytes"], 3000 * 101)
        self.assertGreaterEqual(a["log_rotations"], 2)
        tail = self.job("logs", jid).stdout
        self.assertTrue(tail.endswith(b"789\n"))

    def test_log_max_policy(self):
        self.config("log_max_limit = 50000\n")
        self.job("add", "--log-max", "60000", "--", "true", expect=5)


class Hostile(SpoolTest):
    def setUp(self):
        SpoolTest.setUp(self)
        self.job("add", "--not-before", "+1h", "--", "true")  # creates the spool

    def rejected(self):
        out = {}
        for n in os.listdir(os.path.join(self.spool, "failed")):
            if n.endswith(".result"):
                r = load_json(os.path.join(self.spool, "failed", n))
                out[n[:-7]] = r
        return out

    def test_malformed_files_are_rejected_and_audited(self):
        self.drop("dup.job", '{"format":"termios-job/1","id":"dup","id":"dup","argv":["true"]}')
        self.drop("unknown.job", self.job_json("unknown", argv=["true"], shell="true"))
        self.drop("mismatch.job", self.job_json("other", argv=["true"]))
        self.drop("traversal.job", self.job_json("traversal", argv=["cat"], stdin={"file": "/tmp/../etc/passwd"}))
        self.drop("relative.job", self.job_json("relative", argv=["cat"], stdin={"file": "etc/passwd"}))
        self.drop("nul.job", b'{"format":"termios-job/1","id":"nul","argv":["true\x00"]}')
        self.drop("big.job", self.job_json("big", argv=["true"], label="x" * 70000))
        self.drop("bad name.job", self.job_json("x", argv=["true"]))
        self.drop("noext.json", self.job_json("noext", argv=["true"]))
        self.drop("shellstring.job", self.job_json("shellstring", argv="rm -rf ~"))
        self.drop("origin.job", self.job_json("origin", argv=["true"], origin="x\x1b]0;evil\x07"))
        self.once()
        rej = self.rejected()
        for jid in ("dup", "unknown", "mismatch", "traversal", "relative", "nul", "big", "shellstring", "origin"):
            self.assertIn(jid, rej)
            self.assertEqual(rej[jid]["state"], "rejected")
        names = [r.get("file") for r in rej.values()]
        self.assertIn("bad name.job", names)
        self.assertIn("noext.json", names)
        audited = [e for e in self.audit() if e["event"] == "rejected"]
        self.assertGreaterEqual(len(audited), 11)
        self.assertEqual(os.listdir(os.path.join(self.spool, "running")), [])

    def test_symlink_fifo_and_directory(self):
        target = os.path.join(self.dir, "elsewhere.json")
        with open(target, "w") as f:
            f.write(self.job_json("link", argv=["true"]))
        os.symlink(target, os.path.join(self.spool, "incoming", "link.job"))
        os.mkfifo(os.path.join(self.spool, "incoming", "pipe.job"))
        os.mkdir(os.path.join(self.spool, "incoming", "dir.job"))
        self.once(timeout=scaled(60))
        rej = self.rejected()
        self.assertIn("link", rej)
        self.assertIn("symbolic link", rej["link"]["reason"])
        self.assertIn("pipe", rej)
        self.assertIn("dir", rej)
        self.assertTrue(os.path.exists(target))

    def test_stale_temporary_files_are_removed(self):
        stale = os.path.join(self.spool, "incoming", ".half-written.tmp")
        with open(stale, "w") as f:
            f.write("{")
        old = time.time() - 7200
        os.utime(stale, (old, old))
        fresh = os.path.join(self.spool, "incoming", ".in-progress.tmp")
        open(fresh, "w").close()
        self.once()
        self.assertFalse(os.path.exists(stale))
        self.assertTrue(os.path.exists(fresh))

    def test_reused_id_is_rejected(self):
        jid = self.add("--", "true")
        self.once()
        self.drop(jid + ".job", self.job_json(jid, argv=["true"]))
        self.once()
        self.assertEqual(self.result(jid)["state"], "succeeded")
        self.assertTrue(any(r.get("submitted_id") == jid for r in self.rejected().values()))


class Policy(SpoolTest):
    def test_allow_list(self):
        echo = jobd_module().which("echo", DEFAULT_PATH)
        self.config("allow_command = %s\nallow_dir = %s\n" % (echo, self.dir))
        ok = self.add("--cwd", self.dir, "--", "echo", "allowed")
        self.job("add", "--", "cat", "/etc/passwd", expect=5)
        self.job("add", "--cwd", "/", "--", "echo", "x", expect=5)
        self.job("add", "--env", "LD_PRELOAD=/tmp/x.so", "--", "echo", "x", expect=5)
        self.job("add", "--env", "TERMIOS_JOB_ID=forged", "--", "echo", "x", expect=5)
        self.drop("direct.job", self.job_json("direct", argv=[jobd_module().which("cat", DEFAULT_PATH), "/etc/passwd"],
                                              cwd=self.dir))
        self.once()
        self.assertEqual(self.result(ok)["state"], "succeeded")
        self.assertEqual(self.result("direct")["state"], "rejected")
        self.assertIn("allow_command", self.result("direct")["reason"])
        refused = [e for e in self.audit() if e["event"] == "refused"]
        self.assertEqual(len(refused), 4)

    def test_allow_list_rechecked_at_start(self):
        jid = self.add("--not-before", "+1h", "--", "true")
        self.once()
        self.config("allow_command = /nothing/*\n")
        self.jump(3601)
        self.once()
        self.assertEqual(self.result(jid)["state"], "rejected")

    def test_pending_cap_and_rate_limit(self):
        self.config("max_pending = 2\n")
        self.add("--not-before", "+1h", "--", "true")
        self.add("--not-before", "+1h", "--", "true")
        self.job("add", "--", "true", expect=5)
        self.once()
        self.config("accept_burst = 2\naccept_rate = 0\n")
        for i in range(4):
            self.drop("r%d.job" % i, self.job_json("r%d" % i, argv=["true"]))
        self.once()
        states = sorted(self.result("r%d" % i)["state"] for i in range(4))
        self.assertEqual(states, ["rejected", "rejected", "succeeded", "succeeded"])

    def test_idempotency_key(self):
        a = self.add("--key", "charger-2026-11-30", "--not-before", "+1h", "--", "true")
        b = self.job("add", "--key", "charger-2026-11-30", "--", "true")
        self.assertEqual(b.stdout.decode().strip(), a)
        self.assertIn(b"already belongs", b.stderr)
        self.once()
        self.drop("again.job", self.job_json("again", argv=["true"], idempotency_key="charger-2026-11-30"))
        self.once()
        r = self.result("again")
        self.assertEqual(r["state"], "duplicate")
        self.assertEqual(r["duplicate_of"], a)

    def test_app_jobs_need_a_template(self):
        self.drop("app1.job", self.job_json("app1", argv=["true"], source="app", origin="shortcut:Charger"))
        os.makedirs(os.path.join(self.dir, ".termios", "jobs.d"), 0o700)
        self.job("template", "add", "greet", "--", "sh", "-c", 'echo "input: $(cat)"; cat "$TERMIOS_JOB_INPUT"')
        self.drop("app2.job", self.job_json("app2", template="greet", source="app", origin="shortcut:Charger",
                                            input="hello from Shortcuts"))
        self.drop("app3.job", self.job_json("app3", template="greet", source="app", cwd="/"))
        self.drop("app4.job", self.job_json("app4", template="missing", source="app"))
        self.once()
        self.assertEqual(self.result("app1")["state"], "rejected")
        self.assertIn("template", self.result("app1")["reason"])
        self.assertEqual(self.result("app2")["state"], "succeeded")
        self.assertEqual(self.result("app2")["origin"], "shortcut:Charger")
        self.assertEqual(self.read_log("app2"), b"input: hello from Shortcuts\nhello from Shortcuts")
        self.assertEqual(self.result("app3")["state"], "rejected")
        self.assertEqual(self.result("app4")["state"], "rejected")
        self.config("app_jobs = off\n")
        self.drop("app5.job", self.job_json("app5", template="greet", source="app"))
        self.once()
        self.assertIn("turned off", self.result("app5")["reason"])

    def test_spool_writable_by_others_is_refused(self):
        self.add("--", "true")
        os.chmod(self.spool, 0o777)
        p = self.once(expect=None)
        self.assertNotEqual(p.returncode, 0)
        self.assertIn(b"writable by other users", p.stderr)


class Schedules(SpoolTest):
    def schedule(self, name, *opts):
        self.job("schedule", "add", name, *opts, "--", "sh", "-c", "echo $TERMIOS_JOB_SLOT >> %s/%s.runs" % (self.dir, name))

    def runs(self, name):
        try:
            with open(os.path.join(self.dir, name + ".runs")) as f:
                return f.read().split()
        except OSError:
            return []

    def test_every_with_catch_up_once(self):
        self.schedule("hourly", "--every", "1h")
        self.once()
        self.assertEqual(self.place("hourly"), "scheduled")
        self.assertEqual(self.runs("hourly"), [])
        self.jump(3600 + 5)
        self.once()
        self.once()
        self.assertEqual(len(self.runs("hourly")), 1)
        self.jump(10 * 3600)
        self.once()
        self.once()
        self.assertEqual(len(self.runs("hourly")), 2, "ten missed slots must run once")
        info = json.loads(self.job("schedule", "show", "hourly").stdout)
        self.assertEqual(info["runs"], 2)
        self.assertEqual(info["missed"], 9)

    def test_catch_up_all_is_capped(self):
        self.schedule("every", "--every", "1m", "--catch-up", "all", "--max-catch-up", "3", "--overlap", "queue")
        self.once()
        self.jump(10 * 60 + 5)
        self.once()
        self.once()
        self.assertEqual(len(self.runs("every")), 3)
        self.assertEqual(len(set(self.runs("every"))), 3)

    def test_catch_up_skip(self):
        self.schedule("skipper", "--every", "1h", "--catch-up", "skip", "--grace", "1m")
        self.once()
        self.jump(3 * 3600 + 1800)
        self.once()
        self.assertEqual(self.runs("skipper"), [], "a slot 30 min late is skipped")
        self.jump(1800 + 10)
        self.once()
        self.once()
        self.assertEqual(len(self.runs("skipper")), 1, "an on-time slot runs")

    def test_suspension_seen_by_running_daemon(self):
        self.schedule("tick", "--every", "1m")
        self.start_daemon()
        self.wait_until(lambda: self.place("tick") == "scheduled", scaled(15), "not installed")
        self.jump(5 * 60 + 2)
        self.wait_until(lambda: len(self.runs("tick")) == 1, scaled(20), "no catch-up run after the jump")
        time.sleep(scaled(2))
        self.assertEqual(len(self.runs("tick")), 1)

    def stale_sparse(self, name, fields, *opts):
        """A cron schedule whose latest slot was four days ago and whose last
        run was nine days ago, so the last two days hold no slot. fields picks
        weekly, monthly or yearly from the slot's minute, hour, day of month,
        month and day of week."""
        slot = (int(time.time()) - 4 * 86400) // 60 * 60
        tm = time.gmtime(slot)
        values = {"min": tm.tm_min, "hour": tm.tm_hour, "dom": tm.tm_mday, "mon": tm.tm_mon,
                  "dow": (tm.tm_wday + 1) % 7}
        expr = " ".join(str(values[f]) if f in fields else "*" for f in ("min", "hour", "dom", "mon", "dow"))
        self.schedule(name, "--cron", expr, "--utc", *opts)
        self.once()
        path = os.path.join(self.spool, "scheduled", name + ".state")
        st = load_json(path)
        st["last_slot"] = slot - 5 * 86400
        with open(path, "w") as f:
            json.dump(st, f)
        return slot

    def assert_caught_up(self, name, slot, runs):
        info = json.loads(self.job("schedule", "show", name).stdout)
        self.assertEqual((info["runs"], info["missed"]), (runs, 1 - runs))
        self.assertEqual(len(self.runs(name)), runs)
        st = load_json(os.path.join(self.spool, "scheduled", name + ".state"))
        self.assertEqual(st["last_slot"], slot)

    def test_weekly_after_nine_days_keeps_the_daemon_running(self):
        slot = self.stale_sparse("weekly", ("min", "hour", "dow"))
        p = self.start_daemon()
        self.wait_until(lambda: len(self.runs("weekly")) == 1 or p.poll() is not None, scaled(30),
                        "no catch-up run")
        self.assertIsNone(p.poll(), self.daemon_output(p))
        time.sleep(scaled(2))
        self.assertIsNone(p.poll(), self.daemon_output(p))
        self.assert_caught_up("weekly", slot, 1)

    def test_monthly_after_nine_days_with_catch_up_skip(self):
        slot = self.stale_sparse("monthly", ("min", "hour", "dom"), "--catch-up", "skip", "--grace", "1h")
        self.once()
        self.once()
        self.assert_caught_up("monthly", slot, 0)

    def test_yearly_after_nine_days_with_catch_up_all(self):
        slot = self.stale_sparse("yearly", ("min", "hour", "dom", "mon"), "--catch-up", "all", "--max-catch-up", "3")
        self.once()
        self.once()
        self.assert_caught_up("yearly", slot, 1)

    def test_cron_and_remove(self):
        self.job("schedule", "add", "nightly", "--cron", "0 3 * * *", "--utc", "--", "true")
        self.once()
        rows = json.loads(self.job("schedule", "list", "--json").stdout)
        self.assertEqual(rows[0]["id"], "nightly")
        self.assertTrue(rows[0]["next"].endswith("T03:00:00Z"))
        self.job("schedule", "add", "nightly", "--cron", "0 4 * * *", "--", "true", expect=8)
        self.job("schedule", "add", "nightly", "--cron", "0 4 * * *", "--utc", "--replace", "--", "true")
        self.once()
        self.assertTrue(json.loads(self.job("schedule", "show", "nightly").stdout)["next"].endswith("T04:00:00Z"))
        self.job("schedule", "remove", "nightly")
        self.assertIsNone(self.place("nightly"))
        self.job("schedule", "remove", "nightly", expect=7)

    def test_refused_run_leaves_no_slot_file(self):
        # The queue is full (one job that never starts), so the run is refused.
        self.config("max_pending = 1\nmax_running = 0\n")
        self.add("--", "true")
        self.job("schedule", "add", "ticker", "--every", "1m", "--", "true")
        p = self.start_daemon()
        self.wait_until(lambda: self.place("ticker") == "scheduled", scaled(15), "not installed")
        self.jump(61)
        failed = os.path.join(self.spool, "failed")
        self.wait_until(lambda: any(n.startswith("ticker.") and n.endswith(".result") for n in os.listdir(failed)),
                        scaled(15), "the run was not refused")
        state = os.path.join(self.spool, "state")
        self.assertEqual([n for n in os.listdir(state) if n.endswith(".slot")], [], self.daemon_output(p))

    def test_overlap_skip(self):
        self.job("schedule", "add", "slow", "--every", "1m", "--", "sleep", "3")
        self.start_daemon()
        self.wait_until(lambda: self.place("slow") == "scheduled", scaled(15), "not installed")
        self.jump(61)
        self.wait_until(lambda: any(n.startswith("slow.") for n in os.listdir(os.path.join(self.spool, "running"))),
                        scaled(15), "first run did not start")
        self.jump(60)
        time.sleep(scaled(2))
        st = json.loads(self.job("schedule", "show", "slow").stdout)
        self.assertEqual(st["missed"], 1)


class Conditions(SpoolTest):
    def test_condition_defers_until_met(self):
        flag = os.path.join(self.dir, "charging")
        cond = os.path.join(self.dir, "cond.sh")
        with open(cond, "w") as f:
            f.write("test -e %s\n" % flag)
        jid = self.add("--condition-script", cond, "--condition-recheck", "10m", "--", "echo", "ran")
        self.once()
        st = self.status(jid)
        self.assertEqual(st["state"], "waiting")
        self.assertEqual(st["attempt"], 0)
        open(flag, "w").close()
        self.jump(601)
        self.once()
        res = self.result(jid)
        self.assertEqual(res["state"], "succeeded")
        self.assertEqual(len(res["attempts"]), 1)
        self.assertEqual(self.read_log(jid), b"ran\n")


class Hooks(SpoolTest):
    def test_notify_and_keepalive_wrapper(self):
        calls = os.path.join(self.dir, "calls")
        self.fake_command("termios", 'echo "termios $*" >> %s; exit 0' % calls)
        self.fake_command("termios-busy", (
            'if [ "$1" = -h ]; then exit 0; fi\n'
            'echo "busy $*" >> %s\n'
            'while [ "$1" != -- ]; do shift; done; shift; exec "$@"') % calls)
        ok = self.add("--notify", "always", "--label", "build", "--", "sh", "-c", "exit 0")
        bad = self.add("--notify", "failure", "--no-keepalive", "--", "sh", "-c", "exit 4")
        quiet = self.add("--notify", "failure", "--", "true")
        self.once()
        self.wait_until(lambda: os.path.exists(calls) and read_text(calls).count("notify -t") == 2, scaled(10),
                        "notifications not sent")
        text = read_text(calls)
        self.assertIn("busy run --label build --no-notify --", text)
        self.assertEqual(text.count("busy run"), 2)
        self.assertIn("build finished", text)
        self.assertIn("(exit status 4)", text)
        self.assertTrue(self.result(ok)["attempts"][0].get("keepalive_wrapper"))
        self.assertFalse(self.result(bad)["attempts"][0].get("keepalive_wrapper"))
        self.assertEqual(self.result(quiet)["state"], "succeeded")

    def test_slow_helper_is_asked_again(self):
        # The first answer comes too late (after the 5 s limit), later ones at once.
        first = os.path.join(self.dir, "first")
        self.fake_command("termios-busy", (
            'if [ "$1" = -h ]; then [ -e %s ] && exit 0; touch %s; sleep 8; exit 0; fi\n'
            'while [ "$1" != -- ]; do shift; done; shift; exec "$@"') % (first, first))
        p = self.start_daemon()
        self.assertIn("busy no", self.daemon_output(p))
        self.assertIn("checking the helpers again", self.daemon_output(p))
        self.jump(61)
        self.wait_until(lambda: re.search(r"helpers checked again: notify \w+, busy yes", self.daemon_output(p)),
                        scaled(30),
                        "the helper was not asked again")
        jid = self.add("--", "true")
        self.assertTrue(self.wait_finished(jid)["attempts"][0].get("keepalive_wrapper"))

    def real_busy_wrapper(self):
        """Installs the termios-busy script that the app writes into the
        guest, taken from its source, with a stand-in for termios that logs
        the job records."""
        source = os.path.join(os.path.dirname(os.path.dirname(os.path.dirname(HERE))), "app", "KeepAlive.m")
        if not os.path.exists(source):
            self.skipTest("the app's source is not here")
        text = read_text(source)
        body = text[text.index("static const char busy_script[] ="):]
        body = body[:body.index(";\n")]
        script = "".join(ast.literal_eval(chunk) for chunk in re.findall(r'^\s*("(?:[^"\\]|\\.)*")\s*$', body, re.M))
        path = os.path.join(self.bin, "termios-busy")
        with open(path, "w") as f:
            f.write(script)
        os.chmod(path, 0o755)
        calls = os.path.join(self.dir, "calls")
        self.fake_command("termios", 'echo "termios $*" >> %s; [ "$3" = begin ] && echo 7; exit 0' % calls)
        return calls

    def test_signal_under_the_keepalive_wrapper(self):
        calls = self.real_busy_wrapper()
        timed = self.add("--timeout", "2s", "--kill-grace", "5s", "--", "sleep", "60")
        chose = self.add("--", "sh", "-c", "exit 130")
        killed = self.add("--retry", "1", "--retry-on", "signal", "--retry-delay", "1", "--",
                          "sh", "-c", 'kill -9 $$')
        p = self.start_daemon()
        for jid in (timed, chose):
            self.wait_finished(jid, 60)
        self.wait_until(lambda: self.place(killed) in ("done", "failed"), scaled(30), self.daemon_output(p))
        # Stopped by the daemon: the wrapper raises the signal again.
        first = self.result(timed)["attempts"][0]
        self.assertTrue(first.get("keepalive_wrapper"))
        self.assertEqual((first["outcome"], first["signal"], first["exit_code"]), ("timed_out", signal.SIGTERM, None))
        # A command's own status above 128 stays an exit status.
        res = self.result(chose)
        self.assertEqual((res["attempts"][0]["exit_code"], res["attempts"][0]["signal"]), (130, None))
        # A signal inside the wrapper cannot be told from that, so it is an
        # exit status too, and a retry for signals does not apply.
        res = self.result(killed)
        self.assertEqual((res["attempts"][0]["exit_code"], res["attempts"][0]["signal"]), (137, None))
        self.assertEqual(len(res["attempts"]), 1)
        self.assertIn("exit status 137", res["reason"])
        log = read_text(calls)
        self.assertIn("--status 143", log)
        self.assertIn("--status 130", log)

    def test_app_job_notifications(self):
        # The result path of a job queued by the app: a notification through
        # termios notify when its notify setting asks for one, also when the
        # daemon refuses the job on arrival.
        calls = os.path.join(self.dir, "calls")
        self.fake_command("termios", 'echo "termios $*" >> %s; exit 0' % calls)
        os.makedirs(os.path.join(self.dir, ".termios", "jobs.d"), 0o700)
        self.job("template", "add", "greet", "--", "true")
        self.drop("app-ok.job", self.job_json("app-ok", template="greet", source="app", notify="always",
                                              origin="intent:Queue Job"))
        self.drop("app-missing.job", self.job_json("app-missing", template="missing", source="app",
                                                   notify="failure", origin="intent:Queue Job"))
        self.drop("app-quiet.job", self.job_json("app-quiet", template="missing", source="app", notify="never"))
        self.once()
        self.wait_until(lambda: os.path.exists(calls) and read_text(calls).count("notify -t") == 2, scaled(10),
                        "notifications not sent")
        time.sleep(scaled(1))
        text = read_text(calls)
        self.assertEqual(text.count("notify -t"), 2, text)
        self.assertIn("greet finished", text)
        self.assertIn("missing was refused: template missing does not exist", text)
        self.assertEqual(self.result("app-quiet")["state"], "rejected")

    def test_hooks_absent_or_refusing(self):
        self.fake_command("termios", "exit 2")
        jid = self.add("--notify", "always", "--", "true")
        self.once()
        self.assertEqual(self.result(jid)["state"], "succeeded")
        self.assertNotIn("keepalive_wrapper", self.result(jid)["attempts"][0])


class Pointer(SpoolTest):
    """The file that tells the app where the spool is. The app made
    /run/termios read-only to guest programs, so it lives in ~/.termios."""

    def use_default_pointer(self):
        text = read_text(self.conf).replace("pointer_file =\n", "")
        with open(self.conf, "w") as f:
            f.write(text)

    def test_default_pointer_is_in_the_users_directory(self):
        self.assertFalse(jobd_module().CONFIG_DEFAULTS["pointer_file"].startswith("/run/"))
        self.use_default_pointer()
        p = self.start_daemon()
        state = os.path.join(self.dir, ".termios")
        path = os.path.join(state, "jobd.json")
        self.wait_until(lambda: os.path.exists(path), scaled(30), "no pointer in ~/.termios")
        info = load_json(path)
        self.assertEqual(info["pid"], p.pid)
        self.assertEqual(info["spool"], self.spool)
        self.assertEqual(os.stat(path).st_mode & 0o777, 0o600)
        self.assertEqual(os.stat(state).st_mode & 0o022, 0)
        self.assertEqual(os.stat(state).st_uid, os.geteuid())
        p.send_signal(signal.SIGTERM)
        p.wait(scaled(30))
        # A clean stop keeps the spool's location for jobs queued meanwhile.
        info = load_json(path)
        self.assertEqual(info["spool"], self.spool)
        self.assertIn("stopped", info)
        self.assertIsNone(self.status_file())

    def test_pointer_refused_where_others_can_write(self):
        self.use_default_pointer()
        state = os.path.join(self.dir, ".termios")
        os.mkdir(state)
        os.chmod(state, 0o777)
        p = self.start_daemon()
        self.wait_until(lambda: self.daemon_log_has(p, "closed to other users"), scaled(30),
                        "the daemon did not refuse a directory others can write")
        self.assertFalse(os.path.exists(os.path.join(state, "jobd.json")))


class Doctor(SpoolTest):
    def test_doctor(self):
        self.add("--", "true")
        p = self.job("doctor", "--json")
        checks = dict((c["check"], c["level"]) for c in json.loads(p.stdout))
        self.assertEqual(checks["spool"], "ok")
        self.assertEqual(checks["daemon"], "warn")
        self.start_daemon()
        checks = dict((c["check"], c) for c in json.loads(self.job("doctor", "--json").stdout))
        self.assertEqual(checks["daemon"]["level"], "ok")
        self.assertIn(checks["flock"]["level"], ("ok", "warn"))


if __name__ == "__main__":
    unittest.main()
