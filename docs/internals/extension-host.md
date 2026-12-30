# The extension host

Extensions run in `contour-extension-host`, a process Contour starts for them, one per extension and per
hosting process: the status line's, in the GUI and the daemon, and the daemon's own daemon-scoped ones. That process compiles the extension's WebAssembly module to native
code, runs it, and is locked in the platform's sandbox before it runs any of it. This page explains why,
and how the pieces fit together. What an extension sees is in [Extensions](../extensions.md);
nothing here changes it.

## Why a process of its own

Extensions used to run inside Contour, on WAMR's fast interpreter, with every JIT and AOT mode off. That
was deliberate: Contour maps no executable memory and installs no process-wide signal handler. It was
also too slow for the heavier guests, which spent tens of milliseconds of a 50 ms (status line) or
200 ms (daemon world) call deadline on parsing alone.

Compiling guest code to native code is what makes it fast, and that needs executable memory and fault
handlers. Contour may not have either, so the compiled code runs elsewhere: in a helper process that is
allowed both, and is allowed nothing else. A crash, a hang or an exploited engine bug then takes down that
one extension and nothing more. This is Chrome's renderer model.

The approaches weighed were:

| Approach | Trade-off |
|----------|-----------|
| WAMR AOT (`wamrc`) at build time for the bundled guests | The smallest change, but user modules stay slow, an `.aot` file is tied to an architecture and a WAMR version, and the build needs LLVM. |
| WAMR's LLVM JIT in a helper | Compiles everything, but links LLVM, compiles slowly on first use, and Fast JIT is x86-64 only. |
| **Wasmtime in a sandboxed helper** | Compiles every module, has the most security review of the three, and its epoch interruption fits the deadline model. Costs a new dependency, packaging work and a weaker macOS entitlement. |

Wasmtime in a sandboxed helper was picked. WAMR stays, as the engine of platforms and packages without
Wasmtime, and it runs inside the same sandboxed helper. Isolation is then the same everywhere, and only
the speed differs.

## Shape

```
 Contour (GUI or daemon)                                 contour-extension-host (one per extension)
 ───────────────────────                                 ──────────────────────────────────────────
 ExtensionRuntime ─ ExtensionRegistry (identity, breaker)
   │ IWasmBackend
 RemoteBackend ── ExtensionHostSupervisor (one thread)
   │  HelperIncarnation (one per helper started)
   ├── lane channels 0..3 ──────────────────────────────►  executor threads 0..3 ─┐
   ├── control channel ─────────────────────────────────►  control thread         ├─ HostServer
   ├── interrupt page + wake signal ────────────────────►  InterruptListener      │    │
   └── guest memory objects (Shared mode) ◄────────────►   linear memories ───────┘  IHostedEngine
                                                                                    ├ WasmtimeEngine
                                                                                    └ WamrEngine
```

- **`RemoteBackend`** (`src/vtextension/wasm/remote/`) implements the engine-neutral seam
  (`WasmRuntime.hpp`) by forwarding every runtime, module and instance to a host. It links no engine.
  Backends of one kind share a `RemoteKindState`, which holds the runtime generation and which thread holds
  which lane. Modules loaded under one identity share a host.
- **`HelperIncarnation`** is one started helper as the parent drives it: the handshake, the control
  channel (shared under a mutex), the lanes (one per calling thread, no lock), and the handle on the
  process. Once anything on any channel goes wrong, the incarnation is dead for good, and every later call
  into its instances fails `CallFailure::HostCrashed`. The next instantiation starts a new incarnation.
- **`ExtensionHostSupervisor`** (`remote/process/`) is the one thread per hosting process that launches,
  watches, reaps and kills every helper, and keeps their timers. A launch blocks its caller until it is
  done; everything else is posted and returns at once, so dropping a module or an instance never waits
  for a helper.
- **`ProcessHostConnector`** starts helpers through an `IProcessLauncher` and hands them their channels,
  the interrupt page and the wake signal. **`InProcessHost`** is the other `IHostConnector`: it serves the
  same protocol in the same process, for the test suites.
- **`contour-extension-host`** (`src/contour-extension-host/main.cpp`) is a thin `main` over the host in
  `src/vtextension/wasm/host/`. Its **`HostServer`** serves the protocol and drives an **`IHostedEngine`**,
  the helper's own interface: the seam's operations, plus how the engine shares memory, the guard it
  needs, the devices it keeps open, and preparing a thread before lockdown. It has two implementations,
  `WasmtimeEngine` (`wasm/wasmtime/`) and `WamrEngine` (`wasm/wamr/`).
- **`ExtensionRegistry`** (`src/vtextension/`) sits above the seam. It maps an extension's identity and
  module bytes to one loaded module, so a configuration reload that changes nothing reuses the module and
  its host. Each key has one breaker: `ExtensionLimits::faultsBeforeDisable` (3) host deaths within
  `faultWindow` (60 s) open it, and then nothing of the extension is loaded or started. Every
  configuration reload closes every breaker (`resetBreakers()`).

