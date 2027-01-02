# Building once

To build everything once and keep the results as ordinary files - on CI,
say - without leaving anything served:

```sh
makebelieve build <directory> --output <outdir>
```

This mounts at `<directory>/mount` as `mount` does, opens every output,
other than those that are `%build = requested` (below) - building each that
is not already up to date in `<directory>/.makebelieve` (see
[Resuming](resuming.md)) - copies it to the same path beneath `<outdir>`, then
unmounts and exits. Nothing is built unasked, as with `--build=requested`,
but for outputs that are `%build = all`; instead as many outputs, and
directories, are opened at once as may build at once, so they still build in
parallel. A failed build is reported as `mount` reports it, its output is
not copied, and `build` exits with a non-zero status once the rest are. It
is built only once: whatever else opens it - a copy of it, or a command
reading it - fails as it did, rather than running its command again. So does
Ctrl+C, or `makebelieve unmount <directory>`, which stops it early.

An output's `%build` (see [Per-output build modes](mount.md#per-output-build-modes))
applies here too:

- `requested` outputs are neither opened nor copied. One that another output
  reads is built for it, but still not copied, so what is in `<outdir>` does
  not depend on what happened to be built. A directory holding nothing else is
  left out as well. This goes for `tracing` and `status` outputs too.
- `all` outputs start building when the mount comes up, before anything opens
  them, and are copied as any other.
- `predicted` outputs are opened and copied as if they had no `%build`.

A [generated manifest](imports.md#generated-manifests) is built whatever its `%build`,
to find the outputs it declares, but a `requested` one is not itself copied.

`<outdir>` is created if it does not exist, must be empty if it does, and
must not overlap the source directory or `<directory>`. `-j <builds>`
limits builds as it does for `mount`, and options may follow the
directory: `makebelieve build <directory> -j 2 --output=<outdir>`. As for
`mount`, a manifest [elsewhere](mount.md) goes before the directory:
`makebelieve build <manifest> <directory> --output <outdir>`.
