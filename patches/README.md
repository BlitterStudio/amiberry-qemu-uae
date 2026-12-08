# Patch Deck

The QEMU-UAE integration patches originated from `reinauer/uae-ppc-plugin` commit
`f0eac22850ecedd1f874ee16d6ea06609be182cc`; this repository maintains its own
ordered deck, including downstream Windows-linking and PPC JIT-flush fixes.
They are applied to the official QEMU 11.1.4 release archive:

```text
https://download.qemu.org/qemu-11.1.4.tar.xz
SHA-256: 2ec793f6eb71425797906837e05f7539df2ba580810d5bcfcbb06f2dc9b07458
```

The archive signature (`qemu-11.1.4.tar.xz.sig`) was verified against [QEMU's published release key](https://www.qemu.org/download/#source). The build
script verifies the pinned archive SHA-256 before extraction.

| Patch | Purpose | Scope |
| --- | --- | --- |
| `0001` | Adds the QEMU-UAE plugin API, PPC integration, and UAE host callbacks. | Runtime |
| `0002` | Allows PPC instruction encodings used by UAE guests. | Runtime compatibility |
| `0003` | Routes unassigned-memory diagnostics through UAE logging. | Diagnostics |
| `0004` | Adds the minimal QEMU shared-library build and symbol exports. | Build |
| `0005` | Initializes QEMU subsystems and PPC system state for the plugin. | Runtime |
| `0006` | Integrates modern libslirp with the UAE network callbacks. | Networking |
| `0007` | Selects static GLib, GModule, and zlib dependencies for Windows. | Windows build |
| `0008` | Links iconv for statically linked Windows dependencies. | Windows build |
| `0009` | Exports `ppc_cpu_flush_jit()` to notify QEMU of PPC code changes. | Runtime correctness |
| `0010` | Performs the requested TLB/TB flush at a safe PPC vCPU execution point. | Runtime correctness |
| `0011` | Keeps one RAMBlock per mapped region and retains retired mappings until readers release them. | Runtime correctness |
| `0012` | Uses the CRT's `_setjmpex` on Windows ARM64 after mingw-w64 removed `__mingw_setjmp`. | Windows build |
| `0013` | Re-issues a host pause request if a guest reboot clears it before the vCPU stops. | Runtime correctness |
| `0016`–`0021` | Narrow PPC TLB invalidation and reduce interrupt, `mtmsr`/`rfi`, and system call overhead. | CPU performance |
| `0022`–`0026` | Park the vCPU in an interrupt-enabled idle loop and cache guest branch targets across translated blocks. | CPU performance |
| `0027`–`0029`, `0032` | Add host floating-point and single-precision conversion paths, fuse compares with branches, and preserve signed zero in fused operations. | CPU performance and correctness |
| `0030` | Keep the requested Windows timer resolution when Windows power-throttles the process. | Windows runtime |
| `0034` | Wake the optimized PPC idle branch when the m68k host rewrites shared code. | Runtime correctness |

Patches `0001`–`0006` provide the plugin integration and guest compatibility;
`0007`–`0008` are needed only for static Windows builds. `0009`–`0011` keep PPC
execution coherent when UAE modifies shared PPC code or page tables, or remaps
memory. `0003` adds diagnostics rather than changing emulation behavior.

`0004` enables LTO and disables semantic interposition only on Linux, while
retaining QEMU's default compiler hardening on all platforms.

Patches `0013`, `0016`–`0030`, and `0032` follow the numbers in the
[WinUAE builder deck](https://github.com/reinauer/uae-ppc-plugin/tree/33b95a6fd7a47a97cc885f917f51c53041e886cb/patches).
Amiberry already has its own RAM remapping (`0011`) and QEMU 11.1 startup
(`0005`) changes, so it does not reapply the upstream versions. The upstream
documentation lives in this repository's README rather than in a patch to
QEMU's README.
