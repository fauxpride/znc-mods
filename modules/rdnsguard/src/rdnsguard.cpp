/*
 * rdnsguard.cpp - ZNC network module.
 *
 * Version: 1.1.0 (RDNSGUARD_VERSION below; also shown by 'Version', 'Help'
 *                 and in the module description).
 *
 * Drops an IRC connection before registration completes when the server
 * reports that it could not resolve the bouncer's hostname, and lets ZNC
 * reconnect, so the network is joined through a server that does resolve it.
 *
 * How it decides
 *   Every IRC server line reaches OnRawMessage() before ZNC's own handling.
 *   While the connection is not yet registered (no 001 processed), a NOTICE
 *   whose text matches a "fail" pattern (for example ircu's
 *   "*** Couldn't look up your hostname") makes the module send QUIT and
 *   close the socket. The line, and anything after it, is halted, so ZNC never
 *   registers on that server: no channel joins, no perform. ZNC then
 *   reconnects as after any disconnect, to the next server in the list; for a
 *   round-robin name, ZNC picks a random address from the DNS answer on
 *   every connect.
 *
 *   Some servers send no hostname notice at all: IRCnet's ircd 2.11 is one.
 *   When no notice has given a verdict by 001 and the 001 text ends with this
 *   nick's "nick!user@host" (RFC 2812's "Welcome to the Internet Relay
 *   Network nick!user@host", also sent by recent ircd-hybrid, UnrealIRCd and
 *   InspIRCd), the host decides (CheckWelcome, default on): an IP address
 *   means the server did not resolve the hostname, so the connection is
 *   dropped right there and 001 is halted; a name counts as resolved.
 *
 * Safeguards
 *   - MaxRetries consecutive drops (default 5, 0 = no limit); then the next
 *     connection is accepted whatever the server says. The count resets when
 *     a connection completes registration.
 *   - RetryDelay (default 45 s, 0 = off): after a drop, a new connection to a
 *     server with the same name is held back (OnIRCConnecting returns HALT)
 *     until that many seconds have passed since that name's last drop; each
 *     dropped name is remembered until a connection registers. Measured on the
 *     monotonic clock (sub-second precision, immune to wall-clock steps).
 *     ircu, which runs Undernet, counts every connection from an address,
 *     registered or not, and refuses the fourth one made within 40 seconds
 *     of the previous ("throttled"); each refused attempt restarts that
 *     clock. ZNC's default ServerThrottle of 30 s alone would keep a
 *     single-address server throttled for good.
 *   - Only notices received before registration count, when only the server
 *     can send them; nothing another IRC user sends can trigger a drop.
 *   - RequireFound (default off): a connection whose server reached 001
 *     without any verdict (no recognised notice, and no host in the welcome
 *     or CheckWelcome off) is also dropped.
 *
 * Commands: Help, Version, Status, Enable, Disable, MaxRetries, RetryDelay,
 *           RequireFound, CheckWelcome, Patterns, AddPattern, DelPattern,
 *           History.
 *
 * NV keys:  enabled, maxretries, retrydelay, requirefound, checkwelcome,
 *           pattern.<n>
 *           ("fail <mask>" or "ok <mask>").
 *
 * Build with rdnsguard.ver, so that the module exports nothing but
 * ZNCModuleEntry:
 *   LDFLAGS="-Wl,--version-script=$PWD/rdnsguard.ver" znc-buildmod rdnsguard.cpp
 * ZNC opens modules with RTLD_GLOBAL, so a module loaded later would
 * otherwise resolve template code from ZNC's headers to this module's
 * exported copy, and glibc could then never unload it: `/znc updatemod`
 * would report "Done" and keep running the old code. A plain
 * `znc-buildmod rdnsguard.cpp` also works, with that limitation.
 * Everything module-private is in an anonymous namespace and there are no
 * function-local statics in inline functions, so the object carries no
 * STB_GNU_UNIQUE symbol either (that would block unloading the same way).
 */

