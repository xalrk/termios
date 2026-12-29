# Job file parsing, validation, configuration and schedule arithmetic, tested
# in process against the termios jobd module.

import calendar
import datetime
import json
import os
import time
import unittest

from helpers import jobd_module, scaled

m = jobd_module()


def job(**fields):
    obj = {"format": "termios-job/1", "id": "j1", "argv": ["true"]}
    obj.update(fields)
    for k, v in list(obj.items()):
        if v is None:
            del obj[k]
    return obj


def parse(data):
    return m.validate_job(m.loads_strict(data if isinstance(data, bytes) else data.encode()))


class StrictJson(unittest.TestCase):
    def reject(self, data, fragment=""):
        with self.assertRaises(m.JobError) as cm:
            parse(data)
        self.assertIn(fragment, cm.exception.reason)

    def test_minimal_job(self):
        j = parse(json.dumps(job()))
        self.assertEqual(j["argv"], ["true"])
        self.assertEqual(j["id"], "j1")

    def test_duplicate_keys(self):
        self.reject('{"format":"termios-job/1","id":"a","id":"b","argv":["x"]}', "duplicate")

    def test_unknown_field(self):
        self.reject(json.dumps(job(shell="rm -rf /")), "unknown field")

    def test_wrong_format_version(self):
        self.reject(json.dumps(job(format="termios-job/2")), "format")

    def test_nan_and_infinity(self):
        self.reject('{"format":"termios-job/1","id":"a","argv":["x"],"timeout":NaN}', "NaN")
        self.reject('{"format":"termios-job/1","id":"a","argv":["x"],"timeout":Infinity}', "Infinity")

    def test_nul_bytes(self):
        self.reject(b'{"format":"termios-job/1","id":"a","argv":["x\x00"]}', "NUL")
        self.reject('{"format":"termios-job/1","id":"a","argv":["x\\u0000y"]}', "NUL")

    def test_unpaired_surrogate(self):
        self.reject('{"format":"termios-job/1","id":"a","argv":["\\ud800"]}', "surrogate")

    def test_not_utf8(self):
        self.reject(b'{"format":"termios-job/1","id":"a","argv":["\xff"]}', "UTF-8")

    def test_oversize(self):
        self.reject(json.dumps(job(label="x" * 70000)), "larger")

    def test_deep_nesting(self):
        self.reject("[" * 5000 + "]" * 5000)

    def test_not_an_object(self):
        self.reject('["termios-job/1"]', "object")
        self.reject('"x"', "object")

    def test_trailing_garbage(self):
        self.reject(json.dumps(job()) + "{}", "invalid JSON")


