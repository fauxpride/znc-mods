"""rdnsguard test suite: runs a real ZNC against fake IRC servers.

Assertions are made on what each fake server saw on each connection ZNC made
to it (every line, whether ZNC sent QUIT, whether it joined channels), on
what an attached client received from *rdnsguard and *status, and on the
module's NV store. See ../TESTING.md.

usage: NEW=/path/rdnsguard.so ZNC_BIN=/path/znc python3 suite.py [scenario ...]
"""
import base64
import os
import re
import subprocess
import sys
import time
import traceback

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from hx import (IRCU_FAIL, IRCU_OK, SILENT, WELCOME_HYBRID, WELCOME_IRCU, WELCOME_RATBOX,  # noqa: E402
                WELCOME_RFC2812, WELCOME_UNREAL, Network, Znc, ircnet_auth, modmsgs)
import symbols  # noqa: E402

MOD = "rdnsguard"
M = "*" + MOD
ZNC_BIN = os.environ.get("ZNC_BIN", "/usr/bin/znc")
NEW = os.environ.get("NEW", "")        # rdnsguard.so under test
PROBE = os.environ.get("PROBE", "")    # NEW rebuilt with a different version string
OTHERS = os.environ.get("OTHERS", "")  # directory with the six other repo modules' .so files
if not NEW:
    raise SystemExit("set NEW (the .so under test); see TESTING.md")
EXTRA_ENV = {}
if os.environ.get("ZNC_PRELOAD"):
    EXTRA_ENV["LD_PRELOAD"] = os.environ["ZNC_PRELOAD"]
    EXTRA_ENV["ASAN_OPTIONS"] = os.environ.get("ASAN_OPTIONS", "")
    EXTRA_ENV["UBSAN_OPTIONS"] = os.environ.get("UBSAN_OPTIONS", "")
ROOT = os.environ.get("HX_ROOT", "/tmp/rdnsguard-tests")
RR_NAME = os.environ.get("RR_NAME", "rr.rdns.test")
RR_ADDRS = os.environ.get("RR_ADDRS", "127.0.0.11,127.0.0.12,127.0.0.13").split(",")
ALT_NAME = os.environ.get("ALT_NAME", "lo4.rdns.test")  # another name for 127.0.0.1
VERSION = "1.1.0"  # RDNSGUARD_VERSION of the build under test
ONLY = set(a for a in sys.argv[1:] if not a.startswith("-"))

QUIT_TEXT = "QUIT :Server did not resolve my hostname; reconnecting"
REPO_MODULES = ("delayedperform", "highlightctx", "ignore_drop", "keepchanbuffersize",
                "keepnick_instant", "missingchans")

results = []
open_zncs = []


def check(scn, name, ok, detail=""):
    results.append((scn, name, bool(ok), detail))
    if not ok:
        print("    FAIL %s :: %s :: %s" % (scn, name, detail))


def mk(name, networks, nv=None, extra_mods=None, start=True, global_settings=None, **kw):
    mods = {MOD: NEW}
    mods.update(extra_mods or {})
    regs = {}
    # RetryDelay defaults to 45 s; scenarios that do not test it turn it off
    # so reconnects are immediate. nv=False seeds nothing at all.
    if nv is not False:
        for n in networks:
            if MOD in n.load_lines or n.name in (nv or {}):
                kv = {"retrydelay": "0"}
                kv.update((nv or {}).get(n.name, {}))
                regs.setdefault(n.name, {})[MOD] = kv
    for netname, mod_kv in kw.pop("other_nv", {}).items():
        regs.setdefault(netname, {}).update(mod_kv)
    z = Znc(os.path.join(ROOT, name), ZNC_BIN, mods, networks, registries=regs, extra_env=EXTRA_ENV,
            global_settings=global_settings, **kw)
    open_zncs.append(z)
    if start:
        z.start()
    return z


def net(auth, chans=("#a",), load=True, extra_load=(), **kw):
    lines = ([MOD] if load else []) + list(extra_load)
    return Network("n1", chans=chans, load_lines=lines, auth=auth, **kw)


def fail_then_ok(fails=1, fail=IRCU_FAIL, ok=IRCU_OK):
    return lambda i: fail if i <= fails else ok


SANITIZER_MARKERS = ("AddressSanitizer", "runtime error:", "LeakSanitizer", "SUMMARY:")


def finish(z, scn):
    try:
        alive = z.alive()
        z.close()
    except Exception:
        alive = False
    out = z.output()
    check(scn, "znc alive at end", alive)
    bad = [l for l in out.splitlines() if any(m in l for m in SANITIZER_MARKERS)]
    check(scn, "no sanitizer reports", not bad, "\n".join(bad[:5]))


def dropped(conn):
    """ZNC sent our QUIT on this connection and never joined a channel."""
    return conn.quit_line() == QUIT_TEXT and not conn.joins()


def quit_is_last(conn):
    return bool(conn.lines) and conn.lines[-1][1] == QUIT_TEXT


def status_connected(c):
    return [t for t in c.texts("*status") if t == "Connected!"]


def guard(c):
    return c.texts(M)


def wait_texts(c, pred, timeout=10):
    return c.wait_for(lambda l: any(pred(t) for t in modmsgs([l], M)), timeout)


# ------------------------------------------------------------------ scenarios

def s_basic():
    scn = "basic"
    n = net(fail_then_ok(1), auth_delay=lambda i: 1.0 if i == 1 else 0.3)
    z = mk(scn, [n])
    c = z.client()
    d, live = n.wait_live()
    conns = n.all_conns()
    check(scn, "two connections", len(conns) == 2, [x[1].n for x in conns])
    first = conns[0][1]
    check(scn, "first: QUIT sent", first.quit_line() == QUIT_TEXT, first.quit_line())
    check(scn, "first: QUIT is the last line ZNC sent", quit_is_last(first), first.lines[-3:])
    check(scn, "first: no JOIN", not first.joins())
    check(scn, "first: ZNC closed it", first.t_closed is not None)
    check(scn, "second: live and joined", live.n == 2 and "#a" in live.joined)
    check(scn, "second: no QUIT", live.quit_line() is None)
    c.drain(0.3)
    g = guard(c)
    check(scn, "drop message", any(t.startswith("Dropped 127.0.0.1:%d (127.0.0.1, irc.test) before registering: "
                                                 "the server could not resolve your hostname (\"*** Couldn't look up "
                                                 "your hostname\"). Reconnecting (drop 1 of 5)." % n.port) for t in g), g)
    check(scn, "connected-after message",
          any(t == "Connected to 127.0.0.1:%d (127.0.0.1, irc.test), which resolved your hostname, after 1 drop." % n.port
              for t in g), g)
    check(scn, "ZNC registered exactly once", len(status_connected(c)) == 1, c.texts("*status"))
    check(scn, "failing notice not passed to client",
          not any("Couldn't look up" in l for l in c.lines if "NOTICE" in l and M not in l))
    check(scn, "other pre-registration notices still passed",
          any(l == "NOTICE AUTH :*** Looking up your hostname" for l in c.lines))
    st = c.cmd(M, "Status")
    check(scn, "status: retries reset", "MaxRetries: 5; drops in a row so far: 0" in st, st)
    check(scn, "status: connection resolved",
          any(t.startswith("Connection: 127.0.0.1:%d (127.0.0.1, irc.test), registered, hostname resolved" % n.port)
              for t in st), st)
    h = c.cmd(M, "History")
    check(scn, "history: two entries", len(h) == 2 and "dropped 127.0.0.1" in h[0] and "connected to" in h[1], h)
    check(scn, "history: timestamp format", all(re.match(r"^\d{4}-\d\d-\d\d \d\d:\d\d:\d\d  ", x) for x in h), h)
    finish(z, scn)