The `check_wasm_runtime_containment` lint gate (`scripts/check-wasm-runtime-containment.py`) holds this
shape: no file outside an engine's directory includes that engine's headers, nothing outside the host,
the two engines and the helper includes `wasm/host/`, no executable links two engines, and `contour` and
the out-of-process backend's libraries (`ENGINE_FREE_TARGETS`) link no engine and no part of the host.

## Build options

| Option | Values | Meaning |
|--------|--------|---------|
| `CONTOUR_EXTENSION_HOST` | `out-of-process`, `in-process` | Where extensions run. The default is `out-of-process` on every platform in `_CONTOUR_SANDBOXED_PLATFORMS`, `in-process` elsewhere. In process means the old WAMR interpreter inside Contour. |
| `CONTOUR_WASM_RUNTIME` | `wasmtime`, `wamr`, empty | The engine. Empty (the default) picks `wasmtime` where a Wasmtime was found, extensions run out of process, and the system is not in `_CONTOUR_SANDBOXES_WITHOUT_WASMTIME`; `wamr` otherwise. `wasmtime` with `in-process` is a configure error, as is `wasmtime` with no usable Wasmtime. |
| `_CONTOUR_SANDBOXED_PLATFORMS` | rows of `<CMAKE_SYSTEM_NAME>:<processor regex>` | The platforms the helper has a sandbox on: Linux (x86_64, aarch64), Windows (x86_64), FreeBSD (amd64) and macOS (arm64, x86_64). A platform without a row would run the helper unconfined, which Contour refuses, so it runs extensions in process. |
| `_CONTOUR_SANDBOXES_WITHOUT_WASMTIME` | `CMAKE_SYSTEM_NAME`s | The systems whose sandbox cannot run Wasmtime: FreeBSD. Its sandbox caps the helper's whole address space (`RLIMIT_AS`, `addressSpaceCap()` in `HostBootstrap.hpp`) at twice what its guests may hold plus headroom, which fits WAMR. Wasmtime reserves gigabytes of address space per guest memory and guard. Configuring `CONTOUR_WASM_RUNTIME=wasmtime` explicitly on such a system is a configure error. |

Wasmtime is pinned in `cmake/ContourThirdParties.cmake` (`WASMTIME_VERSION`, an LTS release, moved from
LTS to LTS). With `CONTOUR_USE_CPM=ON`, the prebuilt C API archive for the platform is fetched and checked
against its SHA-256 (`_WASMTIME_ARCHIVES`: Linux x86_64 and aarch64, macOS x86_64 and aarch64, Windows
x86_64). Without CPM, without an archive for the platform, or with `CPM_USE_LOCAL_PACKAGES`, an installed
Wasmtime of the same major is looked for first. It is used only if its headers compile and it was built
with every feature in `_WASMTIME_REQUIRED_FEATURES`. Without either, `CONTOUR_HAVE_WASMTIME` stays off and
the default engine is WAMR. Only the helper links Wasmtime, statically. On Windows, `shell32` and `ole32`
are delay-loaded, so that an AppContainer start does not load `user32`.

The helper is built from the engine target `vtextension_<CONTOUR_WASM_RUNTIME>_helper_engine`. A build on
Wasmtime with tests also builds `contour-extension-host-wamr`, the WAMR twin, so the helper that a build
without Wasmtime ships is tested too. Neither it nor `contour-extension-host-hostile` (the helper
misbehaving on purpose, for the crash tests) is installed.

## Protocol

The protocol lives in `src/vtextension/wasm/remote/proto/`. `Pdu.hpp` defines one struct per PDU and the
enums they carry; `PduTable.hpp` has one row per PDU kind: its channels, its direction, its size cap and its
decoder. A new kind is a new row and a new `Pdu` alternative. `Codec.hpp` frames a PDU as a varint length,
a varint kind and the body, and the reader refuses a frame from its header alone if the declared length is
past the largest cap of any kind, and then past its own kind's cap. Every malformed, over-cap,
wrong-direction or wrong-channel PDU kills the helper. The current version is `ProtocolVersion` (8).

**Channels.** One control channel creates and releases runtimes, modules and instances. Four lane
channels (`MaxLaneChannels`, one per extension worker) carry one thread's calls each. A lane is served by
one helper executor thread, so no call ids are needed. During a `Call`, the helper may send `CallHost`,
and the parent answers `HostResult`; these nest on the same lane, up to `MaxCallDepth` (8) guest calls deep.

**One round trip per call (version 7).** Every message the lane exchanges costs a wake-up on each side, so a
guest call that needs nothing of the parent mid-call is one `Call` and one `CallResult`. Each host function's
row in the runtime's table (`HostFunction::delivery`, sent in `WireHostFunction`) says when the helper may
run it, and the helper decides by that row alone:

