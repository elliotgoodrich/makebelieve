# Resuming

Every successful build is kept in the build directory's `.makebelieve`,
beside its `mount` - `makebelieve mount ../output` keeps builds in
`../output/.makebelieve`. With each output it keeps the command that built
it and what each input looked like: a source file's modification time and
size, a directory's entries if it was listed, or that one was there if it
was only looked at, that nothing was there, or the content of an output
- or of a file in a [directory output](outputs.md#directory-outputs) - read through
the mount. The
mount serves each output from the file kept there, rather than holding it
in memory, so outputs larger than memory are fine; a reader that opened an
output goes on reading the build it opened even once a rebuild replaces
it.

`.makebelieve` is hidden (on Windows it also has the hidden attribute) and
holds a `.gitignore` that ignores everything in it, so git never sees it,
and a [`CACHEDIR.TAG`](https://bford.info/cachedir/), so backup tools that
honour it skip it. Deleting it is always safe: it only costs rebuilding.

When `mount` starts, an output is served as already built, without running
anything, if

- its rule is still in the manifest, with the same command;
- every source file it looked at has the same modification time and size,
  every directory it looked at has the same entries, and every path it
  found missing is still missing; and
- every output it read is itself served as already built, with the content
  it read, and every output path it looked at is still what it was: a
  directory of the same outputs, or not declared.

Every other output is built on its next open, as usual, and its old build is
discarded, as is the build of any output no longer in the manifest. The
same goes for an output that went out of date while served but was not
rebuilt before **makebelieve** stopped - however it stopped, a crash
included. Nor is a build kept if a source file changed after its command
looked at it. A `tracing` or `status` output is never kept.

Two mounts can never share one of these directories: mounting where another
running **makebelieve** keeps its builds fails. Deleting the directory while
nothing is mounted is always safe, and just means building everything afresh.

Files outside the manifest's directory - compilers, system headers - are not
tracked, here as anywhere else, so a toolchain upgrade does not rebuild
anything kept; delete the directory to start afresh.
