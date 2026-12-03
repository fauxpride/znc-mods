"""Live-ZNC test harness for rdnsguard.

Derived from the delayedperform harness and kept as a separate copy so that
each module's tests are self-contained. Compared with that copy it adds what
this module needs from a server: hostname-lookup notices sent before
registration, registration held back until the "lookup" is over (as ircu
does), several servers behind one round-robin name, and a record of every
connection each server accepted.

Components:
  FakeIRCd  - IRC server on one address and port. For each accepted
              connection it runs an auth script: lines sent at once, then,
              after a delay, a last line (the lookup verdict). Registration
              (001..005, 422) is sent only once ZNC has sent NICK and USER and
              the script has finished; with `burst`, the verdict and the
              welcome go out in a single write. Echoes JOIN and PART, answers
              PING. Every connection is recorded in `conns` with the lines ZNC
              sent on it, whether it was welcomed, and when it was accepted.
  Network   - one <Network> block: its channels, LoadModule lines, settings and
              one or more FakeIRCds. `server` is the Server= host (default
              127.0.0.1, or a round-robin name shared by several FakeIRCds).
  Znc       - writes znc.conf with user `tim` and the networks; seeds NV
              registry files; installs module .so files by atomic rename; runs
              `znc --foreground --debug` as user znctest; stop, kill, restart.
  Client    - raw IRC client logged in to one network. Every request is
              followed by a PING to ZNC, whose PONG marks the point where all
              output caused by the request has been received.
"""
import os
import re
import shutil
import signal
import socket
import subprocess
import threading
import time

MYNICK = "tim"


def free_port(addr="127.0.0.1"):
    s = socket.socket()
    s.bind((addr, 0))
    p = s.getsockname()[1]
    s.close()
    return p


def free_port_on(addrs):
    """A port that is free on every address in addrs."""
    for _ in range(200):
        p = free_port(addrs[0])
        ok = True
        for a in addrs[1:]:
            s = socket.socket()
            try:
                s.bind((a, p))
            except OSError:
                ok = False
            finally:
                s.close()
        if ok:
            return p
    raise RuntimeError("no common free port")


def nv_encode(v):
    """ZNC's MCString::Encode: every byte that is not alphanumeric becomes %xx;."""
    out = []
    for b in v.encode("utf-8", "surrogateescape"):
        c = chr(b)
        if c.isascii() and c.isalnum():
            out.append(c)
        else:
            out.append("%%%02x;" % b)
    return "".join(out)


def nv_decode(v):
    return re.sub(r"%([0-9a-fA-F]{1,2});", lambda m: chr(int(m.group(1), 16)), v)


# Auth scripts. Each is a list of lines; the last one is the verdict and is
# sent after the server's auth delay. ircu (Undernet) sends its AUTH notices
# without a prefix on plaintext ports.
IRCU_FAIL = ["NOTICE AUTH :*** Looking up your hostname",
             "NOTICE AUTH :*** Couldn't look up your hostname"]
IRCU_OK = ["NOTICE AUTH :*** Looking up your hostname",
           "NOTICE AUTH :*** Found your hostname"]
SILENT = []

# IRCnet's ircd 2.11 sends no hostname notice. Its only line before
# registration is RPL_HELLO (020), sent when the connection is accepted; the
# lookup verdict is visible only in the host of the 001 text. A trailing None
# in an auth script sends nothing but still waits the auth delay.
def ircnet_auth(server="ircnet.test"):
    return [":%s 020 * :Please wait while we process your connection." % server, None]


# 001 texts (after the colon), with {nick} and {host}.
WELCOME_RFC2812 = "Welcome to the Internet Relay Network {nick}!~{nick}@{host}"  # ircd 2.11 (IRCnet)
WELCOME_HYBRID = "Welcome to the Test Internet Relay Chat Network {nick}!{nick}@{host}"  # ircd-hybrid 8.2
WELCOME_UNREAL = "Welcome to the Test IRC Network {nick}!{nick}@{host}"  # UnrealIRCd, InspIRCd
WELCOME_IRCU = "Welcome to the UnderNet IRC Network, {nick}"  # ircu: nick only
WELCOME_RATBOX = "Welcome to the EFNet Internet Relay Chat Network {nick}"  # ratbox, solanum: nick only