#include <znc/IRCNetwork.h>
#include <znc/IRCSock.h>
#include <znc/Message.h>
#include <znc/Modules.h>
#include <znc/Server.h>
#include <znc/User.h>
#include <znc/Utils.h>

#include <arpa/inet.h>

#include <algorithm>
#include <chrono>
#include <ctime>
#include <deque>
#include <utility>
#include <vector>

#define RDNSGUARD_VERSION "1.1.0"

namespace {

// Wildcard masks (* and ?), matched case-insensitively against the text of a
// pre-registration NOTICE. Sources checked: ircu2 (Undernet) s_auth.c,
// ircd-hybrid lookup.c, solanum authd/providers/rdns.c, bahamut struct.h and
// s_bsd.c, UnrealIRCd h.h, InspIRCd core/hostname_lookup.cpp.
const char* const kBuiltinFail[] = {
    "*Couldn't look up your hostname*",                  // ircu, hybrid, solanum, ratbox, bahamut
    "*Couldn't resolve your hostname*",                  // UnrealIRCd
    "*Could not resolve your hostname*",                 // InspIRCd
    "*Your forward and reverse DNS do not match*",       // ircu, hybrid, bahamut
    "*Invalid hostname*",                                // ircu
    "*Your hostname is too long*",                       // hybrid, solanum
    "*Your hostname contains illegal characters*",       // hybrid
};
const char* const kBuiltinOk[] = {
    "*Found your hostname*",  // all of the above
};

const unsigned int kDefaultMaxRetries = 5;
const unsigned int kMaxRetriesLimit = 1000;
const unsigned int kDefaultRetryDelay = 45;  // seconds
const unsigned int kRetryDelayLimit = 3600;
const size_t kHistoryMax = 20;
const size_t kMaxPatterns = 50;
const size_t kMaxPatternLen = 200;
const size_t kMinPatternLiterals = 4;
const size_t kMaxEchoLen = 200;

// RetryDelay is measured on the monotonic clock: time() has whole-second
// resolution (1.0.0 could end the hold up to a second early) and follows
// wall-clock steps (a step back would have stretched the hold by its size).
using Clock = std::chrono::steady_clock;

enum class Verdict { Unknown, Found, Failed };
enum class Why { NotResolved, WelcomeIP, NoVerdict };

struct Pattern {
    bool bFail;
    CString sMask;
};

// Strict unsigned decimal: digits only, no sign, no spaces, within uMax.
bool ParseUInt(const CString& s, unsigned int uMax, unsigned int& uOut) {
    if (s.empty() || s.size() > 10) return false;
    unsigned long long u = 0;
    for (char c : s) {
        if (c < '0' || c > '9') return false;
        u = u * 10 + static_cast<unsigned long long>(c - '0');
    }
    if (u > uMax) return false;
    uOut = static_cast<unsigned int>(u);
    return true;
}

// Server text echoed back to the user: control characters shown as '?', and
// capped in length, so a hostile server cannot format or flood the output.
CString Printable(const CString& s) {
    CString sOut;
    for (char c : s) {
        unsigned char u = static_cast<unsigned char>(c);
        sOut += (u < 0x20 || u == 0x7f) ? '?' : c;
        if (sOut.size() >= kMaxEchoLen) {
            sOut += "...";
            break;
        }
    }
    return sOut;
}

// True if s is an IPv4 or IPv6 address literal. inet_pton also takes the
// uncompressed IPv6 forms ircd 2.11 writes ("0:0:0:0:0:0:0:1").
bool IsIPLiteral(const CString& s) {
    unsigned char aBuf[16];
    return inet_pton(AF_INET, s.c_str(), aBuf) == 1 || inet_pton(AF_INET6, s.c_str(), aBuf) == 1;
}

// The host of the "nick!user@host" that ends a 001 text, when that mask is
// this connection's own nick (the 001 target); false otherwise.
bool WelcomeHost(const CMessage& Msg, CString& sHost) {
    const VCString& vsParams = Msg.GetParams();
    if (vsParams.size() < 2) return false;
    CString sText = vsParams.back().TrimRight_n(" ");
    const size_t uSpace = sText.rfind(' ');
    const CString sMask = uSpace == CString::npos ? sText : sText.substr(uSpace + 1);
    const size_t uBang = sMask.find('!');
    const size_t uAt = sMask.rfind('@');
    if (uBang == CString::npos || uAt == CString::npos || uAt < uBang) return false;
    if (uBang == 0 || !CString(sMask.substr(0, uBang)).Equals(vsParams[0])) return false;
    sHost = sMask.substr(uAt + 1);
    return !sHost.empty();
}

class CRdnsGuard : public CModule {
  public:
    MODCONSTRUCTOR(CRdnsGuard) {
        AddCommand("Help", t_d("[filter]"),
                   t_d("Show the version and the commands, or those matching a filter"),
                   [this](const CString& sLine) { CmdHelp(sLine); });
        AddCommand("Version", "", t_d("Show the module version"),
                   [this](const CString&) { PutModule("rdnsguard version " RDNSGUARD_VERSION); });
        AddCommand("Status", "", t_d("Show the settings and the current connection"),
                   [this](const CString&) { CmdStatus(); });
        AddCommand("Enable", "", t_d("Start checking connections (the default)"),
                   [this](const CString&) { CmdEnable(true); });
        AddCommand("Disable", "", t_d("Stop checking connections; settings are kept"),
                   [this](const CString&) { CmdEnable(false); });
        AddCommand("MaxRetries", t_d("[count]"),
                   t_d("Show or set how many drops in a row before a connection is accepted anyway (0 = no limit)"),
                   [this](const CString& sLine) { CmdMaxRetries(sLine); });
        AddCommand("RetryDelay", t_d("[seconds]"),
                   t_d("Show or set the minimum wait between a drop and the next attempt on the same server (0 = off)"),
                   [this](const CString& sLine) { CmdRetryDelay(sLine); });
        AddCommand("RequireFound", t_d("[on|off]"),
                   t_d("Show or set whether a server must confirm your hostname before 001"),
                   [this](const CString& sLine) { CmdRequireFound(sLine); });
        AddCommand("CheckWelcome", t_d("[on|off]"),
                   t_d("Show or set whether the host in the 001 welcome decides when no notice did"),
                   [this](const CString& sLine) { CmdCheckWelcome(sLine); });
        AddCommand("Patterns", "", t_d("List the notice patterns, built-in and your own"),
                   [this](const CString&) { CmdPatterns(); });
        AddCommand("AddPattern", t_d("<fail|ok> <mask>"),
                   t_d("Add a wildcard mask for a server notice that means failure or success"),
                   [this](const CString& sLine) { CmdAddPattern(sLine); });
        AddCommand("DelPattern", t_d("<number>"),
                   t_d("Delete one of your own patterns, by its number in Patterns"),
                   [this](const CString& sLine) { CmdDelPattern(sLine); });
        AddCommand("History", "", t_d("Show the last drops and decisions"),
                   [this](const CString&) { CmdHistory(); });
    }

