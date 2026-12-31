## logos-sdk-common's declaration roots, the reference for the roots `<stem>_client.hpp` carries
## (`method_root_*` and `event_root_*`, which a route's `access` lists name; Step 12 of the Basecamp
## port review).
##
## Compiled inside logos-sdk-common's `lcn-common` derivation, as `c5_schema_response.nim` is. The
## documents are accepted again from the sources the description carries, as `lcn-gen describe --check`
## accepts them (`recheckDescription`), never read from its declarations or subtree roots; the primary
## root must be the description's. Then one line per method and event a route that selects the primary
## contract exposes, which are that contract's own and none of its interfaces' (RUNTIME l.878-880,
## l.3146-3150; DECISIONS G1425): `method <bare name> <hex>` or `event <identifier> <hex>`, the hex of
## `declarationRoot` under the contract's model, the lines sorted. `-` for a description with no
## contract a route selects (the common schema, a supporting schema, or a binding with only interfaces). `nix/c2.nix`'s
## `accessRoots` compares the lines with the constants of the rendered client.
##
## Usage: c5_declaration_roots DESCRIPTION.lcnbd

import std/[algorithm, os, sequtils, strutils]
import results
import logos_sdk_common/commitment/schema
import logos_sdk_common/iface/[accept, names]
import logos_sdk_common/codegen/describe

proc hexOf(data: openArray[byte]): string =
  result = newStringOfCap(data.len * 2)
  for b in data:
    result.add(toLowerAscii(toHex(b)))

proc primaryOf(path: string, d: Described): Contract =
  ## The primary contract, accepted again from its source with the documents it needs.
  let opts = AcceptOptions(system: d.system)
  let primary = d.primary.get.source
  let ifaces = d.interfaces.mapIt(it.source)
  let supp = d.supporting.mapIt(it.source)
  if d.module.isSome:
    let b = acceptBinding(
      d.module.get, Opt.some(primary), ifaces, supp, opts, d.extends.mapIt(it.source)
    ).valueOr:
      quit(path & ": " & error, 1)
    b.documents[0]
  else:
    let s = acceptContractSet(primary, ifaces, supp, opts).valueOr:
      quit(path & ": " & error, 1)
    s.documents[0]

proc roots(path: string): seq[string] =
  let data = readFile(path)
  let (d, _) = readDescription(data.toOpenArrayByte(0, data.high)).valueOr:
    quit(path & ": " & error, 1)
  if d.primary.isNone or d.primary.get.model.role notin {srModule, srInterface}:
    return @["-"]
  let c = primaryOf(path, d)
  if c.root != d.primary.get.root:
    quit(path & ": the primary document accepted again has another root", 1)
  for m in c.model.methods:
    result.add(
      "method " & bareMethodName(m.name, c.model.namespace) & " " &
        hexOf(declarationRoot(c.model, m))
    )
  for e in c.model.events:
    result.add("event " & e.name & " " & hexOf(declarationRoot(c.model, e)))
  result.sort(system.cmp)

if paramCount() != 1:
  quit("usage: c5_declaration_roots DESCRIPTION.lcnbd", 2)
for line in roots(paramStr(1)):
  echo line