class Conn:
    """One accepted connection, as the server saw it."""

    def __init__(self, n, sock):
        self.n = n
        self.sock = sock
        self.t_accept = time.monotonic()
        self.lines = []       # (monotonic time, line) ZNC sent
        self.welcomed = False
        self.t_welcome = None
        self.t_closed = None
        self.reg = {"nick": None, "user": False, "auth": False, "done": False}
        self.joined = set()

    def got(self, pred):
        return [l for _, l in self.lines if pred(l)]

    def first(self, pred):
        for t, l in self.lines:
            if pred(l):
                return t, l
        return None

    def quit_line(self):
        q = self.got(lambda l: l.upper().startswith("QUIT"))
        return q[0] if q else None

    def joins(self):
        return self.got(lambda l: l.upper().startswith("JOIN"))


class FakeIRCd:
    """auth: list of lines, or a function (connection number from 1) -> list.
    auth_delay: seconds between the first lines and the last (the verdict);
    a function of the connection number is accepted too.
    burst: send the verdict and the registration burst in one write.
    name: the server name used as the prefix of numerics.
    welcome: the 001 text; a string with {nick}, or a function
    (connection number, nick) -> text. Default "Welcome"."""

    def __init__(self, port, addr="127.0.0.1", auth=SILENT, auth_delay=0.2, burst=False,
                 name="irc.test", nick=MYNICK, names=("alice", "bob"), welcome="Welcome"):
        self.port = port
        self.addr = addr
        self.auth = auth
        self.auth_delay = auth_delay
        self.burst = burst
        self.welcome = welcome
        self.name = name
        self.nick = nick
        self.names = list(names)
        self.srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self.srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.srv.bind((addr, port))
        self.srv.listen(8)
        self.srv.settimeout(0.1)
        self.lock = threading.RLock()
        self.conns = []
        self.conn = None          # the latest live connection
        self.pongs = set()
        self.alive = True
        self.accept_thread = threading.Thread(target=self._accept_loop, daemon=True)
        self.accept_thread.start()

    # ---------------------------------------------------------------- plumbing

    def _accept_loop(self):
        while self.alive:
            try:
                c, _ = self.srv.accept()
            except socket.timeout:
                continue
            except OSError:
                return
            c.settimeout(None)
            if not self.alive:
                c.close()
                continue
            with self.lock:
                conn = Conn(len(self.conns) + 1, c)
                self.conns.append(conn)
                self.conn = conn
            threading.Thread(target=self._reader, args=(conn,), daemon=True).start()
            threading.Thread(target=self._auth, args=(conn,), daemon=True).start()

    def _send(self, conn, lines):
        data = "".join(l + "\r\n" for l in lines).encode("utf-8", "surrogateescape")
        try:
            conn.sock.sendall(data)
        except OSError:
            pass

    def raw(self, line, conn=None):
        with self.lock:
            conn = conn or self.conn
        if conn is None:
            raise RuntimeError("no ZNC connection")
        self._send(conn, [line])

    def _auth(self, conn):
        script = self.auth(conn.n) if callable(self.auth) else list(self.auth)
        delay = self.auth_delay(conn.n) if callable(self.auth_delay) else self.auth_delay
        if [l for l in script[:-1] if l is not None]:
            self._send(conn, [l for l in script[:-1] if l is not None])
        if script:
            time.sleep(delay)
        with self.lock:
            if conn.t_closed is not None:
                return
            out = [l for l in script[-1:] if l is not None]
            conn.reg["auth"] = True
            ready = conn.reg["nick"] and conn.reg["user"]
            if ready and self.burst:
                out += self._welcome_lines(conn)
            elif ready:
                self._send(conn, out)
                out = self._welcome_lines(conn)
            self._send(conn, out)

    def _welcome_lines(self, conn):
        conn.reg["done"] = True
        conn.welcomed = True
        conn.t_welcome = time.monotonic()
        n = conn.reg["nick"]
        s = self.name
        w = self.welcome(conn.n, n) if callable(self.welcome) else self.welcome.format(nick=n)
        return [":%s 001 %s :%s" % (s, n, w), ":%s 002 %s :Host" % (s, n),
                ":%s 003 %s :Created" % (s, n), ":%s 004 %s %s fake-1 io ntk" % (s, n, s),
                ":%s 005 %s CHANTYPES=# PREFIX=(ov)@+ CASEMAPPING=rfc1459 :are supported" % (s, n),
                ":%s 422 %s :No MOTD" % (s, n)]

    def _reader(self, conn):
        buf = b""
        while True:
            try:
                d = conn.sock.recv(65536)
            except OSError:
                break
            if not d:
                break
            buf += d
            while b"\n" in buf:
                ln, buf = buf.split(b"\n", 1)
                try:
                    self._handle(conn, ln.decode("utf-8", "replace").rstrip("\r"))
                except (OSError, RuntimeError):
                    pass
        with self.lock:
            conn.t_closed = time.monotonic()
            if self.conn is conn:
                self.conn = None
        try:
            conn.sock.close()
        except OSError:
            pass

    def _handle(self, conn, ln):
        with self.lock:
            conn.lines.append((time.monotonic(), ln))
        parts = ln.split(" ")
        cmd = parts[0].upper()
        reg = conn.reg
        s = self.name
        if cmd == "QUIT":
            try:
                conn.sock.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass
            return
        if not reg["done"] and cmd not in ("CAP", "NICK", "USER", "PASS", "PING", "PONG"):
            self._send(conn, [":%s 451 * :You have not registered" % s])
            return
        if cmd == "CAP":
            sub = parts[1].upper() if len(parts) > 1 else ""
            if sub == "LS":
                self._send(conn, [":%s CAP * LS :server-time" % s])
            elif sub == "REQ":
                caps = ln.split(":", 1)[1] if ":" in ln else parts[2]
                self._send(conn, [":%s CAP * ACK :%s" % (s, caps)])
        elif cmd in ("NICK", "USER"):
            with self.lock:
                if cmd == "NICK" and len(parts) > 1:
                    reg["nick"] = parts[1].lstrip(":")
                if cmd == "USER":
                    reg["user"] = True
                if not reg["done"] and reg["nick"] and reg["user"] and reg["auth"]:
                    self._send(conn, self._welcome_lines(conn))
        elif cmd == "PING":
            self._send(conn, [":%s PONG %s :%s" % (s, s, ln.split(" ", 1)[1].lstrip(":"))])
        elif cmd == "PONG":
            tok = ln.rsplit(":", 1)[-1] if ":" in ln else parts[-1]
            with self.lock:
                self.pongs.add(tok)
        elif cmd == "JOIN" and len(parts) > 1:
            n = reg["nick"]
            for ch in parts[1].split(","):
                ch = ch.strip()
                if not ch:
                    continue
                self._send(conn, [":%s!tim@me.test JOIN %s" % (n, ch),
                                  ":%s 353 %s = %s :%s %s" % (s, n, ch, n, " ".join(self.names)),
                                  ":%s 366 %s %s :End of NAMES" % (s, n, ch)])
                with self.lock:
                    conn.joined.add(ch.lower())

    # ------------------------------------------------------------- control

    def drop(self, conn=None):
        """Close a connection from the server side; ZNC reconnects."""
        with self.lock:
            conn = conn or self.conn
        if conn is None:
            return
        try:
            conn.sock.shutdown(socket.SHUT_RDWR)
        except OSError:
            pass
        end = time.time() + 5
        while conn.t_closed is None and time.time() < end:
            time.sleep(0.01)

    def sync(self, timeout=10):
        """Return once ZNC has processed everything sent before this call."""
        tok = "sync%d" % int(time.time() * 1e6)
        self.raw("PING :" + tok)
        end = time.time() + timeout
        while time.time() < end:
            with self.lock:
                if tok in self.pongs:
                    return
            time.sleep(0.01)
        raise RuntimeError("sync timeout")

    def live(self):
        """The latest connection if it is registered, joined and still open."""
        with self.lock:
            c = self.conn
        if c is not None and c.reg["done"] and c.t_closed is None:
            return c
        return None

    def close(self):
        self.alive = False
        self.accept_thread.join(timeout=5)
        try:
            self.srv.close()
        except OSError:
            pass
        with self.lock:
            for c in self.conns:
                try:
                    c.sock.close()
                except OSError:
                    pass


