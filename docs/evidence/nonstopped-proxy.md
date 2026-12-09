# Non-stopped proxy evidence retention

A local evidence bundle was preserved outside the repository; the raw logs
and images are not part of it.
The companion `nonstopped-proxy.sha256` records its relative file
paths and SHA-256 hashes. From the bundle directory, verify it using:

```sh
sha256sum -c /path/to/rtmux/docs/evidence/nonstopped-proxy.sha256
```

The bundle contains the three sparse proxy logs, the later dense-census log,
their harness output, status and identity records, recorded image hashes,
the diagnostic replay output and retained replay/checker scripts. It also
contains the kernel, configuration, generated autoconf and initramfs that
match the successful dense run's before/after hashes. The 27 original file
paths and their hashes at copy time are recorded in the bundled `sources.json`.
The separately safety-stopped crash and soak-trace investigations and their
artifacts are excluded.

The first sparse proxy failed its resource-trend gate; the next two and the
dense diagnostic passed their respective checkers. Dense replay is diagnostic
and is not a gate. Preserving these files neither explains the prior failure
nor supplies the three consecutive acceptance passes.

Sparse initramfs archives were overwritten; only their recorded hashes remain.
Each sparse run has one image-hash record rather than a before/after pair.
The three sparse records and the matching dense before/after records agree on
kernel, config and autoconf hashes, but the sparse initramfs hashes differ from
the dense hash, so the recorded sparse archives were not byte-identical to the
retained dense archive. The
overwritten sparse archives cannot establish whether unpacked contents matched.
Identical identity files record a base commit and dirty-file
count, not a complete dirty patch or image identity. An earlier retained
`dense/running.sha256` snapshot has a different initramfs hash from the
successful dense before/after records, and its execution association is
unverified. The preserved checker and replay scripts have no independent
at-run content hashes. Complete per-run source/patch, toolchain and host
identities and verified launcher invocations are not retained in this bundle.
See the bundled `README.md` and `UNAVAILABLE.md` for the complete limitations.