    bool OnLoad(const CString& sArgs, CString& sMessage) override {
        LoadSettings();
        if (!sArgs.Trim_n().empty()) {
            sMessage = "rdnsguard takes no arguments; they were ignored. Use the module's commands.";
        }
        return true;
    }

    EModRet OnIRCConnecting(CIRCSock* pSock) override {
        // Hold back a reconnect to a server name dropped in this episode until
        // RetryDelay has passed since that name's last drop. Every dropped
        // name is tracked, not only the latest: with several names in the
        // server list, ZNC cycles back to an earlier one after ServerThrottle
        // (30 s by default), sooner than ircu's 40 s reconnect window.
        // ZNC deletes the socket and queues the network again; it reports
        // "Some module aborted the connection attempt" each time.
        if (m_bEnabled && m_uRetries > 0 && m_uRetryDelay > 0 && !m_vHolds.empty()) {
            CServer* pServer = GetNetwork() ? GetNetwork()->GetCurrentServer() : nullptr;
            Hold* pHold = pServer ? FindHold(pServer->GetName()) : nullptr;
            if (pHold) {
                const Clock::time_point tNow = Clock::now();
                const Clock::time_point tUntil = pHold->tDropped + std::chrono::seconds(m_uRetryDelay);
                if (tNow < tUntil) {
                    if (!pHold->bAnnounced) {
                        pHold->bAnnounced = true;
                        // Rounded up, so the message never understates the wait.
                        const long long iLeft = static_cast<long long>(
                            std::chrono::ceil<std::chrono::seconds>(tUntil - tNow).count());
                        PutModule("Waiting " + CString(iLeft) + " more second(s) before reconnecting to " +
                                  pServer->GetName() + " (RetryDelay).");
                    }
                    return HALT;
                }
            }
        }
        BeginConnection(pSock);
        return CONTINUE;
    }

