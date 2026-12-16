## [SPEC COMMITMENT §3.1] [DECISIONS G153] A description with an alias cycle, which the renderer must
## refuse rather than follow (Fable's review of the common reader, §2.1's first row and §2.3):
## `coverage_module.lcnbd` with `coverage.level = coverage.sign` and `coverage.sign = coverage.level`,
## types that `coverage.mark_request`'s fields `level` and `sign` name. Acceptance refuses the pair, so
## no `describe` writes it.
##
## The source the description carries says the same. Every root and subtree root the change feeds is
## computed again from the changed model, and replaced wherever the description carries it (the
## call-surface descriptor's schema root included), so a reader that checks roots before references
## still reaches the cycle. The rest (the C layout) is left as it was.
##
## Compiled inside logos-sdk-common's `lcn-common` derivation, as `c5_schema_response.nim` is;
## `nix/c2.nix`'s `aliasCycle` renders the file and expects the refusal.
##
## Usage: c2_alias_cycle COVERAGE_MODULE.lcnbd OUT.lcnbd

import std/[os, strutils]
import results
import logos_sdk_common/[cbor, hash]
import logos_sdk_common/commitment/schema
import logos_sdk_common/codegen/describe

const
  cycle = [("coverage.level", "coverage.sign"), ("coverage.sign", "coverage.level")]
  sources = [
    ("coverage.sign = { sign: -1, v: int16 } / { sign: 1, v: int16 }\n",
      "coverage.sign = coverage.level\n"),
    ("coverage.level = -2 / -1 / 0\n", "coverage.level = coverage.sign\n"),
  ]

func field(v: CborValue, key: string): CborValue =
  v.lookup(key).get(nil)

proc put(v: CborValue, key: string, x: CborValue) =
  for e in v.entries.mitems:
    if e.key.kind == ckText and e.key.text == key:
      e.value = x
      return
  quit("no field " & key, 1)

func digestOf(v: CborValue): Digest =
  for i in 0 ..< DigestLen:
    result[i] = v.bytes[i]

proc swapped(x: var CborValue, swaps: seq[(Digest, Digest)]): bool =
  ## `x` replaced if it is a 32-byte string `swaps` names.
  if x.kind != ckBytes or x.bytes.len != DigestLen:
    return false
  for (was, now) in swaps:
    if x.digestOf == was:
      x = cbor(now)
      return true

proc swapDigests(v: CborValue, swaps: seq[(Digest, Digest)]) =
  ## Every 32-byte string of `v` that `swaps` names, replaced.
  var work = @[v]
  while work.len > 0:
    let x = work.pop()
    case x.kind
    of ckMap:
      for e in x.entries.mitems:
        if not swapped(e.value, swaps):
          work.add(e.value)
    of ckArray:
      for item in x.items.mitems:
        if not swapped(item, swaps):
          work.add(item)
    else:
      discard

proc main() =
  if paramCount() != 2:
    quit("usage: c2_alias_cycle COVERAGE_MODULE.lcnbd OUT.lcnbd", 2)
  let data = readFile(paramStr(1))
  let (d, v) = readDescription(data.toOpenArrayByte(0, data.high)).valueOr:
    quit(paramStr(1) & ": " & error, 1)
  let was = d.primary.get
  let doc = v.field("documents").items[0]
  if doc.field("root").digestOf != was.root:
    quit("the primary document's root is not its model's", 1)
  var m = was.model
  var swaps = @[(was.root, default(Digest))]
  for (name, target) in cycle:
    var found = false
    for decl in m.declarations.mitems:
      if decl.name == name and decl.kind == dkType:
        let before = declarationRoot(m, decl)
        decl.body = SchemaNode(kind: snLocalRef, target: target)
        swaps.add((before, declarationRoot(m, decl)))
        found = true
    if not found:
      quit("no type " & name, 1)
    for x in doc.field("declarations").items:
      if x.field("name").text == name:
        x.put("body", cborMap((cbor("node"), cbor("local-reference")), (cbor("target"), cbor(target))))
  swaps[0][1] = schemaRoot(m)
  var source = doc.field("source").text
  for (old, now) in sources:
    if source.count(old) != 1:
      quit("the source has no line " & old.strip, 1)
    source = source.replace(old, now)
  doc.put("source", cbor(source))
  v.swapDigests(swaps)
  let b = v.field("binding")
  let surface = decodeCbor(b.field("call_surface").bytes).valueOr:
    quit("the call surface: " & $error, 1)
  surface.swapDigests(swaps)
  b.put("call_surface", cbor(encodeCbor(surface)))
  let output = encodeCbor(v)
  # The roots are the changed model's, and the bytes Logos deterministic CBOR.
  let back = decodeCbor(output).valueOr:
    quit("the output: " & $error, 1)
  let doc2 = back.field("documents").items[0]
  if doc2.field("root").digestOf != schemaRoot(m):
    quit("the output's root is not the changed model's", 1)
  for x in doc2.field("declarations").items:
    for decl in m.declarations:
      if decl.name == x.field("name").text and
          x.field("subtree").digestOf != declarationRoot(m, decl):
        quit("the output's subtree root of " & decl.name & " is not the changed model's", 1)
  writeFile(paramStr(2), output)

main()
