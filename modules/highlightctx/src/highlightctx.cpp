// highlightctx.cpp — detached-only highlight context capture for ZNC
// Build:  znc-buildmod highlightctx.cpp
// Load:   /msg *status LoadMod --type=network highlightctx [before=8 after=8 require_ignore_drop=auto excludes=#chan1,#chan2,BadNick,*!*@evil.example]
// Help:   /msg *highlightctx Help
//
// Design goals:
// - Network module, intended for ZNC 1.9.1+.
// - Detached-only capture: records only when this network has no attached clients.
// - Live hooks only: does not inspect/play normal channel buffers.
// - Independent of normal buffer length: keeps its own in-memory per-channel ring buffer.
// - Strict durability for active highlights: only active/completed highlight events are journaled to disk.
// - RAM-only for ordinary channel chatter.
// - Optional ignore_drop integration with three modes: off, on, auto.
// - Replays into *highlightctx on attach, sorted by channel, then clears delivered events.
// - Replays with native IRCv3 server-time semantics when the client supports the time tag/cap; else falls back to inline timestamp text.
// - Exclusions support channels AND nicks/hostmasks, configurable before/after caps, verbose commands.
//
// Exclusion semantics:
// - Channel exclusions cause the channel to be ignored entirely: no triggers,
//   no context collection, no ring buffering for that channel.
// - Nick exclusions are narrower: messages from the excluded nick or hostmask
//   STILL appear as context for other events (before/after), but CANNOT
//   start a new highlight event. This lets you suppress a noisy user as a
//   trigger source without losing context when they comment around a real
//   trigger from someone else.
// - Nick exclusion masks use RFC 1459 case folding and support `*` / `?`
//   wildcards, matching the syntax used by the ignore_drop module. A mask
//   with neither `!` nor `@` is matched against the sender's nickname only;
//   a mask containing either is matched against the full `nick!ident@host`.
//
// Overlapping highlights (extension semantics, since 0.9.0):
// - A qualifying trigger that arrives while an event on the same channel is
//   still collecting its trailing lines does NOT start a second event.
//   Instead it extends the open event: the line is recorded in that event's
//   `after` list, marked as an additional trigger (shown with >>> on replay),
//   and the event's trailing-line target is pushed out so that a full
//   `after` window (using the cap the event started with) follows the new
//   trigger. Repeated triggers keep extending the same event.
// - This removes the duplicated context that overlapping events produced in
//   0.8.0 and earlier, where every line inside both windows was replayed twice.
// - Only a line that could have started an event can extend one: self lines
//   and lines from nick/mask-excluded senders are context only.
// - A trigger that arrives after the open event has already finalized starts
//   a new event as before (with a normal `before` snapshot).
// - Extensions are journaled as `X` records so they survive a restart.
//
// Journaling opt-out (since 0.10.0):
// - Load argument `journal=off` turns off the durable journal entirely. The
//   journal file is then neither read at load nor written during operation,
//   so captured highlight context (channel names, nicks, message text) never
//   reaches disk.
// - The trade-off is durability: with journaling off, open and pending events
//   live only in memory and are lost on unload, restart, or crash.
// - The setting persists in NV storage like the other settings, so a reload
//   without arguments keeps it. `Reset` deliberately does NOT restore it to
//   on, so resetting settings can never silently resume writing to disk.
// - Turning it off leaves any existing journal file untouched and ignored;
//   `Compact` removes that leftover file on an explicit request.
//
// Notes:
// - The "before" and "after" values are maxima, not guarantees.
// - If you attach before enough trailing lines arrive, the event is replayed as partial.
// - If ZNC or the VPS dies mid-capture, the event is recovered from the durable journal
//   and replayed as partial on the next attach if it wasn't fully completed.
// - In auto mode, ignore_drop enforcement is armed only if ignore_drop is positioned
//   ahead of highlightctx in the network's module list, so its hooks fire before ours.
//   The arming state is re-evaluated at these points:
//     * at module OnLoad (by actual list position; this module is already in
//       the list when OnLoad runs)
//     * at ZNC OnBoot (for modules loaded from znc.conf, re-checks actual hook order
//       after all znc.conf modules have loaded — fixes the common /znc restart case
//       where alphabetical ordering puts highlightctx before ignore_drop)
//     * on demand via the Rearm command
//   Runtime load or unload of ignore_drop does not automatically re-arm or disarm,
//   because ZNC 1.9.x and 1.10.x dispatch OnModuleLoading/OnModuleUnloading only
//   to global-scope modules. Use Rearm after runtime changes if you want the armed
//   state to reflect them for display purposes.
//   Capture correctness is independently protected at runtime by a live
//   position check in ShouldCaptureNow() (since 0.14.0): whenever the strict
//   requirement is effective, capture runs only while ignore_drop's hooks fire
//   before ours, regardless of the cached armed flag. That covers ignore_drop
//   being absent AND ignore_drop being loaded but behind us, which is where
//   ZNC's ReloadMod and UpdateMod leave it, since both re-append the module at
//   the end of the list.
//   Armed semantics are deliberately sticky: once armed, the strict requirement
//   stays effective even if ignore_drop is unloaded or reordered, so capture
//   pauses rather than silently resuming without the protection the user asked
//   for. Since 0.14.0 the armed state is persisted, so this also holds across a
//   restart: ZNC writes modules to znc.conf in list order, so after a reload of
//   ignore_drop any config write records highlightctx first, and the next boot
//   would otherwise come up unarmed. Rearm, SetRequireIgnoreDrop and Reset
//   re-check from scratch and can disarm. Highlights that arrive while paused
//   are counted and reported at the next replay.
// - require_ignore_drop=on never refuses to load (since 0.14.0). Refusing made
//   ZNC abort startup with "Unrecoverable config error" whenever znc.conf
//   listed highlightctx before ignore_drop. The live check above enforces the
//   requirement instead: capture stays paused until ignore_drop is ahead.
// - An ignore_drop instance loaded at user scope (possible with ignore_drop
//   1.1.0 and earlier) dispatches before every network module, so it counts as
//   ahead of us.
//
// Journal I/O (since 0.15.0):
// - Records produced while handling one message, command or attach are
//   collected and written with a single write() and fsync() when that
//   operation ends (JournalBatch). The bytes on disk are the same as when each
//   record was appended on its own; only the number of fsync calls changes.
// - The parent directory is fsynced only when an append created the journal,
//   and after a rename or unlink, i.e. when a directory entry changed.
// - A compaction requested in the middle of an operation (by max_event_age
//   expiry) runs when the operation ends, never while FeedOpenEvents or
//   FinalizeAllOpenAsPartial is part-way through the open-event list. A
//   successful compaction discards the records still waiting to be written,
//   because the rewritten file already represents them.
// - Every open uses O_NOFOLLOW and O_CLOEXEC. The compaction temp file is
//   unlinked and recreated with O_EXCL, and removed again if the rewrite
//   fails, so no partial copy of message text is left behind.
// - Failed journal writes are counted and reported at the next replay and in
//   Status, like dropped events. A journal that exists but cannot be read at
//   load suspends journal writes for the session instead of being overwritten
//   by the first compaction.
// - A journal whose last line is incomplete (a write torn by a crash) is
//   rewritten at load, so the next append does not join that line.

#include <znc/znc.h>
#include <znc/Modules.h>
#include <znc/User.h>
#include <znc/IRCNetwork.h>
#include <znc/Chan.h>
#include <znc/Client.h>
#include <znc/Nick.h>
#include <znc/Message.h>

#include <algorithm>
#include <type_traits>
#include <cctype>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>
#include <ctime>

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

