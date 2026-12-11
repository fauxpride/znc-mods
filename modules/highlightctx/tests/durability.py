"""Journal durability and I/O-hardening scenarios for highlightctx 0.15.0.

0.15.0 changes how the journal is written without changing what is written:

  - the records produced by one incoming message (or command, or attach) go
    out in one write() and one fsync(), and the directory is fsynced only
    when a directory entry changes (journal created, temp file renamed);
  - a compaction asked for in the middle of an operation (max_event_age
    expiry reached from FinalizeEvent) runs when the operation ends;
  - every open uses O_NOFOLLOW and O_CLOEXEC; the compaction temp file is
    unlinked, recreated with O_EXCL, and removed again if the rewrite fails;
  - failed journal writes are counted and reported at the next replay;
  - an unreadable journal suspends journal writes instead of being
    overwritten; a journal with a torn last line is rewritten at load.

Most scenarios run against a small LD_PRELOAD shim (fsshim.c, compiled here
with the system C compiler) that logs the module's journal syscalls and can
make journal writes fail on demand. Where a scenario has a baseline contrast,
it applies only to a baseline older than 0.15.0; with a newer baseline it
asserts that the baseline behaves like the build under test.

Imported by suite.py; every function follows the suite's check() convention.
"""
import binascii
import os
import random
import re
import shutil
import signal
import stat
import subprocess
import time


