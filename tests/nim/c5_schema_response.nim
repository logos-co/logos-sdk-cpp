## logos-sdk-common's schema responses, the reference for `logos-cpp-gen schema` (Step 12 of the
## Basecamp port review: the C++ client carries the schema response, so apps no longer build it).
##
## Compiled inside logos-sdk-common's `lcn-common` derivation, as `c2_schema_verdict.nim` is. For each
## description, one line: the primary contract's root and the hex of `schemaResponse`
## (iface/surface.nim) for it, from the description's module binding when it has one and from its
## contract set otherwise, separated by a space; `-`
## for a description with no primary contract a route selects (the common schema, or a binding with
## only interfaces). `nix/c2.nix`'s `schemaResponses` compares the lines with the renderer's.
##
## Usage: c5_schema_response DESCRIPTION.lcnbd...

import std/[os, strutils]
import results
import logos_sdk_common/cbor
import logos_sdk_common/iface/[accept, surface]
import logos_sdk_common/codegen/describe

proc hexOf(data: openArray[byte]): string =
  result = newStringOfCap(data.len * 2)
  for b in data:
    result.add(toLowerAscii(toHex(b)))

proc response(path: string): string =
  let data = readFile(path)
  let (d, _) = readDescription(data.toOpenArrayByte(0, data.high)).valueOr:
    quit(path & ": " & error, 1)
  if d.common or d.primary.isNone:
    return "-"
  let root = d.primary.get.root
  let v =
    if d.module.isSome:
      let b = d.binding.valueOr:
        quit(path & ": " & error, 1)
      schemaResponse(b, root)
    else:
      let s = d.contractSet.valueOr:
        quit(path & ": " & error, 1)
      schemaResponse(s, root)
  let resp = v.valueOr:
    quit(path & ": " & error, 1)
  hexOf(root) & " " & hexOf(encodeCbor(resp))

for i in 1 .. paramCount():
  echo response(paramStr(i))