| Delivery | What the helper does | Statusline world |
|----------|----------------------|------------------|
| `Synchronous` | Sends `CallHost` and waits for `HostResult`. | `log`, `run-command`, the control verbs |
| `Deferred` | Records the call and lets the guest go on; the `CallResult` hands the calls back (`deferred`, at most `MaxDeferredHostCalls`), and the parent runs them, in order, before the call returns. Only the outermost call on the lane defers; one past the cap first sends the recorded calls as `CallHost`, in order, and recording starts over, so the order holds. | `request-frame` |
| `Prepared` | Answers from the result the `Call` carried (`prepared`): lowered by the parent before the call (`IHostContext::prepareResult()`, `PreparedLowering`), placed by the helper -- the first block at the function's last argument, every other block allocated through the guest's `cabi_realloc` in the order lowering allocated it, then every address patched in. The result is answered from until the helper next sends a `CallHost`, as what the parent then runs may change it; a call without one sends `CallHost`. | `state` |

The parent prepares only for an entry point's export call (`load`, `update`, `render`), never inside a host
call, and leaves out a result past `MaxPreparedBlocks` or `MaxPreparedBytes`, whose function then costs a
round trip as before. A host call the guest makes while the helper places a prepared result (from its
allocator) fails, as the parent fails one nested in a host call.

Against the same guest in process, this changes two timings and one error label, and nothing else:

- Timing. Snapshotted before the call, `state`'s clock may lag the guest's moment of asking by the call's
  own run time, at most its deadline.
- Timing. Run after the call, a deferred `request-frame` comes due measured from the end of the call
  (`Runner::requestFrame` takes `now + after` when it runs), not from the moment the guest asked: later by
  the call's run time, at most its deadline.
- Label. An allocator whose memory growth the parent refuses while the helper places a prepared result
  fails the call as `Trapped`, not `OutOfMemory` -- as any refused growth does out of process, whose backend
  does not tell it apart (`MemoryGrowthReporting::Unreported`), and as it did when the parent placed the
  result through round trips.

A `Call` may also ask for the bytes its export returns through memory (`copy`, `maxBytes`): the helper reads
the (pointer, length) pair at the export's first result, copies the bytes into the `CallResult` (`copied`,
`bytes`), and then runs the export's post-return (`postReturn`), so that `render`'s text, and its freeing,
take no round trip of their own (`IWasmInstance::callReturningBytes()`). Bytes it could not copy (out of
bounds, past `maxBytes`) are not freed, as the parent would not have freed them. An idle `clock` tick is then
two round trips: `update` (which reads `state` and asks for a frame) and `render`.
Transport is a Unix socket pair, or a Windows pipe pair.

**Caps.** Fixed caps leave room above the largest honest body. The caps of the PDUs that carry a module,
its descriptions, memory or a compiled artifact follow the stream's `PduLimits`: modules up to 16 MiB,
memory up to 32 MiB, artifacts up to `MaxArtifactBytes` (four times the module cap). Every list is also
checked against its element cap (`MaxImports`, `MaxExports`, `MaxCallValues`, ...) before any element is
read. Where two fields share a frame, each has a cap of its own (`fieldCaps`). A sender refuses to encode
what the reader would refuse (`OverCap`), so the sender learns of it, not the peer.

**Handshake.** The helper's first PDU is `Hello`, on the control channel. The parent refuses a helper that
speaks another version, that failed to confine itself, or that runs unsandboxed while
`BackendConfig::lockdown` is `RequireLockedDown`. It then sends `CreateRuntime`, which the helper answers
with `RuntimeCreated`. All of this must fit the handshake budget.

**Hello's lockdown fields.**

