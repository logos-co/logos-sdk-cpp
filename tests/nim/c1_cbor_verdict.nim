## The Nim kit's verdicts for the C++ SDK's differential run (stepSDK-plan.md §3.6, Fable R9; G619).
##
## Compiled inside core's own `lcn-gen` derivation (the `logos-core-nim` flake input at ce16e2e) with
## nothing in core changed, as SDK-0's spike 2 was; `flake.nix` copies it to `sdk/src/` there. It reads
## one hex-encoded input per line and writes, per input, the kit decoder's verdict under three option
## sets: the strict defaults, invalid UTF-8 kept for the validator, and the depth floor of 128.
## A verdict is `ok` or `<kind>@<offset>`. `tests/diff_verdict.cpp` writes the same for the SDK's
## decoder, and the two files must be equal byte for byte.
##
## Usage: c1_cbor_verdict CORPUS.hex OUT.txt

import std/[os, strutils]
import results
import logos_sdk_common/cbor/decode

func kindName(k: CborErrorKind): string =
  case k
  of cekMalformed: "malformed"
  of cekNonDeterministic: "non-deterministic"
  of cekInvalidUtf8: "invalid-utf8"
  of cekTooDeep: "too-deep"

func verdict(data: openArray[byte], opts: DecodeOptions): string =
  let r = decodeCbor(data, opts)
  if r.isOk:
    "ok"
  else:
    kindName(r.error.kind) & "@" & $r.error.offset

proc main() =
  if paramCount() != 2:
    quit("usage: c1_cbor_verdict CORPUS.hex OUT.txt", 2)
  let strict = defaultDecodeOptions()
  var keep = defaultDecodeOptions()
  keep.allowInvalidUtf8 = true
  var floor = defaultDecodeOptions()
  floor.maxDepth = MinMaxDepth
  var output = open(paramStr(2), fmWrite)
  var n = 0
  for line in lines(paramStr(1)):
    let hex = line.strip()
    var data = newSeq[byte](hex.len div 2)
    for i in 0 ..< data.len:
      data[i] = byte(parseHexInt(hex[2 * i .. 2 * i + 1]))
    output.writeLine(verdict(data, strict) & " " & verdict(data, keep) & " " & verdict(data, floor))
    inc n
  output.close()
  echo "c1_cbor_verdict: ", n, " inputs"

main()