def s_burst():
    """The verdict and the whole registration burst arrive in one write: the
    lines after the verdict must not register ZNC (no OnIRCConnected, so no
    perform, no delayedperform, no JOIN)."""
    scn = "burst"
    extra = {}
    other_nv = {}
    load = ["perform"]
    if OTHERS:
        extra["delayedperform"] = os.path.join(OTHERS, "delayedperform.so")
        load.append("delayedperform")
        other_nv = {"n1": {"delayedperform": {"cmd.0": "0||" + base64.b64encode(b"JOIN #dp").decode()}}}
    # The first verdict is late enough for the client to be attached.
    n = net(fail_then_ok(2), auth_delay=lambda i: 1.0 if i == 1 else 0.3, burst=True, extra_load=load)
    z = mk(scn, [n], extra_mods=extra, other_nv=other_nv, start=False)
    # perform's own registry: one command
    z.write_registry("n1", "perform", {"Perform": "JOIN #perf"})
    z.start()
    c = z.client()
    d, live = n.wait_live()
    c.drain(0.5)
    conns = [x[1] for x in n.all_conns()]
    check(scn, "three connections", len(conns) == 3, len(conns))
    for k in (0, 1):
        check(scn, "conn %d: dropped, no JOIN" % (k + 1), dropped(conns[k]), conns[k].lines)
        check(scn, "conn %d: QUIT last" % (k + 1), quit_is_last(conns[k]), conns[k].lines[-3:])
        check(scn, "conn %d: server had sent 001" % (k + 1), conns[k].welcomed)
    joins = sorted(l.split()[1] for l in live.joins())
    want = ["#a", "#perf"] + (["#dp"] if OTHERS else [])
    check(scn, "live: channel, perform and delayedperform joins", sorted(want) == joins or set(want) <= set(joins), joins)
    check(scn, "ZNC registered exactly once", len(status_connected(c)) == 1, c.texts("*status"))
    finish(z, scn)


TEXTS = [
    # (label, line, dropped?)
    ("ircu fail", "NOTICE AUTH :*** Couldn't look up your hostname", True),
    ("ircu mismatch", "NOTICE AUTH :*** Your forward and reverse DNS do not match, ignoring hostname.", True),
    ("ircu invalid", "NOTICE AUTH :*** Invalid hostname", True),
    ("ircu found", "NOTICE AUTH :*** Found your hostname", False),
    ("hybrid fail", ":hub.test NOTICE * :*** Couldn't look up your hostname", True),
    ("hybrid mismatch", ":hub.test NOTICE * :*** Your forward and reverse DNS do not match, ignoring hostname", True),
    ("hybrid too long", ":hub.test NOTICE * :*** Your hostname is too long, ignoring hostname", True),
    ("hybrid illegal", ":hub.test NOTICE * :*** Your hostname contains illegal characters, ignoring hostname", True),
    ("solanum fail", ":hub.test NOTICE * :*** Couldn't look up your hostname", True),
    ("solanum found", ":hub.test NOTICE * :*** Found your hostname: me.test", False),
    ("bahamut fail", ":hub.test NOTICE AUTH :*** Couldn't look up your hostname", True),
    ("bahamut cached", ":hub.test NOTICE AUTH :*** Found your hostname, cached", False),
    ("unreal fail", ":hub.test NOTICE * :*** Couldn't resolve your hostname; using your IP address instead", True),
    ("unreal cached", ":hub.test NOTICE * :*** Found your hostname (cached)", False),
    ("inspircd fail", ":hub.test NOTICE * :*** Could not resolve your hostname: Request timed out; "
                      "using your IP address (127.0.0.1) instead.", True),
    ("inspircd found", ":hub.test NOTICE * :*** Found your hostname (me.test)", False),
    ("case-insensitive", "NOTICE AUTH :*** COULDN'T LOOK UP YOUR HOSTNAME", True),
    ("ident only", "NOTICE AUTH :*** No ident response", False),
    ("unrelated", ":hub.test NOTICE * :*** Checking Ident", False),
]


def s_texts():
    scn = "texts"
    for label, line, drop in TEXTS:
        auth = (lambda i, line=line: ["NOTICE AUTH :*** Looking up your hostname", line] if i == 1 else IRCU_OK)
        n = net(auth, auth_delay=0.1)
        z = mk("texts-" + re.sub(r"\W+", "_", label), [n])
        d, live = n.wait_live()
        conns = [x[1] for x in n.all_conns()]
        if drop:
            check(scn, label + ": dropped then reconnected",
                  len(conns) == 2 and dropped(conns[0]) and live is conns[1], [x.lines for x in conns])
        else:
            check(scn, label + ": kept", len(conns) == 1 and live is conns[0] and live.quit_line() is None,
                  [x.lines for x in conns])
        finish(z, scn)


def s_post_registration():
    """After 001, hostname-like notices (from the server or anyone) are
    ignored: only the server can speak before registration."""
    scn = "post_registration"
    n = net(IRCU_OK, auth_delay=0.1)
    z = mk(scn, [n])
    c = z.client()
    d, live = n.wait_live()
    for line in ("NOTICE AUTH :*** Couldn't look up your hostname",
                 ":irc.test NOTICE tim :*** Couldn't look up your hostname",
                 ":evil!e@evil.host NOTICE tim :*** Couldn't look up your hostname",
                 ":evil!e@evil.host PRIVMSG tim :*** Couldn't look up your hostname"):
        d.raw(line)
    d.sync()
    c.drain(0.3)
    check(scn, "still one connection", len(n.all_conns()) == 1)
    check(scn, "no QUIT", live.quit_line() is None)
    check(scn, "no module output", not guard(c), guard(c))
    finish(z, scn)


def s_round_robin():
    """One round-robin name, three addresses; the first always fails. Every
    connection that lands on it is dropped before registering; ZNC ends up on
    the others. ZNC picks an address at random, so cycle until the bad one has
    been hit at least three times."""
    scn = "round_robin"
    bad_auth = [":bad.rdns.test NOTICE * :*** Looking up your hostname...",
                ":bad.rdns.test NOTICE * :*** Couldn't look up your hostname"]
    servers = [dict(addr=RR_ADDRS[0], name="bad.rdns.test", auth=bad_auth, auth_delay=0.1)] + \
              [dict(addr=a, name="good%d.rdns.test" % i, auth=IRCU_OK, auth_delay=0.1)
               for i, a in enumerate(RR_ADDRS[1:], 1)]
    n = Network("n1", chans=["#a"], load_lines=[MOD], servers=servers, server=RR_NAME)
    z = mk(scn, [n], nv={"n1": {"maxretries": "0"}})
    c = z.client()
    bad = n.ircds[0]
    cycles = 0
    while len(bad.conns) < 3 and cycles < 60:
        d, live = n.wait_live()
        cycles += 1
        if len(bad.conns) >= 3:
            break
        d.drop(live)
    d, live = n.wait_live()
    c.drain(0.3)
    check(scn, "bad address hit at least 3 times", len(bad.conns) >= 3, (len(bad.conns), cycles))
    check(scn, "every bad connection dropped", all(dropped(x) for x in bad.conns),
          [x.lines for x in bad.conns if not dropped(x)])
    good = [x for dd in n.ircds[1:] for x in dd.conns]
    check(scn, "no good connection dropped", all(x.quit_line() is None for x in good))
    check(scn, "live on a good address", d is not bad)
    g = guard(c)
    drops = [t for t in g if t.startswith("Dropped ")]
    check(scn, "one drop message per bad connection", len(drops) == len(bad.conns), (len(drops), len(bad.conns)))
    want = "Dropped %s:%d (%s, bad.rdns.test) before registering" % (RR_NAME, n.port, RR_ADDRS[0])
    check(scn, "drop names address and server", all(t.startswith(want) for t in drops), drops[:2])
    check(scn, "registered once per good connection", len(status_connected(c)) == len(good),
          (len(status_connected(c)), len(good)))
    finish(z, scn)