def install(ns):
    check = ns["check"]
    finish = ns["finish"]
    filler = ns["filler"]
    labels = ns["labels"]
    events_of = ns["events_of"]
    enc_line = ns["enc_line"]
    baseline_version = ns["baseline_version"]
    norm_version = ns["norm_version"]
    Znc = ns["Znc"]
    open_zncs = ns["open_zncs"]
    V090 = ns["V090"]          # build under test
    V080 = ns["V080"]          # baseline
    ZNC_BIN = ns["ZNC_BIN"]
    ROOT = ns["ROOT"]
    EXTRA_ENV = ns["EXTRA_ENV"]
    BASE_TS = ns["BASE_TS"]

    HERE = os.path.dirname(os.path.abspath(__file__))
    SHIM = [None]

    def shim_path():
        """Compile fsshim.c once per run into ROOT."""
        if SHIM[0] is None:
            os.makedirs(ROOT, exist_ok=True)
            out = os.path.join(ROOT, "fsshim.so")
            cc = os.environ.get("CC", "cc")
            r = subprocess.run([cc, "-shared", "-fPIC", "-O2", "-o", out, os.path.join(HERE, "fsshim.c"), "-ldl"],
                               capture_output=True, text=True)
            if r.returncode != 0:
                raise RuntimeError("cannot build fsshim.so: " + r.stderr)
            os.chmod(out, 0o755)
            SHIM[0] = out
        return SHIM[0]

    def old_baseline():
        """True for a baseline older than 0.15.0, which has the old I/O."""
        try:
            return tuple(int(x) for x in baseline_version().split(".")) < (0, 15, 0)
        except ValueError:
            return True

    def builds():
        return (("baseline", V080), ("under_test", V090))

    class Box:
        """A Znc instance plus the shim's log and fail flag."""

        def __init__(self, name, so, load, chans=("#a", "#b"), shim=True, fail_match=None,
                     fail_mode="full", journal=None, files=None, start=True):
            env = dict(EXTRA_ENV)
            self.workdir = os.path.join(ROOT, name)
            self.log = os.path.join(self.workdir, "shim.log")
            self.flag = os.path.join(self.workdir, "shim.fail")
            if shim:
                pre = shim_path()
                env["LD_PRELOAD"] = (env["LD_PRELOAD"] + ":" + pre) if env.get("LD_PRELOAD") else pre
                env["HXSHIM_LOG"] = self.log
                env["HXSHIM_FAIL_FLAG"] = self.flag
                env["HXSHIM_FAIL_MODE"] = fail_mode
                if fail_match:
                    env["HXSHIM_FAIL_MATCH"] = fail_match
            self.z = Znc(self.workdir, ZNC_BIN, {"highlightctx": so}, [("highlightctx " + load).strip()],
                         chans=chans, extra_env=env)
            open_zncs.append(self.z)
            self.moddir = os.path.dirname(self.z.journal_path())
            self.jpath = self.z.journal_path()
            self.tmp = self.jpath + ".tmp"
            os.makedirs(self.moddir, exist_ok=True)
            if journal is not None:
                with open(self.jpath, "w") as f:
                    f.write(journal)
            for path, content in (files or {}).items():
                with open(path, "w") as f:
                    f.write(content)
            self.mark = 0
            if start:
                self.z.start()

        @property
        def d(self):
            return self.z.ircd

        def fail(self, on):
            if on:
                open(self.flag, "w").close()
            elif os.path.exists(self.flag):
                os.unlink(self.flag)

        def events(self):
            """Shim log entries since the last call."""
            try:
                with open(self.log) as f:
                    lines = f.read().splitlines()
            except FileNotFoundError:
                lines = []
            new = lines[self.mark:]
            self.mark = len(lines)
            return [l.split(" ") for l in new]

        def say(self, chan, nick, text, **kw):
            self.d.say(chan, nick, text, **kw)
            self.d.sync()
            return self.events()

        def registry(self):
            try:
                with open(os.path.join(self.moddir, ".registry")) as f:
                    return f.read()
            except FileNotFoundError:
                return ""

        def jbytes(self):
            try:
                with open(self.jpath, "rb") as f:
                    return f.read()
            except (FileNotFoundError, IsADirectoryError, PermissionError):
                return None

    def fsyncs(evs, which):
        """Count fsync calls on the journal ('file') or the module directory ('dir')."""
        n = 0
        for e in evs:
            if e[0] != "fsync":
                continue
            p = e[2]
            if which == "file" and p.endswith("highlightctx.journal"):
                n += 1
            elif which == "tmp" and p.endswith("highlightctx.journal.tmp"):
                n += 1
            elif which == "dir" and p.endswith("moddata/highlightctx"):
                n += 1
        return n

    def writes(evs, suffix="highlightctx.journal"):
        return sum(1 for e in evs if e[0] == "write" and e[3].endswith(suffix))

    def notes(c):
        return [b for (t, b) in c.attach_lines if b.startswith("note: ")]

    def status(c):
        return [b for (t, b) in c.command("Status") if not b.startswith("Version: highlightctx")]

    def field(lines, prefix):
        for x in lines:
            if x.startswith(prefix):
                return x
        return None

    def reg_value(reg, key):
        """Value of `key` in a ZNC .registry file (keys and values are stored
        with %XX; escapes, e.g. journal%5f;write%5f;failures)."""
        def unesc(x):
            return re.sub(r"%([0-9a-fA-F]{2});", lambda m: chr(int(m.group(1), 16)), x)
        for line in reg.splitlines():
            k, _, v = line.partition(" ")
            if unesc(k) == key:
                return unesc(v)
        return None

    def cmd(c, line):
        return [b for (t, b) in c.command(line) if not b.startswith("Version: highlightctx")]

    def hexs(s):
        return binascii.hexlify(s.encode()).decode().upper()

    def B(eid, chan, ts, cap, before, trig_nick, trig_text):
        return "\t".join(["B", str(eid), hexs(chan), str(ts), str(cap),
                          ",".join(enc_line(ts - 1 - i, "T", "x", t) for i, t in enumerate(before)),
                          enc_line(ts, "T", trig_nick, trig_text)])

    def A(eid, ts, nick, text):
        return "\t".join(["A", str(eid), enc_line(ts, "T", nick, text)])

    def run_detached(so, name, traffic, load="before=2 after=2", **kw):
        """Start, feed `traffic` [(chan, nick, text)], attach once, return
        (events, notes, status, journal_after_traffic)."""
        bx = Box(name, so, load, **kw)
        for chan, nick, text in traffic:
            bx.d.say(chan, nick, text)
        bx.d.sync()
        j = bx.z.journal_lines()
        c = bx.z.client()
        r = (events_of(c), notes(c), status(c), j)
        c.quit(); finish(bx.z)
        return r

    # ------------------------------------------------------------------
    # fsync batching
    # ------------------------------------------------------------------

    def dur_one_fsync_per_message():
        """One write and one fsync per incoming message, and no directory
        fsync except when the journal is created or replaced.

        before=1 after=2 max_event_lines=5, all on #a:
          P1         no event                        -> no records
          T0 tim     starts the event, creates file  -> B
          L1 tim     after[0] extends: target 0+1+2=3, total 1+1+3=5 <= 5 -> A, X
          L2 tim     after[1]: target 1+1+2=4, total 6 > 5 -> capped -> A, X, C
          L3         after size 3 = target 3 -> finalized -> A, F
        The baseline fsyncs the file and the directory once per record:
        2, 4, 6 and 4 calls. The build under test: 1 file fsync per message,
        plus 1 directory fsync for the message that created the journal.
        Attach: the baseline appends D and compacts (2 + 2 fsyncs); the build
        under test discards the queued D because the compaction that follows
        already reflects it (tmp fsync + directory fsync only)."""
        scn = "dur_one_fsync_per_message"
        steps = [("P1", "alice", "P1 chatter"), ("T0", "bob", "T0 tim one"), ("L1", "carol", "L1 tim two"),
                 ("L2", "dave", "L2 tim three"), ("L3", "alice", "L3 chatter")]
        res = {}
        for tag, so in builds():
            bx = Box("%s_%s" % (scn, tag), so, "before=1 after=2 max_event_lines=5", chans=("#a",))
            bx.events()
            per = {}
            for lab, nick, text in steps:
                ev = bx.say("#a", nick, text)
                per[lab] = (fsyncs(ev, "file"), fsyncs(ev, "dir"), writes(ev))
            jb = bx.jbytes()
            c = bx.z.client()
            ev = bx.events()
            per["attach"] = (fsyncs(ev, "file"), fsyncs(ev, "dir"), writes(ev), fsyncs(ev, "tmp"))
            res[tag] = dict(per=per, journal=jb, events=events_of(c), after=bx.jbytes())
            c.quit(); finish(bx.z)
        n, b = res["under_test"], res["baseline"]
        check(scn, "no journal I/O for a line outside any event", n["per"]["P1"] == (0, 0, 0), repr(n["per"]["P1"]))
        check(scn, "creating message: 1 write, 1 file fsync, 1 dir fsync", n["per"]["T0"] == (1, 1, 1), repr(n["per"]["T0"]))
        for lab in ("L1", "L2", "L3"):
            check(scn, "%s: 1 write, 1 file fsync, no dir fsync" % lab, n["per"][lab] == (1, 0, 1), repr(n["per"][lab]))
        check(scn, "attach: compaction only (tmp fsync + dir fsync), no append",
              n["per"]["attach"] == (0, 1, 0, 1), repr(n["per"]["attach"]))
        check(scn, "journal byte-identical to the baseline after the traffic", n["journal"] == b["journal"],
              "\nbase=%r\nnew =%r" % (b["journal"], n["journal"]))
        check(scn, "journal holds B, A, X, A, X, C, A, F",
              [l.split(b"\t")[0] for l in (n["journal"] or b"").splitlines()] == [b"B", b"A", b"X", b"A", b"X", b"C", b"A", b"F"],
              repr(n["journal"]))
        check(scn, "replay identical to the baseline", n["events"] == b["events"], "\n%r\n%r" % (b["events"], n["events"]))
        check(scn, "journal empty after replay", n["after"] == b"" and b["after"] == b"", repr((b["after"], n["after"])))
        if old_baseline():
            check(scn, "baseline: file and dir fsync per record (2/4/6/4)",
                  [b["per"][k][:2] for k in ("T0", "L1", "L2", "L3")] == [(1, 1), (2, 2), (3, 3), (2, 2)],
                  repr(b["per"]))
        else:
            check(scn, "baseline %s batches the same way" % baseline_version(), b["per"] == n["per"], repr(b["per"]))

    def dur_batch_equivalence():
        """Differential: a long, seeded mix of traffic produces a byte-identical
        journal at every checkpoint and an identical replay on both builds.

        Three channels, text/notice/action kinds, an excluded channel, an
        excluded nick, self lines, chained extensions, capped events,
        max_events=6 so pending events are shed, enough volume to cross the
        512-line compaction floor, and a SIGKILL restart part-way through.
        max_event_age stays off: its compaction is the one place where 0.15.0
        deliberately writes different (equivalent) bytes; see
        dur_expired_event_not_resurrected."""
        scn = "dur_batch_equivalence"
        rnd = random.Random(150)
        chans = ("#a", "#b", "#c", "#quiet")
        nicks = ["alice", "bob", "carol", "dave", "spam", "tim"]
        script = []
        for i in range(1600):
            ch = rnd.choice(chans)
            nick = rnd.choice(nicks)
            roll = rnd.random()
            if roll < 0.25:
                text = "M%d hey tim" % i
            elif roll < 0.22:
                text = "M%d tim_ decorated" % i
            else:
                text = "M%d chatter" % i
            kind = rnd.choice("TTTTNA")
            script.append((ch, nick, text, kind))
        res = {}
        for tag, so in builds():
            bx = Box("%s_%s" % (scn, tag), so,
                     "before=3 after=3 max_events=6 max_event_lines=12 excludes=#quiet,spam", chans=chans, shim=False)
            cps = []
            for i, (ch, nick, text, kind) in enumerate(script):
                bx.d.say(ch, nick, text, kind=kind)
                if i % 100 == 99:
                    bx.d.sync()
                    cps.append(bx.jbytes())
                if i == 900:
                    bx.d.sync()
                    bx.z.stop(kill=True)
                    bx.z.start()
            bx.d.sync()
            cps.append(bx.jbytes())
            c = bx.z.client()
            res[tag] = dict(cps=cps, events=events_of(c), notes=notes(c), after=bx.jbytes())
            c.quit(); finish(bx.z)
        n, b = res["under_test"], res["baseline"]
        same = [i for i, (x, y) in enumerate(zip(b["cps"], n["cps"])) if x == y]
        check(scn, "journal byte-identical at all %d checkpoints" % len(n["cps"]), len(same) == len(n["cps"]),
              "differs at %r" % [i for i in range(len(n["cps"])) if i not in same])
        sizes = [len((x or b"").splitlines()) for x in n["cps"]]
        check(scn, "the journal was compacted while detached (it shrank between checkpoints)",
              any(b2 < a2 for a2, b2 in zip(sizes, sizes[1:])), repr(sizes))
        check(scn, "replay identical", n["events"] == b["events"], "%d vs %d events" % (len(b["events"]), len(n["events"])))
        check(scn, "drop notes identical", n["notes"] == b["notes"], "\n%r\n%r" % (b["notes"], n["notes"]))
        check(scn, "events were shed by max_events", any("to stay within max_events=6" in x for x in n["notes"]), repr(n["notes"]))
        check(scn, "the traffic produced extensions and capped events (X and C records on disk)",
              any(b"\nX\t" in (x or b"") for x in n["cps"]) and any(b"\nC\t" in (x or b"") for x in n["cps"]),
              "")
        check(scn, "replay has extended events", any(e["triggers"] for e in n["events"]),
              repr([e["raw_header"] for e in n["events"]]))
        check(scn, "journal identical after replay", n["after"] == b["after"], "")

    # ------------------------------------------------------------------
    # open flags and the temp file
    # ------------------------------------------------------------------

    def dur_open_flags():
        """Every journal, temp-file and directory open uses O_NOFOLLOW (files)
        and O_CLOEXEC; the temp file is created with O_CREAT|O_EXCL."""
        scn = "dur_open_flags"
        res = {}
        for tag, so in builds():
            bx = Box("%s_%s" % (scn, tag), so, "before=1 after=1", chans=("#a",))
            # say() returns (and consumes) the log entries it caused, so keep them.
            ev = bx.say("#a", "bob", "T0 tim")
            ev += bx.say("#a", "alice", "L1 chatter")
            c = bx.z.client()
            c.quit()
            bx.z.stop()
            bx.z.start()        # load path reads the journal
            ev += bx.events()
            opens = [(int(e[1], 16), int(e[2]), e[3]) for e in ev if e[0] == "open"]
            res[tag] = opens
            finish(bx.z)
        n = res["under_test"]
        mine = [(f, r, p) for (f, r, p) in n if "highlightctx.journal" in p or p.endswith("moddata/highlightctx")]
        check(scn, "journal, temp file and directory were opened", any(p.endswith(".tmp") for _, _, p in mine)
              and any(p.endswith(".journal") for _, _, p in mine) and any(p.endswith("highlightctx") for _, _, p in mine), repr(mine))
        bad_cloexec = [(hex(f), p) for f, r, p in mine if not f & os.O_CLOEXEC]
        check(scn, "all opens use O_CLOEXEC", not bad_cloexec, repr(bad_cloexec))
        bad_nofollow = [(hex(f), p) for f, r, p in mine if "highlightctx.journal" in p and not f & os.O_NOFOLLOW]
        check(scn, "all journal and temp-file opens use O_NOFOLLOW", not bad_nofollow, repr(bad_nofollow))
        appends = [f for f, r, p in mine if p.endswith(".journal") and f & os.O_APPEND]
        check(scn, "the append opens were observed (creating and existing journal)", len(appends) >= 2, repr([hex(f) for f in appends]))
        tmp_creates = [f for f, r, p in mine if p.endswith(".tmp")]
        check(scn, "temp file always created with O_CREAT|O_EXCL",
              tmp_creates and all((f & os.O_CREAT) and (f & os.O_EXCL) for f in tmp_creates), repr([hex(f) for f in tmp_creates]))
        check(scn, "load reads the journal with open(), not following links",
              any(p.endswith(".journal") and (f & 3) == os.O_RDONLY and f & os.O_NOFOLLOW for f, r, p in mine), repr(mine))
        if old_baseline():
            b = res["baseline"]
            check(scn, "baseline: appends without O_NOFOLLOW/O_CLOEXEC",
                  any(p.endswith(".journal") and not f & os.O_NOFOLLOW for f, r, p in b), repr(b))

    def dur_tmp_symlink_not_followed():
        """A symlink planted at highlightctx.journal.tmp is replaced, not
        written through. The baseline truncates and overwrites its target and
        then renames the symlink over the journal."""
        scn = "dur_tmp_symlink_not_followed"
        res = {}
        for tag, so in builds():
            bx = Box("%s_%s" % (scn, tag), so, "before=1 after=1", chans=("#a",), shim=False)
            victim = os.path.join(bx.workdir, "victim.txt")
            with open(victim, "w") as f:
                f.write("VICTIM CONTENT\n")
            subprocess.run(["chown", "znctest:znctest", victim], check=True)
            bx.d.say("#a", "bob", "T0 tim")
            filler(bx.d, "#a", ["L1"])
            bx.d.sync()
            os.symlink(victim, bx.tmp)
            c = bx.z.client()      # replay -> compaction
            evs = events_of(c)
            c.quit()
            with open(victim) as f:
                vc = f.read()
            res[tag] = dict(victim=vc, jlink=os.path.islink(bx.jpath), tmp=os.path.lexists(bx.tmp),
                            jmode=stat.S_IMODE(os.lstat(bx.jpath).st_mode) if os.path.lexists(bx.jpath) else None,
                            events=evs)
            finish(bx.z)
        n = res["under_test"]
        check(scn, "target of the planted symlink untouched", n["victim"] == "VICTIM CONTENT\n", repr(n["victim"]))
        check(scn, "journal is a regular 0600 file, symlink gone", not n["jlink"] and n["jmode"] == 0o600 and not n["tmp"], repr(n))
        check(scn, "replay unaffected", len(n["events"]) == 1, repr(n["events"]))
        if old_baseline():
            b = res["baseline"]
            check(scn, "baseline: target truncated and journal replaced by the symlink",
                  b["victim"] == "" and b["jlink"], repr(b))

    def dur_stale_tmp_permissions():
        """A temp file that already exists with mode 0644 is replaced, so its
        permissions never reach the journal. The baseline truncated and reused
        it, and the journal became 0644 after the rename."""
        scn = "dur_stale_tmp_permissions"
        res = {}
        for tag, so in builds():
            bx = Box("%s_%s" % (scn, tag), so, "before=1 after=1", chans=("#a",), shim=False)
            bx.d.say("#a", "bob", "T0 tim")
            filler(bx.d, "#a", ["L1"])
            bx.d.sync()
            with open(bx.tmp, "w") as f:      # planted after load, so load-time cleanup cannot remove it
                f.write("stale\n")
            os.chmod(bx.tmp, 0o644)
            subprocess.run(["chown", "znctest:znctest", bx.tmp], check=True)
            c = bx.z.client()
            c.quit()
            res[tag] = stat.S_IMODE(os.stat(bx.jpath).st_mode)
            finish(bx.z)
        check(scn, "journal is 0600 after the rewrite", res["under_test"] == 0o600, oct(res["under_test"]))
        if old_baseline():
            check(scn, "baseline: journal inherited 0644", res["baseline"] == 0o644, oct(res["baseline"]))

    def dur_stale_tmp_removed_at_load():
        """With journaling on, a temp file left by a crash during compaction is
        removed at load. It is never valid: a completed rewrite renames it."""
        scn = "dur_stale_tmp_removed_at_load"
        res = {}
        for tag, so in builds():
            bx = Box("%s_%s" % (scn, tag), so, "before=1 after=1", chans=("#a",), shim=False, start=False,
                     journal="", files={})
            with open(bx.tmp, "w") as f:
                f.write(A(9, BASE_TS, "bob", "SECRET partial copy") + "\n")
            bx.z.start()
            res[tag] = os.path.exists(bx.tmp)
            c = bx.z.client()
            evs = events_of(c)
            c.quit(); finish(bx.z)
            res[tag + "_events"] = evs
        check(scn, "stale temp file removed at load", res["under_test"] is False, repr(res))
        check(scn, "its content is not loaded", res["under_test_events"] == [], repr(res["under_test_events"]))
        if old_baseline():
            check(scn, "baseline: left in place", res["baseline"] is True, repr(res))

    def dur_failed_compaction_removes_tmp():
        """A compaction whose temp-file write fails part-way leaves no temp
        file behind (the baseline left a partial copy of message text), is
        counted as a journal write failure, and leaves the journal usable.

        The compaction is the one that follows the journal crossing its 512-line
        floor while detached: 60 events x (B + 8 A + F) = 600 lines."""
        scn = "dur_failed_compaction_removes_tmp"
        res = {}
        for tag, so in builds():
            bx = Box("%s_%s" % (scn, tag), so, "before=0 after=8 max_events=off", chans=("#a",),
                     fail_match=".journal.tmp", fail_mode="partial")
            bx.fail(True)
            for i in range(60):
                bx.d.say("#a", "bob", "E%d tim" % i)
                filler(bx.d, "#a", ["E%dL%d" % (i, k) for k in range(8)])
            bx.d.sync()
            ev = bx.events()
            tmp_left = os.path.exists(bx.tmp)
            tmp_text = open(bx.tmp, "rb").read() if tmp_left else b""
            failed_tmp_writes = sum(1 for e in ev if e[0] == "write" and e[2] == "-1" and e[3].endswith(".tmp"))
            reg = bx.registry()
            bx.fail(False)
            c = bx.z.client()
            r = dict(tmp_left=tmp_left, tmp_text=tmp_text, failed=failed_tmp_writes, reg=reg,
                     events=events_of(c), notes=notes(c), st=status(c), after_tmp=os.path.exists(bx.tmp))
            c.quit(); finish(bx.z)
            res[tag] = r
        n, b = res["under_test"], res["baseline"]
        check(scn, "compaction was attempted and failed", n["failed"] >= 1, repr(n["failed"]))
        check(scn, "no temp file left after the failures", not n["tmp_left"], repr(n["tmp_text"][:80]))
        check(scn, "failure count persisted in NV before replay",
              reg_value(n["reg"], "journal_write_failures") == str(n["failed"]), repr(n["reg"]))
        check(scn, "all 60 events replayed", len(n["events"]) == 60, repr(len(n["events"])))
        note = [x for x in n["notes"] if "journal write(s) failed" in x]
        check(scn, "replay reports the failed writes with the error",
              len(note) == 1 and note[0].startswith("note: %d journal write(s) failed since the last replay (last error: No space left on device)" % n["failed"]),
              repr(n["notes"]))
        check(scn, "counter cleared after the replay", "journal write failures since last replay: 0" in n["st"], repr(n["st"]))
        check(scn, "replay identical to the baseline", n["events"] == b["events"], "")
        check(scn, "temp file gone after the replay's compaction", not n["after_tmp"], "")
        if old_baseline():
            check(scn, "baseline: partial temp file with message text left behind",
                  b["tmp_left"] and len(b["tmp_text"]) > 0, repr(b["tmp_text"][:60]))
            check(scn, "baseline: no failure note", not any("journal write" in x for x in b["notes"]), repr(b["notes"]))

    # ------------------------------------------------------------------
    # failure reporting
    # ------------------------------------------------------------------

    def dur_append_failure_reported():
        """Journal appends that fail while detached are counted and reported
        at the next replay. before=1 after=2: the trigger, L1 and L2 each
        produce one batch, so 3 failures; the event itself replays from
        memory. A second run SIGKILLs ZNC before attaching: the event is lost
        (it never reached disk) but the count survives in NV and is reported,
        so the loss is not silent."""
        scn = "dur_append_failure_reported"
        res = {}
        for tag, so in builds():
            out = {}
            for variant in ("live", "restart"):
                bx = Box("%s_%s_%s" % (scn, tag, variant), so, "before=1 after=2", chans=("#a",))
                bx.fail(True)
                filler(bx.d, "#a", ["P1"])
                bx.d.say("#a", "bob", "T0 tim")
                filler(bx.d, "#a", ["L1", "L2"])
                bx.d.sync()
                bx.fail(False)
                reg = bx.registry()
                if variant == "restart":
                    bx.z.stop(kill=True)
                    bx.z.start()
                c = bx.z.client()
                out[variant] = dict(events=events_of(c), notes=notes(c), st=status(c), reg=reg)
                c.quit(); finish(bx.z)
            res[tag] = out
        n = res["under_test"]
        want = "note: 3 journal write(s) failed since the last replay (last error: No space left on device), so some highlight context was not saved to disk."
        for variant in ("live", "restart"):
            v = n[variant]
            check(scn, "%s: replay starts with the failure note" % variant,
                  any(x.startswith(want) for x in v["notes"]), repr(v["notes"]))
            check(scn, "%s: counter cleared after the replay" % variant,
                  "journal write failures since last replay: 0" in v["st"], repr(v["st"]))
        check(scn, "live: the event replays from memory",
              [labels(e) for e in n["live"]["events"]] == [["P1", "*T0", "L1", "L2"]], repr(n["live"]["events"]))
        check(scn, "restart: the event was not on disk and is gone", n["restart"]["events"] == [], repr(n["restart"]["events"]))
        check(scn, "failures persisted in NV before the replay",
              reg_value(n["restart"]["reg"], "journal_write_failures") == "3"
              and reg_value(n["restart"]["reg"], "journal_last_error") == "No space left on device", repr(n["restart"]["reg"]))
        if old_baseline():
            b = res["baseline"]
            check(scn, "baseline: no note in either case",
                  not any("journal" in x for x in b["live"]["notes"] + b["restart"]["notes"]), repr(b))
            check(scn, "baseline: event equally lost after restart", b["restart"]["events"] == [], repr(b["restart"]["events"]))

    def dur_failure_status_line():
        """Status shows the failure count and last error while attached, and
        0 normally. A command's failed journal write (here Compact's rewrite,
        made to fail at its fsync) is counted too."""
        scn = "dur_failure_status_line"
        bx = Box(scn, V090, "before=1 after=1", chans=("#a",), fail_match=".journal.tmp")
        c = bx.z.client()
        st0 = status(c)
        bx.fail(True)
        r = [b for (t, b) in c.command("Compact")]
        st1 = status(c)
        bx.fail(False)
        r2 = [b for (t, b) in c.command("Compact")]
        c.quit(); finish(bx.z)
        check(scn, "Status shows 0 normally", "journal write failures since last replay: 0" in st0, repr(st0))
        check(scn, "failed Compact reports failure", "Journal compaction failed." in r, repr(r))
        check(scn, "Status shows the count and error (empty rewrite, so the fsync is what fails)",
              "journal write failures since last replay: 1 (last error: Input/output error)" in st1, repr(st1))
        check(scn, "Compact works again", "Journal compacted." in r2, repr(r2))

    # ------------------------------------------------------------------
    # unreadable journal
    # ------------------------------------------------------------------

    def unreadable_case(scn, tag, so, breaker, reason):
        """Write a pending event, stop, make the journal unreadable with
        `breaker`, start, capture another event, attach."""
        bx = Box("%s_%s" % (scn, tag), so, "before=1 after=1", chans=("#a",), shim=False)
        bx.d.say("#a", "bob", "OLD0 tim")
        filler(bx.d, "#a", ["OLD1"])
        bx.d.sync()
        bx.z.stop()
        original = bx.jbytes()
        breaker(bx)
        bx.z.start()
        load_out = bx.z.output()
        bx.d.say("#a", "carol", "NEW0 tim")
        filler(bx.d, "#a", ["NEW1"])
        bx.d.sync()
        c = bx.z.client()
        r = dict(original=original, events=events_of(c), notes=notes(c), st=status(c),
                 load=load_out, cmp=[b for (t, b) in c.command("Compact")],
                 clr=[b for (t, b) in c.command("ClearPending")])
        c.quit()
        return bx, r

    def dur_unreadable_journal_not_overwritten():
        """A journal that exists but cannot be read (mode 000 for the ZNC user)
        suspends journal writes for the session. It is neither treated as
        empty nor overwritten by the first compaction, which is what the
        baseline did, destroying the pending event it held. After the file is
        fixed, reloading the module recovers that event."""
        scn = "dur_unreadable_journal_not_overwritten"

        def lock(bx):
            os.chmod(bx.jpath, 0)

        res = {}
        for tag, so in builds():
            bx, r = unreadable_case(scn, tag, so, lock, "Permission denied")
            r["after"] = bx.jbytes()
            r["mode"] = stat.S_IMODE(os.stat(bx.jpath).st_mode)
            os.chmod(bx.jpath, 0o600)
            c = bx.z.client()
            r["reload"] = [b for (t, b) in c.status_cmd("*status", "UpdateMod highlightctx")]
            c.quit()
            c = bx.z.client()
            r["recovered"] = events_of(c)
            c.quit(); finish(bx.z)
            res[tag] = r
        n = res["under_test"]
        check(scn, "load message warns and names the error",
              "the journal file exists but could not be read (Permission denied), so journal writes are suspended" in n["load"],
              [l for l in n["load"].splitlines() if "Loaded highlightctx" in l][-1:])
        check(scn, "replay notes the suspension",
              any(x.startswith("note: journal writes are suspended for this session because the journal file could not be read when highlightctx loaded (Permission denied).") for x in n["notes"]),
              repr(n["notes"]))
        check(scn, "Status says suspended",
              any(x.startswith("journal: enabled, but suspended for this session: the journal file could not be read at load (Permission denied)") for x in n["st"]),
              repr([x for x in n["st"] if x.startswith("journal")]))
        check(scn, "capture still works in memory", [labels(e) for e in n["events"]] == [["*NEW0", "NEW1"]], repr(n["events"]))
        check(scn, "Compact refuses while suspended",
              any(x.startswith("Journal not compacted: journal writes are suspended") for x in n["cmp"]), repr(n["cmp"]))
        check(scn, "ClearPending writes nothing while suspended",
              "Cleared all open/pending highlight events. Journal writes are suspended for this session, so nothing was written to disk." in n["clr"],
              repr(n["clr"]))
        check(scn, "file untouched (bytes and mode)", n["after"] == n["original"] and n["mode"] == 0, repr((oct(n["mode"]),)))
        check(scn, "after fixing it, UpdateMod recovers the old event",
              [labels(e) for e in n["recovered"]] == [["*OLD0", "OLD1"]], repr(n["recovered"]))
        if old_baseline():
            b = res["baseline"]
            check(scn, "baseline: file silently replaced, old event destroyed",
                  b["recovered"] == [] and b["original"] and b["mode"] == 0o600, repr((b["recovered"], oct(b["mode"]))))

    def dur_journal_path_not_a_file():
        """A directory or a symlink at the journal path also suspends journal
        writes, with the reason in the load message, and nothing is written
        through or over it."""
        scn = "dur_journal_path_not_a_file"

        def make_dir(bx):
            os.unlink(bx.jpath)
            os.mkdir(bx.jpath)
            subprocess.run(["chown", "znctest:znctest", bx.jpath], check=True)

        def make_link(bx):
            target = os.path.join(bx.workdir, "elsewhere.journal")
            shutil.move(bx.jpath, target)
            subprocess.run(["chown", "znctest:znctest", target], check=True)
            os.symlink(target, bx.jpath)
            bx.target = target

        for label, breaker, reason in (("dir", make_dir, "not a regular file"),
                                       ("symlink", make_link, "Too many levels of symbolic links")):
            bx, r = unreadable_case(scn + "_" + label, "under_test", V090, breaker, reason)
            check(scn, "%s: load message names the reason" % label,
                  "could not be read (%s)" % reason in r["load"], [l for l in r["load"].splitlines() if "Loaded" in l][-1:])
            check(scn, "%s: capture works in memory" % label, [labels(e) for e in r["events"]] == [["*NEW0", "NEW1"]], repr(r["events"]))
            if label == "dir":
                check(scn, "dir: still an empty directory, no temp file", os.path.isdir(bx.jpath) and os.listdir(bx.jpath) == []
                      and not os.path.exists(bx.tmp), "")
            else:
                with open(bx.target, "rb") as f:
                    tgt = f.read()
                check(scn, "symlink: still a symlink, target unchanged",
                      os.path.islink(bx.jpath) and tgt == r["original"], repr(tgt[:60]))
            finish(bx.z)

    # ------------------------------------------------------------------
    # torn last line
    # ------------------------------------------------------------------

    def dur_torn_tail_rewritten():
        """A journal whose last line was cut short by a crash is rewritten at
        load, so the first record appended afterwards does not join the
        fragment. The baseline appended straight after it, and the new event's
        B record was lost at the next load.

        Journal: event 1 complete (B, A, F) + half of an A record, no newline.
        Then event 2 is captured, ZNC is SIGKILLed and restarted, and both
        events must replay."""
        scn = "dur_torn_tail_rewritten"
        t = BASE_TS - 500
        good = [B(1, "#a", t, 1, ["c1"], "bob", "E1T tim"), A(1, t + 1, "carol", "E1A0"), "F\t1\t0"]
        torn = A(1, t + 2, "carol", "E1A1 torn")
        journal = "\n".join(good) + "\n" + torn[:len(torn) // 2]
        res = {}
        for tag, so in builds():
            bx = Box("%s_%s" % (scn, tag), so, "before=1 after=1", chans=("#a",), shim=False, start=False, journal=journal)
            bx.z.start()
            after_load = bx.jbytes()
            bx.d.say("#a", "bob", "E2T tim")
            filler(bx.d, "#a", ["E2A0"])
            bx.d.sync()
            bx.z.stop(kill=True)
            bx.z.start()
            c = bx.z.client()
            res[tag] = dict(after_load=after_load, events=events_of(c))
            c.quit(); finish(bx.z)
        n = res["under_test"]
        frag = torn[:len(torn) // 2].encode()
        check(scn, "journal rewritten at load: ends with a newline, no fragment",
              n["after_load"].endswith(b"\n") and frag not in n["after_load"], repr(n["after_load"][-60:]))
        check(scn, "both events survive the restart",
              [(e["id"], labels(e)) for e in n["events"]] == [(1, ["c1", "*E1T", "E1A0"]), (2, ["*E2T", "E2A0"])],
              repr([(e["id"], labels(e)) for e in n["events"]]))
        if old_baseline():
            b = res["baseline"]
            check(scn, "baseline: event 2 lost", [e["id"] for e in b["events"]] == [1], repr([e["id"] for e in b["events"]]))

    def dur_torn_tail_newline_fallback():
        """If the load-time rewrite fails as well, the next append starts with
        a newline, so the new record still lands on a line of its own."""
        scn = "dur_torn_tail_newline_fallback"
        t = BASE_TS - 500
        torn = A(1, t + 2, "carol", "E1A1 torn")
        journal = "\n".join([B(1, "#a", t, 1, [], "bob", "E1T tim"), "F\t1\t0"]) + "\n" + torn[:31]
        bx = Box(scn, V090, "before=1 after=1", chans=("#a",), start=False, journal=journal,
                 fail_match=".journal.tmp")
        bx.fail(True)
        bx.z.start()
        bx.fail(False)
        bx.d.say("#a", "bob", "E2T tim")
        filler(bx.d, "#a", ["E2A0"])
        bx.d.sync()
        raw = bx.jbytes()
        bx.z.stop(kill=True)
        bx.z.start()
        c = bx.z.client()
        evs = events_of(c)
        nts = notes(c)
        c.quit(); finish(bx.z)
        check(scn, "fragment kept, new records start on a fresh line",
              (torn[:31] + "\nB\t2\t").encode() in raw, repr(raw[-200:]))
        check(scn, "both events survive the restart", [e["id"] for e in evs] == [1, 2], repr([e["raw_header"] for e in evs]))
        check(scn, "the failed load-time rewrite is reported", any("1 journal write(s) failed" in x for x in nts), repr(nts))

    # ------------------------------------------------------------------
    # compaction deferred to the end of the operation
    # ------------------------------------------------------------------

    def dur_expired_event_not_resurrected():
        """An event that has already outlived max_event_age when it finalizes
        is expired at once. The baseline compacted the journal at that moment,
        while FeedOpenEvents still listed the event as open, so the rewritten
        journal held it as an open event: a restart before the next compaction
        brought it back and it was expired, and counted, a second time. The
        message text also stayed on disk until then.

        This is reachable with a single open event (0.9.0 and later) whenever
        max_event_age is set and an event takes longer than that to collect its
        after window, e.g. in a quiet channel. The fake server's clock is a
        year in the past, so every event here is already older than 1d."""
        scn = "dur_expired_event_not_resurrected"
        res = {}
        for tag, so in builds():
            bx = Box("%s_%s" % (scn, tag), so, "before=1 after=2 max_event_age=1d", chans=("#a",), shim=False)
            filler(bx.d, "#a", ["P1"])
            bx.d.say("#a", "bob", "E0 tim secret words")
            filler(bx.d, "#a", ["L1", "L2"])
            bx.d.sync()
            j = bx.z.journal_lines()
            reg = bx.registry()
            bx.z.stop(kill=True)
            bx.z.start()
            c = bx.z.client()
            res[tag] = dict(journal=j, reg=reg, events=events_of(c), notes=notes(c))
            c.quit(); finish(bx.z)
        n = res["under_test"]
        check(scn, "expired event's text purged from disk at once", n["journal"] == [], repr(n["journal"]))
        check(scn, "drop counted once in NV", reg_value(n["reg"], "dropped_by_age") == "1", repr(n["reg"]))
        check(scn, "nothing replayed", n["events"] == [], repr(n["events"]))
        check(scn, "replay reports exactly 1 expiry",
              any(x.startswith("note: 1 older highlight event(s) were dropped before this replay (1 expired after max_event_age=1d)") for x in n["notes"]),
              repr(n["notes"]))
        if old_baseline():
            b = res["baseline"]
            check(scn, "baseline: journal still holds the event as open (B, A, A, no F/D)",
                  [l.split("\t")[0] for l in b["journal"]] == ["B", "A", "A"], repr([l[:2] for l in b["journal"]]))
            check(scn, "baseline: expired again after the restart and counted twice",
                  any("(2 expired after max_event_age=1d)" in x for x in b["notes"]), repr(b["notes"]))

    def dur_legacy_overlap_compaction():
        """Three open events on one channel, as only a journal written by 0.8.0
        or earlier can contain, with max_event_age=1d. One channel line
        finalizes events 1 and 3 (after_cap 1) and feeds event 2 (after_cap 5).
        Both finalized events are already past the age limit, so each is
        expired as it finalizes.

        In the baseline, event 3's expiry compacted the journal while event 2
        had been moved to slot 0 and slot 1 still held its moved-from shell.
        CString has no move assignment, so the shell kept its channel and
        trigger but its before and after lists were empty, and its B record,
        written after the good one, replaced it at the next load: event 2 came
        back without context. Event 3, still listed as open, was journaled as
        open, came back too, and was replayed although it had expired: after
        the restart it finalized behind the younger event 2, and expiry only
        looks at the front of the queue. The build under test compacts after
        the loop, and only event 2 replays, intact."""
        scn = "dur_legacy_overlap_compaction"
        old = BASE_TS - 400 * 86400
        recent = int(time.time()) - 60
        journal = "\n".join([
            B(1, "#a", old, 1, [], "bob", "E1T tim"),
            B(2, "#a", recent, 5, ["c2"], "carol", "E2T tim keep me"),
            B(3, "#a", old + 5, 1, [], "dave", "E3T tim"),
        ]) + "\n"
        res = {}
        for tag, so in builds():
            bx = Box("%s_%s" % (scn, tag), so, "before=1 after=1 max_event_age=1d", chans=("#a",), shim=False,
                     start=False, journal=journal)
            bx.z.start()
            bx.d.ts = int(time.time())
            filler(bx.d, "#a", ["LIVE1"])
            bx.d.sync()
            j = bx.z.journal_lines()
            bx.z.stop(kill=True)
            bx.z.start()
            c = bx.z.client()
            raw = [b for (t, b) in c.attach_lines]
            res[tag] = dict(journal=j, events=events_of(c), raw=raw)
            c.quit(); finish(bx.z)
        n = res["under_test"]
        ev2 = [e for e in n["events"] if e["id"] == 2]
        check(scn, "event 2 recovered with channel, trigger and context",
              len(ev2) == 1 and ev2[0]["raw_header"] == "[#a] highlight event #2 (partial, before=1, after=1/5)"
              and labels(ev2[0]) == ["c2", "*E2T", "LIVE1"], repr([(e["raw_header"], labels(e)) for e in n["events"]]))
        check(scn, "only event 2 replays (1 and 3 expired)", [e["id"] for e in n["events"]] == [2], repr([e["id"] for e in n["events"]]))
        check(scn, "journal before restart holds exactly event 2, open",
              [l.split("\t")[:2] for l in n["journal"]] == [["B", "2"], ["A", "2"]], repr([l[:12] for l in n["journal"]]))
        if old_baseline():
            b = res["baseline"]
            hdrs = [e["raw_header"] for e in b["events"]]
            check(scn, "baseline: event 2 comes back without its context",
                  "[#a] highlight event #2 (partial, before=0, after=0/5)" in hdrs, repr(hdrs))
            check(scn, "baseline: expired event 3 is replayed", any("event #3" in h for h in hdrs), repr(hdrs))

    # ------------------------------------------------------------------
    # journal=off and temp files
    # ------------------------------------------------------------------

    def dur_journal_off_tmp_leftover():
        """With journal=off, a temporary journal file from an earlier session
        is reported at load and in Status, and Compact removes it with its own
        reply. The baseline never mentioned or removed it."""
        scn = "dur_journal_off_tmp_leftover"
        TMP_TEXT = "B\t1\tpartial copy\n"
        OLD_TEXT = "B\t2\told\n"
        res = {}
        for tag, so in builds():
            for variant in ("tmp_only", "both"):
                bx = Box("%s_%s_%s" % (scn, tag, variant), so, "journal=off", chans=("#a",), shim=False, start=False)
                with open(bx.tmp, "w") as f:
                    f.write(TMP_TEXT)
                if variant == "both":
                    with open(bx.jpath, "w") as f:
                        f.write(OLD_TEXT)
                bx.z.start()
                c = bx.z.client()
                r = dict(load=bx.z.output(), st=status(c), cmp=cmd(c, "Compact"),
                         tmp=os.path.exists(bx.tmp), j=os.path.exists(bx.jpath),
                         cmp2=cmd(c, "Compact"))
                c.quit(); finish(bx.z)
                res[(tag, variant)] = r
        for variant, jlines in (("tmp_only", 0), ("both", 1)):
            n = res[("under_test", variant)]
            check(scn, "%s: load message notes the temp file" % variant,
                  "a temporary journal file from an earlier session still exists on disk and is being ignored; run Compact to remove it" in n["load"], "")
            check(scn, "%s: Status notes the temp file" % variant,
                  any(x.startswith("note: a temporary journal file from an earlier session also exists (%d bytes, " % len(TMP_TEXT))
                      for x in n["st"]), repr(n["st"]))
            want = ["Journaling is disabled (journal=off). Removed the leftover temporary journal file (%d bytes)." % len(TMP_TEXT)]
            if jlines:
                want = ["Journaling is disabled (journal=off). Removed the leftover journal file (%d bytes)." % len(OLD_TEXT)] + want
            check(scn, "%s: Compact removes it" % variant, n["cmp"] == want and not n["tmp"] and not n["j"], repr(n["cmp"]))
            check(scn, "%s: second Compact has nothing to do" % variant,
                  n["cmp2"] == ["Journaling is disabled (journal=off) and no journal file exists; nothing to do."], repr(n["cmp2"]))
        if old_baseline():
            b = res[("baseline", "tmp_only")]
            check(scn, "baseline: temp file ignored by Compact and kept",
                  b["cmp"] == ["Journaling is disabled (journal=off) and no journal file exists; nothing to do."] and b["tmp"], repr(b))

    # ------------------------------------------------------------------
    # journal compatibility and parsing
    # ------------------------------------------------------------------

    def dur_upgrade_downgrade():
        """A journal written by either build, holding pending, open, extended
        and capped events, is recovered identically by the other. The format
        is unchanged."""
        scn = "dur_upgrade_downgrade"
        res = {}
        for writer, reader in (("baseline", "under_test"), ("under_test", "baseline"), ("baseline", "baseline")):
            so_w = V080 if writer == "baseline" else V090
            so_r = V080 if reader == "baseline" else V090
            bx = Box("%s_%s_to_%s" % (scn, writer, reader), so_w, "before=2 after=2 max_event_lines=6",
                     chans=("#a", "#b"), shim=False)
            d = bx.d
            filler(d, "#a", ["P1", "P2"])
            d.say("#a", "bob", "A0 tim")
            d.say("#a", "carol", "A1 tim again")      # extends
            d.say("#a", "dave", "A2 tim more")        # capped
            filler(d, "#a", ["A3", "A4"])
            d.say("#b", "bob", "B0 tim")               # stays open
            filler(d, "#b", ["B1"])
            d.sync()
            bx.z.stop(kill=True)
            bx.z.install_modules({"highlightctx": so_r})
            bx.z.start()
            filler(d, "#b", ["B2"])
            d.sync()
            c = bx.z.client()
            res[(writer, reader)] = events_of(c)
            c.quit(); finish(bx.z)
        ref = res[("baseline", "baseline")]
        check(scn, "reference has an extended+capped and a completed-after-restart event",
              any(e["capped"] and e["triggers"] for e in ref) and any(e["chan"] == "#b" for e in ref), repr([e["raw_header"] for e in ref]))
        check(scn, "upgrade: 0.15.0 recovers a baseline journal identically", res[("baseline", "under_test")] == ref,
              "\n%r\n%r" % ([e["raw_header"] for e in ref], [e["raw_header"] for e in res[("baseline", "under_test")]]))
        check(scn, "downgrade: the baseline recovers a 0.15.0 journal identically", res[("under_test", "baseline")] == ref,
              "\n%r" % [e["raw_header"] for e in res[("under_test", "baseline")]])

    def dur_strict_journal_numbers():
        """Journal number fields accept plain decimal only, which is all the
        module writes. strtoull/strtoll also took leading whitespace and a
        sign, so these hand-made records loaded in the baseline:
          B id ' 5' / '+6', ts ' 100', after_cap '+1', line ts '+7'
          A id '+1', F id ' 1'
        Records with plain values must load exactly as before."""
        scn = "dur_strict_journal_numbers"
        t = BASE_TS - 300

        def line_ts(ts_text, nick, text):
            raw = "%s;T;%s;%s" % (ts_text, hexs(nick), hexs(text))
            return binascii.hexlify(raw.encode()).decode().upper()

        J = [
            B(1, "#a", t, 1, [], "bob", "OK1 tim"),
            "\t".join(["A", "+1", enc_line(t + 1, "T", "x", "BADA")]),
            A(1, t + 2, "x", "OKA"),
            "F\t 1\t0",
            "F\t1\t0",
            "\t".join(["B", " 5", hexs("#a"), str(t), "1", "", enc_line(t, "T", "bob", "SP5 tim")]), "F\t5\t0",
            "\t".join(["B", "+6", hexs("#a"), str(t), "1", "", enc_line(t, "T", "bob", "PL6 tim")]), "F\t6\t0",
            "\t".join(["B", "7", hexs("#a"), " %d" % t, "1", "", enc_line(t, "T", "bob", "TS7 tim")]), "F\t7\t0",
            "\t".join(["B", "8", hexs("#a"), str(t), "+1", "", enc_line(t, "T", "bob", "CAP8 tim")]), "F\t8\t0",
            "\t".join(["B", "9", hexs("#a"), str(t), "1", "", line_ts("+%d" % t, "bob", "LTS9 tim")]), "F\t9\t0",
            "\t".join(["B", "10", hexs("#a"), "-5", "1", "", line_ts("-5", "bob", "NEG10 tim")]), "F\t10\t0",
        ]
        res = {}
        for tag, so in builds():
            bx = Box("%s_%s" % (scn, tag), so, "before=1 after=1", chans=("#a",), shim=False, start=False,
                     journal="\n".join(J) + "\n")
            bx.z.start()
            c = bx.z.client()
            res[tag] = {e["id"]: labels(e) for e in events_of(c)}
            c.quit(); finish(bx.z)
        n = res["under_test"]
        check(scn, "only plain-decimal records load (1 and 10, negative timestamps included)",
              n == {1: ["*OK1", "OKA"], 10: ["*NEG10"]}, repr(n))
        if old_baseline():
            b = res["baseline"]
            check(scn, "baseline: signed/space-padded records loaded too",
                  set(b) >= {1, 5, 6, 7, 8, 9, 10} and b[1] == ["*OK1", "BADA", "OKA"], repr(b))

    # ------------------------------------------------------------------
    # behaviour-preserving refactors: differential command surface
    # ------------------------------------------------------------------

    SETTING_INPUTS = ["", "0", "00", "1", "7", "off", "OFF", "Off", "no", "false", "disable", "disabled",
                      "on", "yes", "true", "enable", "enabled", "auto", "AUTO", "-1", "+1", "1e3", "x",
                      "4294967295", "4294967296", "30d", "1w", "0s", "12H", "99999999999999999999d", "5m5",
                      "off\t", "\toff", "3\t"]

    def dur_settings_vocabulary():
        """Differential: every setting command, fed the same 34 values
        (numbers, every on/off spelling, case variants, signs, tabs, units,
        overflow), gives byte-identical replies and leaves identical settings
        on both builds. The parsers behind them were consolidated in 0.15.0."""
        scn = "dur_settings_vocabulary"
        cmds = ["SetBefore", "SetAfter", "SetMaxEvents", "SetMaxEventLines", "SetMaxEventAge", "SetRequireIgnoreDrop"]
        res = {}
        for tag, so in builds():
            bx = Box("%s_%s" % (scn, tag), so, "", chans=("#a",), shim=False)
            c = bx.z.client()
            out = []
            for name in cmds:
                for v in SETTING_INPUTS:
                    line = (name + " " + v) if v else name
                    out.append((line, cmd(c, line)))
                st = [x for x in status(c) if not x.startswith("journal write failures")]
                out.append(("Status after " + name, [norm_version(x).replace(tag, "X") for x in st]))
            out.append(("Reset", cmd(c, "Reset")))
            out.append(("Status after Reset", [norm_version(x).replace(tag, "X") for x in status(c)
                                               if not x.startswith("journal write failures")]))
            c.quit(); finish(bx.z)
            res[tag] = out
        n, b = res["under_test"], res["baseline"]
        diffs = [(x[0], x[1], y[1]) for x, y in zip(b, n) if x != y]
        check(scn, "all %d replies identical" % len(n), not diffs and len(n) == len(b), repr(diffs[:5]))

    def dur_load_arg_vocabulary():
        """Differential: runtime LoadMod with 40 argument strings, valid and
        invalid, gives the same *status reply on both builds (version
        normalised), and a valid one leaves the same settings."""
        scn = "dur_load_arg_vocabulary"
        args = []
        for key in ("before", "after", "max_events", "max_event_lines", "max_event_age", "journal", "require_ignore_drop"):
            for v in ("0", "5", "off", "OFF", "disabled", "on", "auto", "-1", "x", "4294967296"):
                args.append("%s=%s" % (key, v))
        args = [a for i, a in enumerate(args) if i % 2 == 0] + ["before", "=5", "bogus=1", "excludes=#x,nick,*!*@h,,",
                                                                  "before=3 after=4 max_events=off max_event_lines=0"]

        def text(l):
            return l.split(" :", 1)[1] if l.startswith(":*status!") and " :" in l else None

        def run_status(c, cmd):
            start = len(c.lines)
            c.send("PRIVMSG *status :" + cmd)
            c.send("PRIVMSG *status :Version")
            c._wait(lambda l: (text(l) or "").startswith("ZNC ") and "znc.in" in (text(l) or ""))
            return [text(l) for l in c.lines[start:] if text(l) is not None and not text(l).startswith("ZNC ")
                    and not text(l).startswith("IPv6: ")]

        res = {}
        for tag, so in builds():
            bx = Box("%s_%s" % (scn, tag), so, "", chans=("#a",), shim=False)
            c = bx.z.client()
            out = []
            for a in args:
                run_status(c, "UnloadMod highlightctx")
                r = run_status(c, "LoadMod --type=network highlightctx " + a)
                st = []
                if any("Loaded module" in x or "Loaded highlightctx" in x for x in r):
                    st = [x for x in status(c) if not x.startswith("journal write failures")]
                out.append((a, [norm_version(x).replace(tag, "X") for x in r], [norm_version(x).replace(tag, "X") for x in st]))
            c.quit(); finish(bx.z)
            res[tag] = out
        n, b = res["under_test"], res["baseline"]
        diffs = [x for x, y in zip(b, n) if x != y]
        check(scn, "all %d load replies and resulting settings identical" % len(args), not diffs, repr(diffs[:3]))
        check(scn, "some loads were rejected and some accepted",
              any("Invalid" in " ".join(r) for _, r, _ in n) and any(st for _, _, st in n), "")

    def dur_exclusion_commands():
        """Differential: AddExclude, DelExclude and ListExcludes over channel
        prefixes, case and RFC 1459 variants, masks, duplicates, indexes and
        bad input give identical transcripts."""
        scn = "dur_exclusion_commands"
        script = ["AddExclude #Chan", "AddExclude #chan", "AddExclude &loc", "AddExclude +m", "AddExclude !x",
                  "AddExclude Nick", "AddExclude nICK", "AddExclude N[i]ck", "AddExclude n{i}ck", "AddExclude *!*@Evil.Example",
                  "AddExclude ?ob", "AddExclude a b", "AddExclude", "ListExcludes", "DelExclude 3", "DelExclude #CHAN",
                  "DelExclude NICK", "DelExclude 99", "DelExclude 0", "DelExclude N{I}CK", "DelExclude nobody", "ListExcludes",
                  "DelExclude 1", "DelExclude 1", "DelExclude 1", "DelExclude 1", "DelExclude 1", "DelExclude 1", "ListExcludes"]
        res = {}
        for tag, so in builds():
            bx = Box("%s_%s" % (scn, tag), so, "", chans=("#a",), shim=False)
            c = bx.z.client()
            res[tag] = [(line, cmd(c, line)) for line in script]
            c.quit(); finish(bx.z)
        n, b = res["under_test"], res["baseline"]
        diffs = [(x, y) for x, y in zip(b, n) if x != y]
        check(scn, "all %d transcripts identical" % len(script), not diffs, repr(diffs[:3]))

    def dur_nul_in_command_line():
        """A NUL byte in a command line never reaches the module: ZNC ends the
        line there, so AddExclude sees "bad". Both builds therefore store
        "bad". 0.15.0 also made MakeNickExclude's NUL check real (it scanned a
        c_str() copy and could never see one), which matters only if a NUL
        arrives some other way; this records that the client path is
        unaffected."""
        scn = "dur_nul_in_command_line"
        res = {}
        for tag, so in builds():
            bx = Box("%s_%s" % (scn, tag), so, "", chans=("#a",), shim=False)
            c = bx.z.client()
            c.sock.sendall(b"PRIVMSG *highlightctx :AddExclude bad\x00nick\r\n")
            r = cmd(c, "ListExcludes")
            c.quit(); finish(bx.z)
            res[tag] = r
        check(scn, "ZNC cuts the line at the NUL; mask stored as 'bad'", "1) bad [nick]" in res["under_test"], repr(res["under_test"]))
        check(scn, "identical on both builds", res["under_test"] == res["baseline"], repr(res))

    def dur_help_and_overview_text():
        """Help and Overview state the real defaults and list every setting
        command. Up to 0.14.1 the SetMaxEvents row called off the default and
        said drops were silent, and the Reset row gave max_events=disabled."""
        scn = "dur_help_and_overview_text"
        bx = Box(scn, V090, "", chans=("#a",), shim=False)
        c = bx.z.client()
        hlp = [b for (t, b) in c.command("Help")]
        ov = [b for (t, b) in c.command("Overview")]
        rs = [b for (t, b) in c.command("Reset")]
        c.quit(); finish(bx.z)
        row = lambda name: next((x for x in hlp if x.startswith("\x02" + name)), "")
        check(scn, "SetMaxEvents row: default 100, drops reported",
              "Default 100." in row("SetMaxEvents ") and "reported at the next replay" in row("SetMaxEvents ")
              and "silently" not in row("SetMaxEvents ") and "(the default)" not in row("SetMaxEvents "), repr(row("SetMaxEvents ")))
        check(scn, "Reset row lists all defaults and the journal note",
              "max_events=100, max_event_lines=100, max_event_age=disabled" in row("Reset\x0f")
              and "does not change the journal setting" in row("Reset\x0f"), repr(row("Reset\x0f")))
        check(scn, "Reset row matches what Reset reports", row("Reset\x0f").count(rs[0][len("All settings reset to defaults: "):-1]) == 1,
              "\n%r\n%r" % (row("Reset\x0f"), rs[0]))
        prim = next((x for x in ov if x.startswith("Primary commands:")), "")
        check(scn, "Overview lists SetMaxEventLines and SetMaxEventAge", "SetMaxEventLines" in prim and "SetMaxEventAge" in prim, prim)

    def dur_version_marker():
        """The module reports 0.15.0."""
        scn = "dur_version_marker"
        bx = Box(scn, V090, "", chans=("#a",), shim=False)
        c = bx.z.client()
        out = [b for (t, b) in c.command("Version")]
        c.quit(); finish(bx.z)
        check(scn, "Version reports 0.15.0", any(re.search(r"highlightctx 0\.15\.0\b", b) for b in out), repr(out))

    ns["DURABILITY"] = [dur_one_fsync_per_message, dur_batch_equivalence, dur_open_flags, dur_tmp_symlink_not_followed,
                        dur_stale_tmp_permissions, dur_stale_tmp_removed_at_load, dur_failed_compaction_removes_tmp,
                        dur_append_failure_reported, dur_failure_status_line, dur_unreadable_journal_not_overwritten,
                        dur_journal_path_not_a_file, dur_torn_tail_rewritten, dur_torn_tail_newline_fallback,
                        dur_expired_event_not_resurrected, dur_legacy_overlap_compaction, dur_journal_off_tmp_leftover,
                        dur_upgrade_downgrade, dur_strict_journal_numbers, dur_settings_vocabulary, dur_load_arg_vocabulary,
                        dur_exclusion_commands, dur_nul_in_command_line, dur_help_and_overview_text, dur_version_marker]
