# FEX backend — development notes

The FEX-Emu emulator backend (`sogen::fex`). A standalone backend that mirrors the structure of the
other backends, selected at runtime via `EMULATOR_FEX=1`. Its functional targets are **macOS on Apple
Silicon** and **Android on AArch64** — [FEX](https://fex-emu.com) only JITs x86/x86-64 to ARM64.

## Status

Working on Darwin/Apple Silicon: `test-sample.exe` runs to completion, matching the Unicorn
backend's behavior. Android/AArch64 is now a functional target and currently requires a 4KB host
page. Other AArch64 Linux hosts have build coverage only and are not expected to run.

## Security / address-space model

**FEX shares the guest and host address space — there is no isolation between them.** Unlike
Unicorn/Icicle (a fully software-simulated guest address space, sandboxed from the host process by
construction) or KVM/WHP (real hardware virtualization, a genuinely separate guest physical address
space), FEX is an in-process JIT: it translates x86/x86-64 to ARM64 and executes the result directly
inside this process, treating guest virtual addresses as host virtual addresses (a 1:1 mapping,
`guest VA == host VA`, except for a WoW64 process's low 4GiB, see below). Concretely:

- `map_memory()` is a real `mmap(MAP_FIXED)` at the guest address; `read_memory()`/`write_memory()`
  are a direct host `memcpy` once the range is known to be mapped — there is no page-table or bounds
  check standing between a guest access and this process's own memory.
- A guest out-of-bounds read or write can therefore land directly in this process's own memory —
  including sogen's own runtime state — in a way that is structurally impossible under
  Unicorn/Icicle. This is an inherent property of how FEX-Emu is designed to work (it is built as a
  transparent Linux binfmt-style translation layer, the same category as `qemu-user`/`box64`, where
  "guest pointer is a host pointer" is exactly what makes syscall passthrough and native-speed
  execution possible), not a gap specific to this port. See
  [`FEX-Emu/FEX`'s own `docs/ProgrammingConcerns.md`](https://github.com/FEX-Emu/FEX/blob/main/docs/ProgrammingConcerns.md)
  and `docs/allocator_usage.md`, which state this plainly from FEX's own side.
- This backend's own address-space protections (`host_reserved` region tracking in
  `windows-emulator/memory_manager.cpp`, the Apple-only FEXCore internal arena, and the guest arena
  described below) are mitigations, not a sandbox: they keep ordinary guest
  allocations from *landing on* addresses this backend or the host process needs, reducing collision
  risk. They do not and cannot stop a guest from computing an arbitrary pointer into any other valid
  host-mapped memory — there is no hard fault boundary for that, by design.
- Practically, this means FEX is not an appropriate backend for running guest code you do not trust
  at all to stay within its own memory — the same class of workload Unicorn/Icicle's sandboxed model
  is suited for.
- `deps/CMakeLists.txt` explicitly disables FEX's own internal allocator
  (`-DENABLE_FEX_ALLOCATOR=OFF`, `-DENABLE_JEMALLOC_GLIBC_ALLOC=OFF`) — guest allocation is owned by
  sogen's memory manager. On Apple, the backend separately installs FEXCore allocator hooks that
  steer FEXCore's own anonymous internal mappings into a dedicated 4GiB host-reserved arena, keeping
  them out of guest allocation ranges. This is still only a collision mitigation, not isolation.
- Above 4GB, guest memory comes from a 256GB arena reserved at a fixed address: 64GB on Linux, 1TB on
  macOS, which keeps [64GB, 448GB) for itself. Guest addresses therefore no longer follow the host's
  ASLR, so runs are reproducible and a saved process can be restored in a new one. Images load inside
  the arena, so an image without relocations cannot load at its preferred base. Only one emulator can
  exist per process.
- A WoW64 process's low 4GiB is backed by a separate 4GiB host window, and FEX rebases every guest
  access below 4GiB into it, since the host may already use that range (Android's ART heap) or cannot
  map it at all (Darwin's `__PAGEZERO`). Host memory aliased below 4GiB is mapped a second time inside
  the window instead of appearing at its own address. The window is reserved when the first WoW64
  process starts.

## Architecture

- `fex_x86_64_emulator.hpp`/`.cpp` — factory `sogen::fex::create_x86_64_emulator()` and the backend
  itself; see the file's own top-of-file comment for the implementation-level version of the model
  described above.
- `fex_x86_64_common.hpp` — register classification (`classify_gpr` and friends) mapping
  `x86_register` to FEXCore's `CPUState`.
- Guest `syscall` instructions route back to sogen through a `FEXCore::HLE::SyscallHandler`, which
  invokes the registered syscall instruction-hook — the same mechanism the Windows emulation layer
  uses for every backend.
- Execution hooks and instruction budgets (`start(count)`) use a callback the fork adds to FEX: code
  compiled inside a registered range calls the syscall handler before each instruction. The handler
  runs the hooks, counts the budget, and can leave the block to stop or to follow a changed `rip`.
  Adding or removing a range drops the translated code there. With instruction precision on, the
  whole address space is covered, which costs a host call per guest instruction. In the hypervisor
  mode each host call is a VM exit, about 90 times slower, so the analyzer leaves precision off for
  `--backend hvf` unless `--inst-precision` is given.
- `cpuid`, `rdtsc` and `rdtscp` hooks make FEX translate those instructions to a `#UD` trap; the backend
  runs the hooks, or the native instruction when none skips it. A `#UD` from any other instruction
  goes to the `invalid` instruction hooks and then to the interrupt hooks.
- `hook_memory_read/write` and `hook_basic_block` are accepted for API compatibility but never fire.
- `deps/FEX` is pinned to a personal fork (`github.com/JackTYM/FEX`), not upstream FEX-Emu directly —
  carries a 10-submodule removal (376MB trim), Darwin-portability patches, and the embedder hooks
  described above (instruction callbacks, `cpuid`/`rdtsc` trapping, the WoW64 guest rebase switch);
  see the fork's own commit history for the exact list. **Pinning to a fork means these
  patches don't automatically track upstream FEX-Emu security fixes** — periodically rebasing onto a
  newer upstream release is a maintenance cost worth weighing.

## Build & test

No special setup needed, unlike the KVM backend (which requires a Docker-on-Windows workaround to
build or run at all): from an ARM64 Clang host (Apple Silicon macOS or ARM64 Linux), the ordinary
`cmake --preset=release` picks this backend up automatically once `deps/FEX` is checked out (see the
root `CMakeLists.txt` gate). Run with `EMULATOR_FEX=1`. Android currently requires a 4KB host page.

For iOS, configure with `cmake --preset=ios-simulator-arm64` (Simulator) or `cmake --preset=ios-arm64`
(device). iOS allows no shared libraries outside the app bundle, so FEXCore is linked statically there.
Only building and linking is covered: FEXCore has no executable-memory mechanism for iOS devices, so
the backend cannot run JIT code on a device.

### Hardware TSO on Apple Silicon

The in-process `--backend fex` can use hardware x86 memory ordering on macOS 26.5 or later.
Create an explicit App ID with the **Cross-architecture Compatibility Framework** capability
(`com.apple.developer.cross-architecture-support`) and a macOS development provisioning profile
for that ID, your signing identity, and your Mac. Ad-hoc signing cannot grant this entitlement.

```sh
cmake --preset=release \
  -DSOGEN_ANALYZER_PROVISIONING_PROFILE=/path/to/analyzer.provisionprofile \
  -DSOGEN_ANALYZER_APPLICATION_ID=TEAMID.com.example.sogen.analyzer \
  -DSOGEN_MACOS_SIGN_IDENTITY="Apple Development: Your Name (TEAMID)"
cmake --build --preset=release --target analyzer
build/release/artifacts/analyzer.app/Contents/MacOS/analyzer \
  --backend fex -e /path/to/emulation-root /path/to/program.exe
```

Run the development bundle from the build tree. Single-vCPU in-process FEX automatically uses
hardware TSO when macOS allows it, and otherwise uses software ordering. [`--backend hvf`](hvf-backend.md)
has its own TSO path.

To provision Sogen's `sandbox` executable, use `SOGEN_SANDBOX_PROVISIONING_PROFILE` and
`SOGEN_SANDBOX_APPLICATION_ID` with its own App ID and profile, and build the `sandbox` target.
Its executable is `build/release/artifacts/sandbox.app/Contents/MacOS/sandbox`. The entitlement
does not enable Apple's App Sandbox or change FEX's guest isolation.

## Known limitations

- **A read-modify-write to a `PAGE_NOACCESS` page is reported to the guest as a read.** Faults are
  classified by the ESR WnR bit, and for an instruction that both reads and writes, Arm reports the
  read that faults first. So `lock xadd`, `xchg`, `lock cmpxchg` or a plain `add [mem], reg` on a
  no-access page raises `STATUS_ACCESS_VIOLATION` with `ExceptionInformation[0]` = 0, where Windows
  reports a write. Stores, including stores to read-only memory, are write faults. When no ESR
  describing a data abort is available, the `STLR`-only `decode_arm64_store` is still the fallback.
- **On Linux, drivers that import only anonymous host pointers refuse the GPU bridge's imports.**
  Guest memory is a shared mapping of a memfd. `allocate_imported_memory` in `gpu_bridge.cpp` hands
  such pages to `vkAllocateMemory` through `VkImportMemoryHostPointerInfoEXT`
  (`vulkan_host::import_host_memory`), and amdgpu's userptr import, which libdrm requests
  with `AMDGPU_GEM_USERPTR_ANONONLY`, rejects file-backed pages with `EPERM`. The bridge then falls
  back to driver-allocated memory, which for a 32-bit guest or a snapshot is not placed where the
  guest needs it. This is unverified on hardware, and whether Mesa's RADV takes that path is not
  confirmed.
- **`sync_host_page_apple`'s permission union can strip `PROT_EXEC` or over-grant write access near
  PE section boundaries.** Guest permissions are tracked per-4KB shadow slot but applied per-16KB
  Apple host page (four slots share one host page); when slots sharing a host page disagree, the
  code unions them, so a read-only slot next to a writable one stays writable. A PE's `.text` (RX)
  immediately followed by `.data` (RW) landing in the same host page can lose exec permission on the
  tail of the code page — a real execution fault, not just an over-permissive read-only page.
- **Only a few guard and no-access 4KB pages inside a mixed host page fault, and no reserved
  ones.** On macOS a guard or `PAGE_NOACCESS` 4KB page that shares a 16KB host page with
  accessible memory is caught with the debug registers of the host thread running the guest: as
  many watchpoints as `hw.optional.watchpoint` reports, filled with the host pages nearest below
  the guest stack pointer first. Every other such page, and every reserved page beside committed
  memory, is accessible as before. `clflush`/`clwb` on a watched page do not fault, because Arm
  cache maintenance does not trigger watchpoints. Watchpoints stay off when a startup probe does
  not see a watched 4KB page fault, or when a debugger is attached at startup; a debugger
  attached later receives the hits itself. While they are armed, each JIT write-protect toggle
  costs about 15 ns more, which slows compile-heavy phases slightly.
- **The MMIO fault path isn't fully async-signal-safe.** `handle_mmio_fault` calls the registered
  MMIO callback directly from inside the real signal handler, rather than through this file's own
  `pending_fault_dispatch_` mechanism (built for exactly this class of hazard, and already used for
  `memory_violation_hooks_`/`interrupt_hooks_`). The one production registrant, `kusd_mmio::read`,
  takes `kusd_mmio::mutex_`. While the page is intercepted, the other holders are both
  `kusd_mmio::access` overloads, which syscalls call in normal context (the QPC frequency, the
  system root, the processor count and features), and, once FEX runs more than one vCPU, `read` on
  the other vCPUs. A faulting vCPU's handler can then wait on another vCPU's `read` or on a syscall
  inside `access`. That is a wait and not a deadlock only because `read` holds the tables lock
  shared at most, and no `access` functor touches guest memory or takes the tables lock while it
  holds the mutex. An `access` caller that does either would deadlock against the handler. The
  handler still blocks on a mutex.
- **A smaller, same-bug-class gap remains:** `commit_memory` guards against committing into
  `section_kind`/`host_reserved` regions but has no equivalent guard for a guest probing directly into
  other backends' reserved ranges.

## Multiple vCPUs

FEX still reports a single vCPU: `supports_multiple_vcpus()` is false, so `--vcpus` above 1 is
refused. The per-vCPU groundwork is in place. `sogen::fex::create_x86_64_emulator(vcpu_count)`
builds 1 to 64 vCPUs (one processor group), each with its own FEXCore thread, GDT, alternate signal
stack, and on macOS its JIT write-protect retry slots and armed watchpoints; the backend selection
always asks for one. Syscalls are served by the vCPU running on the calling thread, translated code
is invalidated in every vCPU's FEXCore thread, and on macOS a memory call that changes the
no-access pages stops the other vCPUs once so they arm the new watchpoints. A snapshot keeps vCPU 0's
registers and the thread it runs; the threads on the other vCPUs are saved with the process and handed out
again after a restore, so a thread may come back on another vCPU.
`supports_multiple_vcpus()` can only become true once these gaps are closed:

- **A snapshot can be restored into more vCPUs than it was saved with.** The snapshot does not
  record the vCPU count and the GDT allocation covers only the saved vCPUs, so
  `refresh_execution_context` points a vCPU past it at memory beyond that allocation, and a WoW64
  thread writes its FS descriptor there.
- **On Linux, a host copy to memory the guest maps from a driver can widen protection for the whole
  process.** Guest memory is backed by one memfd, so a host read or write of guest memory that lacks
  the permission it needs copies through a private alias of the same pages and never changes the guest's
  protection, as on macOS. Memory a driver provides through host memory mapping is not part of that
  backing and has no second view: a copy to or from it that needs more access changes the host
  protection while it copies, so another vCPU's guest access during the copy does not fault.

A misaligned `LDAR`/`STLR` that faults goes to FEXCore's `HandleUnalignedAccess`, which backpatches
translated code and emulates host code with naturally aligned atomics. Neither keeps an access that
crosses a 16-byte boundary whole, so another vCPU can observe it torn even where x86 keeps it whole
inside one cache line: FEAT_LSE2 makes an unaligned access single-copy atomic only within an aligned
16-byte block, and ARM64 has no wider single-copy-atomic access to cacheable memory. Without
FEAT_LSE2, as on many Android cores, an unaligned access is not single-copy atomic at all.

## Fixes found during bring-up and review

- **Host-reserved-address-space tracking under Apple's `mmap(MAP_FIXED)` semantics.** Two real
  memory-safety bugs: an MMIO-region-insertion path could violate the host-reserved overlap-tracking
  invariant (undetected until a `mmap(MAP_FIXED)` failure crashed the analyzer), and a
  decommit→recommit window could let a foreign host allocation land in a guest's still-reserved
  range. Fixed by properly carving host-reserved holes and adding
  `memory_interface::release_guest_address_range()` to distinguish decommit (keep the address
  claimed) from release (actually free).
- **Scheduler-quantum-race** (backend-agnostic, extracted to its own fix — see `windows_emulator.cpp`
  `start()`'s quantum-timer watchdog): a non-atomic `switch_thread = true` / `cpu.stop()` pair could
  be split across the scheduler's own consume step, misread as a fatal crash. This backend's
  cooperative page-protect stop makes the race hot enough to hit reliably, which is how it was found.
- **`InterruptFaultPage` unwind atomicity.** A raced interrupt-fault-page unwind (the mechanism this
  backend uses to interrupt JIT-compiled code) could be misread as a fatal stop by `start()`'s run
  loop under concurrent access; tagged and re-armed instead of terminating.
- **`int 2Dh` (the Windows debug-service trap) resumed at the wrong address.** FEXCore only reports
  RIP already past the trapping instruction for real `INT3`/`INT1` (`SetRIPToNext` in FEXCore's
  `OpcodeDispatcher.cpp`); a generic `INT n` this backend can't dispatch directly (remapped from a
  synthetic `#GP` back to its own vector) already reports the instruction's own start address. A
  shared-code fixup that unconditionally corrected for the INT3 case broke this one. Fixed by
  normalizing in this backend, conditioned on FEXCore's `TrapNo == X86_TRAPNO_BP` (verified to be set
  in exactly one place in all of FEXCore — the real `0xCC` case) — which let the shared-code
  workaround be deleted outright rather than patched further.
- **Missing GPR sub-register widths.** `classify_gpr` had no cases for `r8b`-`r15b`/`r8w`-`r15w`/
  `r8d`-`r15d` (only the full 64-bit and the original 8 registers at every width) — silently
  zero-filled on read, silently dropped on write. Common in real x86-64 code (e.g. `mov r9d, eax`).
- **`setup_gdt` discarded an allocation failure.** The GDT used to sit at a fixed address, where a
  collision with a host allocation failed silently. It is now allocated like any other guest memory.
