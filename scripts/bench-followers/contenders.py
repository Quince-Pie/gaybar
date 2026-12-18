#!/usr/bin/env python3
"""Generate complete presentation-program lookup controls from this checkout."""

from argparse import ArgumentParser
from pathlib import Path


def replace_once(source, old, new):
    if source.count(old) != 1:
        raise ValueError(f"expected one source marker {old!r}")
    return source.replace(old, new)


def section(source, start, end, replacement, anchor=""):
    a = source.index(start, source.index(anchor) if anchor else 0)
    b = source.index(end, a)
    return source[:a] + replacement + source[b:]


def no_index(source, linear=False):
    source = section(source, "            if (!p->input.wide && p->follower_count",
                     "                r = build_allocate(&b, row_bytes", "")
    source = section(source, "    if (p->follower_groups) {",
                     "    if (p->follower_count <= 1)", "",
                     "static uint64_t follower_slot(")
    if linear:
        source = section(source, "    uint64_t lo = 0, hi = p->follower_count;", "\n}",
                         """    for (uint32_t i = 0; i < p->follower_count; ++i)
        if (follower_at(p, i).view_node == view)
            return i;
    return UINT64_MAX;""")
    return source


def direct(source):
    source = replace_once(source, "(last_follower_view >> 6) + 1", "last_follower_view + 1")
    source = replace_once(source, "ckd_mul(&group_bytes, groups, sizeof(struct follower_group))",
                          "ckd_mul(&group_bytes, groups, sizeof(uint32_t))")
    source = section(source, "                group_bytes / ", "                !ckd_add", "")
    source = section(source, "                    struct follower_group *group = ",
                     "                }\n",
                     "                    ((uint32_t *)follower_groups(p))[view] = fi + 1;\n")
    return section(source, "    if (p->follower_groups) {", "    if (p->follower_count <= 1)",
                   """    if (p->follower_groups) {
        if (view >= p->follower_groups)
            return UINT64_MAX;
        uint32_t entry = ((const uint32_t *)follower_groups(p))[view];
        return entry ? (uint64_t)entry - 1 : UINT64_MAX;
    }
""", "static uint64_t follower_slot(")


def cached(source):
    source = replace_once(source, "uint32_t box_node, tau_usec;",
                          "uint32_t box_node, parent_box, view_node, tau_usec;")
    source = section(source, "        .parent_box = row.box_node", "        .tau_usec = row.tau_usec",
                     """        .parent_box = row.parent_box == UINT32_MAX ? UINT64_MAX : row.parent_box,
        .view_node = row.view_node,
""")
    return replace_once(source, "(struct narrow_follower){(uint32_t)i, tau}",
                        "(struct narrow_follower){(uint32_t)i, (uint32_t)parent, (uint32_t)view, tau}")


def alternate_groups(source, head, padded):
    if padded:
        source = replace_once(source, "    uint32_t first;\n    uint8_t bits[sizeof(uint64_t)];",
                              "    uint64_t bits;\n    uint32_t first;")
        source = replace_once(source, "sizeof(struct follower_group) == 12",
                              "sizeof(struct follower_group) == 16")
        source = replace_once(source, "uint64_t bits;\n                    memcpy(&bits, group->bits, sizeof(bits));",
                              "uint64_t bits = group->bits;")
        source = replace_once(source, "memcpy(group->bits, &bits, sizeof(bits));",
                              "group->bits = bits;")
        source = replace_once(source, "uint64_t bits;\n        memcpy(&bits, group->bits, sizeof(bits));",
                              "uint64_t bits = group->bits;")
    if head:
        base = "((struct follower_group *)p->followers + p->follower_groups)"
        source = replace_once(source, "const struct narrow_follower *rows = p->followers;",
                              f"const struct narrow_follower *rows = (const struct narrow_follower *){base};")
        source = replace_once(source, "return (struct follower_group *)((struct narrow_follower *)p->followers + p->follower_count);",
                              "return p->followers;")
        source = replace_once(source, "((struct narrow_follower *)p->followers)[fi]",
                              f"((struct narrow_follower *){base})[fi]")
    return source


def main():
    parser = ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    source = args.source.read_text()
    args.output.mkdir(parents=True, exist_ok=True)
    expanded = cached(source)
    variants = {"production": source, "binary": no_index(source),
                "linear": no_index(source, linear=True), "direct": direct(source),
                "cached-rank": expanded, "cached-binary": no_index(expanded),
                "cached-direct": direct(expanded)}
    for name, head, padded in (("rank-head12", True, False), ("rank-head16", True, True),
                               ("rank-tail16", False, True)):
        variants[name] = alternate_groups(source, head, padded)
    for name, code in variants.items():
        (args.output / f"present-{name}.c").write_text(code)


if __name__ == "__main__":
    main()
