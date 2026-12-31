# Logos C++ Module Kit (`MODULE-KIT`) Guide

This guide explains how to author, build, test, and package Logos native modules using `logos-sdk-cpp`
(stepSDK-plan §4, §6, §7.1 C6).

## 1. Claimed Compilers & Standard Floor (§4.1)

- **Standard floor:** C++20 (`-std=c++20`). `include/logos/sdk/config.hpp` checks `__cplusplus >= 202002L`
  and refuses older standards.
- **Claimed compilers (tested on every CI run):**
  - Linux (`x86_64`): **GCC 13, GCC 14, GCC 15** and **Clang 18, Clang 21** — C++20, C++23, and `-fno-exceptions`.
  - macOS (`arm64`): **Clang 18, Clang 21** — C++20, C++23, and `-fno-exceptions`.
- **Not claimed means not tested, not refused:** `config.hpp` refuses `< C++20` and nothing else.
  Other compilers or versions are not rejected by `#error`, but are outside the tested matrix.
- **Dependencies:** `logos-sdk-cpp` is header-only and depends only on the C++20 standard library,
  POSIX threads (`-pthread`), and the generated C ABI headers (`logos_types.h`).

## 2. Generating Bindings (`logos-cpp-gen`)

1. Describe your CDDL contract with `lcn-common describe` (from `logos-sdk-common`):
   ```sh
   lcn-common describe --out:generated contracts/my_module.cddl
   # If your provider accepts Open Admission callers (`CallerKind::Admission`, INTERFACE §2.6):
   lcn-common describe --accepts-admission-reference --out:generated contracts/my_module.cddl
   ```
   Without `--accepts-admission-reference`, the SDK rejects `LOGOS_CALLER_ADMISSION` invocations with
   `MODULE_ERROR` before your handler runs (and in `Services::caller()` / `Invocation::caller()`).
   When enabled, `inv.caller()` returns `CallerKind::Admission` with `runtime_instance` (the target
   Runtime) and `admission_id` (32-byte admission identifier).
2. Render C++ bindings with `logos-cpp-gen`:
   ```sh
   # Shared-mode provider (default):
   logos-cpp-gen render generated/my_module.lcnbd --out:generated

   # Confined-mode + deferred async provider (`_MODULE_async_api`):
   logos-cpp-gen render generated/my_module.lcnbd --out:generated --confined --async-api

   # Typed consumer client (`<stem>_client.hpp`) for a provider you consume:
   logos-cpp-gen client generated/meter_module.lcnbd --out:generated

   # The bridge class of an app that contains the Runtime (§7.2):
   logos-cpp-gen bridge app_bridge.bridge --bind:meter=generated/meter_module.lcnbd --out:generated
   ```
   `render` writes:
   - `<stem>.hpp`: C++ types, deterministic CBOR codec, schema validators, and `::logos::module::<Module>Base`
     + factory declaration `create_<module>(...)`.
   - `<stem>_module.cpp`: C ABI entry points (`_MODULE_name`, `_MODULE_init`, `_MODULE_destroy`,
     `_MODULE_dispatch`, `_MODULE_free`, `_MODULE_call_surface`, typed `_CALL_*`, and optional
     `_MODULE_async_api`).
   - `<stem>.map` (GNU linker version script) and `<stem>.exp` (macOS exported symbols list).
   - `<stem>_client.hpp` (when `--client` or `logos-cpp-gen client` is used): `::logos::client::<Module>Client`.
     The class carries the contract's `contract_root` and the `schema_response` a route that selects it
     needs, and `route_request()` fills a `RouteRequest` with both:
     ```cpp
     auto opened = routes.open_route(::logos::client::MeterModuleClient::route_request());
     ```
     Do not hand-type a root or build the schema response yourself.
     The client is for one contract, the primary one of its description. It has no call and no event of an
     interface that the module implements, since a route to the module's contract carries none (G1416,
     G1425); a comment above the class names each interface it leaves out.
     It also carries the declaration root of each method and event of the contract:
     `method_root_<method>` and `event_root_<event>`, named as the client's calls and
     `subscribe_<event>` are. `access({...})` builds one list of a route's `access` from them, sorted and
     without duplicates as the Runtime requires (`::logos::sdk::access_list`). A route that may call only
     `read` and receive only `changed_event`:
     ```cpp
     using Meter = ::logos::client::MeterModuleClient;
     auto request = Meter::route_request();
     request.access.methods = Meter::access({Meter::method_root_read});
     request.access.subscribe_events = Meter::access({Meter::event_root_changed_event});
     auto opened = routes.open_route(std::move(request));
     ```
     A list left out permits every declaration of its kind, and an empty list permits none. Both event
     lists govern delivery to the consumer: an event arrives only when `publish_events` and
     `subscribe_events` both permit it, so an empty `publish_events` lets no event through, whatever
     `subscribe_events` says (RUNTIME §9.3.12). Leave `publish_events` out unless the route
     is to receive fewer events. A list left out asks for every declaration of its kind, which only a grant
     whose scope leaves that list out too covers: a grant that names the list refuses a request without it
     (core `authority/policy.nim` `listCovers`, l.597-606).

     **A client for an interface** comes from the interface's own description, whichever module implements
     it. Describe its CDDL file alone, with the supporting schemas it imports, and render that:
     ```bash
     lcn-common describe --out:generated --supporting:metrics_types.cddl metrics_source.cddl
     logos-cpp-gen client generated/metrics_source.lcnbd --out:src/generated
     ```
     `logos-cpp-gen sources MODULE.lcnbd --out:DIR` writes the CDDL files that a module's description
     carries, each interface as `interface-N.cddl`, for whoever has only that. A consumer of a module and
     of its interface has two clients and two routes or leases, and needs a permission for each contract:
     ```cpp
     auto own = routes.lease(::logos::client::SensorModuleClient::route_request());
     auto metrics = routes.lease(::logos::client::MetricsSourceClient::route_request());
     ```
     `client` and `render --client` refuse a description without a contract for a client, and say what to
     describe instead: a module with interfaces only, a supporting schema, the common schema. They then write
     no file at all, so render such a module without `--client`.
3. A provider's `.lcnbd` is data, also when you render a client from it. Every command reads the description
   first and refuses one that holds a name `lcn-common describe` could not have written, naming the field
   (G1072): each name the C++ is written from is an identifier, a qualified schema name or a C type, so no
   text of the description becomes code, a path or an extra `describe.args` argument. Free text (a
   contract's source and its text literals) is only ever written escaped. The description's file name goes
   into the first comment line of every file written, so it holds only `[A-Za-z0-9._+-]`. A description
   described under other pins than the renderer's (the spec revision, commitment model, hash profile and
   suite, common schema root and C mapping revision of the pinned `logos-sdk-common`) is refused too,
   naming the field, as is one whose types refer to one another in a cycle (G153). So is a C layout
   whose fields the renderer writes C conversions from do not fit the schema: a C def's kind and cases
   against its type; a member's path, array size, element type and companion members (count, length);
   a member's C type against its type's; a C method's request and response against its surface call's;
   a typed call's array sizes against its members'. These are not all of its fields: `lcn-common describe
   --check` compares the whole description with what common writes. A type that is a list of itself
   through aliases alone (`a = [* a]`) reads, but the renderer refuses it: it cannot write a coder for it.

## 3. Static C++ Runtime Packaging & Binary Hygiene (§4.4, Q9(a))

### Default: Static C++ Runtime (`direct_dynamic` and `hosted_dynamic`)
On Linux, `libstdc++.so.6` is matched by SONAME across the entire process — every library that
dynamically links it shares whichever copy loaded first. To isolate modules built by different
compilers or toolchains inside one `logosd` process, every direct C++ module links the C++ runtime
**statically** and hides all symbols except its C ABI:

