# Testing `rdnsguard`

This document describes the module's test suite: what it verifies, how to run it, and what it does not cover.

The suite runs a **real ZNC process** against fake IRC servers. The module is never mocked or stubbed. Every assertion is made against the built `.so` loaded in ZNC, except the symbol check, which inspects the built file.

Assertions are made at three points:

- **The server's side of each connection.** Every line ZNC sent on it, whether ZNC sent the module's `QUIT` and whether it was the last line, whether ZNC joined any channel, and when the connection was accepted and closed.
- **An attached client.** The exact text of the module's replies and notifications, and ZNC's own `*status` lines.
- **The module's NV store** as ZNC wrote it to disk.

---

## Layout

Everything lives under [`tests/`](./tests/), so the module's tests do not depend on any other module's folder:

| File | Contents |
|---|---|
| `hx.py` | Harness: fake IRC server, ZNC process manager, IRC client. A separate copy of the repository's shared harness, extended with pre-registration hostname notices, registration held back until the lookup verdict, any `001` text, several servers behind one round-robin name, and a per-connection record of what each server saw. |
| `suite.py` | Runner and all scenarios. |
| `symbols.py` | Static check of the built `.so`; also run by the `symbols` scenario. |
| `mutants.py` | Builds deliberately broken copies of the source and confirms that the suite catches each one. |

---

## Requirements

- ZNC and `znc-buildmod`. The suite has been run against ZNC 1.10.3.
- An unprivileged user named `znctest`. ZNC delays startup by 30 seconds when run as root, so the harness launches it as that user through `setpriv`.
- Permission to `chown` scratch directories to that user. ZNC, its modules directory and `HX_ROOT` must be reachable by `znctest`.
- Python 3, with no third-party packages.
- `readelf` and `c++filt` from binutils, for the symbol check.
- Two hosts-file entries. Their names can be changed through the environment variables below:

  ```text
  127.0.0.11 rr.rdns.test
  127.0.0.12 rr.rdns.test
  127.0.0.13 rr.rdns.test
  127.0.0.1  lo4.rdns.test
  ```

  `rr.rdns.test` is the round-robin name. glibc returns all three addresses only with `multi on` in `/etc/host.conf`, which is Ubuntu's default. `lo4.rdns.test` is a second name for `127.0.0.1`, used to show that `RetryDelay` applies to only one server name.
- For the coexistence scenario, the six other modules of this repository built against the same ZNC, in one directory.

---

## Building

```sh
mkdir -p /tmp/b/new /tmp/b/probe /tmp/b/others
export LDFLAGS="-Wl,--version-script=$PWD/src/rdnsguard.ver"
cp src/rdnsguard.cpp /tmp/b/new/ && (cd /tmp/b/new && znc-buildmod rdnsguard.cpp)
sed 's/#define RDNSGUARD_VERSION "[^"]*"/#define RDNSGUARD_VERSION "1.1.0-probe"/' src/rdnsguard.cpp \
    > /tmp/b/probe/rdnsguard.cpp && (cd /tmp/b/probe && znc-buildmod rdnsguard.cpp)
unset LDFLAGS
for m in delayedperform highlightctx ignore_drop keepchanbuffersize keepnick_instant missingchans; do
    cp ../$m/src/$m.cpp /tmp/b/others/ && (cd /tmp/b/others && znc-buildmod $m.cpp)
done
```

The **probe** is the same source with a different version string, so that a successful `/znc updatemod` can be seen. Build the module and the probe with the version script, as the README describes; `updatemod_pinned` fails for a build without it. Build everything with the same compiler as the ZNC it will run in.

## Running

```sh
cd modules/rdnsguard/tests

ZNC_BIN=/usr/local/bin/znc \
NEW=/tmp/b/new/rdnsguard.so \
PROBE=/tmp/b/probe/rdnsguard.so \
OTHERS=/tmp/b/others \
python3 suite.py
```

A full run takes about a minute. The process exits non-zero if any assertion fails. Each failure prints the scenario, the assertion and the observed value.

Pass one or more scenario names to run only those:

```sh
python3 suite.py round_robin retry_delay
```

