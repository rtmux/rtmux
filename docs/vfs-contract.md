# RTMux VFS Transport / Namespace Contract

RTMux keeps file data transport separate from namespace policy.
The namespace borrows the Plan 9/Inferno file shape where it is useful, but the
transport is RTMux I/O-service messaging, not 9P/Styx.

## Transport

Transport is per connection.  `read`, `write`, `msg_read`, and `msg_write` move
bytes over an existing connection and must not redo path lookup.  Transport
paths may block on the target I/O service, but they must not mutate mount
tables or permissions policy.

Directory reads return whole records. Each `d_reclen` covers the header,
the NUL-terminated name and any padding or extras. Successive headers must
be aligned for `struct dirent`. The name length excludes the terminator.
Libc also accepts older procfs records that counted it. A malformed reply
fails the read with EIO, and so does a count above the buffer the read asked
to fill, when one reaches libc.

Libc trusts no read or write count past its request. The kernel clamps a
read's count to the client's reply buffer only when the reply is sent with
parts, and never clamps a write's, so a service can answer either with any
count. libc's `read`, `write`, `pread`, `pwrite` and `_readx`, and the
dynamic loader's read, write and pread, fail with EIO when the count that
reaches them exceeds the bytes asked for, or is negative without being -1.
stdio takes a successful count as the bytes in its buffer or the bytes
written, so it gets that failure and marks the stream in error instead.

## Namespace Policy

Path lookup, mount, permissions of namespace objects, procfs control files, and
process-handle files belong to servers/roottask/path.  These paths may allocate roottask-owned policy
objects and consult credentials.  They are the only place that should decide
which server receives an open or control request.

## File Permissions

A filesystem server checks the mode, owner and group of its own files on every
open, since it is the only one that sees them. `ioserv_check_perm()` does the
POSIX file access check against the sender's credentials: one class of bits
applies (owner, else group including supplementary groups, else others), and the
superuser passes except for executing a file without any execute bit. `access()`
checks the real ids.

cpiofs (the initramfs) and romfs (`/usr`) require search permission on each
directory below their mount point that a lookup walks through, and read
permission to open a file or directory for reading. `read()` and `mmap()` on a
descriptor that was not opened for reading fail. cpiofs drops any leading `/`
and `./` from a name, as its lookup does, before it searches it, so a connect
sent by hand and a link target are checked under the name that is opened.
Limits of the rule:

- The mount point of a server, and the directories above it, are not checked by
  that server.
- `..` is collapsed lexically before a path reaches the server, so the directory
  before it is not searched.
- lkl-fsd enforces no permissions: any client that reaches it may open, rename
  and remove any file on the volume. It gives a file an open creates to the
  client's effective user and group, which records who made it and is not
  access control.

Both images take their modes and owners from the build, not from the builder:
every entry is owned by root, readable by all and writable only by root, except
the password hashes on `/usr` (`0600`), the `/usr.romfs` image that holds them
when the initramfs carries it (`0600`, which the build checks), and the fixtures
under `share/perm` that the conformance suite uses. A `nvme.img` built before the
fixtures were added has none; delete `build/images/nvme*` so that `emu.sh`
builds it again.

The namespace manager starts with umask `022`, and every process inherits the
mask of its parent, so a file created with mode `0666` on a writable filesystem
is writable by its owner alone.

## Rename and Safe Replacement

`rename()` and `renameat()` work within one filesystem server. A server only
sees names relative to its mount, so libc sends `_IO_CONNECT_RENAME` twice: for
the old name without extra data, which the server holding it answers, giving
libc that server and the relative name; then for the new name, to that server
alone, with the relative old name as extra data. A new name that resolves to
another server is `EXDEV`. Neither step falls back, as `open()` does, to a
server that a mount covers; only the namespace manager's own entries are passed
over, so a rename never lands in a covered directory.