- Compile with `-fPIC -fvisibility=hidden -fvisibility-inlines-hidden` (and **`-fno-gnu-unique` on
  GCC only** — Clang does not emit `STB_GNU_UNIQUE` and rejects `-fno-gnu-unique`).
- Link on Linux with:
  ```
  -shared -static-libstdc++ -static-libgcc -Wl,--exclude-libs,ALL \
    -Wl,--version-script=<stem>.map -Wl,-z,defs
  ```
  - **The export list (`.map` / `.exp`) is mandatory.** `--exclude-libs,ALL` only hides symbols from
    static archives; `std::` template instantiations emitted in the module's own object files retain
    default visibility and would otherwise bind across modules under `RTLD_GLOBAL`.
  - **Never call `std::locale::global(...)` with a named locale.** A static C++ runtime has its own
    C++ streams and locale objects, but `std::locale::global` calls libc `setlocale`, mutating
    process-wide locale state for `logosd` and every other module. Imbue a named locale onto the
    specific stream that needs it instead.
- On macOS, link against the system `/usr/lib/libc++.1.dylib` with `-Wl,-exported_symbols_list,<stem>.exp`.

### Windows
A module for x86_64 Windows is a DLL built with MinGW-w64 and the UCRT, on Linux (§8). Core copies a module's
library to a private folder and loads it from there. Windows looks for the libraries that a DLL needs in the
folder of the *program*, not beside the DLL, so a library that you put next to your module is not found. So:

- **Everything lies inside the DLL:** it is linked with `-static`, the C++ runtime, the unwinder and the compiler's
  thread library included. What your module wraps is linked in statically too. The DLL may need only libraries of
  Windows itself, from the one list in `logos-module-check` (`WINDOWS_DLLS`). A name is added there after a look at
  what the module calls in it.
- `SHARED_RUNTIME` is refused.
- **The export list is the `.map` file.** `logos_configure_module_target` writes the `.def` file that the linker
  wants from it.
- ASLR with the full address range and DEP are on. `logos-module-check` refuses a DLL without them, and one whose
  image base you set below 4 GB: Windows then keeps it in the low addresses.
- The SDK does not include `<windows.h>`, whose macros (`min`, `near`, `ERROR`, …) could meet the names of your
  contract. If you include it, define `NOMINMAX` before.
- **The process's code page can be UTF-8,** by the manifest of the program that loads your module, whatever the
  system's is. So use the wide calls of Windows (`CreateFileW`), and convert the UTF-8 paths that you are given.
- `lcn-conform` does not run on Windows. The same source passes it on Linux and macOS.

### Phones: Android and iOS (mobile plan M1.7)
On a phone a module runs in the app's own process, linked into the app and registered `direct_static`
(DECISIONS G106). There is no Module Host, so `PLACEMENT process`, and with it `SHARED_RUNTIME`, is refused
there.

