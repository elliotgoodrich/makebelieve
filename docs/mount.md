# Serving outputs

The manifest in the current directory is served from a build directory
with:

```sh
makebelieve mount <directory>
```

The outputs are served at `<directory>/mount`, and what has been built is
kept in the hidden `<directory>/.makebelieve` (see [Resuming](resuming.md)).
`<directory>` must not overlap the source directory, the one the manifest is
in.

To serve a manifest from anywhere else, or one that is not called
`build.makebelieve`, give its path first:

```sh
makebelieve mount docs/build.makebelieve site
```

The manifest works as it does when served from its own directory: its source
paths are relative to the directory it is in, and its commands run there.
`<directory>` is relative to the current directory, so here `docs` and `site`
are side by side.

`mount` runs in the foreground and serves the outputs until stopped, either
by Ctrl+C or, from another terminal, by:

```sh
makebelieve unmount <directory>
```

`unmount` signals the instance serving from that directory to shut down
and blocks until it has fully torn down.

## Reporting failures

A failed build's standard error - and a `run` command's standard output,
which is not its output but may say why it failed - goes to the terminal
running the mount, under a line naming its output, so builds failing at
once do not interleave. What a build that succeeds writes there is
dropped:

```text
makebelieve: @/index.md failed (exit 1): run pandoc --from markdown index.txt -o %out
    pandoc: index.txt: withBinaryFile: does not exist (No such file or directory)
```

So does each path that comes to be claimed by more than one rule (see
[Patterns](patterns.md)), as `status` shows it, and
again if the rules claiming it change:

```text
makebelieve: @/site/index.html is claimed by more than one rule:
    build.makebelieve:1: @/site/$name.html = run pandoc src/*{name}.md -o %out (matching src/index.md)
    build.makebelieve:2: @/site/index.html = run ./gen.sh
```

From anywhere else, a `status` output holds the same report for every
output that is failing now, along with what is still building.

## Limiting parallel builds

By default, at most one build per core holds a place to run at a time;
`-j <builds>` sets another limit:

```sh
makebelieve mount -j 2 <directory>
```

Options may also follow the directory: `makebelieve mount <directory> -j 2`.

## Build modes