lkl-fsd renames within ext4, and the namespace manager renames shared memory
objects within `/dev/shmem`: only an object's owner or the superuser may move or
replace it, as with `shm_unlink()`, and a lookup finds the replaced object or
the new one. An object still being created is `EBUSY`, since it is removed if
the open that made it and every `O_CREAT` open that found it meanwhile fail; if
one of them succeeds it stays. Other uses of the name do not count, and a
descriptor one of them got then refers to an object without a name, as after
`shm_unlink()`. A name holds one object: of two creators that both found it
absent, the second opens what the first made, or gets `EEXIST` with `O_EXCL`. A
new object has its owner and mode from the moment a lookup can find it. The
read-only filesystems
and everything else the namespace holds answer `EROFS`, and a server without the
operation `ENOSYS`. A
relative `*at` lookup through a directory descriptor whose directory has since
been renamed still uses the old path.

`vi` never writes over a file. It writes a temporary file in the same
directory, checks every write, flushes, syncs and closes it, renames it over
the original and syncs the directory, so a save that fails before the rename
leaves the old text, and one that is interrupted should leave the old text or
the new one, as far as the filesystem and the disk keep what was synced. It can
therefore save only where it may create a file and rename it: on ext4, and on
`/dev/shmem`, which does not survive a reset and where only the owner of a file
or the superuser can save it. A reset before the rename can leave the temporary
file (`.vi-save-<pid>-<n>`) behind.

What has been shown on ext4 under QEMU is narrower than a promise about power
loss: after a machine reset right after a successful save the new text is
there, and after one just before the rename the old text is. A reset keeps what
the host had cached for the emulated disk, so the test does not show that the
data had left a volatile cache; that the disk is sent FLUSH is checked
separately (see `docs/lkl-domain.md`), and no power cut or real media have been
tried.

The saved file is a new file: its owner and group are those of whoever saved
it, so saving another user's file takes it over, other hard links keep the old
text, and lkl-fsd drops the set-user-ID, set-group-ID and sticky bits.
lkl-fsd has no operation to give a file back with. The permission bits of the
original are kept, with two exceptions. Where the group changes, group and
others both keep only the access both had before (`0640` becomes `0600`,
`0664` becomes `0644`), so that no one gains any; the old group may lose
access. Where the owner changes, neither class keeps more than the old owner
had, since that user now falls into one of them (`0044` becomes `0000`). A
set-user-ID bit is dropped where the owner changes, and a set-group-ID bit
where the group does. `vi` asks for that mode as it creates the file and has no
`chmod()` to correct it: where a filesystem gives less, the saved file keeps
less.

lkl-fsd serves one request at a time and refuses most others with `EAGAIN` in
the meantime (see `docs/lkl-domain.md`). `vi` repeats a refused step for some
seconds before the save fails; if the removal of the temporary file is refused
that long, the file stays.

A symbolic link is followed to the file it names. lkl-fsd reports the links
stored in ext4 to `lstat()` and `readlink()`, but opens them within the volume,
where an absolute target means something else than it does outside; `vi` refuses
to save through a link whose two readings differ. A target longer than
`PATH_MAX` is `ENAMETOOLONG` to `readlink()`. A name reached through a link to a
directory is resolved within the volume too, so it can land in a directory that
another mount covers, for `rename()` as for `open()`.