    void OnIRCConnectionError(CIRCSock* pSock) override {
        if (pSock == m_pSock) m_pSock = nullptr;
    }

    void OnIRCDisconnected() override { m_pSock = nullptr; }

    void OnIRCConnected() override {
        // A connection completed registration: the episode of retries ends.
        if (m_uRetries > 0 && m_eVerdict == Verdict::Found) {
            PutModule("Connected to " + Where() + ", which resolved your hostname, after " +
                      CString(m_uRetries) + (m_uRetries == 1 ? " drop." : " drops."));
            Remember("connected to " + Where() + " after " + CString(m_uRetries) +
                     " drop(s); hostname resolved");
        }
        m_uRetries = 0;
        m_vHolds.clear();
    }

    EModRet OnRawMessage(CMessage& Msg) override {
        CIRCNetwork* pNetwork = GetNetwork();
        CIRCSock* pSock = pNetwork ? pNetwork->GetIRCSock() : nullptr;
        if (!pSock) return CONTINUE;
        // Normally set by OnIRCConnecting; this also covers a module loaded
        // while a connection is already registering.
        if (pSock != m_pSock) BeginConnection(pSock);
        if (m_bDropping) return HALT;
        if (pSock->IsAuthed() || !m_bEnabled) return CONTINUE;

        // Pre-registration lines come from the server. Its name, when the
        // server uses a prefix at all (ircu's AUTH notices do not), helps
        // tell round-robin members apart in the output.
        const CString sPrefix = Msg.GetNick().GetNickMask();
        if (m_sServerName.empty() && !sPrefix.empty() && sPrefix.find('!') == CString::npos) {
            m_sServerName = Printable(sPrefix);
        }

        if (m_sRemoteIP.empty()) m_sRemoteIP = pSock->GetRemoteIP();

        if (Msg.GetCommand().Equals("NOTICE") && !Msg.GetParams().empty()) {
            const CString& sText = Msg.GetParams().back();
            Verdict v = Classify(sText);
            if (v == Verdict::Failed) {
                m_eVerdict = Verdict::Failed;
                m_sVerdictText = Printable(sText);
                if (Drop(pSock, Why::NotResolved, m_sVerdictText)) return HALT;
            } else if (v == Verdict::Found && m_eVerdict == Verdict::Unknown) {
                m_eVerdict = Verdict::Found;
                m_sVerdictText = Printable(sText);
            }
        } else if (Msg.GetCommand() == "001") {
            CString sHost;
            if (m_bCheckWelcome && m_eVerdict == Verdict::Unknown && WelcomeHost(Msg, sHost)) {
                m_bFromWelcome = true;
                m_sVerdictText = Printable(sHost);
                if (IsIPLiteral(sHost)) {
                    m_eVerdict = Verdict::Failed;
                    if (Drop(pSock, Why::WelcomeIP, m_sVerdictText)) return HALT;
                } else {
                    m_eVerdict = Verdict::Found;
                }
            }
            if (m_bRequireFound && m_eVerdict == Verdict::Unknown &&
                Drop(pSock, Why::NoVerdict, "")) {
                return HALT;
            }
        }
        return CONTINUE;
    }