namespace {

static const char* kModVersion = "highlightctx 0.15.0";
static const char* kJournalName = "highlightctx.journal";
static const char* kJournalTmpSuffix = ".tmp";

// Compiled-in defaults. Used by the member initialisers, Reset, and the help
// and Reset texts, so the three can no longer disagree.
static const unsigned int kDefaultBefore = 8;
static const unsigned int kDefaultAfter = 8;
static const unsigned int kDefaultMaxEvents = 100;
static const unsigned int kDefaultMaxEventLines = 100;
static const long long kDefaultMaxEventAgeSecs = 0;
// Floor for the compaction trigger. The effective trigger point is derived
// from what the last compaction actually achieved (see m_compact_at), because
// comparing against a fixed constant rewrites the journal on every appended
// line once live state alone exceeds it.
static const size_t kCompactThresholdLines = 512;

enum class ERequireIgnoreMode {
    Off,
    On,
    Auto,
};

static const char* ignore_mode_to_storage(ERequireIgnoreMode mode) {
    switch (mode) {
        case ERequireIgnoreMode::Off: return "off";
        case ERequireIgnoreMode::On:  return "on";
        case ERequireIgnoreMode::Auto:return "auto";
    }
    return "off";
}

// Decimal conversion for the module's own strings.
//
// This deliberately avoids std::to_string. In some libstdc++ versions (seen
// with GCC 11 on Ubuntu 22.04) std::to_string is implemented through
// std::__detail::__to_chars_10_impl, whose function-local __digits tables are
// emitted as STB_GNU_UNIQUE symbols. glibc refuses to unload any library whose
// own unique symbol gets bound, so dlclose() silently does nothing and
// `/znc updatemod` reloads the already-resident old code while reporting
// success — the module only really updates after a full ZNC restart.
//
// Keeping the conversion in this module's own code (internal linkage, no
// function-local statics, no libstdc++ template internals) produces no unique
// symbols on any compiler, so the module stays unloadable. Output is identical
// to std::to_string for every integer type used here.
template <typename T>
static std::string dec_str(T v) {
    char buf[32];
    if (std::is_signed<T>::value) {
        std::snprintf(buf, sizeof buf, "%lld", static_cast<long long>(v));
    } else {
        std::snprintf(buf, sizeof buf, "%llu", static_cast<unsigned long long>(v));
    }
    return std::string(buf);
}

// The words every setting accepts for "off" and "on". `v` must already be
// lower-cased; callers keep their own trimming, so each command accepts
// exactly what it accepted before these were shared.
static bool is_off_word(const CString& v) {
    return v == "off" || v == "no" || v == "false" || v == "disable" || v == "disabled";
}

static bool is_on_word(const CString& v) {
    return v == "on" || v == "yes" || v == "true" || v == "enable" || v == "enabled";
}

// Boolean settings: the words above plus 0 and 1.
static bool parse_on_off(const CString& s, bool& out) {
    CString v = s.AsLower().Trim_n();
    if (v == "0" || is_off_word(v)) {
        out = false;
        return true;
    }
    if (v == "1" || is_on_word(v)) {
        out = true;
        return true;
    }
    return false;
}

// Duration for max_event_age: <number>[s|m|h|d|w], bare number = seconds,
// and the usual off spellings mean "no expiry". Rejects overflow.
static bool parse_duration_secs(const CString& s, long long& out) {
    CString v = s.AsLower().Trim_n();
    if (v.empty()) return false;
    if (v == "0" || is_off_word(v)) {
        out = 0;
        return true;
    }
    char unit = v[v.length() - 1];
    long long mult = 1;
    CString num = v;
    if (unit < '0' || unit > '9') {
        switch (unit) {
            case 's': mult = 1; break;
            case 'm': mult = 60; break;
            case 'h': mult = 3600; break;
            case 'd': mult = 86400; break;
            case 'w': mult = 604800; break;
            default: return false;
        }
        num = v.substr(0, v.length() - 1);
    }
    if (num.empty()) return false;
    errno = 0;
    char* endp = nullptr;
    unsigned long long n = std::strtoull(num.c_str(), &endp, 10);
    if (errno == ERANGE || !endp || *endp != '\0') return false;
    const unsigned long long kMaxSecs = 100ULL * 365ULL * 86400ULL;  // 100 years
    if (n > kMaxSecs / static_cast<unsigned long long>(mult)) return false;
    out = static_cast<long long>(n) * mult;
    return true;
}

static CString format_duration_secs(long long secs) {
    if (secs <= 0) return "disabled";
    struct { const char* suffix; long long unit; } units[] = {
        {"w", 604800}, {"d", 86400}, {"h", 3600}, {"m", 60}, {"s", 1}};
    for (const auto& u : units) {
        if (secs % u.unit == 0) {
            return CString(dec_str(secs / u.unit)) + u.suffix;
        }
    }
    return CString(dec_str(secs)) + "s";
}

static bool parse_ignore_mode(const CString& s, ERequireIgnoreMode& out) {
    bool on = false;
    if (parse_on_off(s, on)) {
        out = on ? ERequireIgnoreMode::On : ERequireIgnoreMode::Off;
        return true;
    }
    if (s.AsLower().Trim_n() == "auto") {
        out = ERequireIgnoreMode::Auto;
        return true;
    }
    return false;
}

// Unsigned decimal for counts, caps and list indexes. Rejects anything that
// does not fit in an unsigned int. Up to 0.14.0 this used CString::ToUInt,
// which wraps modulo 2^32: "4294967297" became 1, so DelExclude removed
// entry #1, and "4294967304" became 8, so SetBefore set a cap of 8.
static bool parse_uint_cstr(const CString& s, unsigned int& out) {
    CString v = s.Trim_n();
    if (v.empty()) return false;
    unsigned long long n = 0;
    for (const char* p = v.c_str(); *p; ++p) {
        if (*p < '0' || *p > '9') return false;
        n = n * 10 + static_cast<unsigned long long>(*p - '0');
        if (n > static_cast<unsigned long long>(UINT_MAX)) return false;
    }
    out = static_cast<unsigned int>(n);
    return true;
}

// A cap that can also be switched off: one of the off words (0 included via
// the number) or an unsigned int. `v` is used as given apart from
// lower-casing for the word check, so each caller decides on trimming.
static bool parse_cap_or_off(const CString& v, unsigned int& out) {
    if (is_off_word(v.AsLower())) {
        out = 0;
        return true;
    }
    return parse_uint_cstr(v, out);
}

// Journal fields. The module writes plain decimal only, so these accept
// exactly that: a non-empty run of digits (with a leading '-' for the signed
// form) that fits the type. strtoull/strtoll, used up to 0.14.1, also took
// leading whitespace and a sign, and turned "-1" into 2^64-1.
static bool parse_u64_strict(const std::string& s, unsigned long long& out) {
    if (s.empty()) return false;
    unsigned long long n = 0;
    for (char c : s) {
        if (c < '0' || c > '9') return false;
        const unsigned long long d = static_cast<unsigned long long>(c - '0');
        if (n > (ULLONG_MAX - d) / 10) return false;
        n = n * 10 + d;
    }
    out = n;
    return true;
}

static bool parse_i64_strict(const std::string& s, long long& out) {
    const bool neg = !s.empty() && s[0] == '-';
    unsigned long long mag = 0;
    if (!parse_u64_strict(neg ? s.substr(1) : s, mag)) return false;
    const unsigned long long lim = neg ? static_cast<unsigned long long>(LLONG_MAX) + 1ULL
                                       : static_cast<unsigned long long>(LLONG_MAX);
    if (mag > lim) return false;
    if (!neg) {
        out = static_cast<long long>(mag);
    } else if (mag == lim) {
        out = LLONG_MIN;
    } else {
        out = -static_cast<long long>(mag);
    }
    return true;
}

// The bytes of `s` up to its first NUL. Several paths (journal encoding,
// replay sanitising, exclusion folding) have always worked on c_str(), so an
// embedded NUL ends the value there. This names that behaviour instead of
// leaving it implicit in std::string(x.c_str()) copies.
static std::string upto_nul(const CString& s) {
    return std::string(s.c_str());
}

static std::string hex_encode(const std::string& in) {
    static const char* kHex = "0123456789ABCDEF";
    std::string out;
    out.reserve(in.size() * 2);
    for (unsigned char c : in) {
        out.push_back(kHex[(c >> 4) & 0x0F]);
        out.push_back(kHex[c & 0x0F]);
    }
    return out;
}

static bool hex_value(char c, unsigned char& out) {
    if (c >= '0' && c <= '9') { out = static_cast<unsigned char>(c - '0'); return true; }
    if (c >= 'a' && c <= 'f') { out = static_cast<unsigned char>(10 + (c - 'a')); return true; }
    if (c >= 'A' && c <= 'F') { out = static_cast<unsigned char>(10 + (c - 'A')); return true; }
    return false;
}

static bool hex_decode(const std::string& in, std::string& out) {
    out.clear();
    if (in.size() % 2 != 0) return false;
    out.reserve(in.size() / 2);
    for (size_t i = 0; i < in.size(); i += 2) {
        unsigned char hi = 0, lo = 0;
        if (!hex_value(in[i], hi) || !hex_value(in[i + 1], lo)) return false;
        out.push_back(static_cast<char>((hi << 4) | lo));
    }
    return true;
}

static std::vector<std::string> split_char(const std::string& s, char delim) {
    std::vector<std::string> out;
    std::string cur;
    for (char c : s) {
        if (c == delim) {
            out.push_back(cur);
            cur.clear();
        } else {
            cur.push_back(c);
        }
    }
    out.push_back(cur);
    return out;
}

static std::string join_char(const std::vector<std::string>& parts, char delim) {
    std::string out;
    bool first = true;
    for (const auto& p : parts) {
        if (!first) out.push_back(delim);
        first = false;
        out += p;
    }
    return out;
}

// ASCII letters and digits. std::isalnum gives the same answer in the C
// locale ZNC runs in, but would change with the process locale.
static bool is_ascii_alnum(unsigned char c) {
    return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
}

static bool is_nick_char(char c) {
    if (is_ascii_alnum(static_cast<unsigned char>(c))) return true;
    switch (c) {
        case '-': case '_': case '[': case ']': case '\\': case '`':
        case '^': case '{': case '}': case '|':
            return true;
        default:
            return false;
    }
}

// RFC 1459 case folding. Adds [ <-> {, ] <-> }, \ <-> |, ~ <-> ^ to ASCII
// A-Z <-> a-z. Matches the folding used by ignore_drop so that nick masks
// compare consistently between the two modules (e.g. [bot] and {bot} fold
// to the same sequence and cannot be used to defeat a mask). Returns the
// folded form as a new string; input is not modified.
static std::string rfc1459_fold(const std::string& in) {
    std::string out;
    out.reserve(in.size());
    for (unsigned char c : in) {
        if (c >= 'A' && c <= 'Z') {
            out.push_back(static_cast<char>(c - 'A' + 'a'));
        } else if (c == '[') {
            out.push_back('{');
        } else if (c == ']') {
            out.push_back('}');
        } else if (c == '\\') {
            out.push_back('|');
        } else if (c == '~') {
            out.push_back('^');
        } else {
            out.push_back(static_cast<char>(c));
        }
    }
    return out;
}

static std::string rfc1459_fold(const CString& in) {
    return rfc1459_fold(upto_nul(in));
}

// Channel prefix detection. The common IRC channel prefix characters are
// #, &, +, !. Some networks permit additional prefixes via the ISUPPORT
// CHANTYPES token, but # covers the overwhelming majority of real channels
// and &+! catch the rest of RFC 2811. Used to classify an exclusion token
// as a channel name vs a nick mask at Add time.
static bool is_channel_name(const CString& s) {
    if (s.empty()) return false;
    char c = s[0];
    return (c == '#' || c == '&' || c == '+' || c == '!');
}

// Iterative * / ? glob matcher with star-backtracking. Inputs are already
// RFC 1459-folded by the caller. Allocation-free. Accepts * for any
// sequence (including empty) and ? for exactly one character. Any other
// byte is matched literally.
static bool wildmatch_folded(const std::string& pattern, const std::string& text) {
    if (pattern == text) return true;
    size_t p = 0, t = 0, star = std::string::npos, match = 0;
    while (t < text.size()) {
        if (p < pattern.size() && (pattern[p] == '?' || pattern[p] == text[t])) {
            ++p;
            ++t;
        } else if (p < pattern.size() && pattern[p] == '*') {
            star = p++;
            match = t;
        } else if (star != std::string::npos) {
            p = star + 1;
            t = ++match;
        } else {
            return false;
        }
    }
    while (p < pattern.size() && pattern[p] == '*') ++p;
    return p == pattern.size();
}

static bool is_hex_digit(unsigned char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

// Remove IRC formatting so highlight matching sees the text as displayed.
// Handles \x03 colour (\x03[N[N]][,N[N]]) and \x04 hex colour
// (\x04[RRGGBB][,RRGGBB]) as the de-facto IRC formatting spec defines them
// (a background is only parsed after a foreground), and drops
// every other C0 control and DEL (bold, italics, underline, reverse, reset,
// monospace, strikethrough). A comma after a colour code that is not followed
// by a colour is literal text and is kept. Without this, the digits of a
// colour code such as \x0304 touch the nick and read as part of a word.
static std::string strip_irc_formatting(const std::string& in) {
    std::string out;
    out.reserve(in.size());
    const size_t n = in.size();
    size_t i = 0;
    while (i < n) {
        const unsigned char c = static_cast<unsigned char>(in[i]);
        if (c == 0x03 || c == 0x04) {
            const bool hex = (c == 0x04);
            const size_t maxd = hex ? 6 : 2;
            auto digit = [&](size_t k) {
                const unsigned char d = static_cast<unsigned char>(in[k]);
                return hex ? is_hex_digit(d) : (d >= '0' && d <= '9');
            };
            ++i;
            size_t d = 0;
            while (i < n && d < maxd && digit(i)) { ++i; ++d; }
            if (d > 0 && i + 1 < n && in[i] == ',' && digit(i + 1)) {
                ++i;
                d = 0;
                while (i < n && d < maxd && digit(i)) { ++i; ++d; }
            }
            continue;
        }
        if (c < 0x20 || c == 0x7F) { ++i; continue; }
        out.push_back(static_cast<char>(c));
        ++i;
    }
    return out;
}

static bool has_alnum(const std::string& s, size_t from, size_t to) {
    for (size_t i = from; i < to; ++i) {
        if (is_ascii_alnum(static_cast<unsigned char>(s[i]))) return true;
    }
    return false;
}

// Highlight detection. Matches against the text with IRC formatting removed
// (see strip_irc_formatting), and folds both sides with RFC 1459 casemapping
// so a nick containing [ ] \ ~ matches the { } | ^ forms the server may
// present, consistently with the self-check and with nick/mask exclusions.
//
// Boundary rule (0.13.0): for each occurrence of the nick, take the run of
// nick characters touching it on each side.
//   - If either run contains a letter or digit, the nick is embedded in a
//     different word or nick (timothy, xtim, tim_2, tim-tam, tim|away): no
//     match.
//   - If both runs are empty (tim, tim:, tim's, <tim>): match.
//   - Otherwise the runs are symbol-only decoration (tim-, tim_, tim^^,
//     [tim], _tim_): match, unless the whole decorated token is the nick of
//     someone else currently in the channel, in which case the line is
//     addressed to them. `is_other_nick` receives that token, already folded.
// Before 0.13.0 any adjacent nick character rejected the occurrence, so a
// line like "tim- hi" was missed.
template <typename IsOtherNick>
static bool contains_nick_highlight(const CString& text, const CString& nick, IsOtherNick&& is_other_nick) {
    std::string hay = rfc1459_fold(strip_irc_formatting(std::string(text.c_str(), text.size())));
    std::string needle = rfc1459_fold(nick);
    if (needle.empty()) return false;

    size_t pos = 0;
    while ((pos = hay.find(needle, pos)) != std::string::npos) {
        const size_t end = pos + needle.size();
        size_t left = pos;
        while (left > 0 && is_nick_char(hay[left - 1])) --left;
        size_t right = end;
        while (right < hay.size() && is_nick_char(hay[right])) ++right;

        if (left == pos && right == end) return true;
        if (!has_alnum(hay, left, pos) && !has_alnum(hay, end, right) &&
            !is_other_nick(hay.substr(left, right - left))) {
            return true;
        }
        ++pos;
    }
    return false;
}

// True if `folded` (already RFC 1459-folded) equals, under the same folding,
// the nick of anyone in `chan` other than `self`. Used only for decorated
// candidates, so it never runs for an ordinary mention. ZNC keys its nick map
// case-sensitively, hence the folded scan instead of FindNick(). `self_folded`
// is our own nick, already folded by the caller once per message.
static bool is_other_nick_in_chan(const CChan* chan, const std::string& self_folded, const std::string& folded) {
    if (!chan) return false;
    for (const auto& it : chan->GetNicks()) {
        const CString& n = it.first;
        if (n.size() != folded.size()) continue;
        std::string nf = rfc1459_fold(n);
        if (nf == folded && nf != self_folded) return true;
    }
    return false;
}

// Write all of `data`, retrying on EINTR and short writes.
static bool write_all(int fd, const std::string& data) {
    const char* p = data.data();
    size_t left = data.size();
    while (left > 0) {
        ssize_t w = ::write(fd, p, left);
        if (w < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        p += static_cast<size_t>(w);
        left -= static_cast<size_t>(w);
    }
    return true;
}

// close() and unlink() on an error path, keeping the errno that caused it.
static void close_keep_errno(int fd) {
    const int saved = errno;
    ::close(fd);
    errno = saved;
}

static void unlink_keep_errno(const std::string& path) {
    const int saved = errno;
    ::unlink(path.c_str());
    errno = saved;
}

static bool fsync_parent_dir(const std::string& path) {
    size_t slash = path.find_last_of('/');
    if (slash == std::string::npos) return true;
    std::string dir = path.substr(0, slash);
    int dfd = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dfd < 0) return false;
    bool ok = (::fsync(dfd) == 0);
    close_keep_errno(dfd);
    return ok;
}

// Open the journal for appending. Never follows a symlink, is never
// inherited by a child process, and only accepts a regular file; O_NONBLOCK
// keeps a FIFO planted at the path from blocking ZNC and has no effect on a
// regular file. `created` says whether this call created the file, which is
// the only case in which the directory has to be fsynced.
static int open_for_append(const std::string& path, bool& created) {
    created = false;
    const int flags = O_WRONLY | O_APPEND | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK;
    int fd = ::open(path.c_str(), flags);
    if (fd < 0 && errno == ENOENT) {
        fd = ::open(path.c_str(), flags | O_CREAT | O_EXCL, 0600);
        if (fd >= 0) created = true;
    }
    if (fd < 0) return -1;
    struct stat st;
    const bool stat_ok = (::fstat(fd, &st) == 0);
    if (!stat_ok || !S_ISREG(st.st_mode)) {
        const int err = stat_ok ? EINVAL : errno;
        ::close(fd);
        errno = err;
        return -1;
    }
    return fd;
}

// Append `data`, which holds one or more complete lines, and fsync it. An
// append to an existing file changes no directory entry, so the directory is
// fsynced only when this call created the file. Up to 0.14.1 every record
// also fsynced the directory.
static bool durable_append(const std::string& path, const std::string& data) {
    bool created = false;
    int fd = open_for_append(path, created);
    if (fd < 0) return false;
    if (!write_all(fd, data) || ::fsync(fd) != 0) {
        close_keep_errno(fd);
        return false;
    }
    ::close(fd);
    return !created || fsync_parent_dir(path);
}

// Atomically replace `path` with `data` through `path`.tmp. Any existing
// temp file is unlinked first and the new one is created with O_EXCL, so a
// symlink or a stale file at that name is never written through and its
// permissions never carry over to the journal. On any failure the temp file
// is removed, so no partial copy of journal content is left behind.
static bool durable_replace_file(const std::string& path, const std::string& data) {
    const std::string tmp = path + kJournalTmpSuffix;
    if (::unlink(tmp.c_str()) != 0 && errno != ENOENT) return false;
    int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) return false;
    if (!write_all(fd, data) || ::fsync(fd) != 0) {
        close_keep_errno(fd);
        unlink_keep_errno(tmp);
        return false;
    }
    ::close(fd);
    if (::rename(tmp.c_str(), path.c_str()) != 0) {
        unlink_keep_errno(tmp);
        return false;
    }
    return fsync_parent_dir(path);
}

// Size of an existing regular file, or -1 if it does not exist / is not one.
static long long file_size_or_missing(const std::string& path) {
    struct stat st;
    if (::stat(path.c_str(), &st) != 0) return -1;
    if (!S_ISREG(st.st_mode)) return -1;
    return static_cast<long long>(st.st_size);
}

static bool remove_file_and_fsync_dir(const std::string& path) {
    if (::unlink(path.c_str()) != 0 && errno != ENOENT) return false;
    return fsync_parent_dir(path);
}

static CString errno_text(int err) {
    return CString(std::strerror(err));
}

enum class EJournalRead {
    Ok,       // read completely
    Missing,  // no file at the path
    Error,    // exists but could not be read; `error` says why
};

// Read the journal into lines with trailing CR/LF removed. `torn_tail` is
// set when the last line has no newline, i.e. the final write was cut short.
// Up to 0.14.1 any open failure, not only a missing file, counted as "no
// journal", and a read error part-way through went unnoticed.
static EJournalRead read_journal_lines(const std::string& path, std::vector<std::string>& lines,
                                       bool& torn_tail, CString& error) {
    lines.clear();
    torn_tail = false;
    int fd = ::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) {
        if (errno == ENOENT) return EJournalRead::Missing;
        error = errno_text(errno);
        return EJournalRead::Error;
    }
    struct stat st;
    if (::fstat(fd, &st) != 0) {
        error = errno_text(errno);
        ::close(fd);
        return EJournalRead::Error;
    }
    if (!S_ISREG(st.st_mode)) {
        error = "not a regular file";
        ::close(fd);
        return EJournalRead::Error;
    }
    FILE* fp = ::fdopen(fd, "rb");
    if (!fp) {
        error = errno_text(errno);
        ::close(fd);
        return EJournalRead::Error;
    }

    char* buf = nullptr;
    size_t cap = 0;
    ssize_t n = 0;
    while ((n = ::getline(&buf, &cap, fp)) != -1) {
        std::string line(buf, static_cast<size_t>(n));
        torn_tail = line.empty() || line.back() != '\n';
        while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) line.pop_back();
        lines.push_back(line);
    }
    const bool failed = ::ferror(fp) != 0;
    const int err = errno;
    if (buf) ::free(buf);
    ::fclose(fp);
    if (failed) {
        lines.clear();
        error = errno_text(err);
        return EJournalRead::Error;
    }
    return EJournalRead::Ok;
}

static std::string sanitize_irc_text(const CString& in) {
    std::string out = upto_nul(in);
    out.erase(std::remove(out.begin(), out.end(), '\r'), out.end());
    out.erase(std::remove(out.begin(), out.end(), '\n'), out.end());
    return out;
}

// strftime in UTC, or `fallback` if the time cannot be represented.
static std::string format_utc(long long ts_sec, const char* fmt, const char* fallback) {
    std::time_t tt = static_cast<std::time_t>(ts_sec);
    struct tm tmv;
#if defined(_WIN32)
    gmtime_s(&tmv, &tt);
#else
    if (gmtime_r(&tt, &tmv) == nullptr) {
        return fallback;
    }
#endif
    char buf[64];
    if (std::strftime(buf, sizeof(buf), fmt, &tmv) == 0) {
        return fallback;
    }
    return buf;
}

static std::string format_iso8601_utc(long long ts_sec) {
    return format_utc(ts_sec, "%Y-%m-%dT%H:%M:%S.000Z", "1970-01-01T00:00:00.000Z");
}

static std::string format_hms_utc(long long ts_sec) {
    return format_utc(ts_sec, "%H:%M:%S", "00:00:00");
}

}  // namespace