cpiofs, the boot archive at `/`, does not follow its links itself. A lookup that
reaches one, as the last component or on the way to it, gets a link reply, and
the client looks the rewritten path up again from the namespace root: a relative
target is taken from the link's directory, the rest of the path follows the
target, and the target may be another link, a path into another mount or a climb
with `..`. The client's lookup depth limit (`SYMLOOP_MAX`) ends a loop with
`ELOOP`. Of a link as the last component, `readlink()` gives exactly the bytes
the archive holds, `lstat()` reports the link itself (`S_IFLNK|0777`, the
target's length as its size, an inode of its own), and `open()` with
`O_CREAT|O_EXCL` is `EEXIST` even when the link dangles. A trailing slash asks
for what the link leads to.

`vi` holds its lines as strings, so it refuses to open a file with a NUL byte in
it, which a save would otherwise cut at that byte.

## Namespace Staleness

Path lookup and the bind that produces a descriptor are not atomic, so namespace
churn between them must never yield a descriptor bound to the wrong object.  Two
monotonic counters enforce this: a global `namespace_version` (bumped on object
attach/detach) and a per-node `entry_generation` (bumped on that node's object
attach/detach).  `open()`
samples `namespace_version` before lookup and rejects the result with `ESTALE`
if the namespace keeps changing before a result binds; it also fails stale named
endpoint redirects and directory OCB binds with `ESTALE` when the node's
`entry_generation` moves between snapshot and bind.  `/sys/namespace-stats` exposes
the current `namespace_version`.  Userspace must treat `ESTALE` from `open()` as
retryable, not fatal.

## Classification

| Operation | Class | Owner |
| --- | --- | --- |
| `open`, `openat`, `creat` | namespace policy plus connection creation | servers/roottask/path, then target I/O service |
| `read`, `pread`, `write`, `pwrite` | transport | target I/O service over existing connection |
| `fstat` and internal chmod/chown messages | transport or per-connection policy | target I/O service |
| `stat`, `lstat`, `readlink`, `fstatat` | namespace policy plus target query | servers/roottask/path resolves, target I/O service answers |
| `mount`, `umount` | namespace policy | servers/roottask/path |
| `rename`, `renameat` | namespace policy plus target query | servers/roottask/path resolves both names, target I/O service renames |
| `/proc/<pid>/fd` reopen | namespace policy with handle validation | servers/roottask/procfs, then target I/O service via `_IO_OPENFD` |
| `openfd()` direct call | per-connection duplication | libc + target I/O service (no namespace lookup) |

Tests should be able to exercise a transport-only path with a preexisting
connection and no path lookup.  Namespace tests should be able to use adapters
for kernel calls and message transport so namespace policy can run on the host.

## Native File-Message Subset

Native I/O services use `_IO_MSG` with `mgrid == _IOMGR_RTMUX_NATIVE`.
The subtype is one of `_IO_NATIVE_ATTACH`, `_IO_NATIVE_WALK`,
`_IO_NATIVE_OPEN`, `_IO_NATIVE_READ`, `_IO_NATIVE_WRITE`,
`_IO_NATIVE_CLUNK`, `_IO_NATIVE_STAT`, or `_IO_NATIVE_CTL_WRITE`.
This is the RTMux file protocol target for new capability-aware servers; the
base `_IO_CONNECT`, `_IO_READ`, `_IO_WRITE`, `_IO_STAT`, and `_IO_DEVCTL`
messages remain valid ABI.

Each native message starts with `struct _io_native_hdr` from
`include/sys/iomsg.h`.  The header carries the wire version, byte count,
request id, caller credential snapshot, three explicit capability slots
(root, object, and I/O), and up to four bounded capability transfers.  The
receiving server must treat path text as presentation only and must authorize
against the carried capabilities, rights, and kernel-provided sender
information.

Capability transfers use `struct _io_native_cap_transfer`: a generation-tagged
handle plus attenuated rights.  Unknown transfer flags are invalid, transfers
with zero rights are invalid, and more than `_IO_NATIVE_CAP_TRANSFER_MAX`
entries must fail early with `E2BIG`.

| Message | Shape | POSIX result rule |
| --- | --- | --- |
| `ATTACH` | attach to a server root or named export | success returns a root fid/object cap; failure replies with errno |
| `WALK` | resolve a relative path from one fid to another fid | path lookup races are rejected with errno rather than silently retargeted |
| `OPEN` | bind open flags and mode to an existing fid | checks requested rights; returns an opened I/O cap or errno |
| `READ` | read at an explicit offset and max byte count | returns byte count; zero means EOF; short reads are valid |
| `WRITE` | write bytes at an explicit offset | returns committed byte count; short writes are valid |
| `CLUNK` | release a fid/open object | close-style errors are returned as errno; authority is not widened |
| `STAT` | return `struct stat` metadata for a fid | metadata must describe the authorized object, not a later path lookup |
| `CTL_WRITE` | write textual or binary data to `/ctl`-style files | command-specific errno; no bespoke ioctl authority outside the caps |

Servers that implement the subset should expose diagnostics through ordinary
files such as `/ctl`, `/stats`, or `/status`.  Control-file writes use
`_IO_NATIVE_CTL_WRITE`; reads use `_IO_NATIVE_READ`.

Current namespace state:

| Namespace | Native subset state |
| --- | --- |
| `/proc` | roottask procfs messages only |
| `/dev/slog` | log `read`/`write` plus native `STAT` and status `READ` |
| `/cap` | read-only capfs scaffold plus native `STAT` and explicit-offset `READ` |
| `/fs/root` | absent unless an `lkl-fsd` namespace bind is delegated |
| `/net` | absent unless an `lkl-netd` namespace bind is delegated |

The current sandbox conformance tests exercise the global namespace behavior
available before `namesrv`: minimal allowed opens (`/dev/zero`), buildbox-style
read inputs (`/bin/true` and `/sys/namespace-stats`), network-denied absence
(`/net/tcp/clone` and `/fs/root` return `ENOENT`), visible read-only denial
(`/cap/self` write opens return `EROFS`), and hidden named endpoints remaining unreachable
through canonical lookup, cwd-relative lookup, symlink traversal, stale
`/proc/self/fd` reopen, and `stat()`.  Path resolve/chdir/chroot dispatch now
enters the `namesrv` extraction boundary before touching the current
namespace tables.  Private per-process namespace storage is still roottask-backed,
but the conformance tests pin the POSIX errno and escape behavior that the
split-server implementation must preserve.

For buffered native messages, the kernel installs nonzero transfer vectors into
the receiver endpoint-cap table before the server handles the request, and does
the reverse for buffered native replies, but only for a client that opted in
with `thread_ctl(RTMUX_TCTL_NATIVE_REPLY, (void *) 1)` around its request (the
kernel never infers a native reply from its bytes, since reply data such as file
content is attacker-controlled).  Oversize vectors fail early with
`E2BIG`.  `/cap/self` exposes self-scoped capability metadata, live
fd/side-channel handle counts, the caller's first endpoint cap id for
diagnostics/tests, and the kernel endpoint cap-table accounting snapshot.
Endpoint caps preserve the descriptor coid context needed by I/O-service
OCB lookup, so a native request may be sent through `msg_send_cap()` without
falling back to the process-local integer fd.  `connect_attach_cap()` returns
the same generation-tagged handle form, and endpoint lifecycle helpers accept
those caps for info, flags, and detach operations.  Closing or detaching the
descriptor revokes that descriptor-context cap; stale cap sends fail with
`EBADF`.

## Capability / Namespace Regression Gate

Run `make check-cap-namespace` from the repo root before landing §7 capability
or namespace patches.  The gate runs host capability tests, userland test
builds, POSIX matrix drift checks, an interactive QEMU smoke boot, and the
guest syscall suite.  Realtime probes remain under `make check-rt` until §7.6
adds capability-specific latency budgets.


### Device identity

Roottask allocates a device number for each external I/O service registration
and releases it with the namespace object. Drivers get the number and inode
from `ioserv_devino` before dispatch starts. Serial and NVMe device nodes
report that number in `st_rdev`. A romfs instance uses it for `st_dev` and
keeps the inode number stored on disk. The boot archive, sysfs, capfs and the
memory namespaces also have distinct device numbers. A pathname alias resolves
to the same device and inode as its target. `ttyname_r` searches the character
device nodes in `/dev` for the open terminal's device number.

### Controlling terminal ownership

Roottask reserves a terminal by server PID before duplicating its descriptor.
The reservation outlives the last process slot until the terminal has processed
the unbind. Binding traffic holds a short registry lock only while changing
the reservation. A delayed terminal therefore occupies its own worker while
other servers continue binding and releasing sessions. One concurrent caller
in the same session may wait up to one second for a detach or rebind. Further
callers receive `EBUSY`. Reusing a process slot transfers its previous session
reference to the cleanup path, which drops it after unlocking the slot.