Opening an output always builds it if it is not up to date, and waits.
`--build=<mode>` sets which outputs are kept built without being asked, other
than those the manifest gives a mode of their own (see
[Per-output build modes](#per-output-build-modes)):

- `requested`: none. An output is built only when it is opened and out of
  date. When one of its inputs changes, an output that has been opened is
  marked out of date - its modification time changes, and whatever watches
  it is told it changed - but nothing is built until something opens it
  again. A failed build is likewise retried only when next opened.
- `predicted`, the default: those that are still being read. Nothing is
  built until it is first opened; after that it is rebuilt - or its failed
  build retried - whenever one of its inputs changes, so the new content is
  usually ready by the time something reads it again. Once a rebuild goes
  unread for a minute, the output is no longer rebuilt until it is next
  opened. Nor is whatever watches it told again when it goes out of date,
  as it was told when that rebuild was written. Opening it, even from
  another output's build, keeps it going.
- `all`: every output, from the moment the mount is up.

A generated manifest (see [Generated manifests](imports.md#generated-manifests)) is
kept up to date in every mode, as what it declares is needed to look up
anything beneath it.

```sh
makebelieve mount --build=all <directory>
```

With `--build=all`, outputs added later - by an edit to the manifest, or a
new file a wildcard matches - are built as they appear, and an output is
rebuilt whenever its inputs change, whether or not anything has read it.
`tracing` and `status` outputs are the exception, as nobody builds one.
Giving `--build` more than once is an error, even with the same mode.

`--unread-timeout=<seconds>` sets how long a rebuild under `predicted` may
go unread before the output stops being rebuilt, in place of a minute:

```sh
makebelieve mount --unread-timeout=300 <directory>
```

The clock starts when the first rebuild nothing was waiting for finishes,
and a later one does not restart it, so an output that keeps changing but
is never read still stops. Giving `--unread-timeout` with another mode, or
more than once, is an error; an output that is `predicted` by its own setting
under another mode has a minute.

## Changes during a build

An output that goes out of date while something is waiting for its build
has that build abandoned: it is stopped, its result thrown away, and a new
one started at once, which everything waiting then waits for. So, unless
the output keeps changing (see below), opening an output never gives you
what was already out of date before the open returned, and you get the
up-to-date content as soon as one build after the change can make it. When
it is abandoned the output's modification time changes, and whatever
watches it is told it changed, as it would be if the file had been
rewritten. If the output keeps changing, after three
builds in a row are abandoned the next is let finish, and whatever waits
gets what it built, so an output that changes faster than it builds is
still served. A build nothing is waiting for - one started only because an
input changed - finishes, and is followed by another. That ends after a few
in a row if the change was to something no earlier build had read, as with a
command that writes a file it also reads: the output is then left out of date
until it is opened or something else it read changes, and the terminal running
the mount says so, once until that output is next built without its inputs
changing.

## Which builds go first

Builds that something is waiting for go first. Opening an output whose build
has yet to start moves it ahead of every build nobody is waiting for - those
of outputs built from the start, or rebuilds started only because an input
changed - and so does every output that build then reads, however deep. A
build that already holds a place keeps it, so an open can still wait for one
of those to finish.

A build's command may itself read other outputs through the mount - a PDF
built from generated Markdown, say. While it waits for one to build, its
build gives up its place, so a chain of such outputs longer than the limit
still completes. Its other threads and processes keep running meanwhile, so
`-j` limits how many builds hold a place, not how many processes are
runnable or how much CPU they use; a command that never reads another output
keeps its place until it finishes.

Opening an output that would wait on a cycle of builds - including a command
reading its own output - fails with `EDEADLK`, and every build on the cycle
fails. Pending opens suspend as coroutines and consume no dispatcher
thread, so there is no 64-open limit. Linux uses low-level FUSE replies;
Windows defers WinFsp transactions. Unmount cancels pending requests.

## Per-output build modes

Outputs differ: a slow report nobody may want is best left until it is asked
for, even under `--build=all`, while an output that is always needed is best
started at once. An indented `%build` line under an output gives it a mode of
its own, and one under a rule gives it to every output using that rule:

```mb
!cc = run clang++ -c %in -o %out
    %build = requested

@/foo.o = !cc foo.cpp
@/bar.o = !cc bar.cpp
    %build = default
```

- `%build = requested`: built only when it is opened. A change to its inputs
  only marks it out of date.
- `%build = predicted`: not built until it is first opened, then rebuilt as
  its inputs change until a rebuild goes unread for too long.
- `%build = all`: built from the moment the mount is up, or as soon as it is
  declared, and rebuilt whenever its inputs change.
- `%build = default`: whatever `--build` says, as without a `%build` at all.
  Under an output, it sets aside the `%build` of the rule it uses.

Each is as `--build` describes it above. An output's own `%build` comes first,
then its rule's, then `--build`: no command line option overrides a `%build`,
so `%build = all` is built from the start even under `--build=requested`, and
`%build = requested` waits to be opened even under `--build=all`.

`%build = all` suits a slow output deep in the dependency tree. What a command
reads is only discovered as it opens it, so otherwise such an output is not
started until whatever needs it has got as far as opening it:

```mb
@/model.bin = run python train.py -o %out
    %build = all
@/report.html = run python report.py @/model.bin -o %out
```

It sets when an output is built, not how soon it gets a place to run: its
build waits its turn like any other that nobody is waiting for.

An output that is not `requested` still builds the `requested` ones it reads,
and is rebuilt when they go out of date, which builds them again.

`%build` can go under any output, including one with a capture, where it
covers every output the pattern makes, and a
[directory output](outputs.md#directory-outputs). It does nothing for a `tracing` or
`status` output while serving, as nobody builds one. A
[generated manifest](imports.md#generated-manifests) is kept up to date whatever its
`%build`, once it has been built, but its `%build` does say when that first
is. What it declares is not known until then, so one that is `requested` holds
back every output it declares, even under `--build=all` or if they are
`%build = all`, until something looks in its directory of outputs.

It is a setting, not a variable: `$build` does not name it. An import cannot
have one, but its value may be a variable that the import of its manifest
sets, so an importer can choose:

```mb
@/blog/ = import blog/build.makebelieve
    when = requested
```

```mb
@/index.html = run pandoc index.md -o %out
    %build = $when
```

Any other value, or setting it twice, is an error. Changing only the `%build`
of an output that is built neither rebuilds it nor discards it from what is
kept (see [Resuming](resuming.md)). One that is out of date starts building as
soon as it becomes `all`.