class CHighlightCtx : public CModule {
  public:
    MODCONSTRUCTOR(CHighlightCtx) {
        AddHelpCommand();

        AddCommand("Overview", "",
                   "Show a detailed explanation of how highlightctx captures, stores, replays, clears highlight-context events, and how the off/on/auto ignore_drop modes behave, including native timestamp replay.",
                   [this](const CString&) { CmdOverview(); });
        AddCommand("Version", "",
                   "Show the module version marker that can be used to track later iterations of this plugin.",
                   [this](const CString&) { PutModule(CString("Version: ") + kModVersion); });
        AddCommand("Status", "",
                   "Show current settings, exclusion list size, whether ignore_drop is required/effective/present, whether auto mode is armed, and how many open/pending events currently exist.",
                   [this](const CString&) { CmdStatus(); });
        AddCommand("ReplayNow", "",
                   "Finalize any currently open detached highlight captures as partial if needed, replay all pending events into *highlightctx for this client now, then clear the delivered events.",
                   [this](const CString&) { ReplayAndClear(/*manual=*/true); });
        AddCommand("SetBefore", "<count>",
                   "Set the maximum number of messages to snapshot before a highlight trigger. This is a cap, not a guarantee; fewer lines may exist if the detached-only ring has less history.",
                   [this](const CString& sLine) { CmdSetBefore(sLine); });
        AddCommand("SetAfter", "<count>",
                   "Set the maximum number of messages to collect after a highlight trigger. This is a cap, not a guarantee; if you attach before enough later traffic arrives, the event is replayed as partial. A further highlight inside an open event's after window extends that event by a fresh window of the cap the event started with, instead of starting an overlapping event, subject to max_event_lines.",
                   [this](const CString& sLine) { CmdSetAfter(sLine); });
        AddCommand("SetMaxEvents", "<count|0|off>",
                   CString(CString("Set the maximum number of finalized pending events to keep at once. When the cap is reached the oldest event is dropped to make room, and the drop is reported at the next replay. Default ") +
                           CString(dec_str(kDefaultMaxEvents)) + ". Use 0 or off to disable the cap entirely."),
                   [this](const CString& sLine) { CmdSetMaxEvents(sLine); });
        AddCommand("SetMaxEventLines", "<count|0|off>",
                   "Set the maximum total captured lines per event (before + trigger + after). This limits extension only: an event always collects the before/after window it started with. 0/off disables the limit.",
                   [this](const CString& sLine) { CmdSetMaxEventLines(sLine); });
        AddCommand("SetMaxEventAge", "<duration|off>",
                   "Drop pending events older than this duration without replaying them. Accepts 30d, 12h, 90m, 3600s, 2w, or off. This is a retention control, not a size control.",
                   [this](const CString& sLine) { CmdSetMaxEventAge(sLine); });
        AddCommand("Reset", "",
                   CString(CString("Reset all settings to compiled-in defaults: ") + DefaultsSummary() +
                           ". Does not discard pending or open events, and does not change the journal setting."),
                   [this](const CString&) { CmdReset(); });
        AddCommand("AddExclude", "<#channel|nick|mask>",
                   "Exclude a channel, nickname, or nick!ident@host mask from detached highlight capture. Channel exclusions drop the channel entirely (no triggers, no context). Nick/hostmask exclusions are narrower: messages from the excluded sender still appear as context around other triggers, but cannot start a new event. A token starting with a channel prefix character (#, &, +, !) is treated as a channel; anything else is treated as a nick mask. Masks use RFC 1459 case folding and support the * and ? wildcards. A mask with neither ! nor @ matches the sender's nickname only; a mask containing either matches the full nick!ident@host.",
                   [this](const CString& sLine) { CmdAddExclude(sLine); });
        AddCommand("DelExclude", "<#channel|nick|mask|index>",
                   "Remove a previously added exclusion by channel name, nick mask, or by the numeric index shown in ListExcludes. Channel and nick/mask exclusions can both be removed with this command.",
                   [this](const CString& sLine) { CmdDelExclude(sLine); });
        AddCommand("ListExcludes", "",
                   "List all currently configured exclusions for this network instance of highlightctx. Shows both channel and nick/hostmask exclusions, each tagged with its kind, in a single numbered list usable by DelExclude.",
                   [this](const CString&) { CmdListExcludes(); });
        AddCommand("SetRequireIgnoreDrop", "<off|on|auto>",
                   "Set ignore_drop integration mode. off = never require ignore_drop. on = capture only while ignore_drop is loaded ahead of highlightctx in hook order, and stay paused otherwise. auto = arm the same strict behavior only if ignore_drop is positioned ahead of highlightctx in the network's module list so its hooks fire before ours; see Rearm to re-check after a runtime change.",
                   [this](const CString& sLine) { CmdSetRequireIgnoreDrop(sLine); });
        AddCommand("Rearm", "",
                   "Re-check ignore_drop presence and hook-order position without reloading the module. Reports whether strict ignore-aware capture is now armed. Note: if ignore_drop is present but positioned after highlightctx in the module list, Rearm cannot fix hook order on its own; unload and reload highlightctx to move it to the end of the list, or reorder the LoadModule lines in znc.conf for the next restart.",
                   [this](const CString&) { CmdRearm(); });
        AddCommand("Compact", "",
                   "Rewrite the durable on-disk journal to the minimum representation needed for currently open/pending events. This is usually automatic after replay/clear and when the journal grows large. With journal=off, this instead removes a journal file, and any temporary journal file, left over from an earlier session.",
                   [this](const CString&) { CmdCompact(); });
        AddCommand("ClearPending", "",
                   "Discard all currently pending/open events for this network instance and compact the journal. This is mainly for emergency cleanup/testing.",
                   [this](const CString&) { CmdClearPending(); });
    }

    bool OnLoad(const CString& sArgs, CString& sMessage) override {
        LoadConfig();
        if (!ApplyLoadArgs(sArgs, sMessage)) return false;

        // This module is already in the network's module list when OnLoad
        // runs, so the position check is accurate here, not a heuristic.
        RecheckIgnoreDropHookOrder(/*keep_armed=*/true);

        // require_ignore_drop=on used to refuse to load when ignore_drop was
        // absent. During znc.conf parsing a refused network module is fatal,
        // so ZNC aborted startup whenever highlightctx was listed before
        // ignore_drop. The requirement is now enforced live instead: capture
        // stays paused until ignore_drop is ahead of us (see the load note).

        TrimAllRings();
        EnsureJournalPath();
        CString journal_note;
        {
            // Any compaction requested while loading runs when this ends.
            JournalBatch batch(*this);
            if (m_journal_enabled) {
                LoadJournal();
                if (m_journal_suspended) {
                    journal_note = " | warning: the journal file exists but could not be read (";
                    journal_note += m_journal_suspend_reason;
                    journal_note += "), so journal writes are suspended for this session rather than overwrite it. Fix the file, then reload highlightctx. See Status";
                } else {
                    RemoveStaleTempFile();
                    ReapplyLineCapOnLoad();
                    ExpireOldPending();
                }
            } else {
                // Do not read, write, or delete an existing journal here:
                // leaving it untouched keeps the opt-out non-destructive, and
                // Compact removes it on an explicit request.
                m_journal_line_count = 0;
                m_compact_at = kCompactThresholdLines;
                if (file_size_or_missing(m_journal_path) > 0) {
                    journal_note = " | note: journal=off, but a journal file from an earlier session still exists on disk and is being ignored; run Compact to remove it";
                }
                if (file_size_or_missing(JournalTmpPath()) > 0) {
                    journal_note += " | note: journal=off, but a temporary journal file from an earlier session still exists on disk and is being ignored; run Compact to remove it";
                }
            }
        }

        SetNV("version_marker", kModVersion);
        sMessage = "Loaded ";
        sMessage += kModVersion;
        sMessage += " | before=";
        sMessage += CString(dec_str(m_before_max));
        sMessage += " after=";
        sMessage += CString(dec_str(m_after_max));
        sMessage += " require_ignore_drop=";
        sMessage += IgnoreModeName();
        if (m_require_ignore_mode == ERequireIgnoreMode::Auto) {
            sMessage += " (armed=";
            sMessage += (m_auto_ignore_drop_armed ? "yes" : "no");
            sMessage += ")";
        }
        sMessage += " journal=";
        sMessage += (m_journal_enabled ? "on" : "off");
        sMessage += " max_events=";
        sMessage += (m_max_events == 0 ? "disabled" : CString(dec_str(m_max_events)).c_str());
        sMessage += " max_event_lines=";
        sMessage += (m_max_event_lines == 0 ? "disabled" : CString(dec_str(m_max_event_lines)).c_str());
        sMessage += " max_event_age=";
        sMessage += format_duration_secs(m_max_event_age_secs);
        sMessage += " excludes=";
        sMessage += CString(dec_str(m_excluded.size()));
        sMessage += "ch/";
        sMessage += CString(dec_str(m_excluded_nicks.size()));
        sMessage += "nick";
        if (IsCapturePausedForIgnoreDrop()) {
            sMessage += " | note: capture is paused until ignore_drop is loaded ahead of highlightctx (ignore_drop is currently ";
            sMessage += IgnoreDropPositionName(IgnoreDropPosition());
            sMessage += "); see Status";
        }
        sMessage += journal_note;
        return true;
    }

    void OnClientAttached() override {
        JournalBatch batch(*this);
        ReplayAndClear(/*manual=*/false);
        ClearVolatileState();
    }

    // Same dispatch as CModule::OnModCommand, inside a JournalBatch so that a
    // command's journal writes are flushed once and any compaction it
    // requests runs after it has finished.
    void OnModCommand(const CString& sCommand) override {
        JournalBatch batch(*this);
        HandleCommand(sCommand);
    }

    void OnClientDetached() override {
        ClearVolatileState();
    }

    bool OnBoot() override {
        // Fires after all znc.conf modules have been loaded. At this point we
        // can inspect actual module-list positions to determine whether
        // ignore_drop's hooks will fire before ours. This fixes the common
        // /znc restart case where znc.conf lists highlightctx before
        // ignore_drop: at our OnLoad ignore_drop is not loaded yet, leaving
        // auto mode unarmed. It also picks up an ignore_drop instance loaded
        // at user scope, since ZNC loads user modules after network modules.
        RecheckIgnoreDropHookOrder(/*keep_armed=*/true);
        return true;
    }

    // Note on OnModuleLoading / OnModuleUnloading: these hooks exist on
    // CModule's virtual interface, but ZNC 1.9.x and 1.10.x dispatch them only
    // via GLOBALMODULECALL, so they fire on global-scope modules only. A
    // network module that overrides them never receives the callback. Runtime
    // load, unload, reload or update of ignore_drop therefore does NOT update
    // our armed flag automatically. Two mechanisms cover this:
    //   1) ShouldCaptureNow() checks ignore_drop's position live on every
    //      incoming message, so whenever the strict requirement is effective,
    //      capture pauses unless ignore_drop's hooks fire before ours —
    //      whether it is absent or was moved behind us by ReloadMod/UpdateMod.
    //   2) The Rearm command re-evaluates the flag on demand after any
    //      runtime change that the operator has performed.
    // Armed semantics are deliberately sticky: once armed, the strict
    // ignore_drop requirement stays effective even if ignore_drop is
    // unloaded or reordered, so capture pauses rather than silently
    // resuming without the protection the user asked for.

    EModRet OnChanTextMessage(CTextMessage& Message) override {
        HandleIncoming(Message, 'T');
        return CONTINUE;
    }

    EModRet OnChanNoticeMessage(CNoticeMessage& Message) override {
        HandleIncoming(Message, 'N');
        return CONTINUE;
    }

    EModRet OnChanActionMessage(CActionMessage& Message) override {
        HandleIncoming(Message, 'A');
        return CONTINUE;
    }

  private:
    struct CaptureLine {
        long long ts_sec{0};
        char kind{'T'};
        CString nick;
        CString text;
        // Set only on a copy stored in an event's `after` list, when that
        // line was a qualifying highlight that extended the event. Never set
        // on ring-buffer lines or on the primary trigger. Not part of the
        // serialized line format; journaled separately as an `X` record.
        bool extends_event{false};
    };

    struct Event {
        unsigned long long id{0};
        CString channel;
        std::string channel_lc;   // RFC 1459 case-folded channel key
        long long started_ts{0};
        unsigned int after_cap{0};
        // Number of trailing lines this event must collect before it is
        // complete. Starts at after_cap and grows each time a later trigger
        // extends the event: target = (index of that trigger in `after`) + 1
        // + after_cap. Derived state; rebuilt from B/A/X records on load.
        size_t after_target{0};
        std::vector<CaptureLine> before;
        CaptureLine trigger;
        std::vector<CaptureLine> after;
        bool finalized{false};
        bool partial{false};
        // Set when max_event_lines prevented at least one extension of this
        // event. Journaled as a C record so it survives a restart.
        bool capped{false};
    };

    struct NickExclude {
        std::string mask_folded;  // RFC 1459-folded mask, preserved wildcards
        bool nick_only{true};     // true = match nick only; false = match full nick!ident@host
    };

    unsigned int m_before_max{kDefaultBefore};
    unsigned int m_after_max{kDefaultAfter};
    // Default since 0.11.0: keep the 100 most recent pending events rather
    // than an unbounded queue. See README for how this value was chosen.
    unsigned int m_max_events{kDefaultMaxEvents};
    // 0 = disabled. Maximum total captured lines per event (before + trigger
    // + after). Limits extension only; an event always gets its configured
    // window. Evaluated against the current value, not captured per event.
    unsigned int m_max_event_lines{kDefaultMaxEventLines};
    // 0 = disabled. Pending events older than this are dropped unreplayed.
    long long m_max_event_age_secs{kDefaultMaxEventAgeSecs};
    // Events dropped since the last replay, reported to the user at replay
    // time and in Status so that shedding is never silent.
    unsigned long long m_dropped_by_cap{0};
    unsigned long long m_dropped_by_age{0};
    // Highlights that arrived while capture was paused for ignore_drop (see
    // IsCapturePausedForIgnoreDrop), reported and cleared at the next replay.
    unsigned long long m_missed_while_paused{0};
    ERequireIgnoreMode m_require_ignore_mode{ERequireIgnoreMode::Auto};
    // Whether ignore_drop's hooks ran before ours at the last re-check (OnLoad,
    // OnBoot, Rearm, SetRequireIgnoreDrop, Reset). Named
    // m_ignore_drop_present_on_module_load up to 0.14.1.
    bool m_ignore_drop_ahead_at_last_check{false};
    bool m_auto_ignore_drop_armed{false};

    std::set<std::string> m_excluded;                 // channel exclusions, RFC 1459 case-folded
    std::vector<NickExclude> m_excluded_nicks;        // nick/hostmask exclusions
    std::map<std::string, std::deque<CaptureLine>> m_ring_by_chan;
    std::map<std::string, std::vector<Event>> m_open_by_chan;
    std::deque<Event> m_pending;

    unsigned long long m_next_id{1};
    std::string m_journal_path;
    size_t m_journal_line_count{0};
    // Line count at which the next compaction is attempted. Recomputed after
    // every successful compaction as max(kCompactThresholdLines, 2 x lines
    // actually written), so the journal must at least double before it is
    // rewritten again. That bounds total rewrite work to O(appends) instead
    // of O(live_lines) per appended line, at the cost of letting the file sit
    // at up to twice the size of live state between compactions.
    size_t m_compact_at{kCompactThresholdLines};
    // When false, the module keeps all state in memory only: the journal is
    // neither read at load nor written during operation, so highlight context
    // never touches disk and does not survive an unload or restart.
    bool m_journal_enabled{true};
    // Set at load when the journal exists but cannot be read. The session
    // then starts with no recovered events and writes nothing to the journal,
    // so the unreadable file is never overwritten by a compaction. Cleared
    // only by reloading the module.
    bool m_journal_suspended{false};
    CString m_journal_suspend_reason;
    // Journal writes (appends and compactions) that failed since the last
    // replay, and the error of the most recent one. Reported at the next
    // replay and in Status, like dropped events. Persisted in NV.
    unsigned long long m_journal_write_failures{0};
    CString m_journal_last_error;