class Fields(unittest.TestCase):
    def reject(self, fragment="", **fields):
        with self.assertRaises(m.JobError) as cm:
            m.validate_job(job(**fields))
        self.assertIn(fragment, cm.exception.reason)

    def test_id(self):
        for bad in ("../x", "a/b", ".hidden", "", "x" * 65, "a b", "-x", 7):
            self.reject("id", id=bad)

    def test_command_choice(self):
        self.reject("exactly one", argv=None)
        self.reject("exactly one", script="/x.sh")
        self.reject("list", argv="echo hi")
        self.reject("strings", argv=["echo", 1])
        self.reject("empty", argv=[""])
        self.reject("list", argv=[])

    def test_relative_and_traversal_paths(self):
        for bad in ("bin/x", "./x", "/a/../etc/passwd", "/a/./b", "//net/x", "/a//b", "/a/"):
            self.reject("path", stdin={"file": bad})
            self.reject("", cwd=bad)
        self.reject("absolute", argv=["bin/tool"])
        self.reject("", script="../x.sh", argv=None)

    def test_stdin_forms(self):
        self.assertEqual(m.validate_job(job(stdin={"text": "hi"}))["stdin"], {"text": "hi"})
        self.reject("exactly one", stdin={"text": "a", "file": "/x"})
        self.reject("unknown field", stdin={"pipe": "/x"})

    def test_env(self):
        self.reject("valid variable", env={"A B": "x"})
        self.reject("string", env={"A": 1})
        self.reject("env_pass", env_pass=["A", "A"])
        self.reject("env_pass", env_pass="PATH")

    def test_numbers_are_checked(self):
        self.reject("number", timeout=True)
        self.reject("between", timeout=-1)
        self.reject("between", timeout=10 ** 400)
        self.reject("integer", nice=1.5)
        self.reject("between", nice=20)
        self.reject("retry.max", retry={"max": 101})
        self.reject("retry.on", retry={"on": ["always"]})
        self.reject("exit_codes", retry={"exit_codes": [0]})
        self.reject("limits", limits={"memory": 5})

    def test_text_fields_reject_control_characters(self):
        self.reject("control", origin="evil\x1b[2J")
        self.reject("control", label="a‮b")
        self.reject("longer", origin="x" * 201)

    def test_times(self):
        t = m.validate_job(job(not_before="2030-01-02T03:04:05Z"))["not_before"]
        self.assertEqual(t, calendar.timegm((2030, 1, 2, 3, 4, 5, 0, 0, 0)))
        self.reject("form", not_before="2030-01-02 03:04:05")
        self.reject("exist", not_before="2030-02-30T00:00:00Z")
        self.reject("range", not_before=-5)

    def test_template_rules(self):
        self.assertEqual(m.validate_job(job(argv=None, template="sync", input="x", source="app"))["template"], "sync")
        self.reject("together with template", argv=None, template="sync", cwd="/")
        self.reject("template", argv=None, template="../x")
        with self.assertRaises(m.JobError):
            m.validate_job({"format": "termios-job/1", "argv": ["x"], "id": "a"}, template=True)

    def test_schedule(self):
        s = m.validate_job(job(schedule={"every": 3600}))["schedule"]
        self.assertEqual(s["catch_up"], "once")
        self.reject("every", schedule={"every": 10})
        self.reject("exactly one", schedule={"every": 60, "cron": "* * * * *"})
        self.reject("five fields", schedule={"cron": "* * *"})
        self.reject("out of range", schedule={"cron": "61 * * * *"})
        self.reject("40", id="x" * 41, schedule={"every": 60})
        self.reject("not_before", schedule={"every": 60}, not_before=5)

    def test_id_must_match_file_name(self):
        with self.assertRaises(m.JobError):
            m.validate_job(job(), expect_id="other")


class ConfigFile(unittest.TestCase):
    def test_defaults_and_lists(self):
        c = m.Config(text="allow_command = /usr/bin/git\nallow_command = /opt/*\nmax_running = 1\nclass.build.max_running = 1\n")
        self.assertEqual(c["max_running"], 1)
        self.assertEqual(c.classes, {"build": 1})
        self.assertEqual(c.lists["allow_command"], ["/usr/bin/git", "/opt/*"])
        self.assertTrue(c.env_denied("LD_PRELOAD"))
        self.assertTrue(c.env_denied("TERMIOS_JOB_ID"))
        self.assertFalse(m.Config(text="").env_denied("LD_PRELOAD"))

    def test_rejects_unknown_and_bad_values(self):
        for text in ("bogus = 1\n", "max_running = -1\n", "watch = sometimes\n", "allow_command = git\n",
                     "kill_leftovers = maybe\n", "no equals sign\n", "allow_dir = rel/dir\n"):
            with self.assertRaises(m.JobError, msg=text):
                m.Config(text=text)


class Schedules(unittest.TestCase):
    def test_every_counts_missed_slots(self):
        s = {"every": 60.0}
        st = {"last_slot": 1000.0, "anchor": 1000.0}
        self.assertEqual(m.schedule_due(s, st, 1059, 1)[0], 0)
        count, slots, nxt = m.schedule_due(s, st, 1000 + 60 * 10 + 5, 1)
        self.assertEqual(count, 10)
        self.assertEqual(slots, [1600.0])
        self.assertEqual(nxt, 1660.0)
        count, slots, _ = m.schedule_due(s, st, 1000 + 60 * 10 + 5, 3)
        self.assertEqual(slots, [1480.0, 1540.0, 1600.0])

    def test_cron_utc(self):
        c = m.Cron("30 3 * * *", utc=True)
        t0 = calendar.timegm((2026, 11, 30, 4, 0, 0, 0, 0, 0))
        self.assertEqual(c.next_after(t0), calendar.timegm((2026, 12, 1, 3, 30, 0, 0, 0, 0)))
        c = m.Cron("*/15 9-17 * * 1-5", utc=True)
        sat = calendar.timegm((2026, 11, 28, 12, 0, 0, 0, 0, 0))
        self.assertEqual(c.next_after(sat), calendar.timegm((2026, 11, 30, 9, 0, 0, 0, 0, 0)))
        c = m.Cron("0 0 1 * 0", utc=True)  # day 1 or Sunday
        self.assertEqual(c.next_after(sat), calendar.timegm((2026, 11, 29, 0, 0, 0, 0, 0, 0)))

    def test_cron_due(self):
        s = {"cron": "0 * * * *", "tz": "utc"}
        base = calendar.timegm((2026, 11, 30, 0, 0, 0, 0, 0, 0))
        count, slots, nxt = m.schedule_due(s, {"last_slot": base}, base + 5 * 3600 + 10, 2)
        self.assertEqual(count, 5)
        self.assertEqual(slots, [base + 4 * 3600, base + 5 * 3600])
        self.assertEqual(nxt, base + 6 * 3600)