The expected version string is the `VERSION` constant near the top of `suite.py`; change it together with `RDNSGUARD_VERSION`.

### Running without root

The suite expects root, a `znctest` user and the hosts-file entries above. Without those, an unprivileged user namespace does the job, provided `kernel.unprivileged_userns_clone` is 1:

- Use two stub scripts, first in `PATH`. A `chown` that does nothing. A `setpriv` that drops its first three arguments (`--reuid=znctest --regid=znctest --init-groups`) and runs the rest.
- Use a private hosts file: a copy of `/etc/hosts` plus the four entries above.
- If the installed `znc` binary runs under a security profile that limits where modules may be loaded from, use a copy of it at a path the profile does not cover.

```sh
unshare -r -m bash -c '
  mount --bind "$HOSTS" /etc/hosts
  exec unshare --map-user=$(id -u) --map-group=$(id -g) env PATH="$SHIMS:$PATH" "$@"
' _ env ZNC_BIN=$ZNC_COPY NEW=... PROBE=... OTHERS=... HX_ROOT=... python3 -I suite.py
```

The outer namespace maps the user to root, so the hosts file can be bind-mounted. The inner one maps them back to their own UID, so ZNC does not take the 30-second root delay. The host's `/etc/hosts` is not changed. 1.0.1 and 1.1.0 were tested this way: the full suite, the mutation check and the sanitizer run.

### Environment variables

| Variable | Default | Meaning |
|---|---|---|
| `ZNC_BIN` | `/usr/bin/znc` | ZNC binary to run. |
| `NEW` | — | The module `.so` under test. Required. |
| `PROBE` | — | The probe build. Without it, `updatemod` is skipped. |
| `OTHERS` | — | Directory containing the six other repository modules. Without it, `coexistence` is skipped and `burst` runs without `delayedperform`. |
| `HX_ROOT` | `/tmp/rdnsguard-tests` | Scratch root; each scenario gets its own ZNC data directory below it, whose `znc.out` holds that instance's debug log. |
| `RR_NAME`, `RR_ADDRS` | `rr.rdns.test`, `127.0.0.11,127.0.0.12,127.0.0.13` | The round-robin name and its addresses. The first address plays the failing server. |
| `ALT_NAME` | `lo4.rdns.test` | A second name for `127.0.0.1`. |
| `ZNC_PRELOAD` | unset | `LD_PRELOAD` value for sanitizer runs. |
| `ASAN_OPTIONS`, `UBSAN_OPTIONS` | unset | Passed through to ZNC. |

---

## Sanitizer runs

Build the module with sanitizers and preload the runtimes into ZNC:

```sh
g++ -std=c++17 $(pkg-config --cflags znc) -fPIC -shared -O1 -g -fno-omit-frame-pointer \
    -fsanitize=address,undefined -fno-sanitize-recover=undefined \
    -Wl,--version-script=rdnsguard.ver -o rdnsguard.so rdnsguard.cpp

ZNC_PRELOAD="$(gcc -print-file-name=libasan.so) $(gcc -print-file-name=libubsan.so)" \
ASAN_OPTIONS="detect_leaks=0" UBSAN_OPTIONS="print_stacktrace=1" \
NEW=/path/to/sanitized/rdnsguard.so OTHERS=/tmp/b/others python3 suite.py
```

After each scenario, the suite scans that ZNC instance's log for sanitizer reports and fails on any hit. A clean sanitizer run proves nothing unless the plumbing is known to work. For 1.0.0 this was confirmed by adding a one-byte heap overflow to the drop path of a throwaway copy: `basic` failed, and ZNC's log held AddressSanitizer's `heap-buffer-overflow` report. For 1.0.1 and 1.1.0 the same check also made `basic` fail. There, UBSan's object-size check reported the write first (`runtime error: store to address ... with insufficient space`) and stopped ZNC.

---

## Harness behaviour