- **Android** (the NDK's clang, API 33 and later, `x86_64` and `arm64-v8a`): the C++ runtime is the NDK's
  static libc++, whatever `ANDROID_STL` says, and every segment is aligned to 16 KiB:
  ```
  -shared -static-libstdc++ -Wl,--exclude-libs,ALL -Wl,-z,max-page-size=16384 \
    -Wl,--version-script=<stem>.map -Wl,-z,defs
  ```
  The NDK has no libgcc (its unwinder is linked statically already), so there is no `-static-libgcc`. The
  library needs only Android's own `libc.so`, `libm.so` and `libdl.so`.
- **iOS** (Xcode's clang, iOS 15.0 and later, arm64 devices and the arm64 simulator): as on macOS, the
  system's libc++ and `-Wl,-exported_symbols_list,<stem>.exp`; the install name is `@rpath/<file>`, so the
  app that embeds the library finds it. What the SDK builds is a plain dylib; an app ships a module as an
  embedded framework (G106 (a), install name `@rpath/<name>.framework/<name>`), which mobile step M2.4
  packages.
- The SDK calls no `dlopen` on a phone: its terminate handler does not pin the library there (§5).
- `mobile-audit` (logos-sdk-common, DECISIONS G910) checks a library built for a phone: its exports, the
  libraries it needs, its undefined symbols, and on Android the 16 KiB alignment, on iOS the platform and
  iOS 15.0. It reads an ld64 list named `.exports` or a version script named `.map`.

### Shared Runtime Switch (Fable P2 — Process Placement Only)
If your module wraps an external **shared C++ library**, you must not link a second static C++
runtime alongside it (exceptions, `std::string`, and thread-local exception state cannot safely
cross two copies of `libstdc++`). Instead:
- Link the shared runtime (`SHARED_RUNTIME` in CMake / `sharedRuntime = true` in `mkLogosCppModule`),
  **and**
- Declare process isolation (`PLACEMENT process` / `hosted_dynamic`).

Both `logos_configure_module_target`, `lib.mkLogosCppModule`, and `logos-module-check` **refuse**
`--shared-runtime` unless `--placement process` is declared.

### Sanitizer Builds (Test Builds Only)
ASan's `__cxa_throw` interception requires a dynamically linked `libstdc++`. Sanitizer builds
(ASan/UBSan/TSan) link the shared C++ runtime and are strictly test builds — never shipped as module
artifacts, and `logos-module-check` does not run on them.

## 4. Threading Modes, C++20 Coroutines & Blocking Lanes (§4.2, §4.3)

### Shared Mode (default)
- Handlers run concurrently on caller threads (`Result<Resp> method(Invocation& inv, const Req& req)`).
  Your module class must be thread-safe.
- **Re-entrancy rule (INTERFACE l.1924):** Direct event subscribers may re-enter your module on the
  publishing thread. **Never call `services.publish(...)` while holding a plain `std::mutex`.**
- The per-instance **lazy service thread** (`LazyServiceThread`, Fable S8) starts only on first need
  (shared-mode coroutine resumes, handed-off prepared-call releases, deferred `report_failure`). A
  purely synchronous provider spawns zero SDK threads.

### Confined Mode (`--confined --async-api`)
- Each instance owns one **module thread** (`ModuleThreadState`). Your module is created and invoked on
  that thread only, so module state need not be thread-safe.
- `destroy()` is the last of your code on the module thread. Your class's destructor, coroutine frames still
  suspended and closures still queued are destroyed later, on the thread that called `_MODULE_destroy`:
  release what is bound to the module thread in `destroy()`. A `thread_local` object of yours on the module
  thread ends after the SDK has let go of that thread: a post from its destructor is refused.
- Use `services.poster()` (copyable, thread-safe) to post work back from external threads. Posts
  after destroy are refused and closures are dropped on the posting thread (G440).
- **G337 Publish Departure:** `services.publish(...)` enqueues onto a dedicated confined publisher
  thread bounded at **64 events or 1 MiB** of queued payload bytes, returning `Ok` on enqueue or
  `NOT_READY` when full. Use `co_await services.publish_async(...)` when you need the Runtime's
  actual delivery return code.
- **No blocking consumer/RC calls on confined or non-blocking threads:** Synchronous `Route::call_*` and
  `RouteSet::call_rc_*` return `NOT_READY` on a confined module thread and on any thread guarded by
  `logos::sdk::NonBlockingThreadGuard` (e.g., a GUI toolkit's main thread in `logos-qt-host`). Use
  `RouteSet::prepare_rc_*`, `call_rc_async_typed`, `prepare_open_route` / `open_route_async`,
  `prepare_renew_route` / `renew_route_async`, `prepare_close_route` / `close_route_async`,
  `co_await client.<method>_async(...)`, or `client.prepare_<method>(...)`.
  A renewal answers a `RouteRecordSummary` with `has_invocation` and `std::optional<RenewalSession> session`
  (RUNTIME §9.3.2): `Continued` with `revision`, `expires_at` and `valid_for_ms`, `NotContinued`, or `Unconfirmed`.
- **Runtime Control event subscriptions (`RouteSet::subscribe_rc*`):** `RouteSet::subscribe_rc_raw`,
  `subscribe_rc_raw_bounded`, and `subscribe_rc<Ev>` subscribe to `logos.runtime_control.*` events
  (event-name constants in `logos::sdk::rc_event::*`) with bounded delivery, automatic `ReleaseSet`
  teardown, and one shared `observe_subscription_end` registration per Runtime Control binding
  (`INTERFACE l.1474–1484`). For `RouteSet::from_raw`, at most one `RouteSet::from_raw` (and no
  competing manual observer) may subscribe on a given `rc` binding.
- **Remote Runtime Control bindings (`RouteSet::connect_remote`):** `RouteSet::connect_remote(endpoint_cbor, expected_contract_root)`
  acquires a remote Runtime Control binding (`INTERFACE §2.5, §5.2`, RC v6 `connect_remote`), verifies
  `out_binding.vtable->schema_root == expected_contract_root`, and returns a move-only `RemoteRuntimeControl`
  wrapper. Use `conn.route_set()` for all remote RC calls, subscriptions, route opens, and leases. The Runtimes keep
  an Open Admission alive by themselves (`INTERFACE l.3947`): there is no deadline to ask for, and a lease or a
  subscription over the binding says when the admission has ended.
  Never call `vtable->release` manually: `RemoteRuntimeControl` keeps the binding at a stable heap address across
  moves, registers in `ReleaseSet` at `kReleasePhaseRemoteRc` (swept after calls, subscriptions, and routes on
  `_MODULE_destroy()` and failed `_MODULE_init()`), drains child handles and in-flight operations on `conn.release()`
  or destruction, rejects post-release operations with `NOT_READY`, and defers release off callback threads (`IFC-0506`).
  On a confined module's thread release it with `conn.release_async(on_released)` (§7.1).

### C++20 Coroutines & Posted-Resume Warning (§4.2, Fable C1)
- Every SDK awaitable (`AsyncCall<Resp>`, `PublishAsyncAwaitable`, `CancelledAwaitable`) resumes
  awaiting coroutines **only via posted resume** (to the module thread in confined mode, or the
  lazy service thread in shared mode) — never inline inside a Runtime completion callback.
- **Serial executor warning:** In confined mode (and on the shared-mode service thread), coroutine
  continuations run serially on one thread. Never block inside a coroutine with mutex waits, file
  I/O, or CPU-heavy loops — offload blocking work to a **blocking lane**.
- **Frames of your own coroutine types:** destroy one that is suspended on an SDK awaitable or on `run_on_lane` only on
  the thread that would resume it, or in your module object's destructor, when that thread has ended. Nothing resumes
  it afterwards, and a lane job that still runs keeps what it captured. On any other thread it races with the resume.
- **Re-entry on that thread (INTERFACE l.1924-1928, G335):** a synchronous entry that arrives on the
  serial thread itself, for example from a direct subscriber, runs its coroutine to the end there. Other
  posted work runs meanwhile, so state may change across a call that can re-enter your module.
- **No capturing coroutine lambdas (CP.51):** Always write free or member coroutine functions taking
  state by value; lambda captures are destroyed before the coroutine's first suspension point resumes.

### Cancel Closures (`inv.on_cancel`)
- The closure runs once, on any thread: the one that cancels, the one that calls `_MODULE_destroy`, or at once
  where it is registered when the call is cancelled already.
- It must not wait (IF l.2111), and must tolerate that its operation is gone (IF l.2107-2108). Nothing
  deregisters it, so it can run after its handler has returned: it owns what it captures. One that never runs
  is destroyed on the thread that drops the call's state last.
- The Runtime's cancel of a synchronous entry runs no closure registered before it. There, also when an async
  handler serves the entry, only polling `inv.is_cancelled()` sees that cancel.
- What it throws fails its call and the instance (§5).
- It may run on a failed instance, so let it only wake something. When a confined instance fails, the
  closures of the calls that still wait run once, on the thread that recorded the failure, or at once when
  registered later. They are the one exception to "none of your code begins" (§5), and what they throw there
  changes nothing more. Such a call reads as cancelled by the Runtime (`is_runtime_cancelled()`): there is no
  third reason.

### Blocking Lanes
Create named worker pools with `services.add_lane(LaneConfig{...})`:
- `add_lane` gives null when a worker cannot start, and after destroy has closed the lanes: check it.
- Configure `workers`, `queue_bound`, `full_policy` (`FullQueuePolicy::Wait` or `Refuse`), and
  `destroy_policy` (`DestroyPolicy::Join` by default, or `Detach` only as a declared exception under
  process isolation).
- A `Detach` job that outlives destroy is cut off: its invocation is answered, and `publish`, Runtime
  Control, the context and `add_lane` answer `NOT_READY` or nothing. Destroy waits for a use of those, and for
  a release of a route, subscription or call, that has already begun. The job must not touch the module
  object, which is gone.
- Periodically check `inv.is_cancelled()` in long-running jobs so drains finish cleanly.
- Queued jobs cancelled before pickup are removed and answered `CANCELLED`.

## 5. Exception / Panic Policy (Q4(a)) & `-fno-exceptions`

- **With exceptions enabled (default):** Every ABI entry point, callback trampoline, module thread,
  service thread, and lane worker runs under `catch_all`. On the first caught exception in a ready
  instance:
  1. The failing call returns `MODULE_ERROR`.
  2. The instance transitions to the **failed** state (all subsequent calls return `MODULE_ERROR`,
     queued lane jobs drain as `MODULE_ERROR`, and non-system module-thread posts are dropped). What a
     handler or a lane job that still runs gives, an error of its own included, is replaced with
     `MODULE_ERROR`; a call whose own code threw names its method. None of your code begins: no async handler, spawned
     task, event handler, end callback or completion callback whose start was still to come (plan §3.4,
     G612). The SDK still makes its own part of each, and a `co_await`ed call is answered `MODULE_ERROR`.
     So do not block a thread until an `on_done` callback has run: `co_await` the call, or make a blocking
     one on a lane. A handler suspended at a `co_await` is not resumed in confined mode, and its call is
     answered. In shared mode it still resumes on the service thread, so what follows the `co_await` runs on
     a failed instance. Code after a `co_await` may never run, in either mode and without any failure (destroy
     ends a suspended handler there), so put no duty after it that a destructor cannot do.
  3. The SDK submits one prepared `report_failure` call to Runtime Control with fixed text
     `"panic in \`<method>\`"` — never the `what()` message (preventing sensitive data leaks).
- **`std::terminate`** (an exception that meets a `noexcept`, one thrown while another unwinds) ends the
  process. In code the SDK runs, its handler writes fixed text in place of the exception's `what()` (IF
  l.375). It leaves every other thread to the handler that was there before, so on a thread you start
  yourself, catch everything: what escapes there is written to standard error, `what()` included.
  On Linux, macOS and Windows the handler pins the library, so `dlclose` or `FreeLibrary` does not unmap it; on
  Android and iOS the app links the library in and never closes it, so the SDK opens nothing there (G106, G900).
- **With `-fno-exceptions`:** The entire SDK and generated bindings compile cleanly under
  `-fno-exceptions`. Because C++ cannot unwind without exceptions, any fatal runtime violation
  aborts the process; modules compiled with `-fno-exceptions` that rely on external throwing code
  or abort-on-failure should run under `hosted_dynamic` (`placement = "process"`).
- The SDK erases its own copies of a marked method's request and response (IF §1.4.1), also when an
  allocation fails on the way, and what it held of any `run_on_lane` result, marked or not. What the module
  copied, or was given by value (an async handler's request, a completion's result), is the module's to
  erase: call `wipe_typed(value)` on it, or keep it in a `Sensitive<T>`.

## 6. Unified 5-Step Destroy Order (Fable S6 / S9)

Before `_MODULE_destroy` returns, both shared and confined modes execute:
1. Signal teardown cancellation on every outstanding async invocation (G338).
2. Run the author's `destroy()` (on the module thread in confined mode while completions and the
   publisher thread are still active — stop any external library here).
3. Close all blocking lanes (queued jobs answered `NOT_READY`, running workers joined/detached),
   then wait up to 2 s for remaining outstanding invocations and complete survivors `NOT_READY`.
4. Sweep remaining entries in `ReleaseSet` in strict phase order (prepared calls -> subscriptions ->
   routes -> remote Runtime Control bindings) and wait for the releases that other threads have begun
   (a `Detach` job may be inside one), drain and join the confined publisher thread (G337/destroy_order),
   close and join the module thread and lazy service thread, re-sweep `ReleaseSet`, and destroy all
   remaining suspended coroutine frames (`TaskTracker::destroy_all()`, Fable S9).
5. Destroy the author's module object (`instance.reset()`).

A `_MODULE_init` that fails gives the host nothing to destroy, so it makes steps 3 to 5 itself before it
returns (IF l.1606-1607): the routes, subscriptions and calls that `create` opened are released, and the
SDK's threads are joined. `destroy()` is not called.

## 7. Consumers (`RouteSet` & Typed Clients)

- Construct a `RouteSet` via `RouteSet::create(init.services)`.
- Open routes with `set.open_route(req, on_route_end)` and wrap each `Route` in the generated
  `::logos::client::<Module>Client(route)`.
- Every `Subscription` enforces G339's **1024-event** delivery bound: exceeding 1024 queued events drains
  already-queued events, unsubscribes, and fires `on_end(ErrorCode::Module)`. An event that there is no
  memory for, or that has no bytes, ends it in the same way.
- A typed subscription (`subscribe<Ev>`, or a generated client's) also ends when an event does not decode as
  `Ev`: the helper cannot deliver it, and skips none (IF l.1472). It is unsubscribed, `on_end(ErrorCode::Module)`
  runs once, and the events queued behind it are dropped, not drained. One line on standard error names the
  event. The usual cause is an event name paired with another event's type, so do not subscribe again without
  a change. A raw subscription gets the bytes as they are.
- `unsubscribe()` that answers OK discards what is still queued, and nothing reaches the handler after it. One that
  fails changes nothing: the `Subscription` is still yours, events go on reaching the handler, and you can ask again.
  (The binding keeps that subscription too, IF l.1422, l.1428. That the SDK does is its own promise.) One runs at a
  time: a second `unsubscribe()` of the same subscription meanwhile, also on another thread, answers `NOT_READY` and
  changes nothing. One after a success answers OK. An event that cannot be queued while an `unsubscribe()` runs still
  ends the subscription with `MODULE_ERROR` once that one has failed (G339).
- That OK comes after the handler that runs has returned (IF l.1416-1419), so you can free what it uses. It does so
  when another thread releases the route, closes the route set or destroys the instance meanwhile, and these wait for
  the handler too, whichever comes first. A thread that is itself in a handler or an end callback of that route does
  not wait. In shared mode the places below do not wait either for an end that another thread began. In confined mode
  they wait as the first one does. A handler that ended its own subscription is still in its last frame. Another
  thread that then calls `unsubscribe()`, drops the `Subscription` or releases the route waits for it.
- A release ends a subscription whatever the binding answers: dropping the `Subscription`, its route's release,
  `RouteSet::close()` and destroy. So does an end that the SDK makes itself (the bound, an event that does not
  decode). If the binding refused to unsubscribe for that end, a later `unsubscribe()` asks it again.
- Self-unsubscribing inside an event handler is safe and avoids self-join deadlock. Another subscription of the
  same route is not the handler's to end (IF l.1937-1940): `unsubscribe()` answers `NOT_READY` and leaves it as
  it was, and a `Subscription` dropped there is ended later, on the service thread.
- A completion or event callback that there is no memory for is refused: `prepare_*`, `call_*_async` and
  `subscribe` answer `MODULE_ERROR`, and make no call or subscription.
- In shared mode each subscription has a delivery worker, and end reports and `prepare_*` completions run
  on the Runtime's thread. In confined mode event handlers, end reports and completions all run on the
  module thread. One that still waits there when its subscription, call or route is released never runs.
- A `co_await`ed call is answered also when its route's release, `RouteSet::close()` or another holder of the
  `AsyncCall` releases it: `CANCELLED` if it was submitted (IF l.2041), else `NOT_READY`. At destroy the handler
  may not run on to see it (§5).
- The operations on one `Route` (and its copies) run one at a time, its release included (IF l.1934): a
  blocking call holds the route until it returns. Use another route for calls that must run at once. In
  one of the route's end callbacks, and inside an operation on it (a blocking call that enters your module again on
  its thread), calls are refused `NOT_READY`, and `release()` and `unsubscribe()` are done later on the service
  thread. That `unsubscribe()` answers OK before the binding is asked (G339). If it fails then, nobody is told: the
  handler hears nothing more, and the subscription stays at the binding until the route's release, which asks again.
- **When your release or close returns, the handlers and completions of what it ends have returned** (IF l.1434,
  l.1483-1484, l.2041, l.2045), and the operation in progress is over, so you can free what they use. That is so for
  `RouteSet::close()`, `Route::release()`, `unsubscribe()`, the release of a call, the end of a handle's scope, and
  destroy, also when another thread's came first, or one that a callback handed off. The exceptions:
  - In a callback or an operation of what it ends, it does not wait, and what it ends there goes later, on the service
    thread.
  - In some places a second end does not wait for the one that another thread began, because that one may be waiting
    for it [IMPL]: a second `unsubscribe()` or drop of a subscription, a second release of a route or of a call, and a
    second close of the route set. Those places are any completion, event handler or end callback, the service thread,
    which resumes a shared instance's coroutines, and an operation that re-entered your module. The last one is a
    method or handler of your module that runs nested in your module's own synchronous call, on the same thread. Its
    author cannot see that it does. A route's first release there still waits for every handler of the route, also one
    whose subscription another thread's `unsubscribe()` began to end.
  - Nor does it where a release drops a handler: the destructor of what the handler captured runs inside that release.
- What you end first you wait for in those places too. So end nothing in a callback that has a handler or completion
  waiting for that callback: in a call's completion, not the subscription whose handler drops that call.
- So make none of them while you hold a lock that one of those handlers or completions takes (IF l.1485, l.2043), and
  none inside a provider handler on another thread that a synchronous call on one of the set's routes waits for. Each
  of the two waits for the other for ever. A handler that such a call runs on its own thread (IF l.1924-1928) does not
  wait: what uses the route is done on the service thread, after the call.
- And let no handler or completion wait for something that only the service thread runs, such as a release made later
  or, in shared mode, a coroutine's resume. That thread may be waiting for the handler, in a release of its own.
- A call is never released from inside its own completion (IF l.2043). Its handle's release there, its
  route's, `RouteSet::close()`, and the callback letting go of the last of them are all done later, on the
  service thread.
- **Keep a submitted `PreparedCall` until its completion ran,** or until the instance is destroyed. Releasing or
  destroying it earlier cancels the call (IF l.2041), and one that is submitted and dropped at once may never
  reach its provider. An `AsyncCall` dropped before it was awaited to the end cancels its call too.
- `PreparedCall` and `AsyncCall<Resp>` enforce all four INTERFACE §2.9.1 release cases (Case 1
  completion-thread release hand-off, Case 2 wipe on discard, Case 3 phased sweep at destroy step 4,
  Case 4 `in_op` synchronization with active `submit`/`cancel`).

### 7.1 Route leases (`RouteLease`)

A route's authority ends at its `expires_at`, and then every call on it fails. `set.lease(request, options)` keeps
one route usable instead, under the rules that every SDK shares: logos-sdk-common's `docs/ROUTE-LEASE.md` (R1-R12).
The C++ choices:

- **Making one.** `RouteSet::lease` takes a `RouteRequest` of cardinality `single` with a schema (else
  `INVALID_PARAMS`) and makes no Runtime Control call: the route opens at the first use, with the request's key, or a
  fresh one when it has none. One lease is for one contract: an interface that the provider implements is a contract
  of its own, and takes a lease of its own (R1). All of `LeaseOptions` may stay empty:
  - `clock`, the wall clock in Unix milliseconds, and `monotonic`, a clock that is never set. The lease reads both at
    each use, and the smaller rest counts (R3). Without `monotonic` a given `clock` is used for both; without either
    they are the system's. Both may be called on any thread, and no more once the lease or its route set is closed.
    A close waits for a reading of them that is under way, so a clock closes nothing (R3).
  - `on_replaced`, the replacement hook (R6), and `on_end`, the lease's end (R11).
- **The handle.** `lease.route(deadline_ms)` gives the handle for a call. It renews first when less than
  `max(validity / 10, kLeaseRenewFloorMs)` is left, or less than the deadline (R2), or when the handle's end was
  reported: a handle's end is not its route's (R4). It opens a new route, with a fresh request key, when a renewal was
  refused with `NOT_AUTHORISED` or `NOT_READY` and the handle has ended or refused a call. A refused renewal behind a
  live handle is only a failed one: the handle stays.
- **A renewal keeps the handle,** and its subscriptions, wherever the Runtime applied the renewal to them. The lease
  makes a new handle after the old one's end, after a call it refused, and once after `not-continued` with a
  descriptor. `lease.expires_at()` is the end it counts to: the route's, or the earlier end of a remote session
  (`RenewalSession`).
- **The pause.** After a renewal that failed or moved no end, the lease waits a quarter of what is left, at least
  `kLeasePauseFloorMs`, before the next one. A use that the handle fits gets the handle meanwhile.
- Renewals and opens run one at a time. A second thread waits for the running one rather than take a handle that may
  end first, and then gets what the first gets, whatever it has left: no better one exists.
- **Calls:** `lease.call([&](const Route& r) { return ...; }, deadline_ms)` runs the call, and once more on another
  handle when it failed with a code that `retry_is_safe` allows, `NOT_AUTHORISED` or `NOT_READY` only (R7). Build the
  request outside the lambda, so a retry reuses its idempotency values. `TRANSPORT_ERROR` is never retried: it does not
  prove that the provider did not run the call.
- **Typed clients:** `<Module>Client(lease)` asks the lease for the handle at each call, and retries as `call` does,
  also a prepared or coroutine call whose preparation was refused (R9). `<Module>Client(route)` keeps its one handle.
- **Subscriptions:** make them through the lease, with `lease.subscribe<Ev>(...)` or a lease client's
  `subscribe_<event>(...)`, and the lease carries each to every new handle itself (R6). At a replacement, before the
  hook, it subscribes on the new handle, then ends the part on the old one, whose waiting events the handler still
  gets. You hold one `Subscription` throughout; it holds the lease too.
  - Its `on_end` hears only its own end, once: the Runtime's (`NOT_AUTHORISED` when you may no longer receive the
    event), `MODULE_ERROR` from the SDK (the delivery bound, an event that does not decode), a resubscription refused
    with a contract error or too often, or the lease's end. A handle's end is carried past.
  - At a new handle the delivery bound counts again, so a move alone ends nothing. But never more than two bounds of
    events wait (2,048), however many handles brought them: past that it ends as at the bound.
  - A resubscription refused with `NOT_AUTHORISED`, `NOT_READY` or `TRANSPORT_ERROR` is tried again: at the next
    replacement, and at a use of the lease after 1 s, then 2 s, up to 30 s. Meanwhile the old part delivers until its
    handle ends. After that a refusal ends the subscription when it is at least the fifth in a row and comes 15 s or
    more after the first; `on_end` hears its code [G1417]. So with a use each second you hear of it after about 15 s.
  - A closed lease ends them without `on_end`.
  - An event may come twice at a replacement, and in shared mode on two threads at once.