  private:
    // ------------------------------------------------------------ settings
    bool m_bEnabled = true;
    unsigned int m_uMaxRetries = kDefaultMaxRetries;
    unsigned int m_uRetryDelay = kDefaultRetryDelay;
    bool m_bRequireFound = false;
    bool m_bCheckWelcome = true;
    std::vector<Pattern> m_vPatterns;  // the user's own, in Patterns order

    // ------------------------------------------- the connection being made
    CIRCSock* m_pSock = nullptr;
    Verdict m_eVerdict = Verdict::Unknown;
    CString m_sVerdictText;    // the notice, or the welcome's host
    bool m_bFromWelcome = false;  // the verdict came from the 001 welcome
    CString m_sServerName;
    CString m_sRemoteIP;
    CString m_sServer;  // "host:port" from the network's server list
    bool m_bDropping = false;
    bool m_bGaveUp = false;

    // ------------------------------------------------ across connections
    unsigned int m_uRetries = 0;  // drops in a row
    struct Hold {
        CString sName;                 // server name as in the server list
        Clock::time_point tDropped{};  // its last drop (monotonic)
        bool bAnnounced = false;       // "Waiting ..." already shown for it
    };
    // One entry per server name dropped in this episode; cleared when a
    // connection registers. A vector, not a std::map: the list is as short as
    // the server list, and std::map would bring in an STB_GNU_UNIQUE symbol
    // (std::piecewise_construct).
    std::vector<Hold> m_vHolds;

    Hold* FindHold(const CString& sName) {
        for (Hold& h : m_vHolds)
            if (h.sName.Equals(sName)) return &h;
        return nullptr;
    }

    std::deque<CString> m_dHistory;

    void BeginConnection(CIRCSock* pSock) {
        m_pSock = pSock;
        m_eVerdict = Verdict::Unknown;
        m_sVerdictText.clear();
        m_bFromWelcome = false;
        m_sServerName.clear();
        m_sRemoteIP.clear();
        m_bDropping = false;
        m_bGaveUp = false;
        CServer* pServer = GetNetwork() ? GetNetwork()->GetCurrentServer() : nullptr;
        m_sServer = pServer ? pServer->GetName() + ":" + (pServer->IsSSL() ? "+" : "") +
                                  CString(pServer->GetPort())
                            : CString("?");
    }

    CString Where() const {
        CString s = m_sServer;
        CString sDetail = m_sRemoteIP;
        if (!m_sServerName.empty()) sDetail += (sDetail.empty() ? "" : ", ") + m_sServerName;
        if (!sDetail.empty()) s += " (" + sDetail + ")";
        return s;
    }

    Verdict Classify(const CString& sText) const {
        for (const char* p : kBuiltinFail)
            if (sText.WildCmp(p, CString::CaseInsensitive)) return Verdict::Failed;
        for (const Pattern& p : m_vPatterns)
            if (p.bFail && sText.WildCmp(p.sMask, CString::CaseInsensitive)) return Verdict::Failed;
        for (const char* p : kBuiltinOk)
            if (sText.WildCmp(p, CString::CaseInsensitive)) return Verdict::Found;
        for (const Pattern& p : m_vPatterns)
            if (!p.bFail && sText.WildCmp(p.sMask, CString::CaseInsensitive)) return Verdict::Found;
        return Verdict::Unknown;
    }