**Fake IRC servers.** Each listens on one address. A network can have several fake servers on different loopback addresses that share a port, behind one round-robin name. For each connection, a server runs an auth script. It sends the script's lines at once, then waits the auth delay and sends the last line, which is the lookup verdict. As ircu does, it holds registration (`001` to `005`, `422`) until ZNC has sent `NICK` and `USER` **and** the verdict has gone out, even when the verdict is a failure. With `burst`, the verdict and the whole registration burst go out in a single write, so they reach ZNC in the same read. Before registration, the server answers anything other than `CAP`, `NICK`, `USER`, `PASS`, `PING`, `PONG` and `QUIT` with `451`, as a real server does. After registration it echoes `JOIN` and answers `PING`. A `QUIT` makes it close the connection. Every connection is recorded with its lines, its accept and close times, and whether it was welcomed.

**Auth scripts.** The ircu ones use ircu's exact, prefix-less form: `NOTICE AUTH :*** Looking up your hostname`, then `NOTICE AUTH :*** Couldn't look up your hostname` or `NOTICE AUTH :*** Found your hostname`. Scenarios also use the other server families' wording, taken from their source (see `texts` below). The ircd 2.11 script sends only `:<server> 020 * :Please wait while we process your connection.` when the connection is accepted, then waits the auth delay without sending a verdict, as IRCnet's ircd does (`ircd/s_bsd.c`, `ircd/s_user.c`).

**Welcome text.** By default a fake server's `001` text is `Welcome`, which carries no host, so the welcome check stays out of every scenario that is not about it. Scenarios about it set the text per connection, using the formats in `hx.py`: RFC 2812's `Welcome to the Internet Relay Network nick!user@host` (ircd 2.11), ircd-hybrid's and UnrealIRCd/InspIRCd's, and ircu's and ircd-ratbox's nick-only forms.

**ZNC process manager.** Writes a `znc.conf` with one user (`Nick = tim`) and the scenario's networks. `ConnectDelay` and `ServerThrottle` are 0, so reconnects happen at once, except in `throttle`. Each network's `FloodRate` is -1. Unless a scenario says otherwise, it seeds the module's NV store with `retrydelay` 0 for the same reason. It can seed any module's NV store, installs `.so` files by atomic rename, and supports restarting against the same data directory.

**Client.** Logs in to one network. Each command is followed by a `PING` to ZNC, and ZNC's `PONG` marks the point where all output caused by the command has arrived. Scenarios that need to see the module's connect-time messages make the first verdict late enough for the client to be attached first.

**What "dropped" means in the assertions.** On that connection, ZNC sent exactly the module's `QUIT` line and no `JOIN`. Where a scenario says so, the `QUIT` was also the last line ZNC sent. "Registered once" means the client received ZNC's own `Connected!` exactly once: ZNC sends it when it processes `001`, so it proves that ZNC never registered on a dropped connection.

---

## Coverage

### Dropping and reconnecting

- **`basic`.** A failing ircu verdict on the first connection and a good one on the second. The first connection gets the module's `QUIT` as its last line, no `JOIN`, and is closed by ZNC; the second registers and joins. The client gets the exact drop message (`... Reconnecting (drop 1 of 5).`) and the exact success message, and ZNC registers once. The failure notice is not passed to the client; other pre-registration notices are. `Status` shows the retry count back at 0 and the current connection as registered and resolved, and `History` shows two timestamped entries.
- **`burst`.** The verdict and the whole registration burst arrive in one write, twice in a row. Neither connection registers: no `JOIN`, `perform` does not run, and `delayedperform` (when `OTHERS` is set) does not run its entry, although the server sent `001` on both. On the third connection, the channel and both performs join exactly once.
- **`texts`.** Each server family's notices, as written in its source, against a fresh ZNC: ircu's failure, forward/reverse mismatch, invalid hostname and success; ircd-hybrid's failure, mismatch, too-long and illegal-characters; solanum's failure and `Found your hostname: <host>`; bahamut's failure and `Found your hostname, cached`; UnrealIRCd's failure and `(cached)` success; InspIRCd's `Could not resolve your hostname: ...` and `Found your hostname (<host>)`. Also an all-capitals failure, which must match case-insensitively, and two unrelated notices (`No ident response`, `Checking Ident`), which must not trigger a drop. Each failure is dropped and followed by a good connection; each other line leaves the first connection alone.
- **`post_registration`.** After registration, four lines carrying the failure text arrive: a prefix-less `NOTICE AUTH`, a server notice, a notice from a user, and a `PRIVMSG` from a user. None of them triggers a drop or any module output.
- **`welcome_texts`.** Servers that send only `020`, each with one `001` text on the first connection and a welcome showing a name on the second. Dropped, after the `001` and with the module's `QUIT` as the last line: ircd 2.11 welcomes with IPv4, uncompressed IPv6 (`2001:db8:0:0:0:0:0:10`), the leading-zero form (`0:0:0:0:0:0:0:1`), compressed IPv6 and IPv4-mapped IPv6; ircd-hybrid's and UnrealIRCd/InspIRCd's forms with an address; the nick in another case; a trailing space. Kept: each form with a name; ircu's and ircd-ratbox's nick-only welcomes; another nick's mask; a mask with no nick; `@` before `!`; an empty host; `192.0.2.10.example.test`; `999.0.2.10`; `192.0.2.10:6667`.
- **`welcome`.** An IRCnet-style server whose first welcome shows an IP address and second a name: the first is dropped after its `001` with no `JOIN` and without `perform`, the second registers once and joins, and the exact drop and success messages, `Status` (`the welcome shows <host>`) and `History` are checked. A `Found your hostname` notice followed by a welcome with an address is kept, and a `Couldn't look up` notice is dropped with the notice as its reason. With `CheckWelcome` stored as 0, an address in the welcome is accepted silently and `Status` says so; `CheckWelcome on` then drops the next one. `RequireFound` accepts a welcome showing a name, and drops it with `CheckWelcome` off, as it does a nick-only welcome. `MaxRetries` 2: two drops, the exact give-up message and `Status`. A burst (`001` with an address and the rest of the registration in one write, with `perform` and `delayedperform`) never registers ZNC. `RetryDelay` 3 holds the name after a welcome drop. A round-robin pool with one address whose welcome shows an IP address: every connection to it is dropped, none to the others. A host with control characters is shown with `?`.
- **`round_robin`.** One round-robin name with three addresses, the first always failing and using a hybrid-style prefixed notice. The scenario drops the good connection from the server side and lets ZNC reconnect, again and again, until ZNC's random choice has landed on the failing address at least three times. Every connection to it is dropped; no connection to the others is. There is one drop message per bad connection, each naming the round-robin name, the port, the failing address and its server name. ZNC registers once per good connection.