    // Journal records waiting to be written by the current operation (see
    // JournalBatch), and how many lines they hold.
    std::string m_journal_buf;
    size_t m_journal_buf_lines{0};
    int m_journal_batch_depth{0};
    // A compaction was asked for during the current operation; it runs when
    // the outermost JournalBatch ends.
    bool m_compact_requested{false};
    // The journal's last line was found incomplete at load and could not be
    // rewritten, so the next successful append starts with a newline.
    bool m_journal_needs_newline{false};

    // Groups the journal writes of one operation (an incoming message, a
    // command, an attach, a load) into one write() and one fsync(), and runs
    // a compaction requested during the operation only once the operation
    // has finished with the open-event list. Nestable; only the outermost
    // instance flushes.
    class JournalBatch {
      public:
        explicit JournalBatch(CHighlightCtx& mod) : m_mod(mod) { ++m_mod.m_journal_batch_depth; }
        ~JournalBatch() {
            if (--m_mod.m_journal_batch_depth == 0) m_mod.EndJournalBatch();
        }
        JournalBatch(const JournalBatch&) = delete;
        JournalBatch& operator=(const JournalBatch&) = delete;

      private:
        CHighlightCtx& m_mod;
    };

    // The four numeric caps share parsing, storage and load-argument
    // handling. Looked up by name rather than kept in a table: a static
    // local or inline static data member here would be emitted as an
    // STB_GNU_UNIQUE symbol and stop UpdateMod from working (see dec_str).
    struct CapSetting {
        const char* load_key;
        const char* nv_key;
        unsigned int CHighlightCtx::*member;
        bool off_allowed;        // also accepts the off words
        const char* load_error;  // reply to an invalid load argument
    };

    static bool LookupCap(const CString& load_key, CapSetting& out) {
        if (load_key == "before") {
            out = {"before", "before_max", &CHighlightCtx::m_before_max, false, "Invalid value for before."};
        } else if (load_key == "after") {
            out = {"after", "after_max", &CHighlightCtx::m_after_max, false, "Invalid value for after."};
        } else if (load_key == "max_events") {
            out = {"max_events", "max_events", &CHighlightCtx::m_max_events, true,
                   "Invalid value for max_events; use a number or off/0 to disable."};
        } else if (load_key == "max_event_lines") {
            out = {"max_event_lines", "max_event_lines", &CHighlightCtx::m_max_event_lines, true,
                   "Invalid value for max_event_lines; use a number or off/0 to disable."};
        } else {
            return false;
        }
        return true;
    }

    static bool ParseCap(const CapSetting& cap, const CString& v, unsigned int& out) {
        return cap.off_allowed ? parse_cap_or_off(v, out) : parse_uint_cstr(v, out);
    }

    void StoreCap(const CapSetting& cap, unsigned int value) {
        this->*cap.member = value;
        SetNV(cap.nv_key, CString(dec_str(value)));
    }

    // The defaults as Reset reports them, also used in its help text.
    static CString DefaultsSummary() {
        CString s = "before=";
        s += CString(dec_str(kDefaultBefore));
        s += ", after=";
        s += CString(dec_str(kDefaultAfter));
        s += ", max_events=";
        s += CString(dec_str(kDefaultMaxEvents));
        s += ", max_event_lines=";
        s += CString(dec_str(kDefaultMaxEventLines));
        s += ", max_event_age=";
        s += format_duration_secs(kDefaultMaxEventAgeSecs);
        s += ", require_ignore_drop=auto, all exclusions (channel and nick/mask) cleared";
        return s;
    }

    void LoadConfig() {
        // Values the module wrote itself are always in range. Anything else
        // keeps the compiled-in default instead of wrapping (up to 0.14.1
        // these were read with CString::ToUInt).
        const char* const cap_keys[] = {"before", "after", "max_events", "max_event_lines"};
        for (const char* key : cap_keys) {
            CapSetting cap;
            LookupCap(key, cap);
            unsigned int n = 0;
            if (HasNV(cap.nv_key) && parse_uint_cstr(GetNV(cap.nv_key), n)) {
                this->*cap.member = n;
            }
        }
        if (HasNV("max_event_age_secs")) {
            long long parsed = 0;
            if (parse_duration_secs(GetNV("max_event_age_secs"), parsed)) {
                m_max_event_age_secs = parsed;
            }
        }
        if (HasNV("dropped_by_cap")) m_dropped_by_cap = GetNV("dropped_by_cap").ToULongLong();
        if (HasNV("dropped_by_age")) m_dropped_by_age = GetNV("dropped_by_age").ToULongLong();
        if (HasNV("missed_while_paused")) m_missed_while_paused = GetNV("missed_while_paused").ToULongLong();
        if (HasNV("journal_write_failures")) m_journal_write_failures = GetNV("journal_write_failures").ToULongLong();
        m_journal_last_error = GetNV("journal_last_error");
        if (HasNV("journal_enabled")) {
            bool parsed = true;
            if (parse_on_off(GetNV("journal_enabled"), parsed)) {
                m_journal_enabled = parsed;
            }
        }
        if (HasNV("require_ignore_drop_mode")) {
            ERequireIgnoreMode parsed = ERequireIgnoreMode::Auto;
            if (parse_ignore_mode(GetNV("require_ignore_drop_mode"), parsed)) {
                m_require_ignore_mode = parsed;
            }
        } else if (HasNV("require_ignore_drop")) {
            ERequireIgnoreMode legacy = (GetNV("require_ignore_drop") == "1") ? ERequireIgnoreMode::On : ERequireIgnoreMode::Off;
            m_require_ignore_mode = legacy;
            SetNV("require_ignore_drop_mode", ignore_mode_to_storage(m_require_ignore_mode));
        }
        // Sticky auto-mode arming from the previous instance (see
        // RecomputeIgnoreDropRuntimeState). Absent before 0.14.0.
        m_auto_ignore_drop_armed = (GetNV("auto_ignore_drop_armed") == "1");

        m_excluded.clear();
        VCString lines;
        GetNV("excluded_channels").Split("\n", lines, false);
        for (const auto& c : lines) {
            CString chan = c.Trim_n();
            if (!chan.empty()) m_excluded.insert(rfc1459_fold(chan));
        }

        m_excluded_nicks.clear();
        VCString nlines;
        GetNV("excluded_nicks").Split("\n", nlines, false);
        for (const auto& raw : nlines) {
            CString t = raw.Trim_n();
            if (t.empty()) continue;
            NickExclude ne;
            if (!MakeNickExclude(t, ne)) continue;
            m_excluded_nicks.push_back(std::move(ne));
        }
    }

    void SaveIgnoreMode() {
        SetNV("require_ignore_drop_mode", ignore_mode_to_storage(m_require_ignore_mode));
        SetNV("require_ignore_drop", (m_require_ignore_mode == ERequireIgnoreMode::On) ? "1" : "0");
    }

    bool ApplyLoadArgs(const CString& sArgs, CString& sError) {
        VCString parts;
        sArgs.Split(" ", parts, false);
        for (const auto& raw : parts) {
            CString part = raw.Trim_n();
            if (part.empty()) continue;
            CString key = part.Token(0, false, "=").AsLower();
            CString val = part.Token(1, true, "=");
            if (key.empty() || val.empty()) {
                sError = "Invalid load arg syntax. Use key=value pairs like before=8 after=8 max_events=100 max_event_lines=100 max_event_age=off journal=on require_ignore_drop=auto excludes=#chan1,#chan2";
                return false;
            }

            CapSetting cap;
            if (LookupCap(key, cap)) {
                unsigned int n = 0;
                if (!ParseCap(cap, val, n)) {
                    sError = cap.load_error;
                    return false;
                }
                StoreCap(cap, n);
            } else if (key == "max_event_age") {
                long long secs = 0;
                if (!parse_duration_secs(val, secs)) {
                    sError = "Invalid value for max_event_age; use a duration like 30d, 12h, 90m, or off.";
                    return false;
                }
                m_max_event_age_secs = secs;
                SetNV("max_event_age_secs", CString(dec_str(m_max_event_age_secs)));
            } else if (key == "journal") {
                bool enabled = true;
                if (!parse_on_off(val, enabled)) {
                    sError = "Invalid value for journal; use on or off.";
                    return false;
                }
                m_journal_enabled = enabled;
                SetNV("journal_enabled", m_journal_enabled ? "1" : "0");
            } else if (key == "require_ignore_drop") {
                ERequireIgnoreMode mode = ERequireIgnoreMode::Auto;
                if (!parse_ignore_mode(val, mode)) {
                    sError = "Invalid value for require_ignore_drop; use off, on, or auto.";
                    return false;
                }
                m_require_ignore_mode = mode;
                SaveIgnoreMode();
            } else if (key == "excludes") {
                m_excluded.clear();
                m_excluded_nicks.clear();
                VCString items;
                val.Split(",", items, false);
                for (const auto& c : items) {
                    CString item = c.Trim_n();
                    if (item.empty()) continue;
                    if (is_channel_name(item)) {
                        m_excluded.insert(rfc1459_fold(item));
                    } else {
                        NickExclude ne;
                        if (MakeNickExclude(item, ne)) {
                            m_excluded_nicks.push_back(std::move(ne));
                        }
                        // Silently skip malformed mask tokens on load-args path;
                        // the interactive AddExclude gives richer errors.
                    }
                }
                SaveExcludes();
                SaveExcludedNicks();
            } else {
                sError = "Unknown load arg key: ";
                sError += key;
                return false;
            }
        }
        return true;
    }

    void SaveExcludes() {
        CString out;
        bool first = true;
        for (const auto& c : m_excluded) {
            if (!first) out += "\n";
            first = false;
            out += c.c_str();
        }
        SetNV("excluded_channels", out);
    }

    void SaveExcludedNicks() {
        CString out;
        bool first = true;
        for (const auto& ne : m_excluded_nicks) {
            if (!first) out += "\n";
            first = false;
            out += ne.mask_folded.c_str();
        }
        SetNV("excluded_nicks", out);
    }

    // Build a NickExclude from a user-supplied token. Applies the same
    // validation rules as ignore_drop so behavior is predictable across the
    // two modules: reject empty, reject embedded CR/LF/NUL (would corrupt
    // the newline-delimited NV storage), and otherwise classify as nick-only
    // vs full-mask based on presence of ! or @.
    // Returns true on success and populates `out`; returns false otherwise.
    // The optional `err` param receives a human-readable reason on failure.
    static bool MakeNickExclude(const CString& in, NickExclude& out,
                                CString* err = nullptr) {
        CString t = in.Trim_n();
        if (t.empty()) {
            if (err) *err = "empty mask";
            return false;
        }
        // Scan the whole value. Up to 0.14.1 this scanned a c_str() copy,
        // which ends at the first NUL, so the NUL check never fired and a
        // mask was silently cut short at the NUL instead of being rejected.
        for (char c : t) {
            if (c == '\r' || c == '\n' || c == '\0') {
                if (err) *err = "mask contains control character (CR/LF/NUL)";
                return false;
            }
        }
        const std::string& raw = t;
        const bool has_bang = raw.find('!') != std::string::npos;
        const bool has_at   = raw.find('@') != std::string::npos;
        out.nick_only = !(has_bang || has_at);
        out.mask_folded = rfc1459_fold(raw);
        return true;
    }

    // Does any configured nick exclusion match this sender?
    // `nick_sample` is the sender's nickname; `full_sample` is nick!ident@host.
    // Both are expected to be RFC 1459-folded by the caller.
    bool IsNickExcluded_folded(const std::string& nick_sample,
                               const std::string& full_sample) const {
        for (const auto& ne : m_excluded_nicks) {
            const std::string& sample = ne.nick_only ? nick_sample : full_sample;
            if (wildmatch_folded(ne.mask_folded, sample)) return true;
        }
        return false;
    }

    // Convenience wrapper for the hot path: builds folded samples once from
    // a CaptureLine's nick and the ZNC Message's full prefix (when available).
    template <typename TMsg>
    bool IsSenderExcluded(const TMsg& Message, const CString& nick_raw) const {
        if (m_excluded_nicks.empty()) return false;
        std::string nick_folded = rfc1459_fold(nick_raw);
        // Prefer the message's full nick!ident@host form; fall back to nick-only.
        std::string full;
        const CNick& n = Message.GetNick();
        CString h = n.GetHost();
        CString i = n.GetIdent();
        if (!i.empty() || !h.empty()) {
            full.reserve(nick_raw.size() + i.size() + h.size() + 2);
            full += upto_nul(nick_raw);
            full += '!';
            full += upto_nul(i);
            full += '@';
            full += upto_nul(h);
        } else {
            full = upto_nul(nick_raw);
        }
        std::string full_folded = rfc1459_fold(full);
        return IsNickExcluded_folded(nick_folded, full_folded);
    }

    // Where ignore_drop sits relative to this module in ZNC's dispatch order
    // for this network's incoming channel messages.
    enum class EIgnoreDropPos {
        Absent,        // no ignore_drop instance that sees this network's traffic
        Behind,        // network-scope instance positioned at or after us
        AheadNetwork,  // network-scope instance positioned before us
        AheadUser,     // user-scope instance (ignore_drop 1.1.0 and earlier)
    };

    // Computed live from ZNC's module lists on every call; nothing is cached.
    //
    // ZNC dispatches a network's channel messages to global modules, then to
    // the user's modules, then to the network's modules, each list in order,
    // and stops at the first HALT. So a user-scope ignore_drop always runs
    // before us, and a network-scope one runs before us only if it precedes
    // us in the network list. ZNC appends a module to the end of its list on
    // every load, including ReloadMod and UpdateMod, which is how a correctly
    // ordered pair ends up reversed at runtime. ignore_drop has never
    // supported global scope, so the global list is not consulted.
    EIgnoreDropPos IgnoreDropPosition() const {
        CIRCNetwork* pNetwork = GetNetwork();
        if (!pNetwork) return EIgnoreDropPos::Absent;
        CUser* pUser = pNetwork->GetUser();
        if (pUser && pUser->GetModules().FindModule("ignore_drop") != nullptr) {
            return EIgnoreDropPos::AheadUser;
        }
        int my_pos = -1;
        int their_pos = -1;
        int i = 0;
        for (CModule* pMod : pNetwork->GetModules()) {
            if (pMod) {
                if (pMod == this) {
                    my_pos = i;
                } else if (their_pos < 0 && pMod->GetModName().Equals("ignore_drop")) {
                    their_pos = i;
                }
            }
            ++i;
        }
        if (their_pos < 0) return EIgnoreDropPos::Absent;
        // If we are not in the list yet, we will be appended after it.
        if (my_pos < 0 || their_pos < my_pos) return EIgnoreDropPos::AheadNetwork;
        return EIgnoreDropPos::Behind;
    }

    static const char* IgnoreDropPositionName(EIgnoreDropPos pos) {
        switch (pos) {
            case EIgnoreDropPos::Absent:       return "not loaded";
            case EIgnoreDropPos::Behind:       return "loaded after highlightctx in the network module list";
            case EIgnoreDropPos::AheadNetwork: return "loaded ahead of highlightctx in the network module list";
            case EIgnoreDropPos::AheadUser:    return "loaded at user scope, which runs before network modules";
        }
        return "unknown";
    }

    bool HasIgnoreDropLoaded() const {
        return IgnoreDropPosition() != EIgnoreDropPos::Absent;
    }

    // True iff ignore_drop's hooks run before ours for this network, so a
    // message it drops never reaches us.
    bool IsIgnoreDropAheadOfUs() const {
        const EIgnoreDropPos pos = IgnoreDropPosition();
        return pos == EIgnoreDropPos::AheadNetwork || pos == EIgnoreDropPos::AheadUser;
    }

