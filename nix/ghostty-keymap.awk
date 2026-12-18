# Build-time adapter for the pinned Ghostty tables. Preserve the first XKB
# match just like its Linux frontend. Only integer keys enter the Wasm image.
function key(tag) {
    sub(/^key_/, "", tag)
    return "GHOSTTY_KEY_" toupper(tag)
}
FILENAME == ARGV[1] && $1 == "#define" && $2 ~ /^XKB_KEY_/ && $3 ~ /^0x/ {
    sym[substr($2, 9)] = strtonum($3)
}
FILENAME == ARGV[2] && match($0, /\.\{ "([^"]+)", \.([a-z0-9_]+) \}/, t) {
    dom[t[1]] = key(t[2])
}
FILENAME == ARGV[2] && match($0, /\.\{ 0x[0-9a-f]+, 0x[0-9a-f]+, (0x[0-9a-f]+), 0x[0-9a-f]+, 0x[0-9a-f]+, "([^"]*)" \}/, t) {
    code = strtonum(t[1]) - 8
    if (code >= 0 && !(code in seen)) {
        seen[code] = 1
        if (t[2] in dom) physical[code] = dom[t[2]]
    }
}
FILENAME == ARGV[3] && /^const keymap:/ { inmap = 1 }
FILENAME == ARGV[3] && inmap && match($0, /\.\{ gdk.KEY_([a-zA-Z0-9_]+), \.([a-z0-9_]+) \}/, t) {
    name = t[1]
    if (!(name in sym)) name = "XF86" name
    if (!(name in sym)) { print "Unknown keysym " t[1] > "/dev/stderr"; bad = 1; next }
    if (!(sym[name] in logical)) logical[sym[name]] = key(t[2])
}
FILENAME == ARGV[3] && /^fn isModifierKeyval/ { inmods = 1 }
FILENAME == ARGV[3] && inmods && match($0, /gdk.KEY_([a-zA-Z0-9_]+),/, t) {
    if (!(t[1] in sym)) bad = 1
    modifier[sym[t[1]]] = 1
}
FILENAME == ARGV[3] && /^\}/ { inmods = inmap = 0 }
END {
    if (bad || physical[30] != "GHOSTTY_KEY_A" || logical[65293] != "GHOSTTY_KEY_ENTER" ||
        length(physical) < 100 || length(logical) < 100 || !(65027 in modifier)) exit 1
    PROCINFO["sorted_in"] = "@ind_num_asc"
    print "/* Physical table derived from Chromium dom_code_data.inc, Copyright 2013 The Chromium Authors. */"
    print "#include <ghostty/vt.h>\n#include <stdint.h>"
    print "static const uint16_t physical_keys[] = {"
    for (i in physical) printf "    [%d] = %s,\n", i, physical[i]
    print "};\nstatic GhosttyKey logical_key(uint32_t sym)\n{\n    switch (sym) {"
    for (i in logical) printf "    case %u: return %s;\n", i, logical[i]
    print "    default: return GHOSTTY_KEY_UNIDENTIFIED;\n    }\n}"
    print "static bool modifier_symbol(uint32_t sym)\n{\n    switch (sym) {"
    for (i in modifier) printf "    case %u:\n", i
    print "        return true;\n    default: return false;\n    }\n}"
}