### Retry control

- **`max_retries`.** `MaxRetries` 3 against an always-failing server. Three drops (`drop 3 of 3`), then the exact give-up message, and the fourth connection registers and joins. `Status` shows the connection as not resolved, accepted because of the limit, with the count reset. When that registered connection ends, the next failure is `drop 1 of 3` again.
- **`unlimited`.** `MaxRetries` 0. Six drops (`drop 6, no limit`), then a good connection and `... after 6 drops.`
- **`retry_delay`.** First, two runs drop 0.95 s past a whole second, one of the wall clock and one of the monotonic clock. In each, the reconnect must still come at least 2.9 s after the drop. ZNC retries from its connect-queue timer, about once a second and 0.1 to 0.2 s after the drop, so a hold kept in whole seconds only shows when the drop is that late in the second. 1.0.0, which used `time()`, failed one of the two. Then, with two names for the same failing server, the first name is dropped, the second is tried at once and dropped too, and the third connection must still come at least 2.9 s after the first drop: both names stay held. 1.0.0 held only the last name and reconnected after 0.3 s. With `RetryDelay` 3 and `ServerThrottle` 0, the reconnect comes at least 2.8 and under 6 seconds after the drop. The client gets exactly one `Waiting N more second(s) before reconnecting to 127.0.0.1 (RetryDelay).`, and ZNC's `Some module aborted the connection attempt`. After a connection has registered, an ordinary reconnect is not held. With `RetryDelay` 30 and a second `Server` line under another name for the same address, the reconnect to the other name follows the drop within 2 seconds. With no stored settings, `Status` shows the 45-second default and no second connection happens within 2 seconds of the drop. `Disable` lifts the hold.
- **`throttle`.** With `ServerThrottle` 3 and `RetryDelay` 0, the reconnect after a drop still waits for ZNC's throttle: the module leaves ZNC's own pacing in place.

### Options and patterns

