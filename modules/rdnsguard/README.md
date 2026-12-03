# rdnsguard

[`rdnsguard`](./src/rdnsguard.cpp) is a ZNC network module that refuses to sign on through an IRC server that could not resolve your hostname. When the server reports the failed lookup, the module drops the connection before ZNC registers, and ZNC reconnects to another server.

It is meant for bouncers with a custom ("vanity") hostname. If one server's resolver is broken, that server shows your IP address instead of your hostname, even though every other server shows your hostname correctly. It understands how most IRC server software reports the lookup: the hostname notices of ircu (Undernet), ircd-ratbox and ircd-hybrid (EFNet), solanum, bahamut, UnrealIRCd and InspIRCd, and, for servers that send no such notice, such as IRCnet's ircd 2.11, the host in the server's welcome.

Current version: **1.1.0**. See [`CHANGELOG.md`](./CHANGELOG.md) for changes and [`TESTING.md`](./TESTING.md) for the test suite.

---

## What it does

Before registering a client, most IRC servers look up the client's hostname and report the result in a notice. ircu, the server software of Undernet, sends one of these:

```text
NOTICE AUTH :*** Found your hostname
NOTICE AUTH :*** Couldn't look up your hostname
NOTICE AUTH :*** Your forward and reverse DNS do not match, ignoring hostname.
NOTICE AUTH :*** Invalid hostname
```

The module reads every line the server sends before registration completes. When a notice says the lookup failed, the module:

1. sends `QUIT :Server did not resolve my hostname; reconnecting` and closes the connection;
2. stops ZNC from processing that line and any line after it, so ZNC never registers on that server. No channels are joined, `perform` and `delayedperform` do not run, and attached clients never see the network as connected;
3. tells attached clients what happened, and records it in `History`.

ZNC then reconnects as it would after any disconnect.

### Servers that send no hostname notice

Some server software does the lookup without saying so. IRCnet's ircd 2.11 is one: before registration it sends only `020 * :Please wait while we process your connection.` Its welcome, however, follows RFC 2812 and ends with the address it gave you:

```text
:irc.example.net 001 nick :Welcome to the Internet Relay Network nick!~user@bnc.example.org
:irc.example.net 001 nick :Welcome to the Internet Relay Network nick!~user@192.0.2.10
```

When the lookup fails, that host is your IP address. So when no notice has given a verdict by the time `001` arrives, and the `001` text ends with your own `nick!user@host`, the module reads the host (`CheckWelcome`, on by default):

- an IPv4 or IPv6 address means the server did not resolve your hostname. The connection is dropped there, and ZNC never processes that `001`;
- a name means it did.

A hostname notice always takes precedence: if the server said `Found your hostname`, the welcome is not checked. Servers whose welcome carries only your nick, such as ircu, ircd-ratbox and solanum, are decided by their notices alone. Recent ircd-hybrid, UnrealIRCd and InspIRCd also put the host in the welcome, but they send their notices first.

On such a server, the drop comes after the server has registered you, because the welcome is the first sign of the failure. You are on the network for a moment, under your IP address, until the `QUIT` arrives. As with every drop, no channel is joined and nothing from your client or your modules is sent.

Turn `CheckWelcome` off on a network whose servers show your IP address even when the lookup works. On IRCnet, an I-line flag can do that (`M` shows the address instead of the name, `N` skips the lookup). Otherwise every connection there is dropped until `MaxRetries` is reached.

### What "before connecting" means here

The server only reports the lookup result after you connect to it, so the TCP connection itself cannot be avoided. The module acts on the first line that reports the failure. Two things can still happen on the server's side, and the module cannot prevent them:

- ircu sends the notice and carries on with registration at once. It may briefly register you before ZNC's `QUIT` arrives. With Undernet's Login on Connect, X may also log you in during that moment. Servers judged by their welcome have always registered you by then (see above). You never join a channel, and nothing from your client or your modules is sent.
- The connection counts against the server's reconnect throttle; see [Retry pacing](#retry-pacing).

