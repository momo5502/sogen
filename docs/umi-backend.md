# Umi backend

The umi backend (`sogen::umi`) runs x86-64 and x86 guest code through [umi](https://github.com/momo5502/umi), a
same-ISA dynamic binary translator: guest code is copied into a code cache with only the instructions that need it
rewritten (syscalls, traps, segment accesses, far transfers), and runs natively on the host CPU in this process.

It is selected with `--backend umi` or `EMULATOR_UMI=1`.

## Status

`test-sample.exe` runs to completion with the same results as the WHP backend, with one and with several vCPUs, on
Windows and on Linux hosts. On Windows the WoW64 sample (`src/samples/wow64-test-sample`) passes too, 32-bit code
running in compatibility mode. The x86-64 backend tests pass; on Windows, the one that needs a fault reported without a
writable stack is skipped (see below).

## Availability

x86-64 Windows (MSVC) and x86-64 Linux hosts, with Rust enabled (`SOGEN_ENABLE_RUST_CODE`). It is built by default
there; `-DSOGEN_ENABLE_UMI_BACKEND=OFF` leaves it out. The Rust bridge in `src/backends/umi-emulator/umi-bridge` exposes a C ABI over the umi crate; the C++ side
implements `x86_64_emulator` on top.

## Address-space model

Guest memory is identity mapped: guest address == host address, as with the FEX backend. umi reserves the guest's
ranges at their real addresses and reports everything else this process uses (its own modules, heaps and code
caches) through `reserved_host_ranges`, so the memory manager places guest images and allocations around it.

**This is not a sandbox.** A guest pointer is a host pointer; guest code can reach any host memory it computes the
address of. Use unicorn, icicle or a hypervisor backend for code you do not trust.

## Limitations

- **KUSER_SHARED_DATA on Windows hosts** at `0x7FFE0000` is the host kernel's own page in this process and cannot be replaced. The
  guest reads the host's page; what sogen maps or writes in that 64 KiB granule is dropped. Host values therefore
  show through: build and version numbers, processor count and features, time, the QPC configuration and
  `SystemRoot`. Relative (reproducible) time, a custom clock, guest time kept across snapshots and an intercepted KUSD
  are rejected when the emulator is created. The analyzer defaults to instruction precision with native timing and
  one vCPU; multiple vCPUs or `--no-inst-precision` disable precision. The sandbox disables it. On Linux hosts the
  address is free and the guest gets sogen's page; only an intercepted KUSD is unavailable there (it needs MMIO).
- **Faults are delivered on the guest stack on Windows hosts.** Guest code runs on the host CPU, so a guest fault is
  taken by the host kernel on the guest's own stack. If that stack is not writable the process cannot survive the fault
  (`reports_faults_without_a_writable_stack()` is false), and guarded stack growth is off there: thread stacks are
  committed in full. Linux delivers faults on a per-thread signal stack instead and grows stacks through guard pages.
- **No MMIO.** `map_mmio` throws.
- **Hooks.** Execution hooks (per address, per range and global), basic block, memory read, memory write, syscall,
  cpuid, rdtsc, rdtscp, invalid instruction, interrupt and violation hooks work. A global execution hook leaves the
  translated code before every instruction and is slow. A basic block hook leaves it at every block entry that passes
  its stop and budget checks, before the block's first instruction runs (after an execution hook there), and reports
  the block's address, size and instruction count; a hook that moves `rip` redirects execution, and the block it was
  told about does not run.
- **Memory hooks run after the instruction.** Unlike unicorn, whose write hooks run before the write, umi reports an
  instruction's watched accesses once it completed: registers and memory are as after it, while `rip` is still the
  instruction's address, and a hook that moves `rip` redirects execution. Each access is reported whole and once, with
  its address, size and data (bytes read as the instruction consumed them, bytes written as committed), to every hook
  whose range it overlaps, in the instruction's access order; a REP string instruction reports each element, a gather
  or scatter each enabled lane. An instruction that touches watched memory runs alone, which is slow when the watched
  ranges are hot. XSAVE-family instructions report their requested state components whole, even where XSAVEOPT skipped
  one. A few instructions cannot be watched (AVX-512 masked instructions with a memory operand other than masked moves,
  AMX tile loads and stores, and instructions that fault on Intel and AMD CPUs in user mode): one runs unwatched where
  its whole memory operand (an embedded broadcast's element) overlaps no hooked range, and emulation stops with an error
  naming it where it may, or where its size is not known. A half-open hook range cannot express an end past
  `0xFFFFFFFFFFFFFFFF`, so that byte cannot be watched. On Windows hosts the guest's KUSER_SHARED_DATA is the host's own
  page: hooks on it are accepted, but its reads and writes are not reported.
- **Backend-native snapshots** (`serialize_state(..., true)`) are unsupported. Sogen's own process snapshots work:
  they save the machine through its registers and memory. Saved register state includes the host's XSAVE layout and
  restores only on hosts with the same layout.
- **Processor identity.** RDTSCP reports the vCPU index only when it is intercepted. CPUID, RDPID and the GDT-limit
  processor number describe the host.

## vCPUs

Every vCPU is its own umi vCPU on one shared umi engine (memory, code invalidation). Hooks belong to the machine:
each vCPU applies the current hook set before it next runs guest code, and a running vCPU is made to leave its
translated code for that, without waiting for it.