class Network:
    def __init__(self, name, chans=("#a",), load_lines=(), settings=None, servers=None,
                 server=None, extra_names=(), ircd_name=None, **ircd_kw):
        """servers: list of dicts of FakeIRCd keyword arguments, one per
        address; they share one port. server: the Server= host; defaults to
        127.0.0.1, or to the round-robin name when several servers are given.
        ircd_name: the single FakeIRCd's server name (its `name`)."""
        if ircd_name is not None:
            ircd_kw["name"] = ircd_name
        self.name = name
        self.settings = {"FloodRate": "-1"}
        self.settings.update(settings or {})
        self.chans = list(chans)
        self.load_lines = list(load_lines)
        specs = servers or [dict(ircd_kw)]
        addrs = [sp.get("addr", "127.0.0.1") for sp in specs]
        self.port = free_port_on(addrs)
        self.ircds = [FakeIRCd(self.port, **sp) for sp in specs]
        self.server = server or "127.0.0.1"
        # More Server= lines on the same port, under other names (for example
        # a hosts-file alias of 127.0.0.1), after the first.
        self.extra_names = list(extra_names)

    @property
    def ircd(self):
        return self.ircds[0]

    def all_conns(self):
        out = []
        for d in self.ircds:
            with d.lock:
                out.extend((d, c) for c in d.conns)
        out.sort(key=lambda dc: dc[1].t_accept)
        return out

    def live(self):
        for d in self.ircds:
            c = d.live()
            if c is not None and all(ch.lower() in c.joined for ch in self.chans):
                return d, c
        return None

    def wait_live(self, timeout=20, after=None):
        """Wait for a registered connection with all channels joined, accepted
        after monotonic time `after` if given. Returns (ircd, conn)."""
        end = time.time() + timeout
        while time.time() < end:
            got = self.live()
            if got and (after is None or got[1].t_accept > after):
                got[0].sync()
                return got
            time.sleep(0.03)
        raise RuntimeError("network %s: no live connection; conns=%s" % (
            self.name, [(d.addr, c.n, c.welcomed) for d, c in self.all_conns()]))

    def wait_conns(self, count, timeout=20):
        """Wait until at least `count` connections have been accepted in total."""
        end = time.time() + timeout
        while time.time() < end:
            if len(self.all_conns()) >= count:
                return self.all_conns()
            time.sleep(0.02)
        raise RuntimeError("network %s: %d connection(s), wanted %d" % (
            self.name, len(self.all_conns()), count))