- A subscription made on a handle (`route->subscribe<Ev>(...)`) lives on it and ends with it. Move it in `on_replaced`:
  subscribe on `new_route`, then end the old subscription.
- **A consumer that only listens** calls `renew_if_due()` from a loop or a timer, at most half of
  `max(validity / 10, 5 s)` apart; once a second is a good default. Off a confined module's thread it answers a failed
  renewal. Act on it: nothing else tells a listener that the lease has nothing for it. Expect a duplicate or a gap at a
  replacement: nothing is replayed (INTERFACE l.1395), so read the state again where it matters.
  - `renew_now()` renews although nothing is due, for a provider that ends an admission without traffic. It answers
    success when the Runtime renewed the route and the lease has a handle, also when no end moved.
  - `renewal_failure()` answers the failure of the last renewal or open until one succeeds. In the pause after a failed
    one `renew_if_due()` answers success, and another thread's use may have run it, so ask this when you show the state.
    Of a lease that has ended or is closed it answers what each use does.
  - `left_ms()` answers what the handle still has, as far as the lease knows, or that there is no live one. After a
    failed renewal it tells whether events can still arrive.
- **Replaced handles** stay valid for whoever holds one until their own end. The lease releases one once its end was
  reported and no prepared call is open on it, and, past `kLeaseRetiredKept` that have not ended, the oldest without
  an open call (R5).
