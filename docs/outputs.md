# Outputs

Generated files live in the mounted output namespace and use `@/`:

```mb
@/output.txt = run cp input.txt %out
```

Paths without `@/` refer to the normal filesystem.

## Reading other outputs

A command reads another output by naming it with `@/` too. Before the
command runs, each `@/<path>` in it becomes that output's path through the
mount, which builds it on the way:

```mb
@/paper.pdf = run pandoc @/paper.md -o %out
@/paper.md = capture python render.py
```

Outside quotes the path runs to the next space or shell metacharacter and
is quoted, so a mountpoint with spaces in it survives the shell; inside
quotes (`"@/my notes.md"`) it runs to the closing quote. Whatever a
command looks at through the mount - named with `@/` or not - becomes one
of its inputs, as anything it looks at in the source does (see
[Inputs](inputs.md)): it is rebuilt whenever an output it opened goes out of
date, an output it found missing is declared, a directory of outputs it
listed gains or loses one, or a directory of outputs it looked at goes.

## Run

An output is assigned an action and what that action applies to. With
`run` the command writes the output itself, to the path `%out` stands
for. That path is a scratch file with the same name as the output, in a
directory of its own under the build directory's `.makebelieve` (see
[Resuming](resuming.md)), so a tool that picks its format from the extension
needs no extra argument to say so:

```mb
@/paper.pdf = run pandoc paper.md -o %out
```

## Capture

With `capture` the command writes nothing, and the bytes it sends
to standard output are the output. Its standard output is that scratch
file rather than a pipe, as if run with `> %out`:

```mb
@/version.txt = capture git describe --tags
```

## Copy

`copy` takes a path rather than a command: the output is the bytes of
that file, read without running anything.

```mb
@/config.json = copy etc/config.json
```

The path is relative to the manifest's directory and must stay inside
it, so the file is always one **makebelieve** can watch - a copy is
rebuilt when its source changes even where command tracing is
unavailable.

