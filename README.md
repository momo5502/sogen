<h1 align="center">
	<a href="https://github.com/momo5502/sogen"><img src="https://momo5502.com/sogen/sogen.svg" height="200" /></a>
	<br>
	<a href="https://discord.sogen.dev"><img src="https://img.shields.io/badge/discord-come%20chat-00B0F8?logo=discord&logoColor=white"/></a>
	<a href="https://github.com/momo5502/sogen/actions"><img src="https://img.shields.io/github/actions/workflow/status/momo5502/sogen/build.yml?branch=main&label=build"/></a>
	<a href="https://github.com/momo5502/sogen/issues"><img src="https://img.shields.io/github/issues/momo5502/sogen?color=F8B000"/></a>
	<img src="https://img.shields.io/github/commit-activity/m/momo5502/sogen?color=FF3131"/>
</h1>

Sogen runs Windows, Linux and macOS programs without a real operating system, and lets you see and control everything they do.

Instead of reimplementing thousands of OS APIs, Sogen emulates programs at the CPU and syscall level and runs the **real system DLLs**, so behavior closely matches the real OS.

Instructions, memory accesses, syscalls and API calls can be hooked, inspected or rewritten (the available hooks depend on the backend), runs can be made reproducible, and emulator state can be snapshotted and restored. Sogen is written in C++ and runs on the [CPU backend](#backends) that fits your use case, from full software emulation to hardware virtualization.

Try it in the browser at <a href="https://sogen.dev">sogen.dev</a> or join the community on <a href="https://discord.sogen.dev">Discord</a>.  
&nbsp;  

## Key Features

- **Real system DLLs**: runs the actual ntdll, kernel32 and user32, not reimplemented stubs
- **Hook and rewrite**: intercept and change memory, instructions, syscalls and API calls
- **Faithful Windows internals**: PE loading (relocations, TLS), Windows memory types, SEH, threading, the registry, filesystem and networking
- **Snapshot and restore**: process state snapshots, fast in-memory snapshots and minidump loading
- **Runs everywhere**: Windows, Linux, macOS, Android, iOS and the browser, on x86-64 and arm64
- **Reproducible**: `--reproducible` stubs clocks and other sources of nondeterminism where the backend supports it
- **Multiple backends**: choose between isolation, speed and analysis depth per use case, see [Backends](#backends)  
&nbsp;  

## Preview

<img src="https://momo5502.com/sogen/preview.svg" width="650" alt="Preview" />

## Out-of-Process Debugging

Debug with the tools you already know, like IDA Pro or GDB, over the GDB protocol, or use the built-in in-browser debugger.  
The debugger runs at the emulator level, outside the guest process, so no debugger is attached that in-process anti-debug checks could find.

<img src="https://momo5502.com/sogen/debugger.png" width="650" alt="Debugging a process running in Sogen from an IDA Pro remote GDB session" />
&nbsp;  

## GUI Apps and Games

Native GUI apps run, with working windows, dialogs and controls.  
GPU paravirtualization enables 3D acceleration on your real GPU, and the Hyper-V backend runs the code natively on your CPU, which is fast enough for games.  
Direct3D 8/9/10/11 titles run through [DXVK](https://github.com/doitsujin/dxvk), which translates Direct3D to Vulkan on top of the GPU bridge.

<img src="https://momo5502.com/sogen/game.png" width="650" alt="A game running inside the Sogen emulator" />
&nbsp;  

## Backends

Each backend trades off three properties:

- **Security**: whether guest memory is isolated from the Sogen host process. Host file and network bridges (mounts, `--network live`) are separate and apply to every backend.
- **Speed**: how guest code is executed.
- **Analysis**: suitability for fine-grained instrumentation that the guest cannot observe. Hook availability alone does not imply transparency: hypervisor backends rely on traps and page protection that the guest can notice.

| Backend | Description | Security | Speed | Analysis |
| --- | --- | --- | --- | --- |
| [Unicorn](https://github.com/unicorn-engine/unicorn) | CPU emulator built on QEMU's code translation. Available on all platforms. | 🟢 Software-isolated | 🔴 Emulated | 🟢 Fine-grained hooks |
| [icicle](https://github.com/icicle-emu/icicle-emu) | Rust CPU emulator with a JIT, designed for fuzzing. Available on all platforms in Rust-enabled builds. | 🟢 Software-isolated | 🔴 JIT-emulated | 🟢 Fine-grained hooks |
| [WHP](https://learn.microsoft.com/en-us/virtualization/api/hypervisor-platform/hypervisor-platform) (Hyper-V) | Windows Hypervisor Platform: runs guest code in a Hyper-V partition. Available on Windows. | 🟢 Hardware-isolated | 🟢 Native | 🔴 Selective hooks |
| [KVM](docs/kvm-backend.md) | Linux kernel hypervisor: runs guest code in a virtual machine. Available on x86-64 Linux. | 🟢 Hardware-isolated | 🟢 Native | 🔴 Syscall and CPU traps |
| [Hypervisor.framework](docs/hvf-backend.md) | Apple's hypervisor API: runs guest code in a virtual machine. Available on macOS. | 🟢 Hardware-isolated for native guests | 🟢 Native | 🔴 Selective execution hooks |
| [Umi](docs/umi-backend.md) | Same-ISA binary translator: runs guest code natively inside the Sogen process. Available on x86-64 Windows and Linux in Rust-enabled builds. | 🔴 Shared address space | 🟢 Translated native code | 🟡 Execution and CPU hooks; more planned |
| [FEX](docs/fex-backend.md) | Binary translator from x86 and x86-64 to ARM64, inside the Sogen process. Available on Apple Silicon and Android. | 🔴 Shared address space | 🟢 JIT-translated | 🟡 Execution and CPU hooks |
| [seccomp](docs/seccomp-backend.md) | Runs ARM64 guest code directly in the Sogen process and traps syscalls with seccomp. Available on ARM64 Linux and Android. | 🔴 Shared address space | 🟢 Native | 🟡 Execution hooks |

🟢 well suited · 🟡 limited · 🔴 not suited

In short: use Unicorn or icicle for detailed analysis, WHP, KVM or Hypervisor.framework for hardware-isolated execution at native speed, and Umi, FEX or seccomp when speed matters and sharing the host address space is acceptable. Heavy instrumentation, such as a hook on every instruction, slows down any backend.

Select a backend with `--backend <name>` in the analyzer or `backend=` in the Python bindings. Backends that share the host address space are not a sandbox: use an isolated backend for code you do not trust. The backend docs in [docs](docs) list the exact hook support and limitations of each one.  
&nbsp;  

## Python Bindings

Install with:

```bash
pip install sogen
```

Python bindings require an emulation root. You can download a ready-made root [here](https://sogen.dev/root.zip), or create your own by following the instructions in the [wiki](https://github.com/momo5502/sogen/wiki/Run-The-Emulator#emulation-root-environment).

Example:

```python
import sogen

emu = sogen.windows.create_application("c:/test-sample.exe", emulation_root="./root")


def on_module_load(module):
    if module.name.lower() == "test-sample.exe":
        emu.hooks.memory_execution_at(module.entry_point, lambda address: print(f"hit entry point: 0x{address:x}"))

emu.callbacks.on_module_load = on_module_load
emu.start()
print(emu.process.exit_status)
```

See `examples/python/README.md` for setup details and a larger example.  
&nbsp;  

## Unofficial Bindings

[Dart bindings](https://github.com/Wdestroier/sogen_dart) are available in a separate repository.  
&nbsp;  

## Quick Start (Windows + Visual Studio)

> [!TIP]  
> See the [Wiki](https://github.com/momo5502/sogen/wiki) for details on building and running the emulator on Windows, Linux and macOS.

1\. Clone the code:

```bash
git clone --recurse-submodules https://github.com/momo5502/sogen.git
```

2\. Run the following command in an x64 Development Command Prompt in the cloned directory:

```bash
cmake --preset=vs2022
```

3\. Build the generated solution at `build/vs2022/sogen.sln`.

4\. Create a registry dump by running [grab-registry.bat](https://github.com/momo5502/sogen/blob/main/src/tools/grab-registry.bat) as administrator, and place it in the artifacts folder next to `analyzer.exe`.

5\. Run a program:

```bash
analyzer.exe C:\example.exe
```

By default, the guest has no access to the host network. Guest sockets use an in-process loopback, DNS queries resolve to no addresses, and the Steam bridge is disabled. To give the guest access to the host network, add `--network live`:

```bash
analyzer.exe --network live C:\example.exe
```

The guest file system is read-only by default, and guest writes fail with `STATUS_ACCESS_DENIED`. Use
`--root-mode rw` to let the guest change the emulation root, or the host drives when no root is set. Use
`--mount HOST:GUEST[:MODE]` to add a host file or directory at a guest path, for example
`--mount .\out:C:\out:rw`. See [docs/filesystem.md](docs/filesystem.md) for the details of mounts and modes.

Windows ARM64 executables run the same way, from an emulation root created with [create-root.bat](https://github.com/momo5502/sogen/blob/main/src/tools/create-root.bat) on a Windows ARM64 machine. They run on WHP on Windows ARM64, on Hypervisor.framework on Apple Silicon and on Unicorn elsewhere.

`--backend` overrides environment-based selection (see [Backends](#backends)). Outside Windows ARM64, where Unicorn's ARM64 backend is not built, `EMULATOR_UNICORN=1` runs ARM64 guests on Unicorn instead of the hypervisor.