- **On a confined module's thread,** or any thread guarded by `logos::sdk::NonBlockingThreadGuard` (such as a GUI
  toolkit's main thread), nothing blocks (R8). The renewal or open is a prepared Runtime Control call, and a new
  handle is made on a helper thread of the lease's own, since `materialize_route` can take many seconds.
  `route(deadline_ms)` gives the current handle while it has the deadline left, and refuses with `NOT_READY` otherwise.
  `route_async(deadline_ms, cb)` calls `cb` there with a handle that has it, or with the renewal's or open's failure,
  also when that renewal blocked on another thread that uses the same lease.
  - The first `route()` there always answers `NOT_READY` and opens the route in the background: start with
    `route_async`.
  - Give a deadline there. Without one the lease asks only that some time is left, and a call that outlives the
    handle's session ends with `TRANSPORT_ERROR`, which is never retried.
  - A deadline longer than the route's validity can never be met: keep a call's deadline below it.
  - `renew_if_due()` and `renew_now()` only begin the renewal there; `renew_now_async(cb)` calls back with its answer.
  - A blocking call there is refused by the SDK with `NOT_READY` before the binding is asked, and is not retried (R7):
    a lease client starts nothing for it, not even a renewal that is due. Use the prepared and coroutine calls there.
    `lease.call` cannot know that your function blocks, so it asks for a handle first, which may begin a due renewal.
    In your own retry use `retry_is_safe(failure)`, which knows the cause, not `retry_is_safe(failure.code)`.
- **A blocking call inside a handler of the lease's own route** (R7) is refused for that handle, and runs once more on
  another handle for the same route. Each event whose handler calls this way costs a renewal, a new handle, a run of the
  hook and a move of the subscriptions. When the Runtime refuses the renewal, the call fails with `NOT_READY`, and no
  second route is opened. Make the call outside the handler, with the asynchronous forms.