def s_max_retries():
    scn = "max_retries"
    n = net(IRCU_FAIL, auth_delay=0.1)
    z = mk(scn, [n], nv={"n1": {"maxretries": "3"}})
    c = z.client()
    d, live = n.wait_live()
    conns = [x[1] for x in n.all_conns()]
    check(scn, "4 connections", len(conns) == 4, len(conns))
    check(scn, "first 3 dropped", all(dropped(x) for x in conns[:3]))
    check(scn, "4th accepted and joined", live is conns[3] and live.quit_line() is None and "#a" in live.joined)
    c.drain(0.3)
    g = guard(c)
    check(scn, "drop 3 of 3", any("Reconnecting (drop 3 of 3)." in t for t in g), g)
    check(scn, "give-up message",
          any(t == "Not dropping 127.0.0.1:%d (127.0.0.1, irc.test): the server could not resolve your hostname "
                   "(\"*** Couldn't look up your hostname\"), but 3 drops in a row reached MaxRetries; "
                   "accepting this connection." % n.port for t in g), g)
    st = c.cmd(M, "Status")
    check(scn, "status shows accepted", any("hostname NOT resolved" in t and "accepted because MaxRetries" in t
                                            for t in st), st)
    check(scn, "status: count reset after registering", any("drops in a row so far: 0" in t for t in st), st)
    # The registered connection ends: a new episode starts from 0.
    t0 = time.monotonic()
    d.drop(live)
    n.wait_conns(5)
    time.sleep(0.5)
    c.drain(0.3)
    g2 = guard(c)[len(g):]
    check(scn, "new episode starts at drop 1", any("Reconnecting (drop 1 of 3)." in t for t in g2), g2)
    d.auth = IRCU_OK
    n.wait_live(after=t0)
    finish(z, scn)


def s_unlimited():
    scn = "unlimited"
    n = net(fail_then_ok(6), auth_delay=0.05)
    z = mk(scn, [n], nv={"n1": {"maxretries": "0"}})
    c = z.client()
    d, live = n.wait_live()
    conns = [x[1] for x in n.all_conns()]
    check(scn, "7 connections, 6 dropped", len(conns) == 7 and all(dropped(x) for x in conns[:6]), len(conns))
    c.drain(0.3)
    check(scn, "drop 6, no limit", any("Reconnecting (drop 6, no limit)." in t for t in guard(c)), guard(c))
    check(scn, "connected after 6 drops", any(t.endswith("after 6 drops.") for t in guard(c)))
    finish(z, scn)


def s_require_found():
    scn = "require_found"
    # Default off: a server that says nothing about the hostname is accepted.
    n = net(SILENT)
    z = mk(scn + "-off", [n])
    d, live = n.wait_live()
    check(scn, "off: silent server accepted", len(n.all_conns()) == 1 and live.quit_line() is None)
    finish(z, scn)
    # On: dropped at 001, then accepted once the server confirms.
    for burst in (False, True):
        n = net(lambda i: SILENT if i == 1 else IRCU_OK, burst=burst, auth_delay=0.1, extra_load=["perform"])
        z = mk(scn + "-on%d" % burst, [n], nv={"n1": {"requirefound": "1"}}, start=False)
        z.write_registry("n1", "perform", {"Perform": "JOIN #perf"})
        z.start()
        c = z.client()
        d, live = n.wait_live()
        conns = [x[1] for x in n.all_conns()]
        tag = "on (burst=%s)" % burst
        check(scn, tag + ": first dropped at 001", len(conns) == 2 and dropped(conns[0]) and conns[0].welcomed,
              [x.lines for x in conns])
        check(scn, tag + ": no perform on first", not conns[0].got(lambda l: "#perf" in l))
        check(scn, tag + ": second live", live is conns[1])
        c.drain(0.3)
        check(scn, tag + ": message", any("the server sent 001 without confirming your hostname (RequireFound is on)"
                                          in t for t in guard(c)), guard(c))
        check(scn, tag + ": registered once", len(status_connected(c)) == 1)
        finish(z, scn)


def s_disabled():
    scn = "disabled"
    n = net(IRCU_FAIL, auth_delay=0.1)
    z = mk(scn, [n], nv={"n1": {"enabled": "0"}})
    c = z.client()
    d, live = n.wait_live()
    check(scn, "disabled: failing server accepted", len(n.all_conns()) == 1 and live.quit_line() is None)
    r = c.cmd(M, "Enable")
    check(scn, "Enable reply", r == ["Enabled: connections are checked."], r)
    check(scn, "Enable stored", z.registry("n1", MOD).get("enabled") == "1", z.registry("n1", MOD))
    d.auth = fail_then_ok(2)  # connection numbers continue: 2 fails, 3 ok
    t0 = time.monotonic()
    d.drop(live)
    d2, live2 = n.wait_live(after=t0)
    conns = [x[1] for x in n.all_conns()]
    check(scn, "enabled: next failing connection dropped", len(conns) == 3 and dropped(conns[1]) and live2 is conns[2])
    r = c.cmd(M, "Disable")
    check(scn, "Disable reply", r == ["Disabled: connections are not checked."], r)
    check(scn, "Disable stored", z.registry("n1", MOD).get("enabled") == "0")
    finish(z, scn)


def s_patterns():
    scn = "patterns"
    n = net(IRCU_OK, auth_delay=0.1)
    z = mk(scn, [n])
    c = z.client()
    d, live = n.wait_live()
    p = c.cmd(M, "Patterns")
    check(scn, "builtins listed", p[0] == "Built-in, failure:" and "  *Couldn't look up your hostname*" in p
          and "  *Found your hostname*" in p and p[-1] == "Your own: none", p)
    bad = {
        "AddPattern": "Usage: AddPattern <fail|ok> <mask>",
        "AddPattern fail": "Usage: AddPattern <fail|ok> <mask>",
        "AddPattern maybe *lookup failed*": "Usage: AddPattern <fail|ok> <mask>",
        "AddPattern fail ***": None,
        "AddPattern fail *a?b*c*": None,
        "AddPattern fail *\x01bad notice*": None,
        "AddPattern fail " + "x" * 201: None,
    }
    for cmd, want in bad.items():
        r = c.cmd(M, cmd)
        if want is None:
            check(scn, "rejected: %r" % cmd[:30], len(r) == 1 and r[0].startswith("Rejected: a mask needs at least 4"), r)
        else:
            check(scn, "usage: %r" % cmd, r == [want], r)
    r = c.cmd(M, "AddPattern FAIL *lookup failed*")
    check(scn, "add fail (kind case-insensitive)", r == ["Added 1. fail *lookup failed*"], r)
    r = c.cmd(M, "AddPattern fail *LOOKUP failed*")
    check(scn, "duplicate refused (case-insensitive)", r == ["That pattern is already in the list."], r)
    r = c.cmd(M, "AddPattern ok *hostname verified for you*")
    check(scn, "add ok with spaces", r == ["Added 2. ok *hostname verified for you*"], r)
    r = c.cmd(M, "AddPattern ok *zzzz*")
    p = c.cmd(M, "Patterns")
    check(scn, "own list", p[-4:] == ["Your own:", "  1. fail *lookup failed*", "  2. ok   *hostname verified for you*",
                                      "  3. ok   *zzzz*"], p[-4:])
    for cmd, want in (("DelPattern", "Usage: DelPattern <number>, as shown by Patterns"),
                      ("DelPattern 0", "Usage: DelPattern <number>, as shown by Patterns"),
                      ("DelPattern x", "Usage: DelPattern <number>, as shown by Patterns"),
                      ("DelPattern 1 2", "Usage: DelPattern <number>, as shown by Patterns"),
                      ("DelPattern 9", "No pattern 9; you have 3.")):
        r = c.cmd(M, cmd)
        check(scn, "del: %r" % cmd, r == [want], r)
    r = c.cmd(M, "DelPattern 3")
    check(scn, "del 3", r == ["Deleted 3. ok *zzzz*"], r)
    reg = z.registry("n1", MOD)
    check(scn, "stored contiguously", reg.get("pattern.0") == "fail *lookup failed*" and
          reg.get("pattern.1") == "ok *hostname verified for you*" and "pattern.2" not in reg, reg)

    # A custom failure text drops; a custom success text satisfies RequireFound.
    c.cmd(M, "RequireFound on")
    d.auth = lambda i: (["NOTICE AUTH :*** Hostname lookup failed"] if i == 2 else
                        ["NOTICE AUTH :*** Hostname verified for you"])
    t0 = time.monotonic()
    d.drop(live)
    d2, live2 = n.wait_live(after=t0)
    conns = [x[1] for x in n.all_conns()]
    check(scn, "custom fail dropped, custom ok accepted",
          len(conns) == 3 and dropped(conns[1]) and live2 is conns[2], [x.lines for x in conns])
    # Failure wins when a notice matches both kinds.
    c.cmd(M, "AddPattern fail *verified for you*")
    t1 = time.monotonic()
    d.auth = lambda i: ["NOTICE AUTH :*** Hostname verified for you"] if i == 4 else IRCU_OK
    d2.drop(live2)
    d3, live3 = n.wait_live(after=t1)
    conns = [x[1] for x in n.all_conns()]
    check(scn, "fail beats ok", len(conns) == 5 and dropped(conns[3]), len(conns))

    # Persistence across a restart.
    c.quit()
    z.stop()
    z.start()
    c = z.client()
    n.wait_live()
    p = c.cmd(M, "Patterns")
    check(scn, "persisted after restart", p[-4:] == ["Your own:", "  1. fail *lookup failed*",
                                                     "  2. ok   *hostname verified for you*",
                                                     "  3. fail *verified for you*"], p[-4:])
    check(scn, "RequireFound persisted", c.cmd(M, "RequireFound") == ["RequireFound: on"])
    # Limit of 50.
    for i in range(4, 51):
        c.send("PRIVMSG %s :AddPattern fail *pattern number %d*" % (M, i))
    c.sync()
    r = c.cmd(M, "AddPattern fail *one too many*")
    check(scn, "51st refused", r == ["Rejected: you already have 50 patterns."], r)
    finish(z, scn)