    // Unified hook-order re-check used by OnLoad, OnBoot and Rearm. Updates
    // m_ignore_drop_ahead_at_last_check and recomputes the auto-armed
    // runtime state.
    void RecheckIgnoreDropHookOrder(bool keep_armed) {
        m_ignore_drop_ahead_at_last_check = IsIgnoreDropAheadOfUs();
        RecomputeIgnoreDropRuntimeState(keep_armed);
    }

    // In auto mode, arms when ignore_drop is ahead of us. With keep_armed, an
    // existing armed state is also kept when it is not: OnLoad and OnBoot pass
    // true, Rearm, SetRequireIgnoreDrop and Reset pass false so they can
    // disarm. The armed state is persisted (since 0.14.0) and read back by
    // LoadConfig before OnLoad's re-check, so stickiness survives a restart or
    // a reload of this module. Without that, ReloadMod or UpdateMod of
    // ignore_drop followed by any config write (ZNC saves modules in list
    // order) would put highlightctx first in znc.conf, and the next restart
    // would silently come up unarmed and unprotected.
    void RecomputeIgnoreDropRuntimeState(bool keep_armed = false) {
        if (m_require_ignore_mode == ERequireIgnoreMode::Auto) {
            m_auto_ignore_drop_armed = m_ignore_drop_ahead_at_last_check ||
                                       (keep_armed && m_auto_ignore_drop_armed);
        } else {
            m_auto_ignore_drop_armed = false;
        }
        const CString stored = m_auto_ignore_drop_armed ? "1" : "0";
        if (GetNV("auto_ignore_drop_armed") != stored) SetNV("auto_ignore_drop_armed", stored);
    }

    bool IsIgnoreDropRequirementEffective() const {
        switch (m_require_ignore_mode) {
            case ERequireIgnoreMode::Off:
                return false;
            case ERequireIgnoreMode::On:
                return true;
            case ERequireIgnoreMode::Auto:
                return m_auto_ignore_drop_armed;
        }
        return false;
    }

    CString IgnoreModeName() const {
        return CString(ignore_mode_to_storage(m_require_ignore_mode));
    }

    // The strict requirement is in force but ignore_drop is not filtering
    // ahead of us, whether because it is absent or because it sits behind us.
    // Checked live: the armed flag only says whether the requirement applies,
    // never whether it is currently met.
    bool IsCapturePausedForIgnoreDrop() const {
        return IsIgnoreDropRequirementEffective() && !IsIgnoreDropAheadOfUs();
    }

    bool ShouldCaptureNow() const {
        if (!GetNetwork()) return false;
        if (GetNetwork()->IsUserAttached()) return false;
        if (IsCapturePausedForIgnoreDrop()) return false;
        return true;
    }

    bool IsExcluded(const CString& channel) const {
        return (m_excluded.find(rfc1459_fold(channel)) != m_excluded.end());
    }

    void EnsureJournalPath() {
        m_journal_path = upto_nul(GetSavePath());
        if (!m_journal_path.empty() && m_journal_path.back() != '/') m_journal_path.push_back('/');
        m_journal_path += kJournalName;
    }

    std::string JournalTmpPath() const {
        return m_journal_path + kJournalTmpSuffix;
    }

    // Journaling is on and was not suspended at load.
    bool JournalWritable() const {
        return m_journal_enabled && !m_journal_suspended;
    }

    static std::string SerializeLine(const CaptureLine& line) {
        const std::string nick_hex = hex_encode(upto_nul(line.nick));
        const std::string text_hex = hex_encode(upto_nul(line.text));
        std::string raw = dec_str(line.ts_sec) + ";" + std::string(1, line.kind) + ";" + nick_hex + ";" + text_hex;
        return hex_encode(raw);
    }

    static bool DeserializeLine(const std::string& rec_hex, CaptureLine& out) {
        std::string raw;
        if (!hex_decode(rec_hex, raw)) return false;
        std::vector<std::string> parts = split_char(raw, ';');
        if (parts.size() != 4) return false;

        long long ts = 0;
        if (!parse_i64_strict(parts[0], ts)) return false;
        if (parts[1].size() != 1) return false;

        std::string nick, text;
        if (!hex_decode(parts[2], nick) || !hex_decode(parts[3], text)) return false;

        out.ts_sec = ts;
        out.kind = parts[1][0];
        out.nick = nick.c_str();
        out.text = text.c_str();
        return true;
    }

    static std::string SerializeBegin(const Event& ev) {
        std::vector<std::string> before_hex;
        before_hex.reserve(ev.before.size());
        for (const auto& line : ev.before) before_hex.push_back(SerializeLine(line));

        return std::string("B\t") + dec_str(ev.id) + "\t" +
               hex_encode(upto_nul(ev.channel)) + "\t" +
               dec_str(ev.started_ts) + "\t" +
               dec_str(ev.after_cap) + "\t" +
               join_char(before_hex, ',') + "\t" +
               SerializeLine(ev.trigger);
    }

    static std::string SerializeAfter(unsigned long long id, const CaptureLine& line) {
        return std::string("A\t") + dec_str(id) + "\t" + SerializeLine(line);
    }

    // X record: the after-line at zero-based `after_index` of event `id` is a
    // trigger that extended the event. The new target is not stored; it is
    // derived as after_index + 1 + after_cap from the event's B record.
    static std::string SerializeExtend(unsigned long long id, size_t after_index) {
        return std::string("X\t") + dec_str(id) + "\t" + dec_str(after_index);
    }

    // Apply an extension at `after_index` to `ev`. Shared by the live feed
    // path and journal recovery so both compute the target identically.
    // Mark the after-line at after_index as an additional trigger and grow the
    // event's target, unless max_event_lines would be exceeded. Returns true
    // if the target grew. Used by the live feed path AND by journal recovery,
    // so a recovered event has exactly the target it had before the restart.
    bool TryExtend(Event& ev, size_t after_index) {
        ev.after[after_index].extends_event = true;
        const size_t proposed_target = after_index + 1 + static_cast<size_t>(ev.after_cap);
        if (proposed_target <= ev.after_target) return false;
        const size_t proposed_total = ev.before.size() + 1 + proposed_target;
        if (m_max_event_lines > 0 && proposed_total > static_cast<size_t>(m_max_event_lines)) {
            ev.capped = true;
            return false;
        }
        ev.after_target = proposed_target;
        return true;
    }

    static size_t CountExtensions(const Event& ev) {
        size_t n = 0;
        for (const auto& line : ev.after) {
            if (line.extends_event) ++n;
        }
        return n;
    }

    // C record: max_event_lines suppressed at least one extension of this
    // event. Carries no payload beyond the id; older builds ignore unknown
    // record types, so this is safe to downgrade past.
    static std::string SerializeCapped(unsigned long long id) {
        return std::string("C\t") + dec_str(id);
    }

    static std::string SerializeFinalize(unsigned long long id, bool partial) {
        return std::string("F\t") + dec_str(id) + "\t" + (partial ? "1" : "0");
    }

    static std::string SerializeDelivered(unsigned long long id) {
        return std::string("D\t") + dec_str(id);
    }

    // Queue one record. Inside a JournalBatch it is written when the batch
    // ends; outside one it is written immediately. The line count includes
    // queued records, as it included each record appended on its own before,
    // so compaction triggers at the same points.
    bool AppendJournal(const std::string& line) {
        if (!JournalWritable()) return true;
        if (m_journal_path.empty()) EnsureJournalPath();
        m_journal_buf += line;
        m_journal_buf.push_back('\n');
        ++m_journal_buf_lines;
        ++m_journal_line_count;
        if (m_journal_batch_depth == 0) return FlushJournal();
        return true;
    }

    // Write the queued records with one write() and one fsync().
    bool FlushJournal() {
        if (m_journal_buf.empty()) return true;
        std::string data;
        if (m_journal_needs_newline) data.push_back('\n');
        data += m_journal_buf;
        const bool ok = durable_append(m_journal_path, data);
        const int err = errno;
        if (ok) {
            m_journal_needs_newline = false;
        } else {
            m_journal_line_count -= m_journal_buf_lines;
            // The failed write may have left part of a line behind.
            m_journal_needs_newline = true;
            NoteJournalFailure(err);
        }
        m_journal_buf.clear();
        m_journal_buf_lines = 0;
        return ok;
    }

    // Called when the outermost JournalBatch ends.
    void EndJournalBatch() {
        if (m_compact_requested) CompactJournalInternal();
        FlushJournal();
    }

    // Ask for a compaction when the current operation ends. Used where the
    // open-event list may be part-way through an update (ExpireOldPending is
    // reached from FinalizeEvent). Outside a batch it runs immediately.
    void RequestCompaction() {
        m_compact_requested = true;
        if (m_journal_batch_depth == 0) EndJournalBatch();
    }

    void NoteJournalFailure(int err) {
        ++m_journal_write_failures;
        m_journal_last_error = errno_text(err);
        SetNV("journal_write_failures", CString(dec_str(m_journal_write_failures)));
        SetNV("journal_last_error", m_journal_last_error);
    }

    // Remove a compaction temp file left by a crash during a rewrite (or by
    // a pre-0.15.0 build after a failed one). Never valid: a successful
    // rewrite renames it over the journal.
    void RemoveStaleTempFile() {
        const std::string tmp = JournalTmpPath();
        if (::unlink(tmp.c_str()) == 0) fsync_parent_dir(tmp);
    }

    void LoadJournal() {
        std::vector<std::string> lines;
        bool torn_tail = false;
        CString read_error;
        switch (read_journal_lines(m_journal_path, lines, torn_tail, read_error)) {
            case EJournalRead::Missing:
                m_journal_line_count = 0;
                return;
            case EJournalRead::Error:
                // Up to 0.14.1 this was treated like a missing journal, and
                // the first compaction then overwrote the unreadable file.
                m_journal_suspended = true;
                m_journal_suspend_reason = read_error;
                m_journal_line_count = 0;
                return;
            case EJournalRead::Ok:
                break;
        }
        m_journal_line_count = lines.size();

        std::map<unsigned long long, Event> all;
        unsigned long long max_id = 0;

        for (const auto& line : lines) {
            if (line.empty()) continue;
            std::vector<std::string> parts = split_char(line, '\t');
            if (parts.empty()) continue;

            const std::string& op = parts[0];
            unsigned long long id = 0;
            if (op == "B") {
                if (parts.size() != 7) continue;
                long long started = 0;
                unsigned long long after_cap = 0;
                if (!parse_u64_strict(parts[1], id) || !parse_i64_strict(parts[3], started) ||
                    !parse_u64_strict(parts[4], after_cap) || after_cap > UINT_MAX) {
                    continue;
                }

                std::string chan;
                if (!hex_decode(parts[2], chan)) continue;

                Event ev;
                ev.id = id;
                ev.channel = chan.c_str();
                ev.channel_lc = rfc1459_fold(ev.channel);
                ev.started_ts = started;
                ev.after_cap = static_cast<unsigned int>(after_cap);
                ev.after_target = ev.after_cap;

                if (!parts[5].empty()) {
                    std::vector<std::string> before_hex = split_char(parts[5], ',');
                    for (const auto& bh : before_hex) {
                        if (bh.empty()) continue;
                        CaptureLine cl;
                        if (!DeserializeLine(bh, cl)) continue;
                        ev.before.push_back(cl);
                    }
                }

                if (!DeserializeLine(parts[6], ev.trigger)) continue;
                all.insert(std::make_pair(id, Event())).first->second = ev;
                if (id > max_id) max_id = id;
            } else if (op == "A") {
                if (parts.size() != 3 || !parse_u64_strict(parts[1], id)) continue;
                auto it = all.find(id);
                if (it == all.end()) continue;
                CaptureLine cl;
                if (!DeserializeLine(parts[2], cl)) continue;
                it->second.after.push_back(cl);
                if (id > max_id) max_id = id;
            } else if (op == "X") {
                unsigned long long idx = 0;
                if (parts.size() != 3 || !parse_u64_strict(parts[1], id) || !parse_u64_strict(parts[2], idx)) continue;
                auto it = all.find(id);
                if (it == all.end()) continue;
                // The X record is always written after the A record it refers
                // to, so a valid index is already present. Ignore anything
                // else (e.g. a torn write that lost the A record).
                if (idx >= it->second.after.size()) continue;
                TryExtend(it->second, static_cast<size_t>(idx));
                if (id > max_id) max_id = id;
            } else if (op == "C") {
                if (parts.size() != 2 || !parse_u64_strict(parts[1], id)) continue;
                auto it = all.find(id);
                if (it == all.end()) continue;
                it->second.capped = true;
                if (id > max_id) max_id = id;
            } else if (op == "F") {
                if (parts.size() != 3 || !parse_u64_strict(parts[1], id)) continue;
                auto it = all.find(id);
                if (it == all.end()) continue;
                it->second.finalized = true;
                it->second.partial = (parts[2] == "1");
                if (id > max_id) max_id = id;
            } else if (op == "D") {
                if (parts.size() != 2 || !parse_u64_strict(parts[1], id)) continue;
                all.erase(id);
                if (id > max_id) max_id = id;
            }
        }

        m_open_by_chan.clear();
        m_pending.clear();
        for (auto& kv : all) {
            Event& ev = kv.second;
            if (ev.finalized) {
                m_pending.push_back(ev);
            } else {
                m_open_by_chan.insert(std::make_pair(ev.channel_lc, std::vector<Event>())).first->second.push_back(ev);
            }
        }

        m_next_id = max_id + 1;
        if (torn_tail) {
            // The last write was cut short. Appending now would join the next
            // record onto that fragment and lose it at the following load, so
            // rewrite the journal from the state just recovered. If that
            // fails, the next append starts on a fresh line instead.
            if (!CompactJournalInternal()) m_journal_needs_newline = true;
        } else if (m_journal_line_count > m_compact_at) {
            CompactJournalInternal();
        }
    }

    // All records for one event, as compaction writes them. Returns the
    // number of lines appended.
    static size_t AppendEventRecords(std::string& out, const Event& ev, bool finalized) {
        size_t n = 0;
        auto add = [&](const std::string& line) {
            out += line;
            out.push_back('\n');
            ++n;
        };
        add(SerializeBegin(ev));
        for (size_t i = 0; i < ev.after.size(); ++i) {
            add(SerializeAfter(ev.id, ev.after[i]));
            if (ev.after[i].extends_event) add(SerializeExtend(ev.id, i));
        }
        if (ev.capped) add(SerializeCapped(ev.id));
        if (finalized) add(SerializeFinalize(ev.id, ev.partial));
        return n;
    }

    bool CompactJournalInternal() {
        m_compact_requested = false;
        // With journaling off there is nothing on disk representing current
        // state, and an untouched leftover file is only removed by Compact.
        // A suspended journal is never written.
        if (!JournalWritable()) return true;
        std::string out;
        size_t lines_written = 0;
        for (const auto& by_chan : m_open_by_chan) {
            for (const auto& ev : by_chan.second) {
                lines_written += AppendEventRecords(out, ev, /*finalized=*/false);
            }
        }
        for (const auto& ev : m_pending) {
            lines_written += AppendEventRecords(out, ev, /*finalized=*/true);
        }

        if (!durable_replace_file(m_journal_path, out)) {
            NoteJournalFailure(errno);
            return false;
        }
        m_journal_line_count = lines_written;
        m_compact_at = std::max(kCompactThresholdLines, lines_written * 2);
        // The rewritten file already holds everything still queued.
        m_journal_buf.clear();
        m_journal_buf_lines = 0;
        m_journal_needs_newline = false;
        return true;
    }

    void TrimAllRings() {
        for (auto& kv : m_ring_by_chan) {
            auto& dq = kv.second;
            while (dq.size() > m_before_max) dq.pop_front();
        }
    }

    void ClearVolatileState() {
        m_ring_by_chan.clear();
    }

    unsigned long long AllocEventId() {
        return m_next_id++;
    }

