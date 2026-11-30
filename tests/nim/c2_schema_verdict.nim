## The Nim kit's schema verdicts for C2's differential run (stepSDK-plan.md §4.3, §7.1 C2).
##
## Compiled inside core's own `lcn-gen` derivation (the `logos-core-nim` flake input) with nothing in
## core changed, as C1's decoder verdicts are. Each description is read with SDK-1's own reader
## (`readDescription`), and each of its documents validated as the kit validates a contract's payloads
## (`iface/payload.nim`): its schema set against the description's dependency context, planned, each
## value decoded with invalid UTF-8 kept and validated against the declaration's body.
##
## Input: a file listing the descriptions, one path per line, and a corpus of
## `<description>\t<document>\t<declaration>\t<hex>` lines (description and document by index).
## Output, per corpus line: `cbor` (no deterministic-CBOR item), or two verdicts separated by a tab,
## the value's outside the marked scope and inside it (G278), each `ok` or `fail <hex>` with the path
## to the offending item as one encoded CBOR array. `tests/c2/schema_check.cpp` writes the same for
## the generated validators, and the two files must be equal byte for byte.
##
## Usage: c2_schema_verdict DESCRIPTIONS.txt CORPUS.tsv OUT.txt

import std/[os, strutils]
import results
import logos_sdk_common/base/wipe
import logos_sdk_common/cbor
import logos_sdk_common/commitment
import logos_sdk_common/iface/accept
import logos_sdk_common/codegen/describe

type Loaded = object
  models: seq[SchemaModel]
  sets: seq[PlannedSet]

proc load(path: string): Loaded =
  let data = readFile(path)
  let (d, _) = readDescription(data.toOpenArrayByte(0, data.high)).valueOr:
    quit(path & ": " & error, 1)
  let ctx = dependencyContext(d.supporting, d.interfaces)
  for c in d.documents:
    result.models.add(c.model)
    result.sets.add(planned(schemaSetFor(c.model, ctx)))

func unhex(s: string): seq[byte] =
  result = newSeq[byte](s.len div 2)
  for i in 0 ..< result.len:
    result[i] = byte(parseHexInt(s[2 * i .. 2 * i + 1]))

func hex(b: openArray[byte]): string =
  for x in b:
    result.add(toHex(x, 2).toLowerAscii)

proc verdict(l: Loaded, doc: int, body: SchemaNode, v: CborValue, marked: bool): string =
  var r: Result[void, seq[CborValue]]
  markedScope(marked):
    r = l.sets[doc].validatePath(0, body, v)
  if r.isOk: "ok" else: "fail " & hex(encodeCbor(cborArray(r.error)))

proc main() =
  if paramCount() != 3:
    quit("usage: c2_schema_verdict DESCRIPTIONS.txt CORPUS.tsv OUT.txt", 2)
  var loaded: seq[Loaded]
  for line in lines(paramStr(1)):
    if line.strip().len > 0:
      loaded.add(load(line.strip()))
  var opts = defaultDecodeOptions()
  opts.allowInvalidUtf8 = true
  var output = open(paramStr(3), fmWrite)
  var n = 0
  for line in lines(paramStr(2)):
    let f = line.split('\t')
    doAssert f.len == 4, "a corpus line is description, document, declaration and hex"
    let l = loaded[parseInt(f[0])]
    let doc = parseInt(f[1])
    let decl = l.models[doc].find(f[2])
    doAssert decl.isSome, f[2] & " is not declared"
    let v = decodeCbor(unhex(f[3]), opts)
    if v.isErr:
      output.writeLine("cbor")
    else:
      let body = decl.get.body
      output.writeLine(verdict(l, doc, body, v.get, false) & "\t" & verdict(l, doc, body, v.get, true))
    inc n
  output.close()
  echo "c2_schema_verdict: ", n, " values over ", loaded.len, " descriptions"

main()