def cron_reference(expr, utc, last, now):
    """Every matching minute in (last, now] and the next one, found by testing
    each minute: slow, plain and independent of the daemon's arithmetic."""
    c = m.Cron(expr, utc=utc)
    out = []
    t = (int(last) // 60 + 1) * 60
    while True:
        tm = time.gmtime(t) if utc else time.localtime(t)
        d = datetime.date(tm.tm_year, tm.tm_mon, tm.tm_mday)
        if (tm.tm_min in c.sets[0] and tm.tm_hour in c.sets[1] and tm.tm_mon in c.sets[3] and
                c._day_matches(d)):
            if t > now:
                return out, float(t)
            out.append(float(t))
        t += 60


class CronArithmetic(unittest.TestCase):
    EXPRS = ("* * * * *", "*/7 * * * *", "30 3 * * *", "*/15 9-17 * * 1-5", "0 0 1 * 0", "5,35 */6 * 2-12 *")

    def check(self, utc, start, spans):
        for expr in self.EXPRS:
            for span in spans:
                last = start + 17
                now = last + span
                ref, ref_next = cron_reference(expr, utc, last, now)
                for limit in (1, 3):
                    count, slots, nxt = m.schedule_due({"cron": expr, "tz": "utc" if utc else "local"},
                                                       {"last_slot": last}, now, limit)
                    what = "%s over %d s, limit %d" % (expr, span, limit)
                    self.assertEqual(count, len(ref), what)
                    self.assertEqual(slots, ref[-limit:], what)
                    self.assertEqual(nxt, ref_next, what)

    def test_matches_a_minute_by_minute_walk_in_utc(self):
        start = calendar.timegm((2026, 11, 27, 22, 50, 0, 0, 0, 0))
        self.check(True, start, (50, 86400 + 600, 4 * 86400 + 7))

    def test_matches_a_minute_by_minute_walk_in_local_time(self):
        old = os.environ.get("TZ")
        os.environ["TZ"] = "Europe/Berlin"
        time.tzset()
        try:
            if time.localtime(calendar.timegm((2026, 6, 1, 0, 0, 0, 0, 0, 0))).tm_gmtoff != 7200:
                self.skipTest("no zone data for Europe/Berlin")
            start = time.mktime((2026, 6, 10, 23, 10, 0, 0, 0, -1))
            self.check(False, start, (3600, 4 * 86400 + 7))
        finally:
            if old is None:
                os.environ.pop("TZ", None)
            else:
                os.environ["TZ"] = old
            time.tzset()

    def test_long_absence_is_quick(self):
        now = calendar.timegm((2026, 12, 6, 12, 0, 30, 0, 0, 0))
        for days in (7, 400):
            began = time.monotonic()
            count, slots, nxt = m.schedule_due({"cron": "* * * * *", "tz": "utc"}, {"last_slot": now - days * 86400},
                                               now, 1)
            self.assertLess(time.monotonic() - began, scaled(1.0), "%d days" % days)
            self.assertEqual(count, days * 1440)
            self.assertEqual(slots, [now - 30])
            self.assertEqual(nxt, now + 30)

    def test_long_absence_with_catch_up_all_is_quick(self):
        now = calendar.timegm((2026, 12, 6, 12, 0, 30, 0, 0, 0))
        for days in (7, 400):
            began = time.monotonic()
            count, slots, nxt = m.schedule_due({"cron": "* * * * *", "tz": "utc"}, {"last_slot": now - days * 86400},
                                               now, 1000)
            self.assertLess(time.monotonic() - began, scaled(1.0), "%d days" % days)
            self.assertEqual(count, days * 1440)
            self.assertEqual(slots, [now - 30 - 60 * k for k in range(999, -1, -1)])
            self.assertEqual(nxt, now + 30)

    def test_next_slot_is_cheap(self):
        c = m.Cron("* * * * *", utc=True)
        t = calendar.timegm((2026, 12, 6, 23, 58, 0, 0, 0, 0))
        calls = []
        real = c._timestamp
        c._timestamp = lambda *a: calls.append(a) or real(*a)
        self.assertEqual(c.next_after(t), t + 60)
        self.assertLess(len(calls), 200)  # a walk through every minute of two days: about 2900


class ClockChangeCost(unittest.TestCase):
    def test_walks_beside_a_clock_change_convert_little(self):
        # Clocks went forward on 29 March 2026 in Berlin; a per-minute
        # schedule looked at on that day and on the next converts only the
        # hours ahead, not every minute of the changed day.
        with in_zone(self, "Europe/Berlin"):
            c = m.Cron("* * * * *", utc=False)
            for wall in ((2026, 3, 29, 20, 0, 0), (2026, 3, 30, 0, 10, 0), (2026, 3, 30, 12, 0, 0)):
                t = time.mktime(wall + (0, 0, -1))
                calls = []
                real = c._timestamp
                c._timestamp = lambda *a: calls.append(a) or real(*a)
                try:
                    self.assertEqual(c.next_after(t), t + 60)
                finally:
                    del c._timestamp
                self.assertLess(len(calls), 600, time.ctime(t))


def local_moment(wall):
    """The first moment whose local time reads wall (seconds, counted as if
    local time were UTC), found by stepping through the moments a quarter of
    an hour apart that can read it. A local time that clocks skip moves
    forward by the length of the skip."""
    t = wall - time.localtime(wall).tm_gmtoff - 3 * 3600
    prev = None
    while True:
        off = time.localtime(t).tm_gmtoff
        if t + off >= wall:
            assert prev is not None, "the search started too late"
            return t if t + off == wall else wall - prev
        prev = off
        t += 900


def cron_slot_reference(expr, utc, last, now):
    """Every slot in (last, now] and the next one, found by converting each
    matching day, hour and minute on its own. A local time that occurs twice
    counts once, at its first occurrence, as for the daemon. Plain and
    independent of the daemon's walk and its shortcuts."""
    c = m.Cron(expr, utc=utc)

    def day_of(t):
        tm = time.gmtime(t) if utc else time.localtime(t)
        return datetime.date(tm.tm_year, tm.tm_mon, tm.tm_mday)

    found = set()
    one = datetime.timedelta(days=1)
    day = day_of(last) - one
    end = day_of(now) + one
    give_up = end + 6 * 366 * one
    while day <= give_up:
        if day.month in c.sets[3] and c._day_matches(day):
            for h in sorted(c.sets[1]):
                for minute in sorted(c.sets[0]):
                    if utc:
                        ts = calendar.timegm((day.year, day.month, day.day, h, minute, 0, 0, 0, 0))
                    else:
                        ts = local_moment(calendar.timegm((day.year, day.month, day.day, h, minute, 0, 0, 0, 0)))
                    if ts > last:
                        found.add(float(ts))
        if day > end and any(t > now for t in found):
            break
        day += one
    due = sorted(t for t in found if t <= now)
    later = [t for t in found if t > now]
    return due, (min(later) if later else None)


class in_zone:
    """Runs a block with TZ set to a zone, or skips the test without its data."""

    def __init__(self, test, zone):
        self.test, self.zone = test, zone

    def __enter__(self):
        self.old = os.environ.get("TZ")
        os.environ["TZ"] = self.zone
        time.tzset()
        offsets = {time.localtime(calendar.timegm((2026, mon, 15, 0, 0, 0, 0, 0, 0))).tm_gmtoff for mon in (1, 7)}
        if self.zone != "UTC" and offsets == {0}:
            self.__exit__()
            self.test.skipTest("no zone data for %s" % self.zone)
        return self

    def __exit__(self, *exc):
        if self.old is None:
            os.environ.pop("TZ", None)
        else:
            os.environ["TZ"] = self.old
        time.tzset()


class SparseSchedules(unittest.TestCase):
    """Schedules that fire less often than every few days, after absences of
    days, weeks and more than a year, compared with a slot-by-slot walk for
    every catch-up limit: 1 is catch-up once and skip, larger ones are
    catch-up all."""

    DAY = 86400
    # Weekly, monthly and yearly, some at local times that a daylight-saving
    # change skips (02:30 on a spring-forward Sunday) or repeats.
    SPARSE = ("0 4 * * 0", "30 2 * * 0", "0 4 1 * *", "15 1 1,15 * *", "0 12 13 * 5", "30 2 8 3 *", "0 0 29 2 *",
              "45 23 * * 6")
    # Denser ones whose slots sit around the hour that a change skips or repeats.
    DENSE = ("*/7 * * * *", "0,59 0-3 * * *", "15,40 2 * * *", "30 0 * * *")
    SPANS = (3 * DAY + 3600, 40 * DAY, 400 * DAY)
    LIMITS = (1, 3, 10)

    def compare(self, expr, utc, last, now, limit):
        ref, ref_next = cron_slot_reference(expr, utc, last, now)
        count, slots, nxt = m.schedule_due({"cron": expr, "tz": "utc" if utc else "local"}, {"last_slot": last}, now,
                                           limit)
        what = "%s from %s to %s, limit %d" % (expr, time.ctime(last), time.ctime(now), limit)
        self.assertEqual(count, len(ref), what)
        self.assertEqual(slots, ref[-limit:], what)
        self.assertEqual(nxt, ref_next, what)

    def sweep(self, zone, ends):
        utc = zone == "UTC"
        with in_zone(self, zone):
            for end in ends:
                now = calendar.timegm(end) if utc else time.mktime(end + (0, 0, -1))
                for expr in self.SPARSE:
                    for span in self.SPANS:
                        for limit in self.LIMITS:
                            self.compare(expr, utc, now - span - 17, now, limit)
                    # A clock set backwards: nothing is due before the last slot.
                    count, slots, _ = m.schedule_due({"cron": expr, "tz": "utc" if utc else "local"},
                                                     {"last_slot": now + 3 * self.DAY}, now, 1)
                    self.assertEqual((count, slots), (0, []), expr)
                for expr in self.DENSE:
                    for limit in self.LIMITS:
                        self.compare(expr, utc, now - self.SPANS[0] - 17, now, limit)

    def test_utc(self):
        self.sweep("UTC", ((2026, 12, 6, 12, 0, 30), (2027, 3, 1, 0, 0, 0), (2028, 3, 2, 3, 0, 0)))

    def test_new_york(self):
        # Clocks went forward on 8 March 2026 at 02:00 and back on 1 November.
        self.sweep("America/New_York", ((2026, 3, 9, 1, 0, 0), (2026, 3, 10, 12, 0, 0), (2026, 3, 11, 6, 0, 0),
                                        (2026, 11, 3, 0, 30, 0)))

    def test_lord_howe(self):
        # A half-hour change: 02:00 became 02:30 on 4 October 2026.
        self.sweep("Australia/Lord_Howe", ((2026, 10, 5, 3, 0, 0), (2026, 10, 7, 1, 0, 0), (2026, 4, 6, 10, 0, 0)))

    def test_santiago(self):
        # Changes at midnight: Sunday 00:00 does not exist on 6 September 2026.
        self.sweep("America/Santiago", ((2026, 9, 7, 0, 30, 0), (2026, 9, 8, 12, 0, 0), (2026, 4, 6, 23, 30, 0)))

    def test_absence_ending_on_a_long_day(self):
        # The last slot in the first hour of a 25-hour day (clocks went back
        # on 25 October 2026), the next look three days and a few minutes
        # later: two days before then is still that day.
        with in_zone(self, "Europe/Berlin"):
            last = time.mktime((2026, 10, 25, 0, 30, 0, 0, 0, -1))
            for expr in ("30 0 * * *", "*/7 * * * *", "0,59 0-3 * * *"):
                for limit in self.LIMITS:
                    self.compare(expr, False, last, last + 3 * self.DAY + 600, limit)

    def test_seeded_random_spans(self):
        import random
        rng = random.Random(20261206)
        with in_zone(self, "Europe/Berlin"):
            for _ in range(40):
                expr = rng.choice(self.SPARSE + self.DENSE)
                now = calendar.timegm((2026, 1, 1, 0, 0, 0, 0, 0, 0)) + rng.randrange(800 * self.DAY)
                span = rng.choice((rng.randrange(3 * self.DAY, 4 * self.DAY), rng.randrange(400 * self.DAY)))
                if expr in self.DENSE:
                    span = min(span, 4 * self.DAY)
                self.compare(expr, False, now - span, now, rng.choice(self.LIMITS))



class Durations(unittest.TestCase):
    def test_parse(self):
        self.assertEqual(m.parse_duration("90"), 90)
        self.assertEqual(m.parse_duration("5m"), 300)
        self.assertEqual(m.parse_duration("1.5h"), 5400)
        with self.assertRaises(m.JobError):
            m.parse_duration("5 minutes")


if __name__ == "__main__":
    unittest.main()