    CString CurrentNick() const {
        if (!GetNetwork()) return "";
        return GetNetwork()->GetCurNick();
    }

    template <typename TMsg>
    CaptureLine MakeCaptureLine(const TMsg& Message, char kind) const {
        CaptureLine line;
        line.ts_sec = Message.GetTime().tv_sec;
        line.kind = kind;
        line.nick = Message.GetNick().GetNick();
        line.text = Message.GetText();
        return line;
    }

    static CString FormatLineForReplay(const CString& channel, const CaptureLine& line, bool mark_trigger, bool add_inline_ts) {
        CString prefix;
        if (add_inline_ts) {
            prefix += "[";
            prefix += format_hms_utc(line.ts_sec).c_str();
            prefix += " UTC] ";
        }
        prefix += "[";
        prefix += channel;
        prefix += "] ";
        if (mark_trigger) prefix += ">>> ";

        if (line.kind == 'A') {
            CString out = prefix;
            out += "* ";
            out += line.nick;
            out += " ";
            out += line.text;
            return out;
        }
        if (line.kind == 'N') {
            CString out = prefix;
            out += "-";
            out += line.nick;
            out += "- ";
            out += line.text;
            return out;
        }
        CString out = prefix;
        out += "<";
        out += line.nick;
        out += "> ";
        out += line.text;
        return out;
    }

    bool ClientSupportsNativeServerTime(CClient* pClient) const {
        if (!pClient) return false;
        return pClient->IsTagEnabled("time") || pClient->IsCapEnabled("server-time");
    }

    CString BuildReplayRawPrivmsg(const CString& body, long long ts_sec, bool with_time_tag, CClient* pClient) const {
        CString line;
        if (with_time_tag) {
            line += "@time=";
            line += format_iso8601_utc(ts_sec).c_str();
            line += " ";
        }

        CString ident = "*";
        ident += GetModName();
        ident += "!znc@znc.in";

        line += ":";
        line += ident;
        line += " PRIVMSG ";
        line += pClient->GetNick();
        line += " :";
        line += CString(sanitize_irc_text(body).c_str());
        return line;
    }

    void ReplayLineToClient(const CString& body, long long ts_sec) {
        CClient* pClient = GetClient();
        if (pClient && ClientSupportsNativeServerTime(pClient)) {
            PutUser(BuildReplayRawPrivmsg(body, ts_sec, true, pClient));
        } else {
            CString fallback = "[";
            fallback += format_iso8601_utc(ts_sec).c_str();
            fallback += "] ";
            fallback += body;
            PutModule(fallback);
        }
    }

    void FinalizeEvent(Event& ev, bool partial) {
        ev.finalized = true;
        ev.partial = partial;
        m_pending.push_back(ev);
        AppendJournal(SerializeFinalize(ev.id, partial));

        ExpireOldPending();
        EnforceMaxEvents();
    }

    // If max_events is enabled, drop the oldest pending event(s) to stay
    // within the cap. Returns how many were dropped. The counter is saved once
    // per call; up to 0.14.1 FinalizeEvent rewrote the NV registry once per
    // dropped event.
    size_t EnforceMaxEvents() {
        if (m_max_events == 0) return 0;
        size_t dropped = 0;
        while (m_pending.size() > m_max_events) {
            AppendJournal(SerializeDelivered(m_pending.front().id));
            m_pending.pop_front();
            ++dropped;
        }
        if (dropped > 0) {
            m_dropped_by_cap += dropped;
            SetNV("dropped_by_cap", CString(dec_str(m_dropped_by_cap)));
        }
        return dropped;
    }

    // Drop pending events older than max_event_age. Pending events are stored
    // in finalize order, so this only has to inspect the front of the vector
    // and is O(1) when nothing has expired.
    void ExpireOldPending() {
        if (m_max_event_age_secs <= 0 || m_pending.empty()) return;
        const long long cutoff = static_cast<long long>(::time(nullptr)) - m_max_event_age_secs;
        size_t dropped = 0;
        while (!m_pending.empty() && m_pending.front().started_ts < cutoff) {
            AppendJournal(SerializeDelivered(m_pending.front().id));
            m_pending.pop_front();
            ++dropped;
        }
        if (dropped > 0) {
            m_dropped_by_age += dropped;
            SetNV("dropped_by_age", CString(dec_str(m_dropped_by_age)));
            // Purge the expired text from disk, but only once the current
            // operation is done with the open-event list. This is reached
            // from FinalizeEvent while FeedOpenEvents or
            // FinalizeAllOpenAsPartial still lists the finalizing event (and,
            // in FeedOpenEvents, possibly moved-from slots) as open. Up to
            // 0.14.1 the rewrite ran right here and journaled that event as
            // open, so an expired event came back after a restart.
            RequestCompaction();
        }
    }

    // TryExtend already reproduces the live target during recovery. This only
    // handles a cap that was LOWERED between sessions, so an event recovered
    // with an older, larger target stops growing under the new limit.
    void ReapplyLineCapOnLoad() {
        if (m_max_event_lines == 0) return;
        for (auto& kv : m_open_by_chan) {
            for (auto& ev : kv.second) {
                const size_t allowed = static_cast<size_t>(m_max_event_lines);
                const size_t base = ev.before.size() + 1;
                if (base + ev.after_target > allowed) {
                    const size_t room = (allowed > base) ? (allowed - base) : 0;
                    const size_t floor_target = static_cast<size_t>(ev.after_cap);
                    const size_t new_target = (room > floor_target) ? room : floor_target;
                    if (new_target < ev.after_target) {
                        ev.after_target = new_target;
                        ev.capped = true;
                    }
                }
            }
        }
    }

    // Tell the user about events shed since the last replay, so that dropping
    // is never silent. Counters are cleared once reported.
    void ReportDroppedEvents() {
        if (m_dropped_by_cap == 0 && m_dropped_by_age == 0) return;
        CString note = "note: ";
        note += CString(dec_str(m_dropped_by_cap + m_dropped_by_age));
        note += " older highlight event(s) were dropped before this replay (";
        bool first = true;
        if (m_dropped_by_cap > 0) {
            note += CString(dec_str(m_dropped_by_cap));
            note += " to stay within max_events=";
            note += CString(dec_str(m_max_events));
            first = false;
        }
        if (m_dropped_by_age > 0) {
            if (!first) note += ", ";
            note += CString(dec_str(m_dropped_by_age));
            note += " expired after max_event_age=";
            note += format_duration_secs(m_max_event_age_secs);
        }
        note += ").";
        ReplayLineToClient(note, static_cast<long long>(::time(nullptr)));
        m_dropped_by_cap = 0;
        m_dropped_by_age = 0;
        SetNV("dropped_by_cap", "0");
        SetNV("dropped_by_age", "0");
    }

    // Tell the user about highlights that arrived while capture was paused
    // for ignore_drop, so that a pause is never silent either.
    void ReportMissedWhilePaused() {
        if (m_missed_while_paused == 0) return;
        CString note = "note: ";
        note += CString(dec_str(m_missed_while_paused));
        note += " highlight(s) arrived while capture was paused and were not captured. require_ignore_drop needs ignore_drop to filter messages before highlightctx sees them, and it was not doing so (not loaded, or loaded after highlightctx, which is where ReloadMod and UpdateMod put it). ignore_drop is currently ";
        note += IgnoreDropPositionName(IgnoreDropPosition());
        note += ". See Status.";
        ReplayLineToClient(note, static_cast<long long>(::time(nullptr)));
        m_missed_while_paused = 0;
        SetNV("missed_while_paused", "0");
    }

    // Tell the user about journal writes that failed, and about a journal
    // that is suspended because it could not be read at load. Writing the
    // journal only happens while detached, so a warning printed at the time
    // reached nobody; up to 0.14.1 a failure was not reported at all.
    void ReportJournalProblems() {
        if (m_journal_write_failures > 0) {
            CString note = "note: ";
            note += CString(dec_str(m_journal_write_failures));
            note += " journal write(s) failed since the last replay (last error: ";
            note += m_journal_last_error;
            note += "), so some highlight context was not saved to disk. Events are replayed from memory, but anything captured while writes were failing would have been lost if ZNC had restarted. See Status.";
            ReplayLineToClient(note, static_cast<long long>(::time(nullptr)));
            m_journal_write_failures = 0;
            m_journal_last_error.clear();
            SetNV("journal_write_failures", "0");
            SetNV("journal_last_error", "");
        }
        if (m_journal_enabled && m_journal_suspended) {
            CString note = "note: journal writes are suspended for this session because the journal file could not be read when highlightctx loaded (";
            note += m_journal_suspend_reason;
            note += "). Events are kept in memory only, and are lost on unload, restart, or crash. Fix the file, then reload highlightctx. See Status.";
            ReplayLineToClient(note, static_cast<long long>(::time(nullptr)));
        }
    }

    void FinalizeAllOpenAsPartial() {
        std::map<std::string, std::vector<Event>> still_open;
        for (auto& kv : m_open_by_chan) {
            for (auto& ev : kv.second) {
                FinalizeEvent(ev, true);
            }
        }
        m_open_by_chan.swap(still_open);
    }

    void MaybeCompactAfterMutation() {
        if (m_journal_line_count > m_compact_at) {
            CompactJournalInternal();
        }
    }

    void StartEvent(const CString& channel, const CaptureLine& trigger_line) {
        Event ev;
        ev.id = AllocEventId();
        ev.channel = channel;
        ev.channel_lc = rfc1459_fold(channel);
        ev.started_ts = trigger_line.ts_sec;
        ev.after_cap = m_after_max;
        ev.after_target = ev.after_cap;
        ev.trigger = trigger_line;

        auto rit = m_ring_by_chan.find(ev.channel_lc);
        if (rit != m_ring_by_chan.end()) {
            ev.before.assign(rit->second.begin(), rit->second.end());
        }

        // A failed write is counted and reported at the next replay. Up to
        // 0.14.1 this printed a warning, but capture only runs while no
        // client is attached, so the warning never reached anyone.
        AppendJournal(SerializeBegin(ev));

        if (ev.after_cap == 0) {
            FinalizeEvent(ev, false);
        } else {
            m_open_by_chan.insert(std::make_pair(ev.channel_lc, std::vector<Event>())).first->second.push_back(ev);
        }
    }

    // Feed a line into every open event on this channel.
    //
    // If `is_trigger` is true (the line is a qualifying highlight that would
    // otherwise start a new event), the most recently started open event on
    // the channel is extended instead: the line is marked as an additional
    // trigger and that event's trailing-line target is pushed out to a full
    // after_cap window past this line. The extension is applied BEFORE the
    // completion check, so a trigger that lands on the last line of the
    // window still extends the event rather than letting it finalize and
    // starting an overlapping one.
    //
    // Only the newest open event is extended. With 0.9.0+ there is normally
    // at most one open event per channel; more can exist only after loading
    // a journal written by 0.8.0 or earlier, and extending just the newest
    // lets the older overlapping ones run out and converge to one.
    //
    // Returns true if the line extended an open event (the caller must then
    // NOT start a new event for it).
    bool FeedOpenEvents(const CString& channel, const CaptureLine& line, bool is_trigger) {
        const std::string chan_l = rfc1459_fold(channel);
        auto it = m_open_by_chan.find(chan_l);
        if (it == m_open_by_chan.end()) return false;
        if (it->second.empty()) {
            m_open_by_chan.erase(it);
            return false;
        }

        const size_t extend_idx = it->second.size() - 1;
        bool extended = false;

        // Finalize completed events in place. Earlier versions rebuilt the
        // vector by copying every surviving Event, which deep-copied all of
        // its before/after lines (two std::strings each) on every incoming
        // message — up to max_event_lines worth of copies per line, per open
        // event. Erasing in place touches only the finalized entries.
        size_t kept = 0;
        for (size_t i = 0; i < it->second.size(); ++i) {
            Event& ev = it->second[i];
            ev.after.push_back(line);
            AppendJournal(SerializeAfter(ev.id, line));
            if (is_trigger && i == extend_idx) {
                // max_event_lines limits extension only: the event always
                // keeps the window it started with, so no cap value can cut
                // into the configured before/after context. A suppressed
                // trigger is still marked, so replay stays honest about it.
                const size_t idx = ev.after.size() - 1;
                const bool was_capped = ev.capped;
                TryExtend(ev, idx);
                AppendJournal(SerializeExtend(ev.id, idx));
                if (ev.capped && !was_capped) AppendJournal(SerializeCapped(ev.id));
                extended = true;
            }
            if (ev.after.size() >= ev.after_target) {
                FinalizeEvent(ev, false);
            } else {
                if (kept != i) it->second[kept] = std::move(ev);
                ++kept;
            }
        }

        if (kept == 0) {
            m_open_by_chan.erase(it);
        } else {
            it->second.resize(kept);
        }
        return extended;
    }

    // Whether `line` could start or extend an event: it mentions our current
    // nick, is not our own, and its sender is not nick/mask-excluded.
    template <typename TMsg>
    bool IsQualifyingTrigger(const TMsg& Message, const CChan* pChan, const CaptureLine& line) const {
        const CString mynick = CurrentNick();
        // RFC 1459 casemapping: [ ] \ fold to { } | on the networks this module
        // targets, so self-detection must fold rather than ASCII-lowercase.
        const std::string mynick_folded = rfc1459_fold(mynick);
        const bool is_self = (rfc1459_fold(line.nick) == mynick_folded);
        return !is_self &&
               contains_nick_highlight(line.text, mynick,
                   [&](const std::string& token) { return is_other_nick_in_chan(pChan, mynick_folded, token); }) &&
               !IsSenderExcluded(Message, line.nick);
    }

    // Called instead of capturing while IsCapturePausedForIgnoreDrop(). The
    // line is not stored anywhere; if it would have been a highlight, it is
    // counted so the next replay can say that highlights were missed. Some of
    // those may be from senders ignore_drop would have dropped; there is no
    // way to tell, which is why the count is reported rather than the lines.
    template <typename TMsg>
    void CountMissedWhilePaused(TMsg& Message, char kind) {
        CChan* pChan = Message.GetChan();
        if (!pChan) return;
        const CString channel = pChan->GetName();
        if (channel.empty() || IsExcluded(channel)) return;
        if (!IsQualifyingTrigger(Message, pChan, MakeCaptureLine(Message, kind))) return;
        ++m_missed_while_paused;
        SetNV("missed_while_paused", CString(dec_str(m_missed_while_paused)));
    }

    template <typename TMsg>
    void HandleIncoming(TMsg& Message, char kind) {
        if (!GetNetwork() || GetNetwork()->IsUserAttached()) return;
        // Every journal record for this message goes out in one write and
        // one fsync when this returns.
        JournalBatch batch(*this);
        if (IsCapturePausedForIgnoreDrop()) {
            CountMissedWhilePaused(Message, kind);
            return;
        }
        // Cheap front-of-queue check; O(1) when nothing has expired. Without a
        // timer this is what keeps expiry timely on an active network.
        ExpireOldPending();
        CChan* pChan = Message.GetChan();
        if (!pChan) return;

        const CString channel = pChan->GetName();
        if (channel.empty() || IsExcluded(channel)) return;

        CaptureLine line = MakeCaptureLine(Message, kind);

        // Classify the line before feeding open events, because a qualifying
        // trigger extends an open event instead of starting a second one.
        // Nick-exclusion gate: an excluded sender cannot start (or extend)
        // an event, but their messages are still fed into open events and
        // the ring buffer as ordinary context.
        const bool is_trigger = IsQualifyingTrigger(Message, pChan, line);

        // Feed already-open events: excluded-nick messages are STILL valid
        // context for other events that were triggered by someone else. This
        // is the intentional difference from channel exclusion, which drops
        // the channel entirely.
        const bool extended = FeedOpenEvents(channel, line, is_trigger);

        if (is_trigger && !extended) {
            StartEvent(channel, line);
        }

        // The ring buffer always receives every eligible channel line,
        // including from excluded senders, so their messages remain
        // available as 'before' context for any future trigger.
        auto& dq = m_ring_by_chan.insert(std::make_pair(rfc1459_fold(channel), std::deque<CaptureLine>())).first->second;
        dq.push_back(line);
        while (dq.size() > m_before_max) dq.pop_front();

        MaybeCompactAfterMutation();
    }

