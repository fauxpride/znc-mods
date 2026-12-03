# rdnsguard changelog

## 1.1.0 — 2026-12-03

- **New: servers that send no hostname notice.** IRCnet's ircd 2.11 does the lookup without reporting it; before registration it sends only `020`, so 1.0.x accepted every IRCnet server whatever its resolver did. Its `001` follows RFC 2812 and ends with `nick!user@host`, and the host is your IP address when the lookup failed. When no notice has given a verdict by `001`, and the `001` text ends with the connection's own nick mask, the host now decides: an IPv4 or IPv6 address (including ircd 2.11's uncompressed IPv6 form) drops the connection there, before ZNC processes the `001`; a name counts as resolved. A hostname notice still takes precedence, and servers whose welcome carries only the nick (ircu, ircd-ratbox, solanum) behave exactly as before.
- **New setting `CheckWelcome [on|off]`**, default on, stored as `checkwelcome`. Turn it off on a network whose servers show your IP address even when the lookup works.
- `RequireFound` now also accepts a welcome that shows a hostname as confirmation.
- `Status` shows `CheckWelcome`, and the source of a welcome verdict (`the welcome shows <host>`).
- **Build: `src/rdnsguard.ver`.** Building with `LDFLAGS="-Wl,--version-script=$PWD/rdnsguard.ver" znc-buildmod rdnsguard.cpp` makes the module export only `ZNCModuleEntry` (a plain build exports 133 symbols). ZNC loads modules with `RTLD_GLOBAL`, so modules loaded after a plain build resolve template code from ZNC's headers to its copy, and glibc can then never unload it: `/znc updatemod` reported `Done` and kept running the old code. This happens whenever the module is loaded at ZNC startup before other modules.
- Tests:
  - The fake servers can send any `001` text and IRCnet's `020`.
  - New scenario `welcome_texts`: 21 welcome texts, covering ircd 2.11 with IPv4, uncompressed, compressed and IPv4-mapped IPv6, and a name; ircd-hybrid, UnrealIRCd and InspIRCd forms; nick-only welcomes (ircu, ratbox); another nick's mask; and near misses such as `192.0.2.10.example.test`, `999.0.2.10` and an empty host. 1.0.1 fails the 9 that must be dropped.
  - New scenario `welcome`: the exact drop, success and give-up messages, `Status` and `History`; a notice taking precedence over the welcome; `CheckWelcome` off and on again; `RequireFound` with a welcome that shows a name, with `CheckWelcome` off, and with a nick-only welcome; `MaxRetries`; a burst with `perform` and `delayedperform`; `RetryDelay`; a round-robin pool with one failing address; and control characters in the host.
  - `commands` and `registry` cover the new command and stored key.
  - New scenario `updatemod_pinned`: modules loaded for the first time after rdnsguard, then `UpdateMod`. A plain build fails it.
  - 9 new mutants, 28 in all; every one is caught.

## 1.0.1 — 2026-12-03

Fixes to `RetryDelay`.

- **Fixed: `RetryDelay` held back only the most recently dropped server name.** After drops on two names in a row, ZNC cycled back to the first one as soon as its `ServerThrottle` ran out (30 s), not after `RetryDelay` (45 s). For a server with a single address, that is the pacing that ircu's reconnect throttle punishes. Every server name dropped since the last registration now keeps its own hold, measured from its own last drop, until a connection registers.
- **Fixed: `RetryDelay` was measured with `time()`.** With its whole-second resolution, a drop late in a second ended the hold up to a second early. It also followed the wall clock, so a step back after a drop would have stretched the hold by the size of the step. The hold now uses the monotonic clock (`std::chrono::steady_clock`).
- `Waiting N more second(s) ...` now rounds the remaining time up.
- The holds are kept in a small `std::vector`, not a `std::map`. A `std::map` would bring in an `STB_GNU_UNIQUE` symbol (`std::piecewise_construct`). The ZNC binary happens to define it as well, so it would be harmless today, but the source promises that the module carries none.
- Tests:
  - `retry_delay` now drops 0.95 s past a whole second, of both the wall clock and the monotonic clock, and checks that the whole delay is still waited. It also checks that both names stay held after drops on two names.
  - New mutants: `hold-last-name-only` and `hold-whole-seconds`. The `hold-*` and `no-episode-reset` mutants were rewritten for the new code. All 19 are caught.
  - The suite takes the expected version from one `VERSION` constant.
  - `TESTING.md` describes running the suite without root.

## 1.0.0 — 2026-12-03

First version.