### Round-robin server names

With one round-robin entry such as `irc.example.net`, ZNC resolves the name again on every connection attempt and picks one of the returned addresses at random. With a bind host set, it picks among the addresses of the same IP version as the bind host. After a drop, the next attempt goes to a random server in the pool, usually a different one. If it lands on the broken server again, that attempt is dropped as well.

With several entries in the network's server list, ZNC moves to the next entry after each drop, as usual.

### Retry pacing

ZNC spaces connection attempts to the same server name by its global `ServerThrottle` setting, which defaults to 30 seconds. The module adds `RetryDelay`, which defaults to 45 seconds. After a drop, the next attempt on the same server name waits until that many seconds have passed since the drop. Every server name dropped since the last successful registration is held this way, each from its own last drop, so a server list with several names cannot cycle back to one of them early. The holds end when a connection registers. The delay is measured on the system's monotonic clock, so it is never cut short by rounding and is not affected if the wall clock is changed.

`RetryDelay` matters because of ircu's reconnect throttle. ircu counts every connection from your address, including ones that never registered. It refuses the fourth connection that arrives within 40 seconds of the previous one with `Your host is trying to (re)connect too fast -- throttled`, and each refused attempt restarts that 40-second window. With ZNC's 30-second pacing alone, repeated drops on a server with a single address could keep you throttled indefinitely, and those refusals would never count towards `MaxRetries`. The 40-second window and the limit of 4 are ircu's defaults (`IPCHECK_CLONE_PERIOD`, `IPCHECK_CLONE_LIMIT`). A network can configure other values. Other server software has its own limits; ircd 2.11's default clone check, for example, only refuses more than 10 connections from one address within 2 seconds, which ZNC's pacing never reaches.

With the defaults, a held attempt goes like this. The drop happens a few seconds after a connection attempt. About 30 seconds after that attempt, ZNC tries again. The module holds that attempt back with one message, and ZNC prints `Some module aborted the connection attempt`. ZNC's next attempt, about a minute after the drop, goes ahead. The hold applies only to server names that were dropped: with several entries in the server list, the next entry that has not been dropped connects without waiting.

### Retry limit

After `MaxRetries` drops in a row (default 5), the module accepts the next connection whatever the server says, so that a problem with your own DNS cannot keep you offline. The count starts again from zero whenever a connection completes registration, so each reconnect after that gets its own retries.

---

## Installation

Build the module against the ZNC headers with the version script next to the source, then copy it into your modules directory:

```sh
cd src
LDFLAGS="-Wl,--version-script=$PWD/rdnsguard.ver" znc-buildmod rdnsguard.cpp
cp rdnsguard.so ~/.znc/modules/
```

The version script makes the module export nothing but its entry point, `ZNCModuleEntry`. ZNC opens modules with `RTLD_GLOBAL`. Without the script, a module loaded later, such as one loaded at startup after this one, can resolve code from ZNC's headers to this module's copy. glibc then cannot unload this module until ZNC restarts, so `/znc updatemod` reports `Done` but keeps running the old code. A plain `znc-buildmod rdnsguard.cpp` build works in every other respect.

Load it on each network that should use it. From a client attached to that network:

```text
/msg *status LoadMod rdnsguard
```

Or, from any client, with `controlpanel` loaded:

```text
/msg *controlpanel LoadNetModule <user> <network> rdnsguard
```

It is a network module only; `--type=user` and `--type=global` are refused. It takes no arguments; any given are ignored with a note.

The module creates no files of its own. Its settings are stored in ZNC's usual module data, `moddata/rdnsguard/.registry` under the network's directory, like any other module's, so it needs no access beyond what ZNC already has for module data.

### Updating in place

`/znc updatemod rdnsguard` replaces the running code on every network where the module is loaded. Settings and patterns are kept. The retry count, the `RetryDelay` holds and `History` are held in memory, so an update or a reload clears them.