    // Returns true if the connection is being dropped, false if the retry
    // limit says to accept it.
    bool Drop(CIRCSock* pSock, Why eWhy, const CString& sText) {
        CString sReason;
        switch (eWhy) {
            case Why::NotResolved:
                sReason = "the server could not resolve your hostname (\"" + sText + "\")";
                break;
            case Why::WelcomeIP:
                sReason = "the server's welcome (001) shows your IP address " + sText + " instead of a hostname";
                break;
            case Why::NoVerdict:
                sReason = "the server sent 001 without confirming your hostname (RequireFound is on)";
                break;
        }

        if (m_uMaxRetries > 0 && m_uRetries >= m_uMaxRetries) {
            if (!m_bGaveUp) {
                m_bGaveUp = true;
                PutModule("Not dropping " + Where() + ": " + sReason + ", but " +
                          CString(m_uRetries) + " drops in a row reached MaxRetries; accepting this connection.");
                Remember("accepted " + Where() + " after " + CString(m_uRetries) + " drop(s): " + sReason);
            }
            return false;
        }

        ++m_uRetries;
        m_bDropping = true;
        CServer* pServer = GetNetwork() ? GetNetwork()->GetCurrentServer() : nullptr;
        if (pServer) {
            Hold* pHold = FindHold(pServer->GetName());
            if (!pHold) {
                m_vHolds.push_back(Hold{pServer->GetName(), Clock::time_point{}, false});
                pHold = &m_vHolds.back();
            }
            pHold->tDropped = Clock::now();
            pHold->bAnnounced = false;
        }

        CString sCount = m_uMaxRetries > 0
                             ? "drop " + CString(m_uRetries) + " of " + CString(m_uMaxRetries)
                             : "drop " + CString(m_uRetries) + ", no limit";
        PutModule("Dropped " + Where() + " before registering: " + sReason + ". Reconnecting (" +
                  sCount + ").");
        Remember("dropped " + Where() + ": " + sReason + " (" + sCount + ")");

        if (!pSock->IsClosed()) {
            pSock->PutIRCRaw("QUIT :Server did not resolve my hostname; reconnecting");
            pSock->Close(Csock::CLT_AFTERWRITE);
        }
        return true;
    }

    void Remember(const CString& sWhat) {
        CString sTZ = GetUser() ? GetUser()->GetTimezone() : CString();
        m_dHistory.push_back(CUtils::FormatTime(time(nullptr), "%Y-%m-%d %H:%M:%S", sTZ) + "  " + sWhat);
        while (m_dHistory.size() > kHistoryMax) m_dHistory.pop_front();
    }

    // ------------------------------------------------------------ storage
    void LoadSettings() {
        m_bEnabled = GetNV("enabled") != "0";
        unsigned int u = 0;
        m_uMaxRetries = ParseUInt(GetNV("maxretries"), kMaxRetriesLimit, u) ? u : kDefaultMaxRetries;
        m_uRetryDelay = ParseUInt(GetNV("retrydelay"), kRetryDelayLimit, u) ? u : kDefaultRetryDelay;
        m_bRequireFound = GetNV("requirefound") == "1";
        m_bCheckWelcome = GetNV("checkwelcome") != "0";

        std::vector<std::pair<unsigned int, Pattern>> v;
        for (MCString::iterator it = BeginNV(); it != EndNV(); ++it) {
            if (!it->first.StartsWith("pattern.")) continue;
            unsigned int n = 0;
            if (!ParseUInt(it->first.substr(8), 0xFFFFFFFFu, n)) continue;
            CString sKind = it->second.Token(0);
            CString sMask = it->second.Token(1, true);
            if ((sKind != "fail" && sKind != "ok") || !ValidMask(sMask)) continue;
            v.push_back({n, Pattern{sKind == "fail", sMask}});
        }
        std::sort(v.begin(), v.end(),
                  [](const std::pair<unsigned int, Pattern>& a,
                     const std::pair<unsigned int, Pattern>& b) { return a.first < b.first; });
        m_vPatterns.clear();
        for (const auto& p : v) {
            if (m_vPatterns.size() >= kMaxPatterns) break;
            m_vPatterns.push_back(p.second);
        }
    }

    void SavePatterns() {
        VCString vsKeys;
        for (MCString::iterator it = BeginNV(); it != EndNV(); ++it)
            if (it->first.StartsWith("pattern.")) vsKeys.push_back(it->first);
        for (const CString& k : vsKeys) DelNV(k, false);
        for (size_t i = 0; i < m_vPatterns.size(); ++i)
            SetNV("pattern." + CString(i),
                  CString(m_vPatterns[i].bFail ? "fail " : "ok ") + m_vPatterns[i].sMask, false);
        SaveRegistry();
    }

