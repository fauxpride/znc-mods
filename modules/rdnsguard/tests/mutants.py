#!/usr/bin/env python3
"""Mutation check for the rdnsguard suite: builds deliberately broken copies
of ../src/rdnsguard.cpp and confirms that the scenario aimed at each one fails.

Each mutant is one exact text replacement in the source. The script refuses
to run if a replacement no longer matches exactly once, so a source change
that invalidates a mutant is noticed rather than silently skipped.

usage: ZNC_BIN=/path/znc [BUILDMOD=znc-buildmod] [WORK=/tmp/rdnsguard-mutants] python3 mutants.py [name ...]
Exit status is non-zero if any mutant survives or fails to build.
"""
import os
import shutil
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
SRC_PATH = os.path.join(HERE, "..", "src", "rdnsguard.cpp")
WORK = os.environ.get("WORK", "/tmp/rdnsguard-mutants")
BUILDMOD = os.environ.get("BUILDMOD", "znc-buildmod")

# (name, original text, replacement, scenario that must fail)
MUTANTS = [
    ("no-halt-on-drop",
     "if (Drop(pSock, Why::NotResolved, m_sVerdictText)) return HALT;",
     "Drop(pSock, Why::NotResolved, m_sVerdictText);", "basic"),
    ("close-without-quit",
     'pSock->PutIRCRaw("QUIT :Server did not resolve my hostname; reconnecting");', "", "basic"),
    ("ignore-authed",
     "if (pSock->IsAuthed() || !m_bEnabled) return CONTINUE;",
     "if (!m_bEnabled) return CONTINUE;", "post_registration"),
    ("no-retry-cap",
     "if (m_uMaxRetries > 0 && m_uRetries >= m_uMaxRetries) {", "if (false) {", "max_retries"),
    ("off-by-one-cap", "m_uRetries >= m_uMaxRetries", "m_uRetries > m_uMaxRetries", "max_retries"),
    ("no-episode-reset", "        m_uRetries = 0;\n        m_vHolds.clear();\n    }",
     "        m_vHolds.clear();\n    }", "max_retries"),
    ("giveup-still-drops",
     "            return false;\n        }\n\n        ++m_uRetries;",
     "        }\n\n        ++m_uRetries;", "max_retries"),
    ("ok-before-fail",
     "for (const char* p : kBuiltinFail)\n            if (sText.WildCmp(p, CString::CaseInsensitive)) return Verdict::Failed;\n"
     "        for (const Pattern& p : m_vPatterns)\n            if (p.bFail",
     "for (const Pattern& p : m_vPatterns)\n            if (!p.bFail && sText.WildCmp(p.sMask, CString::CaseInsensitive)) "
     "return Verdict::Found;\n        for (const char* p : kBuiltinFail)\n            if (sText.WildCmp(p, "
     "CString::CaseInsensitive)) return Verdict::Failed;\n        for (const Pattern& p : m_vPatterns)\n            if (p.bFail",
     "patterns"),
    ("case-sensitive",
     "if (sText.WildCmp(p, CString::CaseInsensitive)) return Verdict::Failed;",
     "if (sText.WildCmp(p, CString::CaseSensitive)) return Verdict::Failed;", "texts"),
    ("requirefound-ignored", "if (m_bRequireFound && m_eVerdict", "if (false && m_eVerdict", "require_found"),
    ("no-printable",
     "m_sVerdictText = Printable(sText);\n                if (Drop",
     "m_sVerdictText = sText;\n                if (Drop", "hostile_text"),
    ("enabled-ignored",
     "if (pSock->IsAuthed() || !m_bEnabled) return CONTINUE;",
     "if (pSock->IsAuthed()) return CONTINUE;", "disabled"),
    ("no-pointer-fallback", "        if (pSock != m_pSock) BeginConnection(pSock);", "", "load_mid_registration"),
    ("hold-ignored", "                if (tNow < tUntil) {", "                if (false) {", "retry_delay"),
    ("hold-any-name",
     "Hold* pHold = pServer ? FindHold(pServer->GetName()) : nullptr;",
     "Hold* pHold = m_vHolds.empty() ? nullptr : &m_vHolds.front();", "retry_delay"),
    ("hold-last-name-only",
     "            Hold* pHold = FindHold(pServer->GetName());",
     "            m_vHolds.clear();\n            Hold* pHold = nullptr;",
     "retry_delay"),
    ("hold-when-disabled",
     "if (m_bEnabled && m_uRetries > 0 && m_uRetryDelay > 0",
     "if (m_uRetries > 0 && m_uRetryDelay > 0", "retry_delay"),
    ("hold-whole-seconds",
     "            pHold->tDropped = Clock::now();",
     "            pHold->tDropped = std::chrono::floor<std::chrono::seconds>(Clock::now());", "retry_delay"),
    ("welcome-ignored",
     "if (m_bCheckWelcome && m_eVerdict == Verdict::Unknown && WelcomeHost(Msg, sHost)) {",
     "if (false) {", "welcome_texts"),
    ("welcome-overrides-notice",
     "if (m_bCheckWelcome && m_eVerdict == Verdict::Unknown && WelcomeHost(Msg, sHost)) {",
     "if (m_bCheckWelcome && WelcomeHost(Msg, sHost)) {", "welcome"),
    ("welcome-no-halt",
     "if (Drop(pSock, Why::WelcomeIP, m_sVerdictText)) return HALT;",
     "Drop(pSock, Why::WelcomeIP, m_sVerdictText);", "welcome"),
    ("welcome-any-nick",
     "if (uBang == 0 || !CString(sMask.substr(0, uBang)).Equals(vsParams[0])) return false;",
     "if (uBang == 0) return false;", "welcome_texts"),
    ("welcome-ipv4-only",
     " || inet_pton(AF_INET6, s.c_str(), aBuf) == 1;", ";", "welcome_texts"),
    ("welcome-name-not-found",
     "                } else {\n                    m_eVerdict = Verdict::Found;\n                }",
     "                }", "welcome"),
    ("checkwelcome-ignored",
     "if (m_bCheckWelcome && m_eVerdict == Verdict::Unknown",
     "if (m_eVerdict == Verdict::Unknown", "welcome"),
    ("checkwelcome-not-loaded",
     'm_bCheckWelcome = GetNV("checkwelcome") != "0";', "m_bCheckWelcome = true;", "welcome"),
    ("welcome-no-printable",
     "m_sVerdictText = Printable(sHost);", "m_sVerdictText = sHost;", "welcome"),
    ("persist-patterns-broken",
     'SetNV("pattern." + CString(i),', 'SetNV("pattern." + CString(i + 1000000),', "patterns"),
]