- **Callbacks** (R12) run after the lease's own work and never under its lock: on the module thread of a confined
  instance; else on the thread of the use that found them due, or on the service thread when that use is made inside a
  route's handler or a completion. Hooks run one at a time, in the order of the replacements; inside one, `route()`
  gives the new handle and renews nothing. Each callback may close the lease. A subscription's `on_end` should not
  close the route set. `RouteSet::close()` returns when none of them runs on another thread, also of a lease that was
  closed before. Made in one of them, `RouteSet::close()` returns at once, and a remote binding is released with
  `release_async`. The answers to `route_async`, `renew_now_async` and `close_async` are not among them: no close waits
  for those. `lease.close()` waits for no hook and no lease's end, but in a plain module it does wait for a
  subscription's handler, its `on_end` too, that runs on another thread: hold no lock there that such a handler takes.
  That holds in a hook and in the lease's end as well. They run on the thread of a use, so when one of them closes the
  lease, make no use under such a lock either.
- **At the module's stop** the lease calls none of them, and reads no clock of yours, once your `destroy()` has returned.
  One that has begun by then goes on, on a thread of the SDK's: your object is deleted only after it, but what
  `destroy()` itself frees may be gone. So close the route set there first. Handlers of events may begin until the set
  is closed. No other thread may still be closing the set, or using a lease of it, when your `destroy()` returns: the
  module's stop does not wait for all of that, and deletes the instance, which both use.
- **Closing.** `lease.close()` releases the lease's handles and closes its route at the Runtime by name; the lease opens
  nothing more and calls nothing back, not even a waiting `route_async`, and what you gave it (the callbacks, the
  clocks) goes, although a copy of the lease lives on. On a confined module's thread it returns at
  once and the rest ends in the background; `close_async(cb)` calls back when it has. `RouteSet::close()` closes its
  leases first. So does letting go of the last copy of the lease and of the last `Subscription` made through it: keep
  one of them.