def s_registry_hand_edited():
    """Bad values in the NV store fall back to defaults; bad pattern entries
    are skipped; numbering follows the stored order."""
    scn = "registry"
    n = net(IRCU_OK, auth_delay=0.1)
    z = mk(scn, [n], nv={"n1": {"maxretries": "-3", "requirefound": "yes", "enabled": "x", "retrydelay": "3601",
                                "checkwelcome": "no",
                                "pattern.10": "fail *ten ten*", "pattern.2": "ok *two two*",
                                "pattern.x": "fail *bad key*", "pattern.3": "maybe *bad kind*",
                                "pattern.4": "fail **", "pattern.5": "fail"}})
    c = z.client()
    n.wait_live()
    st = c.cmd(M, "Status")
    check(scn, "defaults", st[:5] == ["Checking: enabled", "MaxRetries: 5; drops in a row so far: 0",
                                      "RetryDelay: 45 second(s)", "RequireFound: off", "CheckWelcome: on"], st)
    p = c.cmd(M, "Patterns")
    check(scn, "valid entries in key order", p[-3:] == ["Your own:", "  1. ok   *two two*", "  2. fail *ten ten*"], p)
    finish(z, scn)


def s_commands():
    scn = "commands"
    n = net(IRCU_OK, auth_delay=0.1)
    z = mk(scn, [n], nv=False)
    c = z.client()
    n.wait_live()
    check(scn, "Version", c.cmd(M, "Version") == ["rdnsguard version " + VERSION])
    h = c.cmd(M, "Help")
    check(scn, "Help first line", h and h[0].startswith("rdnsguard " + VERSION + ": drops a connection"), h[:1])
    check(scn, "Help lists 13 commands", len([x for x in h[1:] if ":" in x]) == 13, h)
    hf = [re.sub(r"[\x02\x0f]", "", x) for x in c.cmd(M, "Help max")]
    check(scn, "Help filter", len(hf) >= 2 and any(x.startswith("MaxRetries") for x in hf)
          and not any(x.startswith("Status") for x in hf), hf)
    check(scn, "History empty", c.cmd(M, "History") == ["No drops or decisions since the module was loaded."])
    good = {"MaxRetries": "MaxRetries: 5", "MaxRetries 5": "MaxRetries: 5", "MaxRetries 0": "MaxRetries: 0 (no limit)",
            "MaxRetries 1000": "MaxRetries: 1000"}
    for cmd, want in good.items():
        r = c.cmd(M, cmd)
        check(scn, cmd, r == [want], r)
    check(scn, "MaxRetries stored", z.registry("n1", MOD).get("maxretries") == "1000")
    for arg in ("1001", "-1", "+5", "1.5", "5 6", "abc", "00000000001", "4294967301"):
        r = c.cmd(M, "MaxRetries " + arg)
        check(scn, "MaxRetries %s rejected" % arg,
              r == ["Usage: MaxRetries [count], a whole number from 0 to 1000 (0 = no limit)"], r)
    check(scn, "MaxRetries unchanged", c.cmd(M, "MaxRetries") == ["MaxRetries: 1000"])
    for cmd, want in (("RetryDelay", "RetryDelay: 45 second(s)"), ("RetryDelay 0", "RetryDelay: 0 (off)"),
                      ("RetryDelay 3600", "RetryDelay: 3600 second(s)"), ("RetryDelay 60", "RetryDelay: 60 second(s)")):
        r = c.cmd(M, cmd)
        check(scn, cmd, r == [want], r)
    check(scn, "RetryDelay stored", z.registry("n1", MOD).get("retrydelay") == "60")
    for arg in ("3601", "-1", "1.5", "5 6", "x"):
        r = c.cmd(M, "RetryDelay " + arg)
        check(scn, "RetryDelay %s rejected" % arg,
              r == ["Usage: RetryDelay [seconds], a whole number from 0 to 3600 (0 = off)"], r)
    for cmd, want in (("RequireFound", "RequireFound: off"), ("RequireFound ON", "RequireFound: on"),
                      ("RequireFound maybe", "Usage: RequireFound [on|off]"),
                      ("RequireFound on off", "Usage: RequireFound [on|off]"), ("RequireFound off", "RequireFound: off")):
        r = c.cmd(M, cmd)
        check(scn, cmd, r == [want], r)
    for cmd, want in (("CheckWelcome", "CheckWelcome: on"), ("CheckWelcome OFF", "CheckWelcome: off"),
                      ("CheckWelcome maybe", "Usage: CheckWelcome [on|off]"),
                      ("CheckWelcome on off", "Usage: CheckWelcome [on|off]")):
        r = c.cmd(M, cmd)
        check(scn, cmd, r == [want], r)
    check(scn, "CheckWelcome stored", z.registry("n1", MOD).get("checkwelcome") == "0", z.registry("n1", MOD))
    st = c.cmd(M, "Status")
    check(scn, "Status lines", st[:5] == ["Checking: enabled", "MaxRetries: 1000; drops in a row so far: 0",
                                          "RetryDelay: 60 second(s)", "RequireFound: off", "CheckWelcome: off"]
          and st[5].startswith("Connection: 127.0.0.1:")
          and st[5].endswith("registered, hostname resolved (\"*** Found your hostname\")"), st)
    r = c.cmd(M, "CheckWelcome on")
    check(scn, "CheckWelcome on stored", r == ["CheckWelcome: on"] and
          z.registry("n1", MOD).get("checkwelcome") == "1", (r, z.registry("n1", MOD)))
    r = c.cmd(M, "Frobnicate")
    check(scn, "unknown command", r and "Unknown command" in r[0], r)
    finish(z, scn)


def s_module_type():
    scn = "module_type"
    n = net(IRCU_OK, load=False, auth_delay=0.1)
    z = mk(scn, [n])
    c = z.client()
    n.wait_live()
    r = c.cmd("*status", "LoadMod --type=user rdnsguard")
    check(scn, "user type refused", r and "does not support module type" in r[0], r)
    r = c.cmd("*status", "LoadMod --type=global rdnsguard")
    check(scn, "global type refused", r and "does not support module type" in r[0], r)
    r = c.cmd("*status", "LoadMod rdnsguard some args")
    check(scn, "args ignored with a note", r and "takes no arguments; they were ignored" in r[0], r)
    r = c.cmd("*status", "ListAvailMods")
    check(scn, "description has version", any("rdnsguard" in x and "v" + VERSION in x for x in r), [x for x in r if "rdns" in x])
    finish(z, scn)


def maps_count(pid, name):
    try:
        with open("/proc/%d/maps" % pid) as f:
            return len({l.split()[-1] for l in f if name in l and l.split()[-1].endswith(".so")})
    except OSError:
        return -1