    void ReplayAndClear(bool manual) {
        FinalizeAllOpenAsPartial();
        ExpireOldPending();
        ReportDroppedEvents();
        ReportMissedWhilePaused();
        ReportJournalProblems();
        if (m_pending.empty()) {
            if (manual) PutModule("No pending highlight events.");
            CompactJournalInternal();
            return;
        }

        std::sort(m_pending.begin(), m_pending.end(), [](const Event& a, const Event& b) {
            if (a.channel_lc != b.channel_lc) return a.channel_lc < b.channel_lc;
            if (a.started_ts != b.started_ts) return a.started_ts < b.started_ts;
            return a.id < b.id;
        });

        bool first = true;
        for (const auto& ev : m_pending) {
            if (!first) {
                ReplayLineToClient("------------------------------------------------------------", ev.started_ts);
            }
            first = false;

            CString header = "[";
            header += ev.channel;
            header += "] highlight event #";
            header += CString(dec_str(ev.id));
            header += " (";
            header += (ev.partial ? "partial" : "complete");
            header += ", before=";
            header += CString(dec_str(ev.before.size()));
            header += ", after=";
            header += CString(dec_str(ev.after.size()));
            header += "/";
            header += CString(dec_str(ev.after_target));
            // Only extended events get the extra field, so the header of an
            // event with a single trigger is identical to 0.8.0.
            const size_t extensions = CountExtensions(ev);
            if (extensions > 0) {
                header += ", triggers=";
                header += CString(dec_str(extensions + 1));
            }
            if (ev.capped) header += ", capped";
            header += ")";
            ReplayLineToClient(header, ev.started_ts);

            for (const auto& line : ev.before) {
                ReplayLineToClient(FormatLineForReplay(ev.channel, line, false, false), line.ts_sec);
            }
            ReplayLineToClient(FormatLineForReplay(ev.channel, ev.trigger, true, false), ev.trigger.ts_sec);
            for (const auto& line : ev.after) {
                ReplayLineToClient(FormatLineForReplay(ev.channel, line, line.extends_event, false), line.ts_sec);
            }
        }

        for (const auto& ev : m_pending) AppendJournal(SerializeDelivered(ev.id));
        m_pending.clear();
        CompactJournalInternal();
    }

    void CmdOverview() {
        PutModule(CString("Version marker: ") + kModVersion);
        PutModule("highlightctx is a detached-only network module that captures its own highlight context using live incoming channel message hooks only.");
        PutModule("It does not inspect the normal playback buffer, so it remains independent of normal channel buffer length and ordinary buffer replay settings.");
        PutModule("When a channel line mentions your current network nick while this network is detached, the module snapshots up to <before> earlier lines from its own per-channel RAM ring and then starts collecting up to <after> later lines.");
        PutModule("Both values are maximum caps, not guarantees. If you attach before enough later lines arrive, the event is replayed as partial with whatever was already recorded.");
        PutModule("Overlapping highlights: if another qualifying highlight arrives in the same channel while an event is still collecting its after lines, no second event is started. The existing event is extended instead: that line is marked with >>> as an additional trigger, and the event keeps collecting until a full after window (using the after cap the event started with) has followed the latest trigger. The replay header then shows after=<collected>/<target> and triggers=<n>. Self lines and lines from nick/mask-excluded senders never extend an event. A highlight arriving after the event has already completed starts a new event as usual.");
        PutModule("Replay target: *highlightctx. When the current client supports IRCv3 server-time/time tags, replay is emitted as synthetic raw PRIVMSG lines with original @time values so the client can display historical timestamps natively. If the client does not support that, replay falls back to text prefixed with the original UTC timestamp.");
        PutModule("Events are sorted by channel name first, then by event time/id within each channel. A spacer line is added between events for readability.");
        PutModule("Persistence strategy: ordinary chatter stays only in RAM, while actual highlight events are durably journaled to disk as they happen. That keeps the hot path light but preserves active highlight captures across an unexpected VPS shutdown. The records produced by one incoming message are written and fsynced together. A failed journal write is counted and reported at the next replay and in Status.");
        PutModule("Growth controls: max_events caps how many finalized events wait for replay (default 100, oldest dropped first). max_event_lines caps the total captured lines in one event (default 100) by limiting extension, never the configured window; a capped event shows 'capped' in its replay header and the next highlight after it finalizes starts a fresh event. max_event_age optionally drops pending events older than a given duration without replaying them, as a retention control (default off). Whenever events are dropped for either reason, the count is reported at the top of the next replay and in Status, so shedding is never silent.");
        PutModule("Journaling can be turned off with the journal=off load argument. Highlight context then never touches disk, at the cost of losing open and pending events on unload, restart, or crash. Status shows which mode is active, and with journaling off, Compact removes a journal file left over from an earlier session.");
        PutModule("Exclusions: AddExclude accepts both channel names (starting with #, &, +, or !) and nick/hostmask patterns. Channel exclusions drop the channel entirely. Nick/mask exclusions are narrower: messages from the excluded sender still appear as before/after context for other events, but cannot start a new event themselves. Masks use RFC 1459 case folding and support * and ? wildcards, matching the syntax used by ignore_drop. A mask containing ! or @ is matched against the full nick!ident@host; otherwise it is matched against the nickname only.");
        PutModule("ignore_drop modes: off = never required. on = capture only while ignore_drop's hooks fire before ours, and stay paused otherwise. auto = the same strict behavior is armed only if ignore_drop is positioned ahead of highlightctx in the network's module list. Arming is re-evaluated at OnLoad, at OnBoot for znc.conf-loaded modules, and on demand via Rearm; ZNC dispatches module load/unload notifications to global-scope modules only, so a runtime change to ignore_drop does not re-arm by itself. Whether ignore_drop is actually ahead is checked live on every incoming message: whenever the strict requirement is in force and ignore_drop is absent or behind us, capture pauses. ReloadMod and UpdateMod re-add a module at the end of the list, so reloading ignore_drop puts it behind highlightctx; UpdateMod highlightctx afterwards restores the order. Highlights that arrive while paused are counted and reported at the next replay. Armed state is sticky by design, including across restarts and reloads of highlightctx, so capture never silently resumes without the protection the user asked for; Rearm or SetRequireIgnoreDrop off gives it up explicitly. An ignore_drop loaded at user scope runs before all network modules and counts as ahead.");
        PutModule("Primary commands: Status, SetBefore, SetAfter, SetMaxEvents, SetMaxEventLines, SetMaxEventAge, AddExclude, DelExclude, ListExcludes, SetRequireIgnoreDrop, Rearm, Reset, ReplayNow, Compact, ClearPending.");
    }

    void CmdStatus() {
        size_t open_count = 0;
        for (const auto& kv : m_open_by_chan) open_count += kv.second.size();

        PutModule(CString("Version marker: ") + kModVersion);
        PutModule(CString("Detached-only capture active now: ") + (ShouldCaptureNow() ? "yes" : "no"));
        PutModule(CString("Network attached right now: ") + ((GetNetwork() && GetNetwork()->IsUserAttached()) ? "yes" : "no"));
        PutModule(CString("before cap: ") + CString(dec_str(m_before_max)));
        PutModule(CString("after cap: ") + CString(dec_str(m_after_max)));
        PutModule(CString("max_events: ") + (m_max_events == 0 ? "disabled" : CString(dec_str(m_max_events)).c_str()));
        PutModule(CString("max_event_lines: ") + (m_max_event_lines == 0 ? "disabled" : CString(dec_str(m_max_event_lines)).c_str()));
        PutModule(CString("max_event_age: ") + format_duration_secs(m_max_event_age_secs));
        PutModule(CString("events dropped since last replay: ") + CString(dec_str(m_dropped_by_cap)) +
                  " by max_events, " + CString(dec_str(m_dropped_by_age)) + " by max_event_age");
        PutModule(CString("highlights missed while capture was paused for ignore_drop, since last replay: ") +
                  CString(dec_str(m_missed_while_paused)));
        // Position and presence are read live from ZNC's module lists; only
        // the armed flag is state that Rearm and the other re-check points
        // update.
        const EIgnoreDropPos pos = IgnoreDropPosition();
        PutModule(IgnoreModeLine());
        PutModule(IgnoreDropAheadLine(pos));
        PutModule(AutoArmedLine());
        PutModule(RequirementEffectiveLine());
        PutModule(IgnoreDropLoadedLine(pos));
        if (IsCapturePausedForIgnoreDrop()) {
            CString note = "note: capture is PAUSED. require_ignore_drop=";
            note += IgnoreModeName();
            note += (m_require_ignore_mode == ERequireIgnoreMode::Auto ? " (armed)" : "");
            note += " needs ignore_drop to filter messages before highlightctx sees them, but ignore_drop is ";
            note += IgnoreDropPositionName(pos);
            if (pos == EIgnoreDropPos::Behind) {
                note += ". ReloadMod and UpdateMod of ignore_drop both leave it there. To resume protected capture, move highlightctx after it: UpdateMod highlightctx, or UnloadMod highlightctx then LoadMod --type=network highlightctx. ZNC saves modules to znc.conf in list order, so run SaveConfig afterwards to keep the corrected order across a restart.";
            } else {
                note += ". Load it with LoadMod --type=network ignore_drop; a runtime load appends it after highlightctx, so then move highlightctx after it with UpdateMod highlightctx (or UnloadMod and LoadMod).";
            }
            if (m_require_ignore_mode == ERequireIgnoreMode::Auto) {
                note += " To give up the protection instead, run Rearm to disarm, or SetRequireIgnoreDrop off.";
            }
            PutModule(note);
        } else if (m_require_ignore_mode == ERequireIgnoreMode::Auto && !m_auto_ignore_drop_armed && HasIgnoreDropLoaded()) {
            PutModule("note: ignore_drop is loaded now, but auto mode is not armed because ignore_drop is positioned at or after highlightctx in the network module list, so its hooks fire after ours. Try Rearm to re-check; if that still reports unarmed, unload and reload highlightctx so it ends up after ignore_drop in the list, or fix the LoadModule order in znc.conf for the next restart.");
        }
        if (GetClient()) {
            PutModule(CString("current client native server-time replay support: ") + (ClientSupportsNativeServerTime(GetClient()) ? "yes" : "no"));
        }
        PutModule(CString("excluded channels: ") + CString(dec_str(m_excluded.size())));
        PutModule(CString("excluded nicks/masks: ") + CString(dec_str(m_excluded_nicks.size())));
        PutModule(CString("open events: ") + CString(dec_str(open_count)));
        PutModule(CString("pending finalized events: ") + CString(dec_str(m_pending.size())));
        if (!m_journal_enabled) {
            PutModule("journal: disabled (memory only; events are lost on unload, restart, or crash)");
        } else if (m_journal_suspended) {
            PutModule(CString("journal: enabled, but suspended for this session: the journal file could not be read at load (") +
                      m_journal_suspend_reason + "), so nothing is written to it and events are kept in memory only. Fix the file, then reload highlightctx.");
        } else {
            PutModule("journal: enabled (events survive restarts)");
        }
        PutModule(CString("journal path: ") + m_journal_path.c_str());
        CString failures = CString("journal write failures since last replay: ") + CString(dec_str(m_journal_write_failures));
        if (m_journal_write_failures > 0) {
            failures += " (last error: ";
            failures += m_journal_last_error;
            failures += ")";
        }
        PutModule(failures);
        if (!m_journal_enabled) {
            const long long leftover = file_size_or_missing(m_journal_path);
            if (leftover > 0) {
                PutModule(CString("note: a journal file from an earlier session still exists at that path (") +
                          CString(dec_str(leftover)) + " bytes) and is being ignored. Run Compact to remove it.");
            }
            const long long leftover_tmp = file_size_or_missing(JournalTmpPath());
            if (leftover_tmp > 0) {
                PutModule(CString("note: a temporary journal file from an earlier session also exists (") +
                          CString(dec_str(leftover_tmp)) + " bytes, " + JournalTmpPath().c_str() + ") and is being ignored. Run Compact to remove it.");
            }
        }
    }

    // ignore_drop diagnostic lines shared by Status and Rearm. `pos` is read
    // live by the caller.
    CString IgnoreModeLine() const {
        return CString("require_ignore_drop mode: ") + IgnoreModeName();
    }

    static CString IgnoreDropAheadLine(EIgnoreDropPos pos) {
        return CString("ignore_drop ahead of highlightctx in hook order: ") +
               (pos == EIgnoreDropPos::AheadUser ? "yes (user-scope instance)"
                                                 : (pos == EIgnoreDropPos::AheadNetwork ? "yes" : "no"));
    }

    static CString IgnoreDropLoadedLine(EIgnoreDropPos pos) {
        return CString("ignore_drop currently loaded: ") +
               (pos == EIgnoreDropPos::AheadUser ? "yes (user scope)" : (pos == EIgnoreDropPos::Absent ? "no" : "yes"));
    }

    CString AutoArmedLine() const {
        return CString("auto mode armed: ") +
               ((m_require_ignore_mode == ERequireIgnoreMode::Auto && m_auto_ignore_drop_armed) ? "yes" : "no");
    }

    CString RequirementEffectiveLine() const {
        return CString("effective ignore_drop requirement now: ") + (IsIgnoreDropRequirementEffective() ? "yes" : "no");
    }

    // Parse `v` for the cap named `load_key` and store it. False (nothing
    // changed) if `v` is not valid for that cap.
    bool SetCapFromCommand(const char* load_key, const CString& v) {
        CapSetting cap;
        LookupCap(load_key, cap);
        unsigned int n = 0;
        if (!ParseCap(cap, v, n)) return false;
        StoreCap(cap, n);
        return true;
    }

    void CmdSetBefore(const CString& sLine) {
        if (!SetCapFromCommand("before", sLine.Token(1, false))) {
            PutModule("Usage: SetBefore <count>");
            return;
        }
        TrimAllRings();
        PutModule(CString("before cap set to ") + CString(dec_str(m_before_max)));
    }

    void CmdSetAfter(const CString& sLine) {
        if (!SetCapFromCommand("after", sLine.Token(1, false))) {
            PutModule("Usage: SetAfter <count>");
            return;
        }
        PutModule(CString("after cap set to ") + CString(dec_str(m_after_max)) +
                  " (new events use the new cap; already-open events keep the cap they started with)");
    }

    void CmdAddExclude(const CString& sLine) {
        CString tok = sLine.Token(1, true).Trim_n();
        if (tok.empty()) {
            PutModule("Usage: AddExclude <#channel|nick|mask>");
            return;
        }
        if (is_channel_name(tok)) {
            // Channel path — unchanged from 0.7.0 semantics.
            const std::string key = rfc1459_fold(tok);
            auto ins = m_excluded.insert(key);
            SaveExcludes();
            CString msg = ins.second ? "Excluded channel: " : "Channel already excluded: ";
            msg += tok;
            PutModule(msg);
            return;
        }
        // Nick-exclusion path.
        NickExclude ne;
        CString err;
        if (!MakeNickExclude(tok, ne, &err)) {
            CString msg = "Rejected nick/mask exclusion '";
            msg += tok;
            msg += "': ";
            msg += err;
            PutModule(msg);
            return;
        }
        // Reject exact duplicates (folded mask comparison).
        for (const auto& existing : m_excluded_nicks) {
            if (existing.mask_folded == ne.mask_folded && existing.nick_only == ne.nick_only) {
                CString msg = "Nick/mask already excluded: ";
                msg += tok;
                PutModule(msg);
                return;
            }
        }
        m_excluded_nicks.push_back(ne);
        SaveExcludedNicks();
        CString msg = "Excluded ";
        msg += (ne.nick_only ? "nick: " : "mask: ");
        msg += tok;
        msg += " (stored as: ";
        msg += ne.mask_folded.c_str();
        msg += ")";
        PutModule(msg);
    }

