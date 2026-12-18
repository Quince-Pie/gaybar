# Rank-balanced owner index

Derived from FreeBSD `sys/sys/tree.h` at commit
`f739d9f46c24da39651ae981a549a55eb2a3d006`, BSD-2-Clause.

Only the rank-balanced tree section is retained. Splay macros are omitted.
The balancing/removal mechanisms are unchanged. The insertion walk's `child`
local is initialized to nullptr: the upstream invariant prevents its first-iteration
use, but GCC 16's generic expansion cannot prove that fact under `-Werror`.
Platform spellings are adapted
to C23: `uintptr_t`, `typeof`, `[[maybe_unused]]`, `inline`, `nullptr`, and
standard includes. The include guard is local. No GNU/BSD compatibility layer
or alternative runtime tree is selected.

The upstream default rank-balanced deletion policy is retained (`RB_STRICT_HST=0`).
The source documents its difference from the Haeupler–Sen–Tarjan paper.
Production does not enable the recursive diagnostic rank walker; project tests
check ordering, stable identities, parent links and rank invariants independently.

The license is installed with binary distributions. Upstream source:
https://github.com/freebsd/freebsd-src/blob/f739d9f46c24da39651ae981a549a55eb2a3d006/sys/sys/tree.h