def s_updatemod():
    scn = "updatemod"
    if not PROBE:
        print("    (skipped updatemod: set PROBE)")
        return
    n = net(IRCU_OK, auth_delay=0.1)
    z = mk(scn, [n], nv={"n1": {"maxretries": "7"}})
    c = z.client()
    d, live = n.wait_live()
    c.cmd(M, "AddPattern fail *probe failure*")
    z.install_modules({MOD: PROBE})
    r = c.cmd("*status", "UpdateMod rdnsguard")
    check(scn, "UpdateMod reply", r == ["Reloading rdnsguard everywhere", "Done"], r)
    v = c.cmd(M, "Version")
    check(scn, "new code running", v and v[0] != "rdnsguard version " + VERSION and v[0].startswith("rdnsguard version"), v)
    check(scn, "settings kept", c.cmd(M, "MaxRetries") == ["MaxRetries: 7"])
    check(scn, "one mapping of the module", maps_count(z.proc.pid, "rdnsguard") == 1, maps_count(z.proc.pid, "rdnsguard"))
    check(scn, "connection untouched", live.quit_line() is None and len(n.all_conns()) == 1)
    # Reloaded module still works.
    d.auth = lambda i: ["NOTICE AUTH :*** probe failure"] if i == 2 else IRCU_OK
    t0 = time.monotonic()
    d.drop(live)
    n.wait_live(after=t0)
    conns = [x[1] for x in n.all_conns()]
    check(scn, "works after reload", len(conns) == 3 and dropped(conns[1]), len(conns))
    # And back again.
    z.install_modules({MOD: NEW})
    c.cmd("*status", "UpdateMod rdnsguard")
    check(scn, "back to " + VERSION, c.cmd(M, "Version") == ["rdnsguard version " + VERSION])
    check(scn, "still one mapping", maps_count(z.proc.pid, "rdnsguard") == 1)
    finish(z, scn)


def s_updatemod_pinned():
    """ZNC opens modules with RTLD_GLOBAL. A module opened for the first time
    after rdnsguard resolves the template code it shares with rdnsguard (from
    ZNC's headers) to rdnsguard's copy, if rdnsguard exports it, and glibc
    then cannot unload rdnsguard: UpdateMod says "Done" but the old code keeps
    running. Network n1 loads rdnsguard; n2, loaded after it, loads core
    modules that no network loaded before."""
    scn = "updatemod_pinned"
    if not PROBE:
        print("    (skipped updatemod_pinned: set PROBE)")
        return
    a = Network("n1", chans=["#a"], load_lines=[MOD], auth=IRCU_OK, auth_delay=0.1)
    b = Network("n2", chans=["#b"], load_lines=["perform", "kickrejoin", "autoreply", "stickychan"], auth=IRCU_OK,
                auth_delay=0.1)
    z = mk(scn, [a, b])
    a.wait_live()
    b.wait_live()
    c = z.client("n1")
    z.install_modules({MOD: PROBE})
    r = c.cmd("*status", "UpdateMod rdnsguard")
    check(scn, "UpdateMod reply", r == ["Reloading rdnsguard everywhere", "Done"], r)
    v = c.cmd(M, "Version")
    check(scn, "new code running although modules were loaded after it",
          v and v[0] != "rdnsguard version " + VERSION and v[0].startswith("rdnsguard version"), v)
    check(scn, "one mapping of the module", maps_count(z.proc.pid, "rdnsguard") == 1, maps_count(z.proc.pid, "rdnsguard"))
    z.install_modules({MOD: NEW})
    c.cmd("*status", "UpdateMod rdnsguard")
    check(scn, "back to " + VERSION, c.cmd(M, "Version") == ["rdnsguard version " + VERSION])
    check(scn, "still one mapping", maps_count(z.proc.pid, "rdnsguard") == 1)
    finish(z, scn)


def s_load_mid_registration():
    """Loaded while a connection is still registering: that connection is checked."""
    scn = "load_mid_registration"
    n = net(fail_then_ok(1), load=False, auth_delay=2.0)
    z = mk(scn, [n], nv={"n1": {}})
    c = z.client()
    n.wait_conns(1)
    time.sleep(0.4)
    r = c.cmd("*status", "LoadMod rdnsguard")
    check(scn, "loaded", r and "Loaded module" in r[0], r)
    d, live = n.wait_live(timeout=15)
    conns = [x[1] for x in n.all_conns()]
    check(scn, "registering connection dropped", len(conns) == 2 and dropped(conns[0]), [x.lines for x in conns])
    c.drain(0.3)
    check(scn, "drop message names the server",
          any(t.startswith("Dropped 127.0.0.1:%d (127.0.0.1, irc.test) before registering" % n.port) for t in guard(c)),
          guard(c))
    finish(z, scn)


def s_unload_mid_episode():
    scn = "unload_mid_episode"
    n = net(IRCU_FAIL, auth_delay=0.4)
    z = mk(scn, [n], nv={"n1": {"maxretries": "0"}})
    c = z.client()
    n.wait_conns(3)
    r = c.cmd("*status", "UnloadMod rdnsguard")
    check(scn, "unloaded", r and "Module rdnsguard unloaded" in r[0], r)
    d, live = n.wait_live(timeout=15)
    check(scn, "next connection registers despite the notice", live.quit_line() is None)
    check(scn, "no dropped connection after unload", all(dropped(x) for x in [x[1] for x in n.all_conns()][:-1]))
    finish(z, scn)


def s_throttle():
    """The module leaves reconnect pacing to ZNC: ServerThrottle still applies."""
    scn = "throttle"
    n = net(fail_then_ok(1), auth_delay=0.1)
    z = mk(scn, [n], global_settings={"ServerThrottle": "3"})
    d, live = n.wait_live(timeout=20)
    conns = [x[1] for x in n.all_conns()]
    gap = conns[1].t_accept - conns[0].t_accept if len(conns) == 2 else -1
    check(scn, "reconnect waited for ServerThrottle", gap >= 2.8, gap)
    finish(z, scn)


def late_in_second(clock, frac=0.95):
    """An auth delay of 1 to 2 s that sends the verdict `frac` s past a whole
    second of `clock`, so the drop happens late in that second. ZNC retries
    from its connect-queue timer, about once a second and ~0.1-0.2 s after
    the drop, so a hold kept in whole seconds only shows when the fraction it
    loses is larger than that offset: hence 0.95."""
    return 1.0 + ((frac - clock() % 1.0) % 1.0)


def s_retry_delay():
    scn = "retry_delay"
    # The hold is measured with sub-second precision. Each run drops late in a
    # second, of the wall clock and then of the monotonic clock: a hold kept in
    # whole seconds of either clock would end about 0.95 s early there.
    for cname, clock in (("wall", time.time), ("monotonic", time.monotonic)):
        n = net(fail_then_ok(1), auth_delay=lambda i, clock=clock: late_in_second(clock) if i == 1 else 0.1)
        z = mk(scn + "-late-" + cname, [n], nv={"n1": {"retrydelay": "3"}})
        n.wait_live(timeout=20)
        conns = [x[1] for x in n.all_conns()]
        gap = conns[1].t_accept - conns[0].t_closed if len(conns) == 2 and conns[0].t_closed else -1
        check(scn, "%s clock: drop late in a second still waits the whole RetryDelay" % cname,
              2.9 <= gap < 6, gap)
        finish(z, scn)

    # Same server name: the reconnect waits RetryDelay seconds after the drop.
    n = net(fail_then_ok(1), auth_delay=lambda i: 1.0 if i == 1 else 0.1)
    z = mk(scn + "-same", [n], nv={"n1": {"retrydelay": "3"}})
    c = z.client()
    d, live = n.wait_live(timeout=20)
    conns = [x[1] for x in n.all_conns()]
    gap = conns[1].t_accept - conns[0].t_closed if len(conns) == 2 and conns[0].t_closed else -1
    check(scn, "same name: two connections", len(conns) == 2, len(conns))
    check(scn, "same name: waited RetryDelay after the drop", 2.8 <= gap < 6, gap)
    c.drain(0.3)
    w = [t for t in guard(c) if t.startswith("Waiting ")]
    check(scn, "one waiting message", len(w) == 1 and
          re.match(r"^Waiting [23] more second\(s\) before reconnecting to 127\.0\.0\.1 \(RetryDelay\)\.$", w[0]), w)
    check(scn, "ZNC reports the held attempts",
          any(t == "Some module aborted the connection attempt" for t in c.texts("*status")))
    # After registering, an ordinary reconnect is not held.
    t0 = time.monotonic()
    d.drop(live)
    d2, live2 = n.wait_live(after=t0)
    check(scn, "no hold after a registered connection", live2.t_accept - t0 < 2, live2.t_accept - t0)
    finish(z, scn)

    # Every dropped name is held, not only the latest. Name A is dropped, then
    # name B at once (A is held, B is not); the next attempt on either name
    # still waits for its own hold, so the third connection comes RetryDelay
    # after the first drop. Holding only the last dropped name would let A
    # straight back in.
    n = net(fail_then_ok(2), auth_delay=0.1, extra_names=[ALT_NAME])
    z = mk(scn + "-two-names", [n], nv={"n1": {"retrydelay": "3"}})
    n.wait_live(timeout=20)
    conns = [x[1] for x in n.all_conns()]
    check(scn, "two names: three connections", len(conns) == 3, len(conns))
    if len(conns) == 3 and conns[0].t_closed and conns[1].t_closed:
        check(scn, "two names: the second name was tried at once",
              conns[1].t_accept - conns[0].t_closed < 2, conns[1].t_accept - conns[0].t_closed)
        gap = conns[2].t_accept - conns[0].t_closed
        check(scn, "two names: both names held for RetryDelay", 2.9 <= gap < 6, gap)
    finish(z, scn)

    # Another server name in the list is not held.
    n = net(fail_then_ok(1), auth_delay=0.1, extra_names=[ALT_NAME])
    z = mk(scn + "-other", [n], nv={"n1": {"retrydelay": "30"}})
    d, live = n.wait_live(timeout=10)
    conns = [x[1] for x in n.all_conns()]
    gap = conns[1].t_accept - conns[0].t_closed if len(conns) == 2 and conns[0].t_closed else -1
    check(scn, "other name: reconnects at once", len(conns) == 2 and 0 <= gap < 2, gap)
    finish(z, scn)

    # Disabled: no hold either (the module does nothing).
    n = net(IRCU_FAIL, auth_delay=0.1)
    z = mk(scn + "-default", [n], nv=False)
    c = z.client()
    n.wait_conns(1)
    time.sleep(0.5)
    st = c.cmd(M, "Status")
    check(scn, "default RetryDelay 45", "RetryDelay: 45 second(s)" in st, st)
    time.sleep(2)
    check(scn, "default: no second connection within 2 s of the drop", len(n.all_conns()) == 1, len(n.all_conns()))
    c.cmd(M, "Disable")
    n.wait_live(timeout=15)
    check(scn, "Disable lifts the hold", len(n.all_conns()) == 2, len(n.all_conns()))
    finish(z, scn)


