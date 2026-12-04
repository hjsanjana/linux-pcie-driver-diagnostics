# Design notes and interview walkthrough

## Why QEMU's edu device?

It is a real PCI function: config space, a memory BAR, MSI, INTx and a
bus-mastering DMA engine with a restricted address mask. Everything a driver
must handle is there, it runs in CI, and anyone can reproduce the results.
The test flow (enumerate, check config space, exercise MMIO, interrupts and
DMA, inject faults, hot-unplug) is the same one used to bring up a new PCIe
endpoint on a real board.

## Why explicit goto unwinding instead of devm/pcim helpers?

Managed helpers are the right choice for production drivers. Here the point
is to *show* that every acquisition has a matching release in the right
order, and to *test* each unwind path with `fail_at=N`. The test for each
step checks that nothing stays bound, requested, enabled or registered, and
that a later normal probe succeeds.

The mutation that drops `pci_release_regions()` from the error path did more
than leak: the leaked `struct resource` still pointed at the module's name
string, so the next read of `/proc/iomem` after `rmmod` page-faulted in the
kernel. A leak in an error path is a latent crash, which is why every path
gets tested.

## The late-interrupt problem

An operation can time out while the device is still working. If the driver
simply re-armed the same completion for the next operation, the old
operation's interrupt would complete the new one early, and the caller would
read a result that is not ready yet. The driver records which status bits the
current waiter expects (`wait_mask`) and clears the mask under the IRQ lock
when the wait ends for any reason. Bits that nobody is waiting for are
counted as spurious, and the test suite requires that count to stay at zero.

## Hot-unplug with the device open

`remove()` can run while user space holds the device open, or even has BAR0
mapped. The driver handles that in four steps:

1. `misc_deregister()` first: no new opens (and `misc_open` holds `misc_mtx`
   across our `open`, so open/remove cannot interleave).
2. Take the device mutex (waits for an in-flight operation), set `dead`, and
   `unmap_mapping_range()` the device node's address space, which revokes every
   live user mapping of the BAR.
3. Release IRQ, DMA, BAR and regions.
4. `kref_put()`. The structure is freed when the last open file closes.

The test removes the function through sysfs while holding an fd and a
mapping. It then expects `-ENODEV` from the ioctl and SIGBUS from the stale
mapping, rescans the bus, and checks that the re-probed device works and has
its old name.

## The DMA test that could have lied

The driver bounces data through one coherent buffer. A naive round-trip
test (write a pattern, read it back) would pass even if the device never
moved a byte, because the read returns whatever is still in the bounce
buffer. The persistence check writes two different halves separately and
reads the whole buffer back. Only a device that really stored both halves can
return them.

## Why both MSI and INTx?

Both MSI and INTx have to work. INTx lines can be shared, so the handler must
return `IRQ_NONE` when the status register is 0. It must also acknowledge,
because a level-triggered line stays asserted until the status is cleared.
The suite runs fully in both modes, and `pci_config` checks that the MSI
enable bit in config space matches the mode the driver reports.

## Questions to expect

* *Why a 28-bit DMA mask?* The edu device only decodes 28 address bits.
  `dma_set_mask_and_coherent()` makes the DMA API allocate below 256 MiB (or
  bounce). Ignoring the mask works on a small VM and fails on a large one.
* *Why `writeq` before the doorbell?* MMIO writes are ordered after earlier
  normal-memory stores, so the data copied into the coherent buffer is
  visible to the device before the start bit lands.
* *What would you do on real hardware?* The same flow, plus AER error
  injection (`aer-inject`), link retraining and speed/width checks, and
  `lspci -vvv` diffs before and after stress.