- Known follow-up (Fable's close of the lease review, 2026-12-10): if an allocation fails while a renewal's end
  answers the waiting `route_async` callbacks, the callbacks it has already taken from the waiting list can be lost,
  never called. This happens only when memory runs out.

#### Over a remote Runtime Control binding

A lease over `conn.route_set()` ends with the binding (R11), and never gets a new admission by itself: connect again,
make a new lease, subscribe, and read your state again.

- Under Open Admission it ends with `NOT_AUTHORISED` when a renewal and an open were both refused and the handle has
  ended. It ends with `NOT_READY` when the binding is released. Each carried subscription hears its `on_end` first.
  When all of those have returned, the lease hears its own, once. Every later use answers the same code and asks
  nothing of the Runtime.
- It can end so while the admission lives: your own Runtime may not use the remote one for a while, and the route runs
  out meanwhile. The lease cannot tell the two apart. Connect again: an admission that lives is shared.
- **`conn.release()` does it all before it returns:** it closes each lease's route by name, calls the end callbacks,
  closes what else was made over the binding, waits for what still runs, and gives the binding back.
- **On a confined module's thread, release with `conn.release_async(cb)`,** and also inside a callback and under a
  `NonBlockingThreadGuard`. It does the same in the background, with every end callback, and calls `cb` last.
- `release()` in those places cannot wait. It writes one line on standard error, the rest goes on in the background,
  and none of your handlers and callbacks begins any more for what was made over the binding, so nobody hears the end.
  Off a confined module's thread, one that had begun on another thread may still be running when it returns. A
  coroutine that waits for a call is resumed all the same.
- **When the module's stop finds a release unfinished,** it does the rest itself and calls none of your callbacks, `cb`
  neither. Whatever they free, your `destroy()` must free too.
- Dropping `conn` does the same work silently: its owner may be half destroyed.
- `connect_remote` waits up to `kRemoteReleaseWait` for a release that is still in the background, or it would get the
  admission that the release is about to give up. Inside a callback, a lease's too, it does not wait: release with
  `release_async(cb)` there and, in a plain module, connect in `cb`. In a confined module `cb` runs on the module's
  thread, where `connect_remote` is refused: once `cb` has run, connect from a thread of your own.
- Under Mutual Runtime Enrollment there is no admission, and such a lease does not end by itself: once the connection
  is lost, each use fails with `TRANSPORT_ERROR`.

### 7.2 A host app's bridge (`HostBridge`)

An app that contains the Runtime (core's `docs/STANDALONE-APP.md`) calls other modules through a small module of its
own, its bridge. You write neither that module nor its rules. One file, `<module>.bridge`, names the contracts that the
app uses. The generator here writes the class that the app holds, and core's `lcn-app-config bridge` writes the rules
that permit exactly those calls. All of this section is our own choice `[IMPL]`; the specs know no host app's bridge.

**Making it.** The class is compiled into the app's own program, on a phone into the app's one library:

```nix
bridge = logos-sdk-cpp.lib.mkLogosCppHostBridge {
  system = "aarch64-darwin";
  moduleName = "app_bridge";                    # the class is logos::host::AppBridge
  bindings = {
    meter = { description = ./meter_module.lcnbd; methods = [ "read" ]; };
    ledger = { description = ./ledger_module.lcnbd; reach = "facade"; };
  };
  runtimeControl = [ "list_modules" ];          # what the app itself asks the Runtime; empty when left out
};
```

- Put `${bridge}/include` on the include path, beside the SDK's, and compile everything in `${bridge}/src`: the
  `.cpp` files and one `.c` file. `${bridge}/app_bridge.bridge` is for `lcn-app-config bridge`.
- `reach` is `local` for a module in the app's own Runtime, which is the default, or `facade` for one on another Runtime
  that this Runtime presents. Behind a facade the methods with a marked payload are left out, and the class says so in a
  comment. `open-admission` is part of the file's format, but the generator refuses it for now.
- `methods` and `events` make the list shorter. The contract's client keeps its other methods, but the Runtime refuses
  them, and a comment above the accessor names them. An empty `events` list also means that no event arrives.
- Without Nix, run the commands of `nix/host-bridge.nix` yourself: `lcn-common bridge`, `describe`, `static-table`, and
  `logos-cpp-gen render`, `client` and
  `logos-cpp-gen bridge app_bridge.bridge --bind:meter=meter_module.lcnbd --bind:ledger=ledger_module.lcnbd --out:DIR`.
  It checks each description against the file and refuses one of another contract, or without a named declaration.

**Using it:**

```cpp
logos::host::BridgeCallbacks callbacks;
callbacks.on_state = [&](std::string_view alias, const logos::host::BindingState& s) {
    app.post([&, alias = std::string(alias), s] { app.binding_changed(alias, s); });  // not here: see below
};
auto made = logos::host::AppBridge::create(callbacks);        // before logos_runtime_start
if (!made) return report(made.error());
std::unique_ptr<logos::host::AppBridge> bridge = std::move(*made);
logos_runtime_register_binding(runtime, &bridge->binding());  // a phone's app registers its own static table
// ... logos_runtime_start(...) ...
if (auto ready = bridge->wait_ready(std::chrono::seconds(10)); !ready) return report(ready.error());
auto answer = bridge->meter().read({.channel = 3});
```

- **There is one of a kind in a process.** `create` answers `NOT_READY` while the process has another of the same
  class. Without one the module's start fails and says so.
- **Take the client anew for each use,** as `bridge->meter()`. It is a client over a lease (7.1), so renewals, new
  routes and the safe retries are done for you. A client that you kept answers `NOT_READY` once the Runtime has
  restarted the bridge's module. So does every call while the module does not run.
- **`wait_ready(timeout)`** waits until the module runs and every binding has a route. Its failure begins with the
  binding's alias. `NOT_AUTHORISED` ends the wait at once: the rules refuse the route, or no decision could be obtained.
  Every other code is tried again until the timeout.
- **`wake()`** looks at every binding now. Call it when the app comes to the front or the network has changed.
- **`events()`** has a class for each binding with events, by the same alias, and one function there for each event:
  `bridge->events().meter().subscribe_changed_event(handler, on_end)`. See "Threads" below.
- **`calls()`** has one for each binding with methods, and one function there for each method:
  `bridge->calls().meter().read(request, on_answer)`. See "Threads" below too.
- **`on_worker(job)`** runs a job on the bridge's own worker thread. See there as well.
- **`runtime_control()`** has one method for each name in `runtimeControl`, and no other.

**What `on_state` tells.** One thread for each binding asks its lease every second, also when the app makes no call, so
an app that only listens keeps its events. A binding that the worker uses has a second one, for the worker's route (see
"Threads"). `on_state` is called on the binding's first thread. It speaks of the window's route, and
`events_may_be_missing` of both, so that the app has one place to look. A failure of the worker's route comes through
the call of the job that meets it.

| What it says | What it means | What the app does |
|---|---|---|
| `Ready`, with a higher `count` | All that the app held of this binding is dead. The first one has 1 | Takes the client, subscribes and reads its state again |
| `Ready`, with `events_may_be_missing` | Clients and subscriptions go on, but events may have been lost | Reads its state again, and subscribes to nothing |
| `Ready`, with neither | A failure has passed, and nothing was lost | Shows that it works again |
| `Failing`, with `failure` | A renewal or a new route failed. It kills nothing | Shows it at most. Calls may fail and events may stop |

- Subscribe on a higher `count` and nowhere else, or the app hears each event twice.
- The callback runs on the binding's own thread, which renews nothing meanwhile. Note the state there and act on another
  thread. Every function of the bridge may be called in it but `wait_ready`, which is refused.
- A subscription has its own `on_end` as well: for the delivery bound, an event that does not decode, or an event that
  the app may no longer receive. The binding is `Ready` all the same, and only that subscription is over.
- Two gaps go unsaid:
  - When a new handle refuses a carried subscription for some seconds and then takes it, the events of that time are
    lost, although `Ready` came before. A refusal that stays ends the subscription, and `on_end` tells.
  - When a connection to another Runtime dies without a sign, its handle is silent until the Runtime notices. If the
    route is renewed in that time, the old handle has not ended yet, and `Ready` comes without `events_may_be_missing`.
- What a handler of an event or of an answer throws fails the bridge's module, as in every module (§5). What `on_state`
  and a job throw is noted, and the bridge goes on.

**Threads.** The thread that draws the app's window must never wait for the Runtime. Keep a
`logos::host::WindowThread` on it for as long as it uses the bridge. The SDK then refuses a blocking call there at once
with `NOT_READY`. The window has four ways that never wait:

```cpp
const logos::host::WindowThread window;                       // on the window's thread, once

// 1. A call of the bridge's: made at once, given up at once. The answer comes on another thread.
auto call = bridge->calls().meter().read({.channel = 3}, [&app, screen = std::weak_ptr(screen)](auto answer) {
    app.post(/* ... */);
});
if (call) screen->reading = std::move(*call);                 // a logos::host::Call, which is given up with the screen

// 2. The bridge's worker, for whatever may wait. Ask for the client inside the job.
bridge->on_worker([&] { auto answer = bridge->meter().read({.channel = 3}); app.post(/* ... */); });

// 3. and 4. A subscription of the bridge's: made at once, ended at once.
auto sub = bridge->events().meter().subscribe_changed_event(
    [&app, screen = std::weak_ptr(screen)](const meter::Changed_event& e) { app.post(/* ... */); },
    [&app](logos::sdk::ErrorCode why) { app.post(/* ... */); });
if (sub) screen->readings = std::move(*sub);                  // a logos::host::Subscription, which ends with the screen
```

| What the window does | What it can answer | What the app does then |
|---|---|---|
| `calls()…` | `NOT_READY` while the bridge's module does not run, and while the lease renews the route, which it also does when the route ends sooner than the call may take | Tries again a little later, or gives the call to the worker |
| `on_worker` | `NOT_READY` while the bridge's module does not run, and when 1,024 jobs wait | Shows that the app is not ready |
| `events()…subscribe_…` | As `on_worker`. What the Runtime refuses comes through `on_end`, with the code | Shows it. Not again at once: a refusal may last |

- **The worker** runs one job after the other. A long job costs the window no route, but the jobs and the subscriptions
  after it wait. So does what the app gives up meanwhile, a call, a subscription or a refused job: it is kept until the
  worker comes to it, with no bound on how much. A call in a job that lasts longer than the worker's own route can cost
  that one, and `events_may_be_missing` tells. A job may give another job, and may wait for the Runtime's shutdown. It
  may not destroy the bridge: that ends the process with a message.
- **The worker has a route of its own** for each binding that it uses. The operations on one route's handle run one at a
  time `[SPEC INTERFACE l.1946]`, so without it the window's call would wait for a blocking call of the worker. The
  first job that uses a binding makes that route: its call takes as long as a new route does, and can be refused as one.
  - Blocking calls on *other* threads of the app use the window's route. Give them to the worker, or the window can
    wait.
  - In Runtime Control and in the diagnostics the app shows up with two routes to such a module.
- **The end of a subscription or a call** is `end()` or its destructor, and never waits. A call that is under way is
  cancelled at once; it may have reached the provider all the same. After it no handler and no `on_end` begins,
  but for one that another thread runs, or is about to run, at that moment. So it must not use what the app frees with
  the object: hand the event or the answer to the window's thread, and hold what you use there weakly, as above.
- **What a job holds** is destroyed on the worker, whether the job ran, was refused, or was dropped because the
  module stopped before its turn. So its end may wait. A `logos::host::Call` or `Subscription` in it ends as anywhere
  else, and its handler does not begin any more.
- **The clients' own `subscribe_…`** and the end of the `logos::sdk::Subscription` that they give wait, also on a thread
  with the mark. So does the end of a `logos::sdk::PreparedCall` that is under way, which the clients' `prepare_…` give:
  it waits until the completion has run. They belong in a job, or on another thread of the app's.

**The end.** Keep this order:

1. `logos_runtime_request_shutdown`, then `logos_runtime_wait_for_shutdown`. This and step 3 may wait, so they belong on
   a thread of the app's that is not the window's.
2. If that answered `LOGOS_OK`, let go of every client, every `logos::sdk::Subscription` and every
   `logos::sdk::PreparedCall` that came from the bridge. The stop has ended them, so this waits for nothing. Not before
   the shutdown: such an end waits for a blocking call that is under way on the same route, and only the shutdown
   cancels that one. A `logos::host::Subscription` or `Call` may stay: it does nothing once the bridge is gone.
3. Then destroy the bridge, and not inside `on_state` or a job: that ends the process with a message. This waits for the
   job that the worker runs.
4. **If the shutdown answered anything else, let go of nothing, and destroy neither the bridge nor the Runtime.**
   Something in this process may still run that nobody can end, and the bridge's destructor would wait for it for ever.
   A handler can even begin now, also while the app writes, so guard what both use. Write and flush what the app must
   keep, since `std::_Exit` need not flush a stream, and end the process with that. A return from `main` would run that
   destructor if `main` or a static object holds the bridge, and `std::exit` if a static object does.

**What must live how long.** Until the shutdown has answered, `on_state` and every handler can still run, and the job
that runs can until the bridge is destroyed. The shutdown waits for a handler that runs, and after `LOGOS_OK` none
begins. So:

- What they use lives that long, or they hold it weakly, as in the example above. Then a screen may go at any time.
- None of them waits for the thread that shuts the Runtime down, or for one that waits for it: post to the window's
  thread, and do not wait there for the answer.
- Nothing has to go before the shutdown. A screen that closes while the app runs gives up its
  `logos::host::Subscription` and `Call`, whose end never waits, and lets go of a client's own objects in a job.

A call that another thread of the app has under way when the module stops ends with an error, and the bridge keeps what
that call still uses until the bridge itself goes. That is why it goes last. A `logos::host::Call` under way is
cancelled, and its handler told so: it runs once, with `CANCELLED`, before the module's stop is over, and so before a
shutdown answers `LOGOS_OK` `[SPEC INTERFACE l.2052]`. None begins after `LOGOS_OK`. A blocking call of another thread,
on the same binding or on one that closes before it, can hold the handler back until that call has ended, also beyond a
shutdown that gives up. Do not take `CANCELLED` as the one sign of your own shutdown: `NOT_READY` or `TRANSPORT_ERROR`
can come a moment before. A `logos::host::Subscription` that was made ends without its `on_end`; one that the worker is
making right then tells it `NOT_READY`. The stop drops the jobs that wait, and the worker destroys them. The one that
runs goes on, and from then on every client answers it with `NOT_READY`.

**The stop waits for a blocking call that is under way,** in a job or on another thread. The Runtime cancels it. A
provider that reacts ends it at once. If the provider does not react, the shutdown gives up after `shutdown_grace_ms`
(10 s by default) and says so: `LOGOS_ERR_MODULE`. The Runtime ends its Module Hosts then, and with them a call to a
provider in one. A provider in the app's own process cannot be ended, as on a phone, where every provider is one: such a
call lasts as long as the method runs. So give a call that can last to `calls()`: its end waits for no provider
`[SPEC INTERFACE l.2053]`.

## 8. Packaging & CMake / Nix Integration

- **CMake:** `find_package(LogosSdk REQUIRED)` provides `LogosSdk::sdk`, `LOGOS_CPP_GEN`,
  `LOGOS_MODULE_CHECK`, and `logos_configure_module_target(...)`. See `template/CMakeLists.txt`.
  A version may be asked for, as `find_package(LogosSdk 0.1 REQUIRED)`: below 1.0 it matches the same minor
  version only, at or above the one asked for. `LogosSdk::sdk`'s include directory also holds the C headers
  the shipped renders in `logos/sdk/gen/` include.
  - **Android:** configure with the NDK's toolchain file (`$NDK` is the NDK's root; logos-sdk-common's
    `android-ndk` has it at `libexec/android-sdk/ndk-bundle`) and name the package's directory, since the
    toolchain file confines package searches to the NDK's sysroot:
    ```sh
    cmake -B build -DCMAKE_TOOLCHAIN_FILE=$NDK/build/cmake/android.toolchain.cmake \
      -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-33 -DCMAKE_BUILD_TYPE=Release \
      -DLogosSdk_DIR=<logos-sdk-cpp>/lib/cmake/LogosSdk
    ```
  - **iOS:** CMake's own iOS support with Xcode's clang, for `iphoneos` or `iphonesimulator`:
    ```sh
    cmake -B build -DCMAKE_SYSTEM_NAME=iOS -DCMAKE_OSX_SYSROOT=$(xcrun --sdk iphoneos --show-sdk-path) \
      -DCMAKE_OSX_ARCHITECTURES=arm64 -DCMAKE_OSX_DEPLOYMENT_TARGET=15.0 -DCMAKE_BUILD_TYPE=Release \
      -DLogosSdk_DIR=<logos-sdk-cpp>/lib/cmake/LogosSdk
    ```
  - The flake's `template-android-*` packages and `nix run .#build-ios-template-framework` (on an arm64 Mac
    with Xcode) build the template these ways through `mkLogosCppModule` (below), and audit each library;
    `nix run .#build-ios-template` builds M1.7's plain dylibs. The apps use the Xcode that `xcode-select`
    names; `DEVELOPER_DIR` is not read, since a Nix shell points it at Nix's macOS SDK.