- **`require_found`.** Off by default: a server that sends no hostname notice is accepted. On, it is dropped when it sends `001`, both with registration in a separate write and in the same write as the rest. `perform` does not run on it, the exact message is shown, and the next connection, which sends `Found your hostname`, registers once.
- **`disabled`.** With `enabled` stored as 0, a failing server is accepted. `Enable` stores 1 and the next failing connection is dropped. `Disable` stores 0. Exact replies.
- **`patterns`.** `Patterns` lists the built-ins and `Your own: none`. Rejected input, each with its exact reply: no arguments, a missing mask, an unknown kind, masks that are only wildcards or have fewer than 4 literal characters, a control character, 201 characters. Kinds are case-insensitive. Duplicates are refused case-insensitively, and a mask with spaces is accepted. `DelPattern` is checked with no argument, 0, `x`, two arguments, and a number out of range, and deleting renumbers the list. The NV store holds the patterns under contiguous keys. A custom failure text is dropped, and a custom success text satisfies `RequireFound`. A notice matching both a failure and a success pattern is dropped. After a restart, the patterns and `RequireFound` are still there. The 51st pattern is refused.
- **`registry`.** A hand-edited store: out-of-range and non-numeric values fall back to the defaults (`checkwelcome` stored as `no` means on), entries with a bad key, an unknown kind, a wildcard-only mask or no mask are skipped, and the rest are listed in key order.
- **`commands`.** `Version`; the first line of `Help`, and the exact number of commands it lists (13); `Help max` shows only `MaxRetries`; `History` when empty. `MaxRetries` without an argument, with 5, 0 and 1000, and rejected for 1001, -1, +5, 1.5, two numbers, letters, eleven digits and a value that overflows 32 bits, leaving the setting unchanged. `RetryDelay` with 0, 3600 and 60, and rejected for 3601, -1, 1.5, two numbers and letters. `RequireFound` with upper-case `ON`, an invalid word, and two words. `CheckWelcome` with upper-case `OFF`, an invalid word and two words, and both values stored. The exact `Status` lines, and an unknown command.

### Lifecycle, other modules, and the build

- **`module_type`.** `--type=user` and `--type=global` are refused. Loading with arguments works and reports that they were ignored. `ListAvailMods` shows the version in the description.
- **`updatemod`.** With settings and a custom pattern stored and the network connected, the probe build is installed and `UpdateMod` is run. The exact reply is checked. `Version` reports the probe's version, the settings are kept, the process maps exactly one `rdnsguard` object, and the live connection is untouched. The reloaded module then drops a connection on the stored custom pattern. Updating back to the build under test is checked the same way.
- **`updatemod_pinned`.** Network `n1` loads rdnsguard; network `n2`, loaded after it, loads `perform`, `kickrejoin`, `autoreply` and `stickychan`, which no network loaded before. ZNC opens modules with `RTLD_GLOBAL`, so those resolve template code from ZNC's headers to rdnsguard's copy if rdnsguard exports it, and glibc then cannot unload rdnsguard. After `UpdateMod` with the probe, `Version` must report the probe and the process must map exactly one `rdnsguard` object; then back again. A build without the version script fails: `UpdateMod` replies `Done` and the old version keeps answering.
- **`load_mid_registration`.** The module is loaded while a connection is waiting for its verdict. That connection is dropped, and the drop message names its server.
- **`unload_mid_episode`.** The module is unloaded while an always-failing server is being retried. The next connection registers despite the failure notice, and ZNC keeps running.
- **`error_before_verdict`.** A server that sends `ERROR` and is closed before any verdict: the module sends no `QUIT` and records nothing.
- **`hostile_text`.** A failure notice that carries IRC formatting codes and 400 extra characters. The drop message contains no control characters, shows them as `?`, and is cut off with `...`.
- **`two_networks`.** Two networks with the module loaded on each: settings and `History` are separate, and the network with a good server is never dropped.
- **`coexistence`.** All six other repository modules (`delayedperform`, `highlightctx`, `ignore_drop`, `keepchanbuffersize`, `keepnick_instant`, `missingchans`) and six of ZNC's own (`perform`, `keepnick`, `kickrejoin`, `route_replies`, `simple_away`, `autoreply`) are loaded on the network, once with `rdnsguard` loaded first and once with it last. Two burst-mode failures, then success. Both dropped connections end with the module's `QUIT` and have no `JOIN`. The good connection joins the channel, the `perform` channel and the `delayedperform` channel. ZNC registers once, every module is still loaded, and ZNC's log has no `Some module aborted`.
- **`symbols`.** The build defines no `STB_GNU_UNIQUE` symbol that the `znc` binary lacks. Such a symbol would stop glibc from unloading the module, so `/znc updatemod` would keep running the old code. The build exports `ZNCModuleEntry`, and no module-private name is exported. Built with the version script, it exports nothing else at all.