A path under `@/` copies another output, which must be declared in the
manifest, or by a [generated manifest](imports.md#generated-manifests) it imports.
It is built first, and whenever it goes out of date, so does
the copy:

```mb
@/latest.json = copy @/releases/v2.json
```

## Failed builds

A build that fails makes opening its output fail with an I/O error (`EIO`
on Linux, `STATUS_IO_DEVICE_ERROR` on Windows) - never with
`ENOENT`, which would suggest the output does not exist. That covers a
command exiting nonzero, a `run` command that exits successfully but
writes nothing to `%out`, and a `copy` whose source cannot be read. Why
it failed - the reason for the last two, and whatever the command wrote
to standard error (or, for a `run` command, standard output) - is in a
`status` output (see below), and on **makebelieve**'s standard error
under a line naming the output. A failed output is retried the next
time it is opened, or when a file its build read changes - the fix for
what it failed on, say, or the missing source of a `copy` appearing - just
as a built output is rebuilt (unless it is built only when `requested`,
which waits for the next open; see [Serving](mount.md)).

## Tracing

`tracing` takes no argument: the output is a trace of what
**makebelieve** itself has been doing - every file opened through the
mount, every build with its command and how long it took, and an arrow
from the open that asked for a build to the build itself. Each reading
process gets a group of its own, named after its executable, and
**makebelieve** another for its own threads and builds. Within a group,
work goes on rows (`reader`, `build`) that are reused as it finishes, so
a group holds as many rows as it ever had work running at once. It is in
the
[Trace Event Format](https://docs.google.com/document/d/1CvAClvFfyA5R-PhYUmn5OOQtYMH4h6I0nSsKchNAySU/preview),
ready to open in [Perfetto](https://ui.perfetto.dev) or
`chrome://tracing`.

```mb
@/tracing.json = tracing
```

Recording runs from the moment the mount starts, whether or not a
`tracing` rule exists, keeping the most recent 64 MiB of events. Every
open of the output takes a fresh snapshot. That rewrite is not
announced as a change, so a tool that rereads files when told they
changed does not reread the trace forever.

## Status

`status` takes no argument either: the output is what **makebelieve**
is doing and what went wrong, so whoever reads the outputs - an AI
agent, say, with no view of the terminal running the mount - can tell
whether to wait, and why something failed. It is empty once everything
asked for is built and nothing is failing, so an empty `status` output
is the check that everything built.

```mb
@/status.txt = status
```

It holds, each part in path order:

- the problems that kept the latest edit to the manifest from being
  applied, one per line, as the mount reports them;
- each path that more than one rule produces, with each of those rules
  and what it matched, indented (see
  [Patterns](patterns.md));
- each build under way, as `building`, or `waiting to build` while it
  waits its turn for a place to run, with its command - and
  `(its last build failed)` after one being retried;
- each output whose most recent build failed: a line naming the output,
  why it failed - its command's exit status, or the error that stopped
  it - and its command, followed by whatever the command wrote to
  standard error, indented: its first 16 KiB, and a line saying how much
  more there was. One that read an output that is failing still names
  that output beside its own reason, as its command may have failed for
  it - or for something else. A `copy` of an output that is failing gets
  a single line naming that output instead, as that is its only reason.

```text
build.makebelieve:4: expected `@/<output> = <action> <command>`
@/site/about.html waiting to build: run pandoc about.md -o %out
@/site/style.css building: run sass style.scss %out (its last build failed)
@/site/index.html failed because @/site/index.md failed
@/site/sitemap.xml failed (exit 1; it read @/site/index.md, which failed): capture ./sitemap.sh
    sitemap.sh: cannot open @/site/index.md
@/site/index.md failed (exit 1): run pandoc --from markdown index.txt -o %out
    pandoc: index.txt: withBinaryFile: does not exist (No such file or directory)
```

A build leaves the report once it finishes, a failure once the output
next builds or its rule leaves the manifest, and a conflict once only one
rule produces the path; the manifest's
problems leave it once an edit to it is applied. While anything is
building or waiting, the report will change again, so read it again
later for the answer. Reading it builds nothing.

What the report shows changes as builds start and finish, so it is made
when read. A tool that rereads a file when told it changed hears once,
the first time anything changes after it read the report, and then
nothing until it reads it again - however many builds come and go
meanwhile - so it can reread as often as suits it. Between reads, the
size it reports before being opened may be out of date. A command that
reads a `status` output gets what it showed then, and its output is not
rebuilt as the report changes.

## Directory outputs

Some tools write a whole directory, and which files go in it is not known
until they run: `tsc --outDir`, a static site generator, a code generator
writing a file per type. An output ending in `/**` is a directory whose
command writes it, and what the command leaves there is the output:

```mb
@/lib/** = run tsc -p tsconfig.json --outDir %out
```

`%out` is a directory named after the output (`lib`), and the same one
every time: each build finds what the last build left in it. A tool that
works out what to redo from what it wrote last time - `tsc` with
`--incremental`, `sass --update`, `sphinx-build` - does only what changed.
It lives in the build directory's `.makebelieve`, so nothing the command
reads or writes there becomes one of its inputs, and it is kept from one
mount to the next. The command may empty the directory, or delete it and
make it again, but must leave a directory there, or the build fails as a
`run` command that writes nothing to `%out` does. Whatever it leaves is
served, so a file whose source was deleted stays until the command
removes it - and few tools do, so a command that should drop such files
has to clear the directory first itself.

Nothing inside the directory can be seen until it is built: listing it,
or looking up or opening anything in it, waits for its build - as
opening an output does - and fails if that build fails. Once it is
built, what it serves is a copy of what the command left, so a reader
keeps reading what it opened however the next build rewrites it. A
rebuild changes only the files whose content changed - a file the
command left alone, or wrote again as it was, keeps its modification
time - so a tool that reloads files as they change hears only of those. Opening a file inside
the directory counts as opening the output, where it is built as
`predicted` (see [Serving](mount.md)).

Whatever reads a file inside the directory goes out of date whenever the
directory output does, as which of its files will change is not known
until it is rebuilt.

Only a `run` rule can be a directory output, and it cannot have a
capture (see [Patterns](patterns.md)). Nothing else
can be declared inside it, nor can `copy` copy it, and a pattern over
outputs does not match it or the files in it. It is kept between runs as
any output is, file by file (see [Resuming](resuming.md)), and its next
build still starts from the directory its command left.
