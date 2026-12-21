#!/bin/sh
# complete.sh CC HEADER_DIR PROBE_OUTPUT: on a clang leg, checks fields.inc against the C compiler's
# own dump of every record in logos_types.h. Every `logos_*` struct the dump holds must be listed with
# the same size and alignment, and its top-level fields at the same offsets; a record or field the
# list misses, or one it has and the header does not, fails.
set -eu
cc=$1
hdr=$2
probe=$3
printf '#include <logos_types.h>\n' > complete_dump.c
"$cc" -I"$hdr" -Wno-unused-command-line-argument -fsyntax-only -Xclang -fdump-record-layouts-complete \
  complete_dump.c > complete_dump.txt 2> complete_dump.err || { cat complete_dump.err; exit 1; }
# The dump: a "*** Dumping AST Record Layout" line, then "OFF | struct NAME", fields indented two
# spaces per level after the bar, and a closing "| [sizeof=S, dsize=D, align=A, ...]". In C, a
# struct declared as `typedef struct { ... } name;` is dumped as "struct (unnamed at FILE:LINE:COL)":
# its name is the typedef's, read from the header at the line closing that struct.
awk -v header="$hdr/logos_types.h" '
  BEGIN { while ((getline l < header) > 0) hl[++nh] = l }
  /Dumping AST Record Layout/ { rec = ""; next }
  {
    bar = index($0, "| ")
    if (bar == 0) next
    left = substr($0, 1, bar - 1); gsub(/ /, "", left)
    right = substr($0, bar + 2)
    if (right ~ /^\[sizeof=/) {
      if (rec != "") {
        s = right; sub(/^\[sizeof=/, "", s); sub(/,.*/, "", s)
        a = right; sub(/.*align=/, "", a); sub(/[,\]].*/, "", a)
        print "record " rec " size=" s " align=" a
      }
      rec = ""; next
    }
    match(right, /^ */); depth = RLENGTH
    body = substr(right, depth + 1)
    if (depth == 0) {
      rec = ""
      if (body ~ /^struct logos_[a-z0-9_]*$/) { rec = body; sub(/^struct /, "", rec) }
      else if (body ~ /^struct \(unnamed at .*logos_types\.h:[0-9]+:[0-9]+\)$/) {
        at = body; sub(/.*logos_types\.h:/, "", at); sub(/:.*/, "", at)
        if (hl[at + 0] ~ /^typedef struct/) {
          for (i = at + 0; i <= nh; i++) if (hl[i] ~ /^} *[a-z0-9_]+;/) { rec = hl[i]; gsub(/^} *|;.*$/, "", rec); break }
        }
      }
      next
    }
    if (rec != "" && depth == 2) {
      n = split(body, w, " ")
      print "field " rec " " w[n] " offset=" left
    }
  }
' complete_dump.txt | sort -u > complete_dump.list
# The probe, as the dump states it: records, and top-level fields without their sizes.
awk '
  $1 == "record" { print }
  $1 == "field" && index($3, ".") == 0 { print $1 " " $2 " " $3 " " $4 }
' "$probe" | sort -u > complete_probe.list
if diff complete_probe.list complete_dump.list > complete.diff; then
  echo "ok   layout list complete: $(grep -c '^record' complete_dump.list) records, $(grep -c '^field' complete_dump.list) fields, as clang dumps them"
else
  echo "FAIL layout list differs from the dump (< list, > dump):"
  cat complete.diff
  exit 1
fi
