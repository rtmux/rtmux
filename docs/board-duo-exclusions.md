# Board test exclusions: Milk-V Duo 256M

`syscall-testing` cases that the board cannot run. `scripts/board-check.sh duo`
reads the table below; see "Board test list" in [building](building.md).

The board has no NVMe, so the nine cases here, which pass in QEMU, cannot pass
on it. They are on the board test list (`build/board/duo/qemu-tests.txt`, every
case that passes in QEMU), so they count in the totals, and `summary.txt`
reports them as `EXCLUDED`.

Each row stands for one `PASS` line of the QEMU run, so a name printed twice has
two rows. The output is from a run on the board on 2026-12-18.

| case | reason | failing output | PB-ID |
| --- | --- | --- | --- |
| `nvme negative SEEK_END` | No NVMe: the test cannot open `/dev/nvme0n1p8` and ends before this case. | `FAIL  nvme lseek setup: No such file or directory` | - |
| `nvme negative SEEK_CUR` | As above. | `FAIL  nvme lseek setup: No such file or directory` | - |
| `nvme_raw_perm root open` | No NVMe: the test returns at once without `/dev/nvme0n1`. This is the case for `/dev/nvme0n1`. | none, the case did not run | - |
| `nvme_raw_perm mode 0600` | As above, for `/dev/nvme0n1`. | none, the case did not run | - |
| `nvme_raw_perm root open` | As above, for `/dev/nvme0n1p8`. | none, the case did not run | - |
| `nvme_raw_perm mode 0600` | As above, for `/dev/nvme0n1p8`. | none, the case did not run | - |
| `nvme_raw_perm unprivileged open is EACCES` | As above, for both nodes. | none, the case did not run | - |
| `lseek negative absolute` | No NVMe: the test cannot open `/dev/nvme0n1p8`, its seekable file, and ends before this case. | `FAIL  errno-corner nvme setup: No such file or directory` | - |
| `lseek bad whence` | As above. | `FAIL  errno-corner nvme setup: No such file or directory` | - |

No contract in [platform-boundary-contracts](platform-boundary-contracts.md)
covers a platform without NVMe, hence `-`: `PB-INTC-ABSENT` is about a missing
PLIC, which this board has, and `PB-DMA-COHERENT` about how an NVMe device that
is there sees memory.