def s_hostile_text():
    scn = "hostile_text"
    junk = "\x02bold\x03" + "4red\x1d" + "A" * 400
    n = net(fail_then_ok(1, fail=["NOTICE AUTH :*** Couldn't look up your hostname " + junk]), auth_delay=0.1)
    z = mk(scn, [n])
    c = z.client()
    n.wait_live()
    c.drain(0.3)
    drops = [t for t in guard(c) if t.startswith("Dropped ")]
    check(scn, "dropped", len(drops) == 1, drops)
    t = drops[0] if drops else ""
    check(scn, "no control characters echoed", not re.search(r"[\x00-\x1f\x7f]", t), repr(t[:120]))
    check(scn, "control characters shown as ?", "?bold?4red?" in t, t[:120])
    check(scn, "text capped", '...")' in t and len(t) < 400, len(t))
    finish(z, scn)


def s_error_before_verdict():
    """A server that closes the link itself is not a drop by this module."""
    scn = "error_before_verdict"
    n = net(lambda i: ["NOTICE AUTH :*** Looking up your hostname", "ERROR :Closing Link: throttled"]
            if i == 1 else IRCU_OK, auth_delay=0.1)
    # The fake keeps the socket open after ERROR; close it from our side.
    z = mk(scn, [n])
    c = z.client()
    n.wait_conns(1)
    time.sleep(0.4)
    n.ircd.drop(n.ircd.conns[0])
    n.wait_live()
    check(scn, "no QUIT from the module", n.ircd.conns[0].quit_line() is None)
    check(scn, "history empty", c.cmd(M, "History") == ["No drops or decisions since the module was loaded."])
    finish(z, scn)


def s_two_networks():
    scn = "two_networks"
    a = Network("na", chans=["#a"], load_lines=[MOD], auth=fail_then_ok(1), auth_delay=0.1)
    b = Network("nb", chans=["#b"], load_lines=[MOD], auth=IRCU_OK, auth_delay=0.1)
    z = mk(scn, [a, b])
    a.wait_live()
    b.wait_live()
    ca = z.client("na")
    cb = z.client("nb")
    ca.cmd(M, "MaxRetries 2")
    check(scn, "settings are per network", cb.cmd(M, "MaxRetries") == ["MaxRetries: 5"])
    check(scn, "history per network", len(ca.cmd(M, "History")) == 2 and
          cb.cmd(M, "History") == ["No drops or decisions since the module was loaded."])
    check(scn, "b never dropped", all(x[1].quit_line() is None for x in b.all_conns()))
    finish(z, scn)


def s_coexistence():
    scn = "coexistence"
    if not OTHERS:
        print("    (skipped coexistence: set OTHERS)")
        return
    core = ["perform", "keepnick", "kickrejoin", "route_replies", "simple_away", "autoreply"]
    for order in ("first", "last"):
        repo = list(REPO_MODULES)
        load = [MOD] + repo + core if order == "first" else repo + core + [MOD]
        n = Network("n1", chans=["#a"], load_lines=[], auth=fail_then_ok(2),
                    auth_delay=lambda i: 1.0 if i == 1 else 0.2, burst=True)
        n.load_lines = load
        extra = {m: os.path.join(OTHERS, m + ".so") for m in repo}
        other_nv = {"n1": {"delayedperform": {"cmd.0": "0||" + base64.b64encode(b"JOIN #dp").decode()},
                           "perform": {"Perform": "JOIN #perf"}}}
        z = mk(scn + "-" + order, [n], extra_mods=extra, other_nv=other_nv)
        c = z.client()
        d, live = n.wait_live()
        c.drain(1.0)
        conns = [x[1] for x in n.all_conns()]
        tag = "rdnsguard " + order
        check(scn, tag + ": 3 connections, 2 dropped", len(conns) == 3 and dropped(conns[0]) and dropped(conns[1]),
              [x.lines for x in conns])
        check(scn, tag + ": only our QUIT, last", all(quit_is_last(x) for x in conns[:2]))
        joins = sorted(l.split()[1] for l in conns[2].joins())
        check(scn, tag + ": joins once on the good connection", sorted(set(joins)) == ["#a", "#dp", "#perf"], joins)
        check(scn, tag + ": registered once", len(status_connected(c)) == 1, c.texts("*status"))
        mods = c.cmd("*status", "ListMods")
        check(scn, tag + ": all loaded", all(any(m in x for x in mods) for m in [MOD] + repo + core), mods)
        out = z.output()
        check(scn, tag + ": no module aborted", "Some module aborted" not in out)
        finish(z, scn)


# ------------------------------------------------------- the 001 welcome check

def welcome(fmt, host):
    """A FakeIRCd welcome function: fmt with this nick and host."""
    return lambda i, nick: fmt.format(nick=nick, host=host)


GOOD_HOST = "bnc.example.test"

WELCOME_TEXTS = [
    # (label, 001 text format, host, dropped?)
    ("ircd 2.11 IPv4", WELCOME_RFC2812, "192.0.2.10", True),
    ("ircd 2.11 IPv6 uncompressed", WELCOME_RFC2812, "2001:db8:0:0:0:0:0:10", True),
    ("ircd 2.11 IPv6 leading zero", WELCOME_RFC2812, "0:0:0:0:0:0:0:1", True),
    ("IPv6 compressed", WELCOME_RFC2812, "2001:db8::10", True),
    ("IPv4-mapped IPv6", WELCOME_RFC2812, "::ffff:192.0.2.10", True),
    ("ircd 2.11 name", WELCOME_RFC2812, GOOD_HOST, False),
    ("hybrid IPv4", WELCOME_HYBRID, "192.0.2.10", True),
    ("hybrid name", WELCOME_HYBRID, GOOD_HOST, False),
    ("unreal/inspircd IPv4", WELCOME_UNREAL, "198.51.100.7", True),
    ("unreal/inspircd name", WELCOME_UNREAL, GOOD_HOST, False),
    ("ircu: nick only", WELCOME_IRCU, None, False),
    ("ratbox: nick only", WELCOME_RATBOX, None, False),
    ("another nick's mask", "Welcome to the Internet Relay Network bob!~bob@{host}", "192.0.2.10", False),
    ("nick differs in case", "Welcome to the Internet Relay Network {upper}!~{nick}@{host}", "192.0.2.10", True),
    ("trailing space", WELCOME_RFC2812 + " ", "192.0.2.10", True),
    ("mask without nick", "Welcome to the Internet Relay Network !~{nick}@{host}", "192.0.2.10", False),
    ("mask with @ before !", "Welcome to the Internet Relay Network {nick}@{host}!x", "192.0.2.10", False),
    ("empty host", WELCOME_RFC2812, "", False),
    ("numeric-looking name", WELCOME_RFC2812, "192.0.2.10.example.test", False),
    ("out-of-range quad", WELCOME_RFC2812, "999.0.2.10", False),
    ("IPv4 with port-like suffix", WELCOME_RFC2812, "192.0.2.10:6667", False),
]