`updatemod` replaces the code only if glibc can unload the old object; see [Installation](#installation). To make sure, compare the inode of the new file with the `rdnsguard.so` mapping in `/proc/<znc pid>/maps`, or check `/msg *rdnsguard Version`. If an older build that exports its symbols keeps running, restart ZNC.

---

## Commands

Send commands to `*rdnsguard`, for example `/msg *rdnsguard Status`.

| Command | Description |
|---|---|
| `Help [filter]` | Shows the version and the commands, or only the commands matching the filter. |
| `Version` | Shows the module version, such as `rdnsguard version 1.1.0`. |
| `Status` | Shows the settings, the retry count, and the current connection: server, address, whether it has registered, and what the server said about your hostname. |
| `Enable` / `Disable` | Turns checking on or off. Settings are kept. The default is enabled. |
| `MaxRetries [count]` | Shows or sets how many drops in a row are allowed before a connection is accepted anyway. 0 to 1000; 0 means no limit. Default 5. |
| `RetryDelay [seconds]` | Shows or sets the minimum time between a drop and the next attempt on the same server name. 0 to 3600; 0 turns the hold off. Default 45. |
| `RequireFound [on\|off]` | Shows or sets whether a server must confirm your hostname before registering. Default off. |
| `CheckWelcome [on\|off]` | Shows or sets whether the host in the server's welcome (`001`) decides when no notice did. Default on. |
| `Patterns` | Lists the built-in patterns and your own. |
| `AddPattern <fail\|ok> <mask>` | Adds a pattern for a server notice that means the lookup failed (`fail`) or succeeded (`ok`). |
| `DelPattern <number>` | Deletes one of your own patterns, by its number in `Patterns`. |
| `History` | Shows the last 20 drops and decisions, with times in your ZNC user's timezone. |

Numbers must be plain decimal digits. A sign, decimal point or out-of-range value is rejected and the setting is left unchanged.

### `RequireFound`

By default, a server that gives no verdict at all is accepted: it sent no recognised hostname notice, and its welcome carries no host (or `CheckWelcome` is off). With `RequireFound on`, such a server is dropped when it sends `001`, before ZNC processes it, so again nothing is joined. A welcome that shows a hostname counts as confirmation. Use this only on networks whose servers always give a verdict, or add an `ok` pattern for the text yours send. Otherwise every connection is dropped until `MaxRetries` is reached.

---

## Patterns

A pattern is a wildcard mask, with `*` and `?`, matched case-insensitively against the text of a notice the server sends before registration. A notice that matches a failure pattern and a success pattern counts as a failure.

Built-in failure patterns, with the server software that sends them (checked against each project's source):

| Pattern | Sent by |
|---|---|
| `*Couldn't look up your hostname*` | ircu (Undernet), ircd-ratbox and ircd-hybrid (EFNet), solanum, bahamut |
| `*Couldn't resolve your hostname*` | UnrealIRCd |
| `*Could not resolve your hostname*` | InspIRCd |
| `*Your forward and reverse DNS do not match*` | ircu, ircd-hybrid, bahamut |
| `*Invalid hostname*` | ircu |
| `*Your hostname is too long*` | ircd-hybrid, solanum |
| `*Your hostname contains illegal characters*` | ircd-hybrid |

Built-in success pattern: `*Found your hostname*`, sent by all of the above.

IRCnet's ircd 2.11 sends none of these; see [Servers that send no hostname notice](#servers-that-send-no-hostname-notice).

ircu's "forward and reverse DNS do not match" means that your address's reverse (PTR) record names a host whose forward (A or AAAA) record does not point back to that address. If every server reports it, the problem is in your own DNS rather than in one server.

Your own patterns cover servers with other wording:

```text
/msg *rdnsguard AddPattern fail *Hostname lookup failed*
/msg *rdnsguard AddPattern ok *Hostname verified*
```

A mask must contain at least 4 characters other than `*` and `?`, be at most 200 characters long, and contain no control characters. You can have up to 50 patterns.

---

## What you see

On a drop, attached clients receive:

```text
<*rdnsguard> Dropped irc.example.net:6667 (192.0.2.10) before registering: the server could not resolve your hostname ("*** Couldn't look up your hostname"). Reconnecting (drop 1 of 5).
<*status> Disconnected from IRC. Reconnecting...
<*rdnsguard> Waiting 17 more second(s) before reconnecting to irc.example.net (RetryDelay).
<*status> Some module aborted the connection attempt
```

A drop decided by the welcome reads:

```text
<*rdnsguard> Dropped irc.example.net:6667 (192.0.2.30, b.example.net) before registering: the server's welcome (001) shows your IP address 198.51.100.7 instead of a hostname. Reconnecting (drop 1 of 5).
```

The parentheses give the address ZNC connected to. When the server put its name on any line before the drop, the name follows the address. ircu's `AUTH` notices carry no name, but its reply to ZNC's capability request usually does. `History` keeps the same details, so you can tell which server in a round-robin pool is failing.

When a later attempt succeeds:

```text
<*rdnsguard> Connected to irc.example.net:6667 (192.0.2.20), which resolved your hostname, after 1 drop.
```

When the retry limit is reached:

```text
<*rdnsguard> Not dropping irc.example.net:6667 (192.0.2.10): the server could not resolve your hostname ("*** Couldn't look up your hostname"), but 5 drops in a row reached MaxRetries; accepting this connection.
```

Server text quoted in these messages, including a host taken from the welcome, has control characters replaced with `?` and is cut off after 200 characters. Messages are sent only to clients attached at the time; `History` keeps the last 20.

---

## Working with other modules

- The module stops lines only on a connection it is dropping. Every other line, and every line after registration, is left alone.
- To other modules, a dropped connection looks like any connection that ended before registering: `OnIRCConnected` is never called for it. `perform`, `delayedperform` and `missingchans` therefore run only on the connection that is kept.
- Global and user modules, and network modules loaded before `rdnsguard`, still see the failure notice in their own `OnRawMessage`. Network modules loaded after it do not.
- Notices that come after registration, from the server or from another user, are never treated as lookup results, so nobody on IRC can make the module drop you.
- Lines such as `Disconnected from IRC. Reconnecting...` and `Some module aborted the connection attempt` come from ZNC itself.

---

## Stored settings

Per network, in the module's NV store:

| Key | Value |
|---|---|
| `enabled` | `1` or `0` |
| `maxretries` | 0 to 1000 |
| `retrydelay` | 0 to 3600 |
| `requirefound` | `1` or `0` |
| `checkwelcome` | `1` or `0`; anything other than `0` means on |
| `pattern.<n>` | `fail <mask>` or `ok <mask>`, numbered from 0 in list order |

An invalid stored value falls back to its default, and an invalid pattern entry is skipped.

---

## Limitations

- The module relies on what the server tells you: its notices, or the host in its welcome. A server that reveals neither is accepted, unless `RequireFound` is on.
- The welcome check looks only for an IP address. It does not compare the host with the name you expect, so a server that resolved your address to some other name is accepted.
- It cannot choose which address ZNC connects to. On a round-robin name, it can only reject an address after connecting to it.
- `RetryDelay` applies to server names that were dropped. It does not know which address the next lookup will return.
- `ServerThrottle` is a global ZNC setting and applies to every network. The module does not change it.
- The retry count, the `RetryDelay` holds and `History` are kept in memory and are lost on reload or restart.

---

## Testing

The suite under [`tests/`](./tests/) runs a real ZNC 1.10.3 against fake IRC servers that send each IRC server family's hostname notices, or, like ircd 2.11, only a welcome with your host. It covers drops and reconnects, a round-robin name with one failing address, the retry limit, `RetryDelay` and ZNC's own throttle, `RequireFound`, custom patterns, every command and its limits, loading and unloading mid-reconnect, `/znc updatemod`, and running alongside the six other modules in this repository and ZNC's core modules. See [`TESTING.md`](./TESTING.md).