- **Nix:** Use `logos-sdk-cpp.lib.mkLogosCppModule` to build a CMake module against `logos-sdk-cpp`,
  verify its binary with `logos-module-check`, and expose `passthru.conformCheck`.
  - **For Windows, give it `windowsPkgs`:** a package set for x86_64 Windows with the UCRT, `pkgsCross.ucrt64` or your
    own, on an x86_64 Linux host. Everything in one package should come from one such set, so that it has one compiler.
    It gives `$out/lib/lib<libName>.dll`, checked by `logos-module-check` on Linux. `passthru.conformCheck` is empty.
    ```nix
    logos-sdk-cpp.lib.mkLogosCppModule {
      system = "x86_64-linux";
      windowsPkgs = nixpkgs.legacyPackages.x86_64-linux.pkgsCross.ucrt64;
      # the rest as for Linux; exportsFile is the .map file
    }
    ```
    The SDK's own tests are built for Windows by `nix build .#windows-test-suite`, or with your compiler by
    `lib.x86_64-linux.mkWindowsTestSuite { windowsPkgs = …; }`. Copy the result to a Windows machine and run
    `run-suite.ps1` in it.
  - **For a phone, give it a `target`** (mobile plan M2.4), one of the Rust SDK's names:
    `x86_64-linux-android` and `aarch64-linux-android` (a derivation, on x86_64 Linux, with
    logos-sdk-common's `android-ndk`, API 33), or `aarch64-apple-ios` and `aarch64-apple-ios-sim` (an app,
    on an arm64 Mac, that builds the module with the host's Xcode when it runs, iOS 15.0).
    `lib.<system>.mobileTargets` lists the ones a host builds. Another target, or one the host cannot
    build, is refused at evaluation, as are `placement = "process"` and `sharedRuntime` (a phone has one
    process and no Module Host). `exportsFile` is the module's version script (`.map`) for Android and its
    ld64 list (`.exp`) for iOS.
  - Android gives `$out/lib/lib<libName>.so` with `build.log` and `audit.txt`. iOS's app, `<app> [DIR]`,
    writes `DIR/<libName>.framework` (the library as `<libName>`, install name
    `@rpath/<libName>.framework/<libName>`, an `Info.plist` with `MinimumOSVersion` 15.0, signed ad hoc for
    the embedding app to sign again) with `build.log` and `audit.txt`. Every library passes
    logos-sdk-common's `mobile-audit` in place of `logos-module-check`, and nothing runs it on the host, so
    `passthru.conformCheck` is empty. A library the audit refuses is not written.
  - **A module's own native dependencies** (a C library it links statically) are built for the same
    target in its `preConfigure`, which runs before CMake with `LOGOS_TARGET`, `LOGOS_AUTOCONF_HOST` (a
    configure script's `--host`), `LOGOS_CC`, `LOGOS_CXX`, `LOGOS_AR`, `LOGOS_RANLIB`,
    `LOGOS_TARGET_CFLAGS` (the target, its lowest OS version, the SDK and `-fPIC`) and
    `LOGOS_DEPS_PREFIX` (an empty directory) in its environment, and adds its CMake arguments to the bash
    array `cmakeFlagsArray`. On iOS these are known only when the app runs, so the dependency cannot be a
    derivation of its own. openmetrics_module builds libmicrohttpd this way.
  - A package the module's CMake project finds is named by its directory (`-D<Pkg>_DIR=`): the NDK's
    toolchain file confines package searches to its sysroot.
- **Binary checker:** Run `logos-module-check <lib> --exports <map|exp> --lang cpp --placement direct`
  to verify zero shared C++ runtime dependencies, exact exports, zero `STB_GNU_UNIQUE`, glibc floor,
  versioned undefineds, no `STATIC_TLS`/`TEXTREL`, `/nix/store` `RUNPATH`, and non-exec `GNU_STACK`.
  For a `.dll`, on any system: exact exports, only Windows' own libraries, ASLR and DEP (§3).