    void CmdDelExclude(const CString& sLine) {
        CString tok = sLine.Token(1, true).Trim_n();
        if (tok.empty()) {
            PutModule("Usage: DelExclude <#channel|nick|mask|index>");
            return;
        }

        // Numeric index path — index into the same numbered order that
        // ListExcludes prints: channels first (sorted), then nicks (insertion order).
        // Any all-digit token is an index (an IRC nick cannot start with a
        // digit). 0, and numbers too large for an index, are out of range;
        // up to 0.14.0, 0 fell through to the nick/mask path and a number
        // past 2^32 wrapped onto a real entry.
        if (tok.find_first_not_of("0123456789") == CString::npos) {
            unsigned int idx = 0;
            if (!parse_uint_cstr(tok, idx) || idx == 0) {
                PutModule(CString("Index ") + tok + " is out of range.");
                return;
            }
            {
                // Reproduce the listing order from ListExcludes.
                std::vector<CString> chans;
                chans.reserve(m_excluded.size());
                for (const auto& c : m_excluded) chans.push_back(c.c_str());
                std::sort(chans.begin(), chans.end());

                const size_t nchans = chans.size();
                const size_t nnicks = m_excluded_nicks.size();
                if (idx <= nchans) {
                    CString removed = chans[idx - 1];
                    m_excluded.erase(removed);
                    SaveExcludes();
                    CString msg = "Removed channel exclusion: ";
                    msg += removed;
                    PutModule(msg);
                    return;
                }
                size_t nick_idx = idx - nchans;
                if (nick_idx >= 1 && nick_idx <= nnicks) {
                    NickExclude gone = m_excluded_nicks[nick_idx - 1];
                    m_excluded_nicks.erase(m_excluded_nicks.begin() + (nick_idx - 1));
                    SaveExcludedNicks();
                    CString msg = "Removed ";
                    msg += (gone.nick_only ? "nick exclusion: " : "mask exclusion: ");
                    msg += gone.mask_folded.c_str();
                    PutModule(msg);
                    return;
                }
                PutModule(CString("Index ") + tok + " is out of range.");
                return;
            }
        }

        // Channel-name path.
        if (is_channel_name(tok)) {
            auto it = m_excluded.find(rfc1459_fold(tok));
            if (it == m_excluded.end()) {
                PutModule("That channel is not currently excluded.");
                return;
            }
            m_excluded.erase(it);
            SaveExcludes();
            CString msg = "Removed channel exclusion: ";
            msg += tok;
            PutModule(msg);
            return;
        }

        // Nick/mask path: match against the folded form.
        const std::string target = rfc1459_fold(tok);
        for (auto it = m_excluded_nicks.begin(); it != m_excluded_nicks.end(); ++it) {
            if (it->mask_folded == target) {
                NickExclude gone = *it;
                m_excluded_nicks.erase(it);
                SaveExcludedNicks();
                CString msg = "Removed ";
                msg += (gone.nick_only ? "nick exclusion: " : "mask exclusion: ");
                msg += tok;
                PutModule(msg);
                return;
            }
        }
        PutModule("That nick/mask is not currently excluded.");
    }

    void CmdListExcludes() {
        if (m_excluded.empty() && m_excluded_nicks.empty()) {
            PutModule("No exclusions configured.");
            return;
        }
        size_t i = 0;
        // Channels first (sorted). This matches the numbering used by
        // DelExclude <index>.
        std::vector<CString> chans;
        chans.reserve(m_excluded.size());
        for (const auto& c : m_excluded) chans.push_back(c.c_str());
        std::sort(chans.begin(), chans.end());
        for (const auto& c : chans) {
            ++i;
            PutModule(CString(dec_str(i)) + ") " + c + " [channel]");
        }
        // Nick/mask exclusions in insertion order.
        for (const auto& ne : m_excluded_nicks) {
            ++i;
            CString line = CString(dec_str(i)) + ") " + ne.mask_folded.c_str()
                         + " [" + (ne.nick_only ? "nick" : "mask") + "]";
            PutModule(line);
        }
    }

    void CmdSetRequireIgnoreDrop(const CString& sLine) {
        ERequireIgnoreMode mode = ERequireIgnoreMode::Auto;
        if (!parse_ignore_mode(sLine.Token(1, false), mode)) {
            PutModule("Usage: SetRequireIgnoreDrop <off|on|auto>");
            return;
        }
        // Setting on no longer requires ignore_drop to be loaded already: the
        // requirement is enforced live, so with ignore_drop absent or behind
        // us capture simply stays paused, and the reply says so.
        m_require_ignore_mode = mode;
        // Fresh position check: an explicit mode change may disarm.
        RecheckIgnoreDropHookOrder(/*keep_armed=*/false);
        SaveIgnoreMode();

        CString msg = "require_ignore_drop mode set to ";
        msg += IgnoreModeName();
        if (m_require_ignore_mode == ERequireIgnoreMode::Auto) {
            msg += " (armed=";
            msg += (m_auto_ignore_drop_armed ? "yes" : "no");
            msg += ")";
            if (!m_auto_ignore_drop_armed && HasIgnoreDropLoaded()) {
                msg += " | note: ignore_drop is loaded now but auto mode is unarmed because ignore_drop is positioned at or after highlightctx in the module list; try Rearm to re-check, or unload and reload highlightctx to move it after ignore_drop.";
            }
        }
        if (IsCapturePausedForIgnoreDrop()) {
            msg += " | note: capture is paused until ignore_drop is loaded ahead of highlightctx (ignore_drop is currently ";
            msg += IgnoreDropPositionName(IgnoreDropPosition());
            msg += "); see Status";
        }
        PutModule(msg);
    }

    void CmdRearm() {
        // Re-check ignore_drop presence and hook-order position on demand.
        // This updates the armed flag but CANNOT fix hook order by itself —
        // hook dispatch order is a function of module-list position, which is
        // fixed at the time each module was added to the list. The user-
        // visible value here is (a) diagnosing the current state accurately
        // without a module reload, and (b) clearing a stale "unarmed" state
        // if something has changed (e.g. ignore_drop was unloaded and then
        // re-loaded in the correct order at runtime via LoadMod).
        if (!GetNetwork()) {
            PutModule("Cannot rearm: no network context.");
            return;
        }

        const bool was_armed = m_auto_ignore_drop_armed;
        RecheckIgnoreDropHookOrder(/*keep_armed=*/false);

        // Same order as before 0.15.0; Status prints these lines in its own
        // order. The position is read again live, which is what the re-check
        // just stored, so "ahead" agrees with m_ignore_drop_ahead_at_last_check.
        const EIgnoreDropPos pos = IgnoreDropPosition();
        const bool now_loaded = (pos != EIgnoreDropPos::Absent);
        const bool now_ahead  = m_ignore_drop_ahead_at_last_check;

        PutModule(IgnoreDropLoadedLine(pos));
        PutModule(IgnoreDropAheadLine(pos));
        PutModule(IgnoreModeLine());
        PutModule(AutoArmedLine());
        PutModule(RequirementEffectiveLine());

        if (m_require_ignore_mode == ERequireIgnoreMode::Auto) {
            if (!now_loaded) {
                PutModule("Rearm result: not armed (ignore_drop is not loaded on this network).");
            } else if (!now_ahead) {
                PutModule("Rearm result: not armed. ignore_drop is loaded but positioned at or after highlightctx in the module list, so its hooks fire after ours. To fix hook order: UpdateMod highlightctx, or UnloadMod highlightctx then LoadMod --type=network highlightctx, or reorder the LoadModule lines in znc.conf for the next restart.");
            } else {
                PutModule("Rearm result: armed. ignore_drop is ahead of highlightctx in hook order.");
            }
        } else {
            PutModule("Note: require_ignore_drop mode is not 'auto'; Rearm updates the ahead-in-hook-order state for diagnostics but does not change behavior outside auto mode.");
            if (IsCapturePausedForIgnoreDrop()) {
                PutModule(CString("Capture is paused: require_ignore_drop=on and ignore_drop is ") +
                          IgnoreDropPositionName(pos) + ". See Status for how to resume it.");
            }
        }

        if (was_armed && !m_auto_ignore_drop_armed) {
            PutModule("Warning: auto mode transitioned from armed to unarmed as a result of this re-check. Capture now runs without ignore_drop protection, so messages from ignored senders can start highlight events and appear in their context.");
        } else if (!was_armed && m_auto_ignore_drop_armed) {
            PutModule("auto mode transitioned from unarmed to armed as a result of this re-check.");
        }
    }

    void CmdSetMaxEvents(const CString& sLine) {
        const CString val = sLine.Token(1, false).Trim_n();
        if (val.empty() || !SetCapFromCommand("max_events", val)) {
            PutModule("Usage: SetMaxEvents <count|0|off>  (0 or off = disabled, no cap on pending events)");
            return;
        }

        if (m_max_events == 0) {
            PutModule("max_events set to disabled (no cap on pending events).");
        } else {
            PutModule(CString("max_events set to ") + CString(dec_str(m_max_events)) +
                      " (new events will start dropping the oldest once the cap is reached).");
            const size_t dropped = EnforceMaxEvents();
            if (dropped > 0) {
                PutModule(CString("Dropped ") + CString(dec_str(dropped)) +
                          " oldest pending event(s) to enforce the new cap immediately.");
                CompactJournalInternal();
            }
        }
    }

    void CmdSetMaxEventLines(const CString& sLine) {
        // "0" needs no special case: it parses as the number 0.
        const CString val = sLine.Token(1, false);
        if (val.empty() || !SetCapFromCommand("max_event_lines", val)) {
            PutModule("Usage: SetMaxEventLines <count|0|off>");
            return;
        }
        if (m_max_event_lines == 0) {
            PutModule("max_event_lines set to disabled (events can grow without limit through extension).");
            return;
        }
        PutModule(CString("max_event_lines set to ") + CString(dec_str(m_max_event_lines)) +
                  " total lines per event. It applies to all capture from now on, including events recovered from the journal; attaching already closed any event that was in progress.");
        // 64-bit: before and after can each be up to UINT_MAX.
        const unsigned long long natural = static_cast<unsigned long long>(m_before_max) + 1 +
                                           static_cast<unsigned long long>(m_after_max);
        if (m_max_event_lines < natural) {
            PutModule(CString("note: that is below the natural size of a single event (before ") +
                      CString(dec_str(m_before_max)) + " + trigger + after " +
                      CString(dec_str(m_after_max)) + " = " + CString(dec_str(natural)) +
                      " lines), so extension is effectively disabled. Events still collect their full configured window.");
        }
    }

    void CmdSetMaxEventAge(const CString& sLine) {
        CString val = sLine.Token(1, false);
        long long secs = 0;
        if (val.empty() || !parse_duration_secs(val, secs)) {
            PutModule("Usage: SetMaxEventAge <duration|off> — e.g. 30d, 12h, 90m, 3600s, 2w, off");
            return;
        }
        m_max_event_age_secs = secs;
        SetNV("max_event_age_secs", CString(dec_str(m_max_event_age_secs)));
        if (m_max_event_age_secs == 0) {
            PutModule("max_event_age set to disabled (pending events are kept until replayed).");
            return;
        }
        // Defensive: while a client is attached the pending queue is empty
        // (attaching replays and clears it), so this normally drops nothing.
        // Expiry that matters happens at load and as traffic arrives.
        ExpireOldPending();
        PutModule(CString("max_event_age set to ") + format_duration_secs(m_max_event_age_secs) +
                  ". Pending events older than that are dropped without being replayed, and the count is reported at your next replay.");
    }

    void CmdReset() {
        CapSetting cap;
        LookupCap("before", cap);
        StoreCap(cap, kDefaultBefore);
        LookupCap("after", cap);
        StoreCap(cap, kDefaultAfter);
        LookupCap("max_events", cap);
        StoreCap(cap, kDefaultMaxEvents);
        LookupCap("max_event_lines", cap);
        StoreCap(cap, kDefaultMaxEventLines);
        m_max_event_age_secs = kDefaultMaxEventAgeSecs;
        SetNV("max_event_age_secs", CString(dec_str(m_max_event_age_secs)));
        m_require_ignore_mode = ERequireIgnoreMode::Auto;
        m_excluded.clear();
        m_excluded_nicks.clear();
        RecheckIgnoreDropHookOrder(/*keep_armed=*/false);
        TrimAllRings();
        SaveIgnoreMode();
        SaveExcludes();
        SaveExcludedNicks();
        PutModule(CString("All settings reset to defaults: ") + DefaultsSummary() + ".");
        PutModule("Pending/open events were not affected. Use ClearPending to discard them.");
        PutModule(CString("The journal setting was left unchanged (currently ") + (m_journal_enabled ? "on" : "off") +
                  "), so Reset never re-enables writing highlight context to disk. Change it with the journal=on/off load argument.");
    }

    void CmdCompact() {
        if (!m_journal_enabled) {
            const long long leftover = file_size_or_missing(m_journal_path);
            const long long leftover_tmp = file_size_or_missing(JournalTmpPath());
            if (leftover < 0 && leftover_tmp < 0) {
                PutModule("Journaling is disabled (journal=off) and no journal file exists; nothing to do.");
                return;
            }
            if (leftover >= 0) {
                if (remove_file_and_fsync_dir(m_journal_path)) {
                    PutModule(CString("Journaling is disabled (journal=off). Removed the leftover journal file (") +
                              CString(dec_str(leftover)) + " bytes).");
                } else {
                    PutModule("Journaling is disabled (journal=off), but removing the leftover journal file failed.");
                }
            }
            // Up to 0.14.1 a temp file left by an interrupted or failed
            // compaction was never removed, and held a partial copy of
            // captured message text.
            if (leftover_tmp >= 0) {
                if (remove_file_and_fsync_dir(JournalTmpPath())) {
                    PutModule(CString("Journaling is disabled (journal=off). Removed the leftover temporary journal file (") +
                              CString(dec_str(leftover_tmp)) + " bytes).");
                } else {
                    PutModule("Journaling is disabled (journal=off), but removing the leftover temporary journal file failed.");
                }
            }
            return;
        }
        if (m_journal_suspended) {
            PutModule(CString("Journal not compacted: journal writes are suspended for this session because the journal file could not be read at load (") +
                      m_journal_suspend_reason + "). Fix the file, then reload highlightctx.");
            return;
        }
        if (CompactJournalInternal()) PutModule("Journal compacted.");
        else PutModule("Journal compaction failed.");
    }

    void CmdClearPending() {
        m_open_by_chan.clear();
        m_pending.clear();
        ClearVolatileState();
        if (!m_journal_enabled) {
            PutModule("Cleared all open/pending highlight events. Journaling is disabled, so nothing was written to disk.");
        } else if (m_journal_suspended) {
            PutModule("Cleared all open/pending highlight events. Journal writes are suspended for this session, so nothing was written to disk.");
        } else if (CompactJournalInternal()) {
            PutModule("Cleared all open/pending highlight events and compacted the journal.");
        } else {
            PutModule("Cleared in-memory events, but journal compaction failed.");
        }
    }
};

template<> void TModInfo<CHighlightCtx>(CModInfo& Info) {
    Info.SetWikiPage("highlightctx");
    Info.SetHasArgs(true);
    Info.SetDescription(
        "Detached-only highlight context capture with independent live history, durable active-event journaling, native timestamp replay into *highlightctx when supported, channel and nick/hostmask exclusions, and ignore_drop integration modes off/on/auto."
    );
    Info.AddType(CModInfo::NetworkModule);
}

NETWORKMODULEDEFS(CHighlightCtx, "Detached-only highlight context capture with durable active-event journaling")