    static bool ValidMask(const CString& sMask) {
        if (sMask.empty() || sMask.size() > kMaxPatternLen) return false;
        size_t uLiterals = 0;
        for (char c : sMask) {
            unsigned char u = static_cast<unsigned char>(c);
            if (u < 0x20 || u == 0x7f) return false;
            if (c != '*' && c != '?') ++uLiterals;
        }
        return uLiterals >= kMinPatternLiterals;
    }

    // ------------------------------------------------------------ commands
    void CmdHelp(const CString& sLine) {
        PutModule("rdnsguard " RDNSGUARD_VERSION
                  ": drops a connection before registration when the server could not resolve your "
                  "hostname, and reconnects.");
        HandleHelpCommand(sLine);
    }

    void CmdStatus() {
        PutModule(CString("Checking: ") + (m_bEnabled ? "enabled" : "disabled"));
        PutModule("MaxRetries: " + (m_uMaxRetries ? CString(m_uMaxRetries) : CString("0 (no limit)")) +
                  "; drops in a row so far: " + CString(m_uRetries));
        PutModule("RetryDelay: " + (m_uRetryDelay ? CString(m_uRetryDelay) + " second(s)" : CString("0 (off)")));
        PutModule(CString("RequireFound: ") + (m_bRequireFound ? "on" : "off"));
        PutModule(CString("CheckWelcome: ") + (m_bCheckWelcome ? "on" : "off"));

        CIRCSock* pSock = GetNetwork() ? GetNetwork()->GetIRCSock() : nullptr;
        if (!pSock || pSock != m_pSock) {
            PutModule("Connection: none");
        } else {
            CString sState = pSock->IsAuthed() ? "registered" : "registering";
            if (m_bDropping) sState = "being dropped";
            CString sVerdict = m_eVerdict == Verdict::Found    ? "hostname resolved"
                               : m_eVerdict == Verdict::Failed ? "hostname NOT resolved"
                                                               : "no hostname notice seen";
            if (m_bFromWelcome)
                sVerdict += " (the welcome shows " + m_sVerdictText + ")";
            else if (!m_sVerdictText.empty())
                sVerdict += " (\"" + m_sVerdictText + "\")";
            if (m_bGaveUp) sVerdict += "; accepted because MaxRetries was reached";
            PutModule("Connection: " + Where() + ", " + sState + ", " + sVerdict);
        }
    }

    void CmdEnable(bool bOn) {
        m_bEnabled = bOn;
        SetNV("enabled", bOn ? "1" : "0");
        PutModule(bOn ? "Enabled: connections are checked." : "Disabled: connections are not checked.");
    }

    void CmdMaxRetries(const CString& sLine) {
        CString sArg = sLine.Token(1);
        unsigned int u = 0;
        if (sArg.empty()) {
            // fall through to the report
        } else if (!sLine.Token(2).empty() || !ParseUInt(sArg, kMaxRetriesLimit, u)) {
            PutModule("Usage: MaxRetries [count], a whole number from 0 to " +
                      CString(kMaxRetriesLimit) + " (0 = no limit)");
            return;
        } else {
            m_uMaxRetries = u;
            SetNV("maxretries", CString(u));
        }
        PutModule("MaxRetries: " + (m_uMaxRetries ? CString(m_uMaxRetries) : CString("0 (no limit)")));
    }

    void CmdRetryDelay(const CString& sLine) {
        CString sArg = sLine.Token(1);
        unsigned int u = 0;
        if (sArg.empty()) {
            // fall through to the report
        } else if (!sLine.Token(2).empty() || !ParseUInt(sArg, kRetryDelayLimit, u)) {
            PutModule("Usage: RetryDelay [seconds], a whole number from 0 to " +
                      CString(kRetryDelayLimit) + " (0 = off)");
            return;
        } else {
            m_uRetryDelay = u;
            SetNV("retrydelay", CString(u));
        }
        PutModule("RetryDelay: " + (m_uRetryDelay ? CString(m_uRetryDelay) + " second(s)" : CString("0 (off)")));
    }