def s_welcome_texts():
    """Servers like IRCnet's send no hostname notice: the host in the 001
    decides. The second connection always shows a name and is kept."""
    scn = "welcome_texts"
    for label, fmt, host, drop in WELCOME_TEXTS:
        def wl(i, nick, fmt=fmt, host=host):
            if i > 1:
                return WELCOME_RFC2812.format(nick=nick, host=GOOD_HOST)
            return fmt.format(nick=nick, upper=nick.upper(), host=host if host is not None else "")
        n = net(ircnet_auth(), auth_delay=0.1, welcome=wl, ircd_name="ircnet.test")
        z = mk("wtexts-" + re.sub(r"\W+", "_", label), [n])
        d, live = n.wait_live()
        conns = [x[1] for x in n.all_conns()]
        if drop:
            check(scn, label + ": dropped at 001 then reconnected",
                  len(conns) == 2 and dropped(conns[0]) and quit_is_last(conns[0]) and conns[0].welcomed
                  and live is conns[1], [x.lines for x in conns])
        else:
            check(scn, label + ": kept", len(conns) == 1 and live is conns[0] and live.quit_line() is None,
                  [x.lines for x in conns])
        finish(z, scn)


def s_welcome():
    scn = "welcome"
    ip = "192.0.2.10"

    # IRCnet-style server: no notice, an IP address in the first 001 and a
    # name in the second. perform must not run on the dropped connection.
    n = net(ircnet_auth(), auth_delay=lambda i: 1.0 if i == 1 else 0.2, ircd_name="ircnet.test", extra_load=["perform"],
            welcome=lambda i, nick: WELCOME_RFC2812.format(nick=nick, host=ip if i == 1 else GOOD_HOST))
    z = mk(scn + "-ircnet", [n], start=False)
    z.write_registry("n1", "perform", {"Perform": "JOIN #perf"})
    z.start()
    c = z.client()
    d, live = n.wait_live()
    c.drain(0.5)
    conns = [x[1] for x in n.all_conns()]
    check(scn, "ircnet: two connections", len(conns) == 2, len(conns))
    first = conns[0]
    check(scn, "ircnet: first dropped after its 001, QUIT last, no JOIN",
          first.welcomed and dropped(first) and quit_is_last(first), first.lines[-3:])
    check(scn, "ircnet: no perform on the first", not first.got(lambda l: "#perf" in l))
    check(scn, "ircnet: second live, channel and perform joined",
          live is conns[1] and {"#a", "#perf"} <= live.joined, sorted(live.joined))
    g = guard(c)
    want = ("Dropped 127.0.0.1:%d (127.0.0.1, ircnet.test) before registering: the server's welcome (001) shows "
            "your IP address %s instead of a hostname. Reconnecting (drop 1 of 5)." % (n.port, ip))
    check(scn, "ircnet: drop message", want in g, g)
    check(scn, "ircnet: connected-after message",
          "Connected to 127.0.0.1:%d (127.0.0.1, ircnet.test), which resolved your hostname, after 1 drop." % n.port
          in g, g)
    check(scn, "ircnet: ZNC registered exactly once", len(status_connected(c)) == 1, c.texts("*status"))
    st = c.cmd(M, "Status")
    check(scn, "ircnet: status shows the welcome's host",
          any(t == "Connection: 127.0.0.1:%d (127.0.0.1, ircnet.test), registered, hostname resolved "
                   "(the welcome shows %s)" % (n.port, GOOD_HOST) for t in st), st)
    h = c.cmd(M, "History")
    check(scn, "ircnet: history", len(h) == 2 and "the server's welcome (001) shows your IP address" in h[0]
          and "connected to" in h[1], h)
    finish(z, scn)

    # A notice verdict wins over the welcome: "Found" then an IP address in
    # the 001 is kept; "Couldn't look up" drops at the notice, before 001.
    n = net(lambda i: IRCU_OK if i == 1 else IRCU_FAIL, auth_delay=0.1, welcome=welcome(WELCOME_HYBRID, ip))
    z = mk(scn + "-notice-wins", [n], nv={"n1": {"maxretries": "1"}})
    c = z.client()
    d, live = n.wait_live()
    check(scn, "notice Found + IP welcome: kept", len(n.all_conns()) == 1 and live.quit_line() is None)
    t0 = time.monotonic()
    d.drop(live)
    d2, live2 = n.wait_live(after=t0)
    c.drain(0.3)
    conns = [x[1] for x in n.all_conns()]
    check(scn, "notice fail: dropped", len(conns) == 3 and dropped(conns[1]), [x.quit_line() for x in conns])
    drops = [t for t in guard(c) if t.startswith("Dropped ")]
    check(scn, "notice fail: the notice is the reason, not the welcome",
          len(drops) == 1 and "Couldn't look up" in drops[0] and "welcome" not in drops[0], drops)
    finish(z, scn)

    # CheckWelcome off: the IP address in the welcome is ignored.
    n = net(ircnet_auth(), auth_delay=0.1, welcome=welcome(WELCOME_RFC2812, ip))
    z = mk(scn + "-off", [n], nv={"n1": {"checkwelcome": "0"}})
    c = z.client()
    d, live = n.wait_live()
    check(scn, "CheckWelcome off: IP welcome accepted", len(n.all_conns()) == 1 and live.quit_line() is None)
    c.drain(0.3)
    check(scn, "CheckWelcome off: no module output", not guard(c), guard(c))
    st = c.cmd(M, "Status")
    check(scn, "CheckWelcome off: status", "CheckWelcome: off" in st and
          any(t.endswith("registered, no hostname notice seen") for t in st), st)
    # Back on: the next connection with an IP address is dropped.
    c.cmd(M, "CheckWelcome on")
    d.welcome = lambda i, nick: WELCOME_RFC2812.format(nick=nick, host=ip if i == 2 else GOOD_HOST)
    t0 = time.monotonic()
    d.drop(live)
    d2, live2 = n.wait_live(after=t0)
    conns = [x[1] for x in n.all_conns()]
    check(scn, "CheckWelcome on again: IP dropped", len(conns) == 3 and dropped(conns[1]) and live2 is conns[2],
          [x.lines for x in conns])
    finish(z, scn)

    # RequireFound: a name in the welcome is a confirmation; with
    # CheckWelcome off, or with no host in the welcome, it is not.
    for tag, nv, fmt, want_drop in (
            ("RequireFound + name", {"requirefound": "1"}, WELCOME_RFC2812, False),
            ("RequireFound + name, CheckWelcome off", {"requirefound": "1", "checkwelcome": "0"}, WELCOME_RFC2812, True),
            ("RequireFound + nick-only welcome", {"requirefound": "1"}, WELCOME_IRCU, True)):
        first_fmt = fmt
        n = net(lambda i: ircnet_auth() if i == 1 else IRCU_OK, auth_delay=0.1,
                welcome=lambda i, nick, f=first_fmt: f.format(nick=nick, host=GOOD_HOST))
        z = mk(scn + "-rf-" + re.sub(r"\W+", "_", tag), [n], nv={"n1": nv})
        c = z.client()
        d, live = n.wait_live()
        c.drain(0.3)
        conns = [x[1] for x in n.all_conns()]
        if want_drop:
            check(scn, tag + ": dropped at 001", len(conns) == 2 and dropped(conns[0]) and conns[0].welcomed and
                  any("RequireFound is on" in t for t in guard(c)), (len(conns), guard(c)))
        else:
            check(scn, tag + ": accepted", len(conns) == 1 and live.quit_line() is None, (len(conns), guard(c)))
        finish(z, scn)

    # MaxRetries applies to welcome drops; the accepted connection is reported.
    n = net(ircnet_auth(), auth_delay=0.1, welcome=welcome(WELCOME_RFC2812, ip), ircd_name="ircnet.test")
    z = mk(scn + "-maxretries", [n], nv={"n1": {"maxretries": "2"}})
    c = z.client()
    d, live = n.wait_live()
    c.drain(0.3)
    conns = [x[1] for x in n.all_conns()]
    check(scn, "maxretries: 2 dropped, 3rd accepted", len(conns) == 3 and all(dropped(x) for x in conns[:2])
          and live is conns[2] and live.quit_line() is None, len(conns))
    check(scn, "maxretries: give-up message",
          ("Not dropping 127.0.0.1:%d (127.0.0.1, ircnet.test): the server's welcome (001) shows your IP address %s "
           "instead of a hostname, but 2 drops in a row reached MaxRetries; accepting this connection." % (n.port, ip))
          in guard(c), guard(c))
    st = c.cmd(M, "Status")
    check(scn, "maxretries: status", any(t.endswith("registered, hostname NOT resolved (the welcome shows %s); "
                                                    "accepted because MaxRetries was reached" % ip) for t in st), st)
    finish(z, scn)

    # Burst: the 001 with an IP address and the rest of the registration in
    # one write. Nothing after the 001 may register ZNC.
    extra, other_nv, load = {}, {}, ["perform"]
    if OTHERS:
        extra["delayedperform"] = os.path.join(OTHERS, "delayedperform.so")
        load.append("delayedperform")
        other_nv = {"n1": {"delayedperform": {"cmd.0": "0||" + base64.b64encode(b"JOIN #dp").decode()}}}
    n = net(ircnet_auth(), auth_delay=lambda i: 1.0 if i == 1 else 0.2, burst=True, extra_load=load,
            welcome=lambda i, nick: WELCOME_RFC2812.format(nick=nick, host=ip if i <= 2 else GOOD_HOST))
    z = mk(scn + "-burst", [n], extra_mods=extra, other_nv=other_nv, start=False)
    z.write_registry("n1", "perform", {"Perform": "JOIN #perf"})
    z.start()
    c = z.client()
    d, live = n.wait_live()
    c.drain(0.5)
    conns = [x[1] for x in n.all_conns()]
    check(scn, "burst: three connections, two dropped", len(conns) == 3 and all(dropped(x) and quit_is_last(x)
                                                                               for x in conns[:2]), len(conns))
    joins = sorted(set(l.split()[1] for l in live.joins()))
    want = sorted(["#a", "#perf"] + (["#dp"] if OTHERS else []))
    check(scn, "burst: joins only on the good connection", joins == want, joins)
    check(scn, "burst: ZNC registered exactly once", len(status_connected(c)) == 1, c.texts("*status"))
    finish(z, scn)

    # RetryDelay holds a name dropped by its welcome, too.
    n = net(ircnet_auth(), auth_delay=lambda i: 1.0 if i == 1 else 0.1,
            welcome=lambda i, nick: WELCOME_RFC2812.format(nick=nick, host=ip if i == 1 else GOOD_HOST))
    z = mk(scn + "-retrydelay", [n], nv={"n1": {"retrydelay": "3"}})
    d, live = n.wait_live(timeout=20)
    conns = [x[1] for x in n.all_conns()]
    gap = conns[1].t_accept - conns[0].t_closed if len(conns) == 2 and conns[0].t_closed else -1
    check(scn, "retrydelay: same name waited after a welcome drop", 2.8 <= gap < 6, gap)
    finish(z, scn)

    # Round-robin pool, IRCnet style: one address shows an IP address.
    servers = [dict(addr=RR_ADDRS[0], name="bad.ircnet.test", auth=ircnet_auth("bad.ircnet.test"), auth_delay=0.1,
                    welcome=welcome(WELCOME_RFC2812, ip))] + \
              [dict(addr=a, name="good%d.ircnet.test" % k, auth=ircnet_auth("good%d.ircnet.test" % k), auth_delay=0.1,
                    welcome=welcome(WELCOME_RFC2812, GOOD_HOST)) for k, a in enumerate(RR_ADDRS[1:], 1)]
    n = Network("n1", chans=["#a"], load_lines=[MOD], servers=servers, server=RR_NAME)
    z = mk(scn + "-rr", [n], nv={"n1": {"maxretries": "0"}})
    c = z.client()
    bad = n.ircds[0]
    cycles = 0
    while len(bad.conns) < 3 and cycles < 60:
        d, live = n.wait_live()
        cycles += 1
        if len(bad.conns) >= 3:
            break
        d.drop(live)
    d, live = n.wait_live()
    c.drain(0.3)
    check(scn, "rr: bad address hit at least 3 times", len(bad.conns) >= 3, (len(bad.conns), cycles))
    check(scn, "rr: every bad connection dropped", all(dropped(x) for x in bad.conns))
    good = [x for dd in n.ircds[1:] for x in dd.conns]
    check(scn, "rr: no good connection dropped", all(x.quit_line() is None for x in good))
    drops = [t for t in guard(c) if t.startswith("Dropped ")]
    check(scn, "rr: drops name address and server",
          len(drops) == len(bad.conns) and all(t.startswith("Dropped %s:%d (%s, bad.ircnet.test) before registering"
                                                            % (RR_NAME, n.port, RR_ADDRS[0])) for t in drops), drops[:2])
    finish(z, scn)

    # A hostile host in the welcome is shown with control characters as '?'.
    n = net(ircnet_auth(), auth_delay=0.1, welcome=welcome(WELCOME_RFC2812, "\x02bad\x03host.test"))
    z = mk(scn + "-hostile", [n])
    c = z.client()
    n.wait_live()
    st = [t for t in c.cmd(M, "Status") if t.startswith("Connection:")]
    check(scn, "hostile host: kept and shown printable", len(n.all_conns()) == 1 and st and
          st[0].endswith("(the welcome shows ?bad?host.test)") and not re.search(r"[\x00-\x1f]", st[0]), st)
    finish(z, scn)


