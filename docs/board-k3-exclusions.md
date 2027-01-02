# Board test exclusions: SpacemiT K3

`syscall-testing` cases that the K3 cannot pass. `scripts/board-check.sh k3`
reads the table below; see "Board check" in [SpacemiT K3](spacemit-k3.md).

They pass in QEMU, so they are on the board test list
(`build/board/k3/qemu-tests.txt`), count in the totals, and `summary.txt`
reports them as `EXCLUDED`. Each row stands for one `PASS` line of the QEMU
run, so a name printed more than once has a row for each line the board does
not pass. The output is from a run on the board on 2027-01-02.

| case | reason | failing output | PB-ID |
| --- | --- | --- | --- |
| `pci_owner another open's detach is EPERM` | No `/dev/pci` on the board: the kernel does not take the K3's PCIe node for a host (see Limitations in [SpacemiT K3](spacemit-k3.md)), so the test skips before its cases. | `SKIP  pci_owner (no /dev/pci)` | - |
| `pci_owner another open's attach by handle is EPERM` | As above. | `SKIP  pci_owner (no /dev/pci)` | - |
| `pci_owner the owner attaches by handle` | As above. | `SKIP  pci_owner (no /dev/pci)` | - |
| `pci_owner the owner drops the extra lock` | As above. | `SKIP  pci_owner (no /dev/pci)` | - |
| `pci_owner the owner detaches` | As above. | `SKIP  pci_owner (no /dev/pci)` | - |
| `pci_owner a detached handle is no longer the owner's` | As above. | `SKIP  pci_owner (no /dev/pci)` | - |
| `pci_owner close releases an open's show_pci locks` | As above. | `SKIP  pci_owner (no /dev/pci)` | - |
| `stack cache of another process taken back on ENOMEM` | The test fills memory with `mmap()` until it fails, but a process has 1 GiB of user address space and the board 16 GiB of RAM, so the fill runs out of addresses first, and the case skips instead of testing the reclaim. | `SKIP  stack cache of another process taken back on ENOMEM (the fill reached the end of the address space)` | - |
| `stack cache of another process taken back for shm` | As above. | `SKIP  stack cache of another process taken back for shm (the fill reached the end of the address space)` | - |
| `stack cache of the mapper taken back for its shared map` | As above. | `SKIP  stack cache of the mapper taken back for its shared map (the fill reached the end of the address space)` | - |
| `stack cache of the holder emptied by the reclaim` | Checked after the reclaim of the map case, so a skip of that case leaves it out. | - | - |
| `stack cache of the holder emptied by the reclaim` | As above, for the shared-memory case. | - | - |
| `stack cache of the holder emptied by the reclaim` | As above, for the shared anonymous mapping case. | - | - |
| `stack cache reclaim beside creates and joins` | The churn case fills memory the same way, so it skips as well. | `SKIP  stack cache reclaim beside creates and joins (the fill reached the end of the address space)` | - |

No contract in [platform-boundary-contracts](platform-boundary-contracts.md)
covers these, hence `-`. The PCI cases are not the missing PLIC of
`PB-INTC-ABSENT` (see Limitations in [SpacemiT K3](spacemit-k3.md)). The
`stack-cache` cases skip because the board has more memory than one process
can map, not for a fault of the board.