    void CmdRequireFound(const CString& sLine) {
        CString sArg = sLine.Token(1).AsLower();
        if (sArg.empty()) {
            // fall through to the report
        } else if (!sLine.Token(2).empty() || (sArg != "on" && sArg != "off")) {
            PutModule("Usage: RequireFound [on|off]");
            return;
        } else {
            m_bRequireFound = sArg == "on";
            SetNV("requirefound", m_bRequireFound ? "1" : "0");
        }
        PutModule(CString("RequireFound: ") + (m_bRequireFound ? "on" : "off"));
    }

    void CmdCheckWelcome(const CString& sLine) {
        CString sArg = sLine.Token(1).AsLower();
        if (sArg.empty()) {
            // fall through to the report
        } else if (!sLine.Token(2).empty() || (sArg != "on" && sArg != "off")) {
            PutModule("Usage: CheckWelcome [on|off]");
            return;
        } else {
            m_bCheckWelcome = sArg == "on";
            SetNV("checkwelcome", m_bCheckWelcome ? "1" : "0");
        }
        PutModule(CString("CheckWelcome: ") + (m_bCheckWelcome ? "on" : "off"));
    }

    void CmdPatterns() {
        PutModule("Built-in, failure:");
        for (const char* p : kBuiltinFail) PutModule("  " + CString(p));
        PutModule("Built-in, success:");
        for (const char* p : kBuiltinOk) PutModule("  " + CString(p));
        if (m_vPatterns.empty()) {
            PutModule("Your own: none");
            return;
        }
        PutModule("Your own:");
        for (size_t i = 0; i < m_vPatterns.size(); ++i)
            PutModule("  " + CString(i + 1) + ". " + (m_vPatterns[i].bFail ? "fail " : "ok   ") +
                      m_vPatterns[i].sMask);
    }

    void CmdAddPattern(const CString& sLine) {
        CString sKind = sLine.Token(1).AsLower();
        CString sMask = sLine.Token(2, true).Trim_n();
        if ((sKind != "fail" && sKind != "ok") || sMask.empty()) {
            PutModule("Usage: AddPattern <fail|ok> <mask>");
            return;
        }
        if (!ValidMask(sMask)) {
            PutModule("Rejected: a mask needs at least " + CString(kMinPatternLiterals) +
                      " characters other than * and ?, at most " + CString(kMaxPatternLen) +
                      " characters, and no control characters.");
            return;
        }
        if (m_vPatterns.size() >= kMaxPatterns) {
            PutModule("Rejected: you already have " + CString(kMaxPatterns) + " patterns.");
            return;
        }
        for (const Pattern& p : m_vPatterns) {
            if (p.bFail == (sKind == "fail") && p.sMask.Equals(sMask)) {
                PutModule("That pattern is already in the list.");
                return;
            }
        }
        m_vPatterns.push_back(Pattern{sKind == "fail", sMask});
        SavePatterns();
        PutModule("Added " + CString(m_vPatterns.size()) + ". " + sKind + " " + sMask);
    }

    void CmdDelPattern(const CString& sLine) {
        unsigned int n = 0;
        if (!sLine.Token(2).empty() || !ParseUInt(sLine.Token(1), kMaxPatterns, n) || n == 0) {
            PutModule("Usage: DelPattern <number>, as shown by Patterns");
            return;
        }
        if (n > m_vPatterns.size()) {
            PutModule("No pattern " + CString(n) + "; you have " + CString(m_vPatterns.size()) + ".");
            return;
        }
        Pattern p = m_vPatterns[n - 1];
        m_vPatterns.erase(m_vPatterns.begin() + (n - 1));
        SavePatterns();
        PutModule("Deleted " + CString(n) + ". " + (p.bFail ? "fail " : "ok ") + p.sMask);
    }

    void CmdHistory() {
        if (m_dHistory.empty()) {
            PutModule("No drops or decisions since the module was loaded.");
            return;
        }
        for (const CString& s : m_dHistory) PutModule(s);
    }
};

}  // namespace

NETWORKMODULEDEFS(CRdnsGuard,
                  "Drops a connection before registration when the server could not resolve "
                  "your hostname, then reconnects. v" RDNSGUARD_VERSION)