def s_symbols():
    scn = "symbols"
    fails = symbols.check_module(NEW, ZNC_BIN, report=lambda s: None)
    check(scn, "symbols", not fails, fails)


SCENARIOS = [
    ("basic", s_basic), ("burst", s_burst), ("texts", s_texts), ("post_registration", s_post_registration),
    ("round_robin", s_round_robin), ("max_retries", s_max_retries), ("unlimited", s_unlimited),
    ("require_found", s_require_found), ("disabled", s_disabled), ("patterns", s_patterns),
    ("registry", s_registry_hand_edited), ("commands", s_commands), ("module_type", s_module_type),
    ("updatemod", s_updatemod), ("updatemod_pinned", s_updatemod_pinned),
    ("load_mid_registration", s_load_mid_registration),
    ("unload_mid_episode", s_unload_mid_episode), ("throttle", s_throttle), ("retry_delay", s_retry_delay),
    ("hostile_text", s_hostile_text),
    ("error_before_verdict", s_error_before_verdict), ("two_networks", s_two_networks),
    ("welcome_texts", s_welcome_texts), ("welcome", s_welcome),
    ("coexistence", s_coexistence), ("symbols", s_symbols),
]


def main():
    os.makedirs(ROOT, exist_ok=True)
    subprocess.run(["chown", "znctest:znctest", ROOT], check=False)
    t0 = time.time()
    for name, fn in SCENARIOS:
        if ONLY and name not in ONLY:
            continue
        print("[%s]" % name, flush=True)
        try:
            fn()
        except Exception:
            check(name, "scenario raised", False, traceback.format_exc())
        finally:
            while open_zncs:
                z = open_zncs.pop()
                try:
                    z.close()
                except Exception:
                    pass
    passed = sum(1 for r in results if r[2])
    failed = [r for r in results if not r[2]]
    scns = len({r[0] for r in results})
    print("\n%d scenario(s), %d check(s): %d passed, %d failed (%.0f s)" % (
        scns, len(results), passed, len(failed), time.time() - t0))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