| Field | Meaning |
|-------|---------|
| `memoryMode` | `Copy` or `Shared`, see [Memory](#memory). |
| `lockdown` | `LockedDown`, `Unsandboxed`, or `Failed`. |
| `failedStep` | With `Failed`, the first `LockdownStep` that failed. |
| `failureCode` | What that step said: an errno, an HRESULT's bit pattern, or an `ExtensionError` for `Priming`. |
| `unavailableStep` | A step this system lacks, which the helper went without while still confined (Linux without Landlock: `FileSystem`). The parent logs it once, and extensions run. |

`proto/LockdownSteps.hpp` phrases each step for users. Both ends use the same table, so the parent names a
refused helper's step the way the helper would.

**Artifact fields (version 6).** `RuntimeCreated.artifactFingerprint` says what an artifact of this runtime
is valid for, and is empty where the engine keeps none (WAMR). `Load.artifact` carries kept code to try
before compiling, and `Load.wantArtifact` asks for the code back. `Loaded.source` says whether the module
was `Compiled` or taken from the `Artifact`, and `Loaded.artifact` carries the compiled code when it was
asked for and fits `MaxArtifactBytes`. See [Compile cache](#compile-cache).

## Memory

The engine decides how an instance's linear memory reaches the parent, and the helper's `Hello` says which.

- **Shared.** The memory lives in an object both processes map. Wasmtime uses it wherever the system can
  map guest memory (`canMapGuestMemory()`: always on POSIX; on Windows 10 1803 and later, where the
  placeholder functions exist and a probe mapping works).
- **Copy.** The parent reads and writes memory through `MemoryRead`, `MemoryData` and `MemoryWrite`. WAMR
  always copies, and so does Wasmtime where memory cannot be mapped. The parent keeps a shadow of the
  memory (`CopyPathMemory`), fetches a page the first time a view reaches it, and writes back what was
  written before the instance next runs.

Under Shared mode the parent is authoritative (`SharedGuestMemory`):

- The **parent creates** each instance's object and hands it down with `Instantiate` (`MemoryGrant`). No
  descriptor ever flows from helper to parent. Linux and FreeBSD make a memfd sealed against resizing;
  macOS a POSIX shared memory object under a name unique to the process, unlinked at once and sized once;
  Windows an unnamed pagefile-backed section, reserved, and committed page by page. The object is the
  runtime's memory cap rounded up to whole guest pages (`memoryObjectBytes()`).
- **Growth goes through the parent.** The engine's memory growth becomes a `Grow` PDU. The parent checks
  the new size against the cap and answers `Grown` with `Granted` or `Refused`. A request no honest helper
  makes kills the helper. Every view the parent takes is checked against the size it acknowledged, never
  against a size the helper reports.
- In the helper, the object is mapped with the guard the engine's code relies on behind it
  (`IHostedEngine::memoryGuardBytes()`). Bytes past the acknowledged size stay inaccessible.

Under either mode, decoding goes through a single fetch (`readOnce()` in `src/vtextension/GuestMemoryReads.hpp`):
every byte the host validates is copied once into host-owned storage and never read again from guest
memory, which the helper could change underneath it.

## Deadlines and the backstop

Call deadlines are the existing ones: the watchdog interrupts an instance whose call overstays. For a
remote instance, `interrupt()` is wait-free. It raises the instance's slot on the interrupt page
(`transport/ControlPage.hpp`, one page that the parent creates and only ever writes) and raises the wake
signal (`transport/WakeSignal.hpp`: one byte on a socket pair on POSIX, an event on Windows), which never
blocks. It takes no lock and does no channel I/O, so a helper cannot stall the
watchdog.

In the helper, an `InterruptListener` thread waits on the wake signal, scans the page and interrupts each
raised instance. Wasmtime runs with epoch interruption: the interrupt moves the epoch, the running guest
wakes at its deadline, and the callback traps it. Nothing else moves the epoch, so an idle helper never
wakes.

**CPU time is reported (version 8).** A deadline is CPU time, and out of process the guest spends it on the
helper's lane thread while the calling thread waits. So the helper reads its lane thread's clock
(`HostServerConfig::cpuClock`, `IThreadCpuClock::consumedByCurrentThread()`) as the outermost call begins and at every report,
and each `CallHost` and `CallResult` carries what was spent since the last one (`guestCpuNanoseconds`; 0
where the clock cannot be read; 0 in a result's `deferred`). The parent charges it to the calling thread
(`RemoteKindState::creditCpu()`), whose clock the engine's deadlines read (`IWasmBackend::threadCpuClock()`),
until the thread gives its lane back. A host call reports mid-call, and a call that returns having spent its
budget fails `DeadlineExceeded` (`GuestCall::guarded()`), so the 200 ms contract is the same in and out of
process.

A guest that computes without a host call reports nothing until it returns, so the watchdog also charges the
time the host spends while the calling thread waits on its lane (`RemoteKindState::awaitHost()`). Nothing of
that is read on the lane's round trip: a wait only marks its lane busy (a brief uncontended mutex, no system
call). The kind's clock says its readings are sampled (`CpuReadings::Sampled`), so the engine looks at such a
deadline every eighth of its budget (`Engine::SampledLooks`) rather than once the budget could be spent, and
each look asks the host what it spent (`IHostHandle::readCpu()`). The first look notes the sample it saw,
which may predate the wait; the first younger sample is the baseline, and the charge is what was spent since,
capped by the real time between the two readings. A host process can tell only what all of it spent: its
supervisor, which alone touches the process, samples it on its own thread when asked and publishes the figure
(`HostCpuSamples`), the same samples the lanes' CPU graces use. A host serving in the parent's process reads
the lane's own thread. The charge is dropped when the wait ends, and the exact `guestCpuNanoseconds` takes
its place. Only a `CallHost` or `CallResult` ends the wait, as only they carry that figure: a `Grow` is
answered within it, keeping its baseline and its charge, so a guest that grows its memory between every two
looks is charged like any other and does not spin uncharged until the real-time bound. A spinning guest is so stopped about two eighths of its budget late, not at the real-time bound,
`deadlineRealTimeFactor` times the deadline, which stays the backstop for a host whose CPU time cannot be
read. Because a host process's figure covers every lane, a guest that spins while another lane of the same
host is busy may be charged that lane's time too, never more than real time. A paused
deadline (a durable store call) resumes with what was left of both its CPU budget and its real-time bound.

The helper's CPU figure is untrusted: it is what the helper says, and a compromised helper says what it likes.
Over-reporting only makes its own guests' calls fail sooner; under-reporting (0, always) leaves them the
real-time bound, which the parent measures on its own clock and enforces by interrupt and the supervisor's
backstop. So against a compromised helper only the real-time bound limits a call; the CPU figure makes the
contract the same for an honest one. The parent adds the figure saturating and never trusts it for anything
else.

The backstop is the supervisor's. Each lane records its frames (`LaneWatch`). An interrupted frame that has
not ended within `HostTimeouts::interruptGrace` (50 ms) has its helper killed (`KillReason::Grace`). Time
the innermost frame spends serving a host call in the parent is not counted, since the parent is the slow
one then.

The steps that are not calls have budgets of their own (`HostTimeouts` in `BackendConfig.hpp`):

| Step | Budget |
|------|--------|
| Handshake (start to `Hello` and the runtime) | 2 s |
| Load (compile) | 10 s |
| Instantiate | 1 s |

A helper that overstays a step is killed (`KillReason::StepTimeout`), counts as a fault of its extension,
and the call fails `HostUnavailable`.

## The daemon world

Daemon-scoped extensions (`wit/daemon`) run on the backend `contour daemon` composes for its status-line
extensions (`makeDaemonExtensionBackend()` in `src/contour/cli/ContourApp.cpp`), so out of process wherever
the status line's are. Nothing of the daemon world is special to the host:

- **Host functions cross the channel.** Every daemon-world import is a row of the runtime's table
  (`DaemonImportRows`), `Synchronous`: the helper sends `CallHost`, and the daemon runs it. None is
  `Deferred` or `Prepared`, as each reads guest memory or answers what only the daemon knows. The table is
  far below the protocol's `MaxHostFunctions`.
- **Consent, grants, roots and limits stay in the daemon.** The grant is looked up before the module is
  loaded, and an extension waiting for consent starts no host. Roots, declared panes and processes,
  `file-read` and the store are checked and served by the host functions, in the daemon; the helper can
  reach none of them, its sandbox opening no file.
- **Its own host.** A daemon-scoped extension's module identity is its world, its grant digest and its
  host id (`moduleIdentityOf()`), so it shares no host, and no compiled code, with a status-line extension
  of the same host id, and a regranted one starts a new host. It has no `HostBreaker`: its runner counts a
  host death as one of its faults, and disables it after `faultsBeforeDisable` of them within `faultWindow`.
- **Deadlines.** The daemon world's call deadline is CPU time, bounded by `deadlineRealTimeFactor` times it
  in real time (`daemonWorldLimits()`). Out of process the helper reports what the guest spent (see
  [Deadlines and the backstop](#deadlines-and-the-backstop)), so a call over 200 ms of CPU fails as in
  process. A call that never makes a host call is stopped once the watchdog's samples of its host show the
  budget spent, some 50 ms late; what runs off a lane (a start function, as the module is loaded) is stopped
  by the real-time bound, 5 s for a load, and fails when it returns all the same.

The engine-agnostic daemon suites (`DaemonGuest_test`, `DaemonProbe_test`, `WorldCheck_test`,
`WasmFeatures_test`) run in every test binary of [Testing](#testing) that runs guests: in process on WAMR,
through `InProcessHost` on Wasmtime, and through real helper processes on both engines
(`vtextension_add_daemon_world_suites()`).

## Sandbox per platform

The helper binds its life to Contour's first thing (`bindToParent()`), then hardens itself, starts and
prepares its threads, caps its resources and locks itself down (`HostBootstrap.hpp`, `Sandbox.hpp`). What is
per thread and inherited (no_new_privs, Landlock) is set before the first thread starts. What must reach
threads already running (a system call filter synchronized across threads, capability mode, a sandbox
profile) comes after every thread was started and prepared. Preparing a thread does once what running a
guest on it would do the first time (signal handlers, the alternate signal stack), so that nothing a guest
does later needs what the locked-down helper may no longer do.

| Platform | Parent death | Hardening | Lockdown | Resource caps |
|----------|--------------|-----------|----------|---------------|
| Linux | `PR_SET_PDEATHSIG` (SIGKILL) | no core dumps, not dumpable | no_new_privs, Landlock (no file system access), seccomp with TSYNC; the default action kills the process (`linux/SystemCallRows.cpp`) | `RLIMIT_NPROC` 0, `RLIMIT_DATA` |
| FreeBSD | `PROC_PDEATHSIG_CTL` (SIGKILL) | no core dumps, not traceable | `PROC_NO_NEW_PRIVS` (14 and later), `PROC_WXMAP_CTL`, each descriptor rights-limited (`DescriptorRights.hpp`), then `cap_enter()` | `RLIMIT_NPROC` 1 (FreeBSD reads 0 as unlimited), `RLIMIT_AS` |
| macOS | none; only checks the parent is there | no core dumps | a deny-by-default Seatbelt profile (`macos/SandboxProfile.hpp`) | none |
| Windows | the kill-on-close job | no fault reports | started in an AppContainer with no capabilities; checks its token, turns on its mitigations, checks it runs in its job | the job: one process, a memory limit |

On Windows, an AppContainer needs read and execute access to the helper's directory. Before a launch from
a directory it has not granted yet, the launcher grants `ALL APPLICATION PACKAGES` that access
(`remote/process/AppContainer_win32.cpp`). Where this user may not grant it, it logs once that the
installer must, and the helper is refused (`HelperNotGranted`). It asks again at the next launch, as an
administrator may grant it meanwhile.

On macOS, Wasmtime's Mach exception port is off, so its traps arrive as plain signals and no extra thread
runs. The helper, and only the helper, carries `com.apple.security.cs.allow-unsigned-executable-memory`
(`support/macOS/contour-extension-host.entitlements`), because Wasmtime makes compiled code executable
without `MAP_JIT`. A helper on WAMR carries no entitlement. Whether the hardened runtime really refuses
that code without the entitlement is not proven by CI: GitHub's macOS runners run with System Integrity
Protection off (run 46254015806), where code made without the entitlement ran too. The CI job warns and
skips that verdict there. [macOS code signing](macos-code-signing.md) has the probe and how to run the
check by hand on a Mac with SIP on.

In sanitizer and coverage builds, the Wasmtime helper traps in software (`TrapMode::Software`): no signal
handler, no alternate signal stack. The Linux helper also runs without LeakSanitizer's exit check
(`host/SanitizerOptions.cpp`), because its tracer needs `clone` and `ptrace`, which the filter forbids. Leaks
in the host's code are found by the in-process `HostServer` tests.

**A refusal that lasts is kept.** A helper refused at the handshake for a reason that would hold for the
next one (`RefusalPersistence::Lasting` in `HostRefusals.hpp`: another protocol version, a failed lockdown,
or no sandbox where one is required) is the last its `ProcessHostConnector` starts. Every later connect fails
`HostUnavailable` without launching, until the backend is recreated, which means until Contour restarts. A
lockdown failure is a property of the system and the build, not of one extension, and relaunching would
start a doomed helper per pane. The cost is that a transient cause stays refused until restart. The one
transient case the table knows, preparing a thread while out of memory, is refused as `OutOfResources`
and is retried. Each reason is logged once per backend.

**Residual risks**, accepted provisionally and open to the owner's ruling:

- **Linux: file metadata.** `newfstatat` and `statx` are allowed with `AT_EMPTY_PATH`, for `fstat`. Seccomp
  cannot read the path argument, so a path given with that flag still resolves, and Landlock does not
  cover stat. File metadata, not contents, stays observable.
- **Linux without Landlock.** Where the kernel has no Landlock, files are guarded by the system call
  filter alone. The helper reports this as `unavailableStep`, and extensions run.
- **macOS: no parent-death binding.** A compromised helper that ignores the closed channels lives on until
  it next touches them.
- **FreeBSD: threads.** `RLIMIT_NPROC` counts processes, so the helper's threads are not bounded by it.

## Compile cache

A Wasmtime helper hands back the code it compiled, and the parent keeps it, so that the next start loads
it instead of compiling again. WAMR keeps nothing (its fingerprint is empty).

- **Key** (`artifactKey()` in `remote/CompileCache.hpp`): SHA-256 over the module's SHA-256, the engine's
  fingerprint, the runtime's memory, stack and table limits, and the SHA-256 of the extension's host id
  (`ModuleIdentity::key`). The host id keeps the cache inside the boundary hosts draw: code one extension's
  host compiled is never loaded into another extension's host, even for the same bytes. The fingerprint
  (`artifactFingerprint()`, `wasmtime/WasmtimeEngine.cpp`) covers the Wasmtime version, the feature table,
  the trap mode, the memory mode, the guard and reservation sizes, the limits, and the target. It has no
  CPU feature word of its own: Wasmtime records its compiler flags in each artifact and refuses one that
  differs, and the module is then compiled again.
- **Location** (`remote/CacheDirectory.hpp`): `$XDG_CACHE_HOME/contour/extension-host` if that is set and
  absolute, else `$HOME/.cache/contour/extension-host` (macOS included), and on Windows
  `%LOCALAPPDATA%\contour\cache\extension-host`. Under Flatpak, `$XDG_CACHE_HOME` is the application's own
  `~/.var/app/<id>/cache`. There is no temporary-directory fallback: no private directory means no cache.
  The GUI and the daemon share it, so entries are written under a temporary name and renamed into place,
  and an entry that vanishes under another process's eviction is a miss. On POSIX nothing is read, listed or
  removed unless the directory is the user's own and exactly 0700, and an entry is a miss unless it is the
  user's own and exactly 0600: whoever could write where the cache lives could otherwise plant code the
  user's hosts run. A write makes a directory the user owns private again.
- **Trust.** The parent stores code only under its own key of what it sent, never under anything the
  helper says, only after a `Loaded` with `source = Compiled`, and only up to `MaxArtifactBytes`. Before
  deserializing, the engine checks the artifact's digest: SHA-256 over the fingerprint, the module's
  SHA-256 and the code. That catches a corrupt, truncated or stale entry, or one of another module. It is
  not a proof of origin, since the same user can write both. What contains a tampered entry is that it runs
  only inside the sandbox, and only for the module whose bytes it names. A helper that dies during a `Load`
  that carried kept code, or after it took that code, has the entry dropped before its death is counted,
  so one bad entry cannot keep an extension failing until reload. Dropping only records the key, from the
  supervisor's thread, which must never wait on a file system. This process serves the entry no more from
  then on; its file is removed at this process's next lookup or store, before anything else (or as it exits),
  and a file that cannot be removed yet stays dropped until it can. Another process sharing the directory may
  load the entry once more before the file is gone.
- **Eviction.** The cache is a least-recently-used set capped at `DefaultCompileCacheBytes` (256 MiB),
  trimmed after every store. Temporary files untouched for `AbandonedWriteAge` (one hour) are swept. A cache
  that cannot be read or written is noted once in the `vtextension.compile-cache` log category (off by
  default), and every module is then compiled as it loads. Deleting the directory is always safe.

## Packaging

The helper is installed as `libexec/contour/contour-extension-host` on Unix
(`CONTOUR_EXTENSION_HOST_INSTALL_DIR`), beside `contour.exe` on Windows, and in `Contents/Helpers/` in a
macOS bundle. Contour finds it relative to its own executable (`locateExtensionHost()`).

| Package | Where extensions run | Engine in the helper |
|---------|---------------------|----------------------|
| DEB (Ubuntu) | out of process | Wasmtime; the job configures `CONTOUR_WASM_RUNTIME=wasmtime` and fails without it |
| AppImage | out of process | Wasmtime (`scripts/build-appimage.sh`); the helper's dependencies are deployed where it lies |
| macOS DMG | out of process | Wasmtime, with the helper's entitlement |
| Windows MSI and zip | out of process | Wasmtime; the helper is signed beside `contour.exe` (`src/contour/packaging/signpath/payload.xml`) |
| Fedora RPMs (`contour`, `contour-daemon`) | out of process | WAMR, pinned with `-DCONTOUR_WASM_RUNTIME=wamr` (`.github/fedora/contour.spec`): Koji builds offline, and an unpinned CI build would fetch Wasmtime and differ from it |
| FreeBSD | out of process | WAMR (`_CONTOUR_SANDBOXES_WITHOUT_WASMTIME`) |
| Flatpak | out of process | Wasmtime with the module below, WAMR without it |

Packages on WAMR isolate extensions exactly as the others do. They do not run them faster than before.

**Flatpak.** Flathub's manifest builds with `CONTOUR_USE_CPM=OFF`, so Contour finds Wasmtime only as an
installed `wasmtime` CMake package. The prebuilt archive has no CMake files, so the module installs the
archive and writes them. It is build-time only, as the helper links Wasmtime statically:

```yaml
  - name: wasmtime
    buildsystem: simple
    cleanup:
      - '*'
    build-commands:
      - install -d /app/include /app/lib/cmake/wasmtime
      - cp -r include/. /app/include/
      - install -m 644 lib/libwasmtime.a /app/lib/
      - install -m 644 wasmtime-config.cmake wasmtime-config-version.cmake /app/lib/cmake/wasmtime/
    sources:
      - type: archive
        only-arches: [x86_64]
        url: https://github.com/bytecodealliance/wasmtime/releases/download/v48.0.10/wasmtime-v48.0.10-x86_64-linux-c-api.tar.xz
        sha256: 5fc9a0b8c825ae7e2730f41f6260ec38556236f28bcd34fbb9b76e15c9f56e27
      - type: archive
        only-arches: [aarch64]
        url: https://github.com/bytecodealliance/wasmtime/releases/download/v48.0.10/wasmtime-v48.0.10-aarch64-linux-c-api.tar.xz
        sha256: 7be1929dd01708212668696cf55b224b4c82bd562bc231596122563e2eb32a3d
      - type: inline
        dest-filename: wasmtime-config.cmake
        contents: |
          add_library(wasmtime::wasmtime STATIC IMPORTED)
          set_target_properties(wasmtime::wasmtime PROPERTIES
              IMPORTED_LOCATION "${CMAKE_CURRENT_LIST_DIR}/../../libwasmtime.a"
              INTERFACE_INCLUDE_DIRECTORIES "${CMAKE_CURRENT_LIST_DIR}/../../../include"
              INTERFACE_LINK_LIBRARIES "pthread;dl;m")
      - type: inline
        dest-filename: wasmtime-config-version.cmake
        contents: |
          set(PACKAGE_VERSION 48.0.10)
          if(PACKAGE_FIND_VERSION_MAJOR EQUAL 48)
              set(PACKAGE_VERSION_COMPATIBLE TRUE)
          endif()
```

The `contour` module then adds `-DCONTOUR_WASM_RUNTIME=wasmtime` to its `config-opts`, so that a Wasmtime
that cannot be used fails the build instead of falling back to WAMR. The version and the hashes must follow
`WASMTIME_VERSION` and `_WASMTIME_ARCHIVES` in `cmake/ContourThirdParties.cmake`. Contour was built and run
inside a real Flatpak (KDE 6.11 runtime) with this module: the hosts start under Flatpak's seccomp filter and
their own, compile, and reuse the compile cache in the application's cache directory. The bundled extensions
need Rust's `wasm32-wasip1` target, which Flathub's `rust-stable` SDK extension (26.08) lacks: the manifest
must provide it, or build with `CONTOUR_EXTENSIONS_BUNDLED=OFF`. The module goes to Flathub's
`org.contourterminal.Contour` repository with the release.

**FreeBSD.** The port lives outside this repository. Its `pkg-plist` needs
`libexec/contour/contour-extension-host`. The FreeBSD CI job builds and tests the WAMR helper.

## Testing

Each test binary is one composition of the pieces above:

| Binary | Composition |
|--------|-------------|
| `vtextension_test` | The extension engine on the in-process WAMR backend (`vtextension_wamr`), plus the remote backend's engine-free units: the codec, the channels, the compile cache, the copied memory. |
| `vtextension_remote_test` | `HostServer` and `RemoteBackend` over real channels, with the host serving in the same process (`InProcessHost`) on Wasmtime. The engine-agnostic suites of `vtextension_test` run again on it, through the protocol. |
| `vtextension_remote_wamr_test` | The backend contract through the protocol on WAMR, in process. A binary of its own, because one executable never links both engines. Also the host's engine-free tests (executor threads, sandbox). |
| `vtextension_helper_test` | The real `contour-extension-host` on Wasmtime, started as Contour starts it, locked down where the build has a sandbox. Links no engine. Runs the contract and the suites over real helper processes. |
| `vtextension_wamr_helper_test` | The same over the WAMR helper: `contour-extension-host` where the build runs WAMR, `contour-extension-host-wamr` where it runs Wasmtime. |
| `vtextension_process_test` | The launcher against a probe executable, the transport pieces the helper inherits, and the test launchers. No engine, so it cross-builds and runs under wine. |
| `vtextension_wasmtime_test` | The Wasmtime backend's own suite: the contract, and what drives its C API directly. |

`vtextension_remote_fuzz` is the codec's libFuzzer target; CI runs its fixed-seed mutation case in
`vtextension_test` instead. `ctest -L lint` runs the containment gate.

## Adding a backend

A backend for an engine `<runtime>` is the directory `src/vtextension/wasm/<runtime>/`. Copy from
`wasm/wamr/` or `wasm/wasmtime/`. It provides:

- **A `CMakeLists.txt` with the target `vtextension_<runtime>`**, the backend of the seam
  (`WasmRuntime.hpp`). It links `vtextension` publicly and the engine privately, and it is the only target
  that links the engine. Where extensions run in process, `vtextension_runtime` links it.
- **The engine the helper runs: `IHostedEngine`** (`wasm/host/IHostedEngine.hpp`) over that backend, and a
  target `vtextension_<runtime>_helper_engine` that defines `makeHelperEngine()` and
  `makeCopyingHelperEngine()` (`wasm/host/HelperEngine.hpp`). `src/contour-extension-host/` links
  `vtextension_${CONTOUR_WASM_RUNTIME}_helper_engine`. An engine that keeps compiled code returns an
  `IModuleArtifacts` with a fingerprint.
- **A value of `CONTOUR_WASM_RUNTIME`**: `<runtime>` added to `_CONTOUR_WASM_RUNTIMES` in the top-level
  `CMakeLists.txt`, which refuses any value not on that list.
- **`makeDefaultBackend(BackendConfig)`** (declared in `wasm/DefaultBackend.hpp`) for the in-process case,
  defined in the backend's target. Out of process, `wasm/remote/DefaultBackend.cpp` defines it for every
  engine.
- **`vtextension::wasm::testing::preparedGeneration()`** (`wasm/testing/PreparedGeneration.hpp`), defined in
  a `PreparedGeneration.cpp` of the directory's test target.
- **The contract suite**: a traits struct whose `make()` returns a new backend, and
  `CONTOUR_WASM_BACKEND_CONTRACT(Traits)` from `wasm/testing/BackendContract.hpp`. Every case tagged
  `[wasm-contract]` must pass. Each engine also runs it through a helper process: add a twin of
  `vtextension_wamr_helper_test` for it.
- **A passing containment gate**: add the engine to `BACKENDS` in `scripts/check-wasm-runtime-containment.py`
  (its directory, its C headers and its link target), and to `ENGINE_TARGETS` where its targets do not
  match the patterns there (`vtextension_*_helper_engine` matches every helper engine). Keep
  `ctest -L lint` green.