class Znc:
    """One ZNC instance with user `tim` and the given networks."""

    def __init__(self, workdir, znc_bin, modules, networks, user_load_lines=(), registries=None,
                 extra_env=None, global_load_lines=(), global_settings=None):
        self.workdir = workdir
        self.znc_bin = znc_bin
        self.networks = list(networks)
        self.user_load_lines = list(user_load_lines)
        self.global_load_lines = list(global_load_lines)
        self.global_settings = {"ConnectDelay": "0", "ServerThrottle": "0"}
        self.global_settings.update(global_settings or {})
        self.extra_env = dict(extra_env or {})
        self.proc = None
        self.log = None
        self.listen_port = free_port()
        shutil.rmtree(workdir, ignore_errors=True)
        os.makedirs(os.path.join(workdir, "configs"))
        os.makedirs(os.path.join(workdir, "modules"))
        self.install_modules(modules)
        self.write_config()
        for where, mods in (registries or {}).items():
            for mod, kv in mods.items():
                self.write_registry(where, mod, kv)

    def net(self, name=None):
        if name is None:
            return self.networks[0]
        return next(n for n in self.networks if n.name == name)

    def install_modules(self, modules):
        for name, path in modules.items():
            dst = os.path.join(self.workdir, "modules", name + ".so")
            tmp = dst + ".tmp"
            shutil.copy(path, tmp)
            os.rename(tmp, dst)  # atomic replace, never overwrite a mapped .so in place
        if self.proc is not None:
            subprocess.run(["chown", "-R", "znctest:znctest", os.path.join(self.workdir, "modules")], check=True)

    def write_config(self):
        net_blocks = ""
        for n in self.networks:
            mods = "".join("            LoadModule = %s\n" % l for l in n.load_lines)
            chans = "".join("            <Chan %s>\n            </Chan>\n" % c for c in n.chans)
            nset = "".join("        %s = %s\n" % kv for kv in n.settings.items())
            srv = "".join("        Server = %s %d\n" % (h, n.port) for h in [n.server] + n.extra_names)
            net_blocks += "    <Network %s>\n%s%s%s%s    </Network>\n" % (n.name, srv, nset, mods, chans)
        umods = "".join("    LoadModule = %s\n" % l for l in self.user_load_lines)
        gmods = "".join("LoadModule = %s\n" % l for l in self.global_load_lines)
        gset = "".join("%s = %s\n" % kv for kv in self.global_settings.items())
        cfg = """Version = 1.10.3
{gset}{gmods}<Listener l>
    Port = {lp}
    IPv4 = true
    IPv6 = false
    SSL = false
</Listener>
<User tim>
    <Pass password>
        Method = plain
        Hash = pass
    </Pass>
    Admin = true
    Nick = tim
    AltNick = tim_
    Ident = tim
    RealName = tim
    MaxNetworks = 10
{umods}{nets}</User>
""".format(lp=self.listen_port, umods=umods, nets=net_blocks, gmods=gmods, gset=gset)
        with open(self.config_path(), "w") as f:
            f.write(cfg)

    def config_path(self):
        return os.path.join(self.workdir, "configs", "znc.conf")

    def registry_path(self, where, mod):
        if where == "user":
            base = os.path.join(self.workdir, "users", "tim")
        else:
            base = os.path.join(self.workdir, "users", "tim", "networks", where)
        return os.path.join(base, "moddata", mod, ".registry")

    def write_registry(self, where, mod, kv):
        p = self.registry_path(where, mod)
        os.makedirs(os.path.dirname(p), exist_ok=True)
        with open(p, "w") as f:
            for k, v in kv.items():
                f.write("%s %s\n" % (nv_encode(k), nv_encode(v)))
        if self.proc is not None:
            subprocess.run(["chown", "-R", "znctest:znctest", os.path.join(self.workdir, "users")], check=True)

    def registry(self, where, mod):
        """The module's NV store as ZNC last wrote it, or None if absent."""
        p = self.registry_path(where, mod)
        if not os.path.exists(p):
            return None
        out = {}
        with open(p, errors="surrogateescape") as f:
            for ln in f:
                ln = ln.rstrip("\n")
                if not ln:
                    continue
                k, _, v = ln.partition(" ")
                out[nv_decode(k)] = nv_decode(v)
        return out

    def start(self):
        subprocess.run(["chown", "-R", "znctest:znctest", self.workdir], check=True)
        env = dict(os.environ)
        env["HOME"] = "/home/znctest"
        env.update(self.extra_env)
        self.log = open(os.path.join(self.workdir, "znc.out"), "a")
        self.proc = subprocess.Popen(
            ["setpriv", "--reuid=znctest", "--regid=znctest", "--init-groups",
             self.znc_bin, "--foreground", "--debug", "--datadir", self.workdir],
            stdout=self.log, stderr=subprocess.STDOUT, env=env)
        end = time.time() + 15
        while time.time() < end:
            s = socket.socket()
            try:
                s.connect(("127.0.0.1", self.listen_port))
                return
            except OSError:
                time.sleep(0.05)
            finally:
                s.close()
            if self.proc.poll() is not None:
                raise RuntimeError("ZNC exited: " + self.output()[-2000:])
        raise RuntimeError("ZNC listener did not come up")

    def alive(self):
        return self.proc is not None and self.proc.poll() is None

    def stop(self, kill=False):
        if not self.proc:
            return
        if self.proc.poll() is None:
            self.proc.send_signal(signal.SIGKILL if kill else signal.SIGTERM)
        try:
            self.proc.wait(timeout=15)
        except subprocess.TimeoutExpired:
            self.proc.kill()
            self.proc.wait()
        self.proc = None
        self.log.close()

    def close(self):
        try:
            self.stop()
        finally:
            for n in self.networks:
                for d in n.ircds:
                    d.close()

    def output(self):
        p = os.path.join(self.workdir, "znc.out")
        if not os.path.exists(p):
            return ""
        with open(p, errors="replace") as f:
            return f.read()

    def client(self, net=None, nick="tim"):
        return Client(self.listen_port, self.net(net).name, nick=nick)


