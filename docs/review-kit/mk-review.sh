#!/bin/sh
# Build a fresh reviewer prompt.
# Usage: mk-review.sh <worktree> <base> <pr-text-file> [threads-file] [context-text] > prompt.md
# base: target branch, for example upstream/dev or origin/main
set -eu
KIT=$(cd "$(dirname "$0")" && pwd)
WT=$1; BASE=$2; PRF=$3; THF=${4:-}; CTX=${5:-none}
python3 - "$KIT" "$WT" "$BASE" "$PRF" "$THF" "$CTX" <<'PY'
import sys
kit, wt, base, prf, thf, ctx = sys.argv[1:]
s = open(f"{kit}/reviewer-prompt.md").read()
threads = open(thf).read() if thf else "none"
for k, v in (("REVIEW_KIT", kit), ("WORKTREE", wt), ("BASE", base), ("PR_TEXT", open(prf).read()),
             ("THREADS", threads), ("CONTEXT", ctx)):
    s = s.replace(k, v)
print(s)
PY