Every scenario also checks that ZNC is still running at the end and that its log holds no sanitizer report.

---

## Mutation check

`mutants.py` makes one exact text change to the source per mutant, builds it with `znc-buildmod`, and runs the scenario aimed at it. That scenario must fail. If a change no longer matches the source exactly once, the script stops, so a mutant cannot be skipped without anyone noticing.

```sh
LDFLAGS="-Wl,--version-script=$PWD/../src/rdnsguard.ver" ZNC_BIN=/usr/local/bin/znc python3 mutants.py
```

`mutants.py` builds with `znc-buildmod` and the environment it was given, so `LDFLAGS` applies to every mutant.

The mutants for 1.1.0:

- the failure line not halted
- the connection closed without `QUIT`
- notices after registration treated as verdicts
- no retry limit
- the limit off by one
- the count not reset on registration
- the connection still dropped after the limit is reached
- success patterns checked before failure patterns
- case-sensitive matching
- `RequireFound` ignored
- server text echoed raw
- `Disable` ignored
- no tracking of a connection that started before the module was loaded
- no `RetryDelay` hold
- the hold applied to every server name
- only the most recently dropped name held (1.0.0's behaviour)
- the hold applied while disabled
- the drop time kept in whole seconds
- patterns stored under keys that do not load back
- the welcome never checked
- the welcome checked even after a notice gave a verdict
- the `001` of a welcome drop not halted
- a welcome mask accepted whatever its nick
- IPv6 addresses not recognised
- a welcome showing a name not counted as a verdict
- `CheckWelcome off` ignored
- the stored `checkwelcome` not loaded
- the welcome's host echoed raw

All 28 are caught.

---

## Known gaps

- **No real servers.** The fake servers reproduce ircu's notices and registration order from the ircu2 source (`ircd/s_auth.c`), ircd 2.11's `020` and `001` from IRCnet's source, and the other families' notices from their sources. No end-to-end run against a real server was made. A network's servers may differ from the public source in details that do not appear there.
- **ircd 2.11 I-line flags.** An I-line with the `M` or `N` flag makes ircd 2.11 show the IP address of a client whose lookup succeeded or was skipped. The welcome check cannot tell that apart from a failure; `CheckWelcome off` is the remedy. This is documented, not tested.
- **`RetryDelay` under ZNC's default throttle.** With ZNC's default `ServerThrottle` of 30 s and the default `RetryDelay` of 45 s, the expected gap after a drop is about a minute. The suite does not measure that combination, which would make it several minutes longer; `retry_delay` and `throttle` check each mechanism on its own.
- **Wall-clock steps.** The hold uses the monotonic clock, so stepping the wall clock should not affect it. This is not tested, because changing the wall clock needs privileges the suite does not have.
- **ircu's reconnect throttle.** The fake servers do not implement it. The reason for `RetryDelay` comes from reading ircu's `ircd/IPcheck.c`, not from a test.
- **TLS.** All fake servers are plaintext. The module does not depend on the transport, and ircu sends the same notices over TLS.
- **IPv6.** The harness listens on IPv4 loopback only, so ZNC's choice between IPv4 and IPv6 addresses with a bind host is not exercised.
- **Server-side effects.** On a real server, a dropped connection may briefly register, and with Undernet's Login on Connect, X may log you in, before ZNC's `QUIT` arrives. A connection dropped by its welcome has always registered on the server. The fake servers cannot show this.
- **Single user.** The suite uses one ZNC user with up to two networks, never several users.
