# Linux PCI driver + C++ diagnostics, validated in QEMU

[![ci](https://github.com/hjsanjana/linux-pcie-driver-diagnostics/actions/workflows/ci.yml/badge.svg)](https://github.com/hjsanjana/linux-pcie-driver-diagnostics/actions/workflows/ci.yml)
![kernel](https://img.shields.io/badge/kernel-Ubuntu%206.8%20generic-orange)
![checks](https://img.shields.io/badge/VM%20checks-52%2F52-brightgreen)
![mutation](https://img.shields.io/badge/injected%20driver%20bugs%20caught-9%2F9-brightgreen)

A Linux kernel driver for QEMU's `edu` PCI device, plus a C++17 diagnostic
suite. Both are validated by booting a real Ubuntu kernel in QEMU with **two**
devices and running an automated sequence. It covers enumeration, config space,
BAR/MMIO, MSI and legacy interrupts, DMA, error paths, concurrency, probe
failure unwinding, load/unload cycles and **surprise hot-unplug while user
space has the device open and mapped**.

```
$ make test
booting (tcg, 2 edu devices, seed 7) ...
  [PASS] enumeration                -     2 edu functions (1234:11e8) on the PCI bus: 0000:00:03.0 0000:00:04.0
  [PASS] probe_unwind_step1..9      -     step N failed on all 2 functions; nothing bound or leaked
  [PASS] pci_config                 edu0  0000:00:03.0 rev 10, BAR0 [0xfe900000, 1 MiB], command 0x0507, MSI cap enabled
  [PASS] factorial_irq              edu0  121 results correct; IRQ latency n=121 min=9.0us avg=20.0us
  [PASS] interrupts                 edu0  300 interrupts raised and acknowledged (MSI); sysfs +300, /proc/interrupts +300
  [PASS] dma                        edu0  35 round trips + persistence check, 177396 bytes compared
  [PASS] error_paths                edu0  13 invalid requests rejected with the right errno; device healthy afterwards
  [PASS] concurrency                edu0  4 threads x 40 mixed operations on one device, all correct; 0 timeouts
  [PASS] hotplug_surprise_removal   edu0  0000:00:03.0 removed with fd + mmap open: ioctl -> ENODEV, stale mapping -> SIGBUS
  [PASS] load_unload_cycles         -     20 insmod/rmmod cycles (MSI and INTx alternating), clean every time
  [PASS] kernel_log                 -     no BUG/WARNING/Oops/refcount reports
52/52 checks passed on 2 devices (edu0, edu1) in 44 s [tcg]
```

## The device and the driver

QEMU's `edu` device (`docs/specs/edu.rst`) is a teaching PCI device. It has a
1 MiB BAR0 with an ID register, a liveness register, a factorial engine, an
interrupt controller (INTx or MSI), and a DMA engine with a 4 KiB on-device
buffer limited to a **28-bit DMA mask**.

`driver/edu_pci.c` (one file, ~550 lines, `-Wall -Werror`):

| Area | What it does |
|---|---|
| **Probe** | 9 steps (enable, request regions, iomap, identity/liveness check, bus master + 28-bit DMA mask, coherent DMA buffer, IRQ vectors, IRQ handler, misc device), each with explicit `goto` unwinding |
| **Fault injection** | `fail_at=N` forces probe step N to fail, so every unwind path is exercised in CI, not just the happy path |
| **Interrupts** | MSI by default, legacy INTx with `use_msi=0`; the handler is shared-line aware (`IRQ_NONE` when the status is 0) and acknowledges exactly the bits it read |
| **Timeouts** | one operation in flight per device; the wait mask is cleared under the IRQ lock whatever the outcome, so a *late* interrupt from a timed-out operation is counted as spurious instead of completing the next one |
| **DMA** | coherent buffer within the device's 28-bit mask; overflow-safe bounds check (`len > size - offset`, never `offset + len > size`) |
| **User interface** | `/dev/eduN` misc device: ioctls for info, liveness, factorial, IRQ raise, DMA to/from the device; read-only uncached `mmap` of BAR0 |
| **Hot-unplug** | the device struct is reference counted and outlives open files; `remove()` marks it dead and **zaps live user mappings**, so later ioctls return `-ENODEV` and touching a stale mapping raises SIGBUS instead of reaching a dead BAR |
| **sysfs** | `irq_count`, `spurious_irqs`, `timeouts`, `irq_mode` under the PCI device |
| **Stress fault injection** | `drop_irq_ppm=N` loses N completions per million interrupts, producing the intermittent timeouts that [driver-stress-log-triage](https://github.com/hjsanjana/driver-stress-log-triage) has to detect |

## The diagnostic suite (`diag/edu_diag.cpp`)

A static C++17 binary that runs inside the guest. It prints one structured
`EDU-TEST {json}` line per check:

| Check | How |
|---|---|
| `pci_config` | parses raw config space from sysfs: IDs, class, command register (memory decode + **bus master**), BAR0 type and size, walks the capability list to find MSI and checks its enable bit against the driver's mode |
| `identity`, `liveness` | ID register format, 2000 random liveness writes (device returns `~value`) |
| `mmio_mmap` | reads BAR0 through `mmap` and cross-checks it with ioctl results; writable or oversize maps must be refused |
| `factorial_irq` | n! mod 2^32 for 121 inputs via the device's interrupt-driven engine, with latency statistics |
| `interrupts` | 300 raised interrupts: handler saw the exact bits, sysfs and `/proc/interrupts` grew by exactly 300, **no spurious interrupts** |
| `dma` | fixed patterns, walking ones, random lengths/offsets including 1-byte and boundary transfers, and a **persistence** check (two halves written separately, read back as one) that a shared bounce buffer cannot fake |
| `error_paths` | 13 invalid requests (zero/oversize length, offset overflow, NULL/unmapped/kernel pointers, unknown ioctls) must fail with the exact errno, and the device must still work afterwards |
| `concurrency` | 4 threads x mixed operations on one device; DMA threads own disjoint buffer slices, so interleaving shows up as foreign bytes |
| `hotplug` | removes the function through sysfs under an open fd and a live mapping, checks `-ENODEV` and SIGBUS, rescans, and requires the re-probed device to get its old name back |

The guest init (`guest/init`) adds the system-level checks: enumeration
before any driver loads, fault injection of every probe step (nothing may stay
bound, requested, enabled or registered), MSI and INTx runs, repeated
`insmod`/`rmmod` cycles, and a scan of the whole kernel log.

## Mutation testing: would these tests catch a real driver bug?

`make bugs` injects realistic bugs into a copy of the driver one at a time
(`bugs/mutations.json`). It rebuilds the module and boots a VM for each, and
stops at the first failing check.

| Injected bug | Caught by | How it showed up |
|---|---|---|
| Probe error path forgets `pci_release_regions()` | VM supervisor | **kernel oops during `probe_unwind_step3`**: reading `/proc/iomem` after `rmmod` followed the leaked region's name pointer into the unloaded module |
| IRQ handler never acknowledges | `interrupts` | 300 spurious interrupts during the test |
| `pci_set_master()` missing | `pci_config` | bus mastering disabled - DMA impossible |
| Device-to-RAM DMA without the direction bit | VM supervisor | QEMU's device model aborted on the out-of-range DMA inside `dma` (on real hardware: silent memory corruption) |
| Data copied to user before the DMA completion interrupt | `dma` | device buffer did not retain both halves |
| Bounds check written as `offset + len > size` | VM supervisor | 32-bit overflow let offset `0xfffffff8` through; QEMU aborted inside `error_paths` |
| `remove()` leaves user mappings alive | `hotplug` | stale BAR mapping still readable after removal |
| ioctl does not check the removed flag | `hotplug` | ioctl on a removed device returned success |
| `remove()` never returns the device index | `hotplug` | re-probed device became `/dev/edu2` instead of `/dev/edu0` |

**9/9 detected.** The first version of the suite caught only 7. Mutation
testing showed that the interrupt test tolerated unacknowledged status bits,
and that hot-unplug did not check index reuse. Both checks were tightened.

## Running it

Requirements: QEMU, GCC, Python 3, busybox-static. No root needed, and KVM is
used automatically when available.

```bash
make            # fetch the Ubuntu generic kernel + headers (no install), build module, diag, initramfs
make test       # boot QEMU with two edu devices, run everything (~45 s without KVM)
make bugs       # mutation testing (~1 min per mutant)
```

`scripts/fetch_kernel.sh` downloads the current Ubuntu generic kernel image
and headers with `apt-get download` and unpacks them locally. Nothing is
installed on the host. The module is built against exactly the kernel it runs
on, so the `vermagic` always matches. `scripts/mkinitramfs.py` writes the cpio
archive directly, including the `/dev/console` node, so no `mknod` or root is
needed.

## Layout

```
driver/edu_pci.c        the driver
driver/edu_ioctl.h      user/kernel ABI (fixed-size fields, compat-safe)
diag/edu_diag.cpp       C++17 diagnostic suite (static binary)
guest/init              in-VM test sequence (busybox sh)
scripts/fetch_kernel.sh kernel image + headers without installing
scripts/mkinitramfs.py  rootless initramfs builder
scripts/run_vm.py       boots QEMU, parses results, JUnit XML, crash attribution
scripts/mutation_test.py
bugs/mutations.json     injected-bug catalogue
```

See [docs/DESIGN_NOTES.md](docs/DESIGN_NOTES.md) for the reasoning behind each design choice.

## License

GPL-2.0 for the kernel module (`driver/`), MIT for everything else.