def main():
    only = set(sys.argv[1:])
    src = open(SRC_PATH).read()
    for name, old, _, _ in MUTANTS:
        if src.count(old) != 1:
            raise SystemExit("mutant %s: text matches %d times; update mutants.py" % (name, src.count(old)))
    shutil.rmtree(WORK, ignore_errors=True)
    failures = 0
    for name, old, new, scn in MUTANTS:
        if only and name not in only:
            continue
        d = os.path.join(WORK, name)
        os.makedirs(d)
        with open(os.path.join(d, "rdnsguard.cpp"), "w") as f:
            f.write(src.replace(old, new))
        b = subprocess.run([BUILDMOD, "rdnsguard.cpp"], cwd=d, capture_output=True, text=True)
        if b.returncode != 0:
            print("%-24s BUILD FAILED" % name)
            failures += 1
            continue
        env = dict(os.environ, NEW=os.path.join(d, "rdnsguard.so"), HX_ROOT=os.path.join(d, "hx"))
        r = subprocess.run([sys.executable, os.path.join(HERE, "suite.py"), scn], env=env,
                           capture_output=True, text=True, timeout=600)
        last = (r.stdout.strip().splitlines() or ["(no output)"])[-1]
        caught = r.returncode != 0
        failures += 0 if caught else 1
        print("%-24s %s  [%s] %s" % (name, "caught  " if caught else "SURVIVED", scn, last))
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
