"""Turns the interesting lines of build.log into GitHub annotations (readable without logs access)."""
import re
import sys

title = sys.argv[1] if len(sys.argv) > 1 else "Build failed"
try:
    lines = open("build.log", encoding="utf-8", errors="replace").read().splitlines()
except OSError:
    print("::error title=%s::build.log missing" % title)
    sys.exit(0)

pat = re.compile(r"(error|fatal|undefined reference|undefined symbol|FAILED:|not found|No such file)", re.I)
hits = [l for l in lines if pat.search(l) and "warning" not in l.lower()]


def esc(s):
    return s.replace("%", "%25").replace("\r", "").replace("\n", "%0A")


# One annotation with the matches (first 80), one with the tail of the log for context.
if hits:
    print("::error title=%s (errors)::%s" % (title, esc("\n".join(hits[:80]))[:60000]))
print("::error title=%s (log tail)::%s" % (title, esc("\n".join(lines[-50:]))[:60000]))