# A line ZNC delivers to the client: optional tags, :prefix, command, params.
LINE = re.compile(r"^(?:@(?P<tags>\S+) )?:(?P<src>\S+) (?P<cmd>\S+) (?P<target>\S+)(?: :?(?P<text>.*))?$")


class Client:
    _seq = 0

    def __init__(self, port, network, nick="tim"):
        self.sock = socket.create_connection(("127.0.0.1", port), timeout=15)
        self.buf = b""
        self.lines = []
        self.mark = 0
        self.send("PASS tim/%s:pass" % network)
        self.send("NICK %s" % nick)
        self.send("USER tim 0 * :tim")
        self._wait(lambda l: " 001 " in l)
        self.attach_lines = self.sync(keep_prior=True)

    def send(self, line):
        self.sock.sendall((line + "\r\n").encode("utf-8", "surrogateescape"))

    def _readline(self, deadline=None):
        while b"\n" not in self.buf:
            if deadline is not None:
                left = deadline - time.time()
                if left <= 0:
                    raise socket.timeout()
                self.sock.settimeout(left)
            try:
                d = self.sock.recv(65536)
            finally:
                self.sock.settimeout(15)
            if not d:
                raise RuntimeError("connection closed")
            self.buf += d
        ln, self.buf = self.buf.split(b"\n", 1)
        ln = ln.decode("utf-8", "replace")
        if ln.endswith("\r"):
            ln = ln[:-1]
        if ln.startswith("PING "):
            self.send("PONG " + ln[5:])
        self.lines.append(ln)
        return ln

    def _wait(self, pred):
        while True:
            ln = self._readline()
            if pred(ln):
                return ln

    def wait_for(self, pred, timeout):
        """Read until a line matches pred; returns it, or None on timeout."""
        end = time.time() + timeout
        while True:
            try:
                ln = self._readline(deadline=end)
            except socket.timeout:
                return None
            if pred(ln):
                return ln

    def drain(self, seconds):
        start = len(self.lines)
        end = time.time() + seconds
        while True:
            try:
                self._readline(deadline=end)
            except socket.timeout:
                break
        return self.lines[start:]

    def sync(self, keep_prior=False):
        Client._seq += 1
        tok = "hx%d" % Client._seq
        start = 0 if keep_prior else self.mark
        self.send("PING :" + tok)
        self._wait(lambda l: " PONG " in l and l.endswith(tok))
        out = self.lines[start:-1]
        self.mark = len(self.lines)
        return out

    def cmd(self, target, text):
        """Send PRIVMSG to a module (e.g. *status) and return its replies."""
        self.sync()
        self.send("PRIVMSG %s :%s" % (target, text))
        got = self.sync()
        return modmsgs(got, target)

    def texts(self, target):
        """Every PRIVMSG/NOTICE text from target received so far."""
        return modmsgs(self.lines, target)

    def quit(self, wait=0.3):
        try:
            self.send("QUIT :bye")
            time.sleep(0.1)
            self.sock.close()
        except OSError:
            pass
        time.sleep(wait)


def modmsgs(lines, target):
    """Text of each PRIVMSG/NOTICE from `target` (e.g. *status) in lines."""
    out = []
    for l in lines:
        m = LINE.match(l)
        if m and m.group("src").split("!")[0] == target and m.group("cmd") in ("PRIVMSG", "NOTICE"):
            out.append(m.group("text") or "")
    return out
