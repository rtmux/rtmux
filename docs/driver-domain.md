# Native Driver-Domain Contract

This is the §10 import seam for native driver domains.  It is a contract for
future vendor/HAL code; the current in-tree drivers remain local RTMux code.

## Import Boundary

- Vendor code lives under its own subtree and includes one local OSAL header
  before any vendor header.
- Warning suppressions are scoped to that subtree's Makefile.  RTMux code keeps
  the normal warning-clean build.
- Vendor headers must not redefine RTMux compiler, type, endian, atomic, or
  assert macros.  Guard those names in the OSAL header before including vendor
  headers.
- Shared helpers live once in RTMux code, not inside each driver: power-of-two
  math, bounded rings, and 32-bit atomic load/store wrappers.

## Authority

- MMIO, IRQ, DMA, block fd, and namespace binds must arrive as explicit
  delegated resources.  A driver must not self-scan ambient physical memory or
  publish a device node before its delegated resources are valid.
- IRQ handling follows `docs/irq-contract.md`: kernel hard-IRQ paths only claim,
  mask, and record; user-mode ISTs acknowledge device state, drain bounded work,
  wake waiters, and unmask.
- Revoke order is mask IRQ, stop DMA or bus mastering, reset device state where
  possible, then release mappings and namespace binds.

## Bring-Up State

Every native driver records its clock, power, reset, IRQ, DMA, and publish steps
as an explicit checked sequence.  A failed step unwinds earlier resources and
must not leave a usable device node behind.

Current drivers satisfy the contract without a vendor seam:

| Driver | Contract evidence |
| --- | --- |
| `userland/dev-nvme` | PCI resources come from `pci-server`; BAR0 is mapped only from the typed PCI BAR handle returned by attach, BAR/IRQ details are logged and smoked by `pci-nvme-smoke`, as is one FLUSH for one `fsync()` of the disk; discovery polls for completions, and requests are served on interrupts; every command has a time limit (below). |
| `userland/dev-serial-8250` / `dev-serial-sifive` / `dev-serial-pl011` | MMIO records are delegated through `/dev/virtio-mmio`; IRQ setup and IST order are recorded in `docs/irq-contract.md` / `docs/driver-review-checklist.md`. |
| `servers/pci` | Maps ECAM/DBI only from typed boot MMIO records and delegates narrowed BAR/IRQ data to device drivers. A device handle belongs to the open of `/dev/pci` that attached it: a detach or an attach by handle from any other open fails with `EPERM` (every opener able to send the PCI protocol is root, since an open asking for read or write access needs euid 0, so root is no override), and closing the open releases every lock it took, `show_pci` attaches included. |

### A command that does not complete

`dev-nvme` waits at most 30 s (`NVME_CMD_TIMEOUT_MS`) for any command, admin or
I/O, polled or on interrupts. At the limit it looks at the completion queue once
itself. If the completion is there, only its interrupt was lost: the command
counts as complete and the queue stays in use.

Otherwise the driver marks the controller failed, for good. The controller may
still use the command's slot and its buffer, and there is one bounce buffer for
all requests, so neither can be used again. No later command is sent, no
doorbell is rung, and a completion that arrives late is not taken. The driver
masks the controller's interrupt and resets it, which ends its DMA; it does not
start it again. The client gets `EIO` at the latest one reset time (`CAP.TO`)
after the limit, and every later read, write, and `fsync()` of a disk with a
write cache gets `EIO` at once. A write that failed this way may or may not have
reached the disk. A completion that names another command is handled the same
way, since the command sent is then still out.

Any failure before the driver serves requests ends it. Once the driver has
enabled the controller, and so given it memory, it resets the controller first;
a failure before that, the first reset's included, leaves the controller as the
driver found it, with none of the driver's memory. If the controller does not
confirm the reset, it may still write to the memory it was given. The driver then keeps
that memory, and so its process, which stays without serving requests. It
destroys its channel, so an open of a path it had published fails and does not
wait. `tests/host/test-nvme-flush.c` covers the command and reset cases on a
software controller.

## Deferred Gates

Add these only with the first real imported vendor subtree:

- a vendor-header redefinition probe;
- a Makefile check that third-party warning flags do not leak to RTMux objects;
- the smallest driver smoke that fails on wrong clock, power, reset, IRQ, or DMA
  order before publication.
