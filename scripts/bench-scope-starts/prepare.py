"""Rebuild the service's three outlier-queue alternatives from the same checkout."""

import shutil
import sys
from pathlib import Path

root, out = map(Path, sys.argv[1:])
src = root / "src/broker"
source = (src / "scopes.c").read_text()
for name in ["append", "successor", "deque", "both"]:
    private = out / name
    private.mkdir(parents=True, exist_ok=True)
    text = source
    # Establish the common source forms even if an improved contender is integrated.
    remove = """        (void)RB_REMOVE(scope_waits, tree, n);
        if (*first == n)
            *first = RB_MIN(scope_waits, tree);"""
    next_first = """        if (*first == n)
            *first = RB_NEXT(scope_waits, tree, n);
        (void)RB_REMOVE(scope_waits, tree, n);"""
    if next_first in text:
        text = text.replace(next_first, remove)
    elif remove not in text:
        raise ValueError("unrecognized start-tree removal")
    plain = """        n->wake = n->deadline;
        if (RB_INSERT(scope_waits, &r->start_tree, n))"""
    prepend = """        if (start_compare(n, r->starts.head) < 0) {
            n->queue_previous = nullptr;
            n->queue_next = r->starts.head;
            r->starts.head->queue_previous = n;
            r->starts.head = n;
            return;
        }
"""
    if prepend in text:
        text = text.replace(prepend, "")
    if plain not in text:
        raise ValueError("unrecognized outlier insertion")
    if name in ("deque", "both"):
        text = text.replace(plain, prepend + plain)
    if name in ("successor", "both"):
        text = text.replace(remove, next_first)
    (private / "scopes.c").write_text(text)
    for hdr in ["scopes_internal.h", "scope_cache_private.h"]:
        shutil.copyfile(src / hdr, private / hdr)
