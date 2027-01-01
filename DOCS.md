# makebelieve Manifest

A manifest describes generated files and the commands used to produce them.

## Generated Files

Generated files live in the mounted output namespace and use `@/`:

```mb
@/output.txt = run cp input.txt %out
```

Paths without `@/` refer to the normal filesystem.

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
[Inputs](#inputs)): it is rebuilt whenever an output it opened goes out of
date, an output it found missing is declared, a directory of outputs it
listed gains or loses one, or a directory of outputs it looked at goes.

An output is assigned an action and what that action applies to. With
`run` the command writes the output itself, to the path `%out` stands
for. That path is a scratch file with the same name as the output, in a
directory of its own under the build directory's `.makebelieve` (see
[Resuming](#resuming)), so a tool that picks its format from the extension
needs no extra argument to say so:

```mb
@/paper.pdf = run pandoc paper.md -o %out
```

With `capture` the command writes nothing, and the bytes it sends
to standard output are the output. Its standard output is that scratch
file rather than a pipe, as if run with `> %out`:

```mb
@/version.txt = capture git describe --tags
```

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
manifest, or by a [generated manifest](#generated-manifests) it imports.
It is built first, and whenever it goes out of date, so does
the copy:

```mb
@/latest.json = copy @/releases/v2.json
```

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
which waits for the next open; see [Serving](#serving)).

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
  [Directory Expansion](#directory-expansion));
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

### Directory outputs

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
`predicted` (see [Serving](#serving)).

Whatever reads a file inside the directory goes out of date whenever the
directory output does, as which of its files will change is not known
until it is rebuilt.

Only a `run` rule can be a directory output, and it cannot have a
capture (see [Directory Expansion](#directory-expansion)). Nothing else
can be declared inside it, nor can `copy` copy it, and a pattern over
outputs does not match it or the files in it. It is kept between runs as
any output is, file by file (see [Resuming](#resuming)), and its next
build still starts from the directory its command left.

## Inputs

Every command runs traced, and everything it looks at in the manifest's
directory becomes one of its inputs - whatever tool it runs, and whatever
that starts in turn:

- each file it reads, or only looks at the size or modification time of;
- each directory it lists, looks at the attributes of, or passes through on
  the way to something beneath it; and
- each path it looks for and finds nothing at.

An output is rebuilt whenever what it saw of an input changes:

- a file's content, which its modification time and size stand in for, so
  touching a file rebuilds what read it, even if its content is the same;
- a directory's entries, if it listed it: the names of the files and
  directories directly in it, so adding, removing or renaming one rebuilds
  what listed it, but writing a file in it, or touching the directory
  itself, does not;
- a directory going, or becoming a file, if it only looked at it - which is
  all that looking at a directory without listing it shows;
- a path found missing appearing - as a file or a directory. A directory
  appearing also rebuilds whatever found a path beneath it missing, even if
  that path is still missing, as it may have arrived full.

On Windows, a listing also shows each file's size and modification time.
They are not part of a directory's value there either, so a tool that
decides what is out of date from a listing alone, without looking at the
files, is not rebuilt when one of them is rewritten.

Commands are expected to run and exit. A long-lived service that learns of
changes without looking at the files again - a file watcher or a compile
server, say - is not supported, as what it learns is not traced.

## Rules

Reusable commands can be declared as rules: a name prefixed with `!`,
assigned an action - `run`, `capture` or `copy` - and its argument.

```mb
!cc = run clang++ $flags -c %in -o %out
    flags = -O2
```

An output below the rule uses it by name, in place of an action:

```mb
@/foo.o = !cc foo.cpp
@/bar.o = !cc bar.cpp
    flags = -O0 -g
```

`%in` in the rule becomes whatever follows the rule's name, and each
`$variable` its value, so these are `run clang++ -O2 -c foo.cpp -o %out`
and `run clang++ -O0 -g -c bar.cpp -o %out`. From there the output is
treated as if it had been written out in full, so an output with a
capture takes its sources from the expanded command (see
[Directory Expansion](#directory-expansion)):

```mb
@/out/$name.o = !cc src/*{name}.cpp
```

The indented `variable = value` lines under a rule give its variables
default values, and those under an output set them for that output. A
variable with no default must be set, or captured (see
[Directory Expansion](#directory-expansion)), by every output using the rule. A
value runs to the end of its line and may be empty. Setting a variable
that neither the rule nor the output's own line names is an error, as is
giving something for `%in` to a rule without one, or nothing to a rule
with one.

An output that uses no rule may set variables too, for its own line:

```mb
@/$lang/index.html = run pandoc -M lang=$lang index.md -o %out
    lang = en
```

A variable is used as `$name`, or as `${name}` where what follows would
otherwise run on into the name, as in `${name}_draft`. A name is
letters, digits and `_`, not starting with a digit. `$$` is a single
`$`, and a `$` before anything else that cannot start a name, as in
`$(date)` or `$1`, is left for the shell. What a variable or `%in` is
replaced with is not expanded again, and a value in a path is taken as
it is, `/` included.

In a rule, every `$name` and `${name}` is one of its variables, so a
shell `${HOME}` in a rule is written `$${HOME}`. An output's own line -
its path, and its command or the argument it gives a rule - expands only
the variables it sets and the names it captures, before any rule is
expanded. Anything else on it is the shell's: `$HOME` stays `$HOME`, and
an output that sets and captures nothing expands nothing, `$$` included.
A rule's defaults are for its body alone, so naming one on the line of
an output that does not set it is an error.

A rule must be declared above the outputs that use it, and only once.

Without the `!`, the right-hand side is a built-in action (`run`,
`capture`, `copy`, `tracing`, `status`, or `import` - see
[Imports](#imports)) and its argument, if it takes one.

Lines starting with `#` are comments. Any number of spaces or tabs at
the start of a line, at least one, indents it. Only variables, and the
settings `%build` (see [Per-output build modes](#per-output-build-modes))
and `%cwd` (see [Imports](#imports)), are indented: every other line starts
at the left margin.

## Directory Expansion

A capture in a command creates one output per matching source file.
`*{name}` captures part of each matching file's path, and the output
uses what it captured as the variable `$name`:

```mb
@/out/$name.o = run clang++ -c src/*{name}.cpp -o %out
@/site/$name.md = copy notes/*{name}.md
```

The source files are those matching the source pattern: the first word
with a capture in it, once any rule is expanded - for `copy`, the path.
With `src/main.cpp` present the first rule declares `@/out/main.o`,
built by `run clang++ -c src/main.cpp -o %out`. Outputs, and the
directories they are in, appear and disappear as matching files do.

Captures can take a path apart and lay it out differently:

```mb
@/$year/$month/$day/$name.html = run pandoc posts/*{year}-*{month}-*{day}-*{name}.md -o %out
```

With `posts/2024-01-02-my-post.md` present, this declares
`@/2024/01/02/my-post.html`.

The source pattern is an unquoted path inside the manifest's directory,
and captures go nowhere else: a capture elsewhere is an error. Each name
is captured once and used as `$name` (or `${name}`) wherever its value
is wanted - the output's path, its command, or the body of the rule it
uses:

```mb
!post = run pandoc -M date=$year-$month-$day %in -o %out

@/$year/$month/$day/$name.html = !post posts/*{year}-*{month}-*{day}-*{name}.md
```

A capture sets its variable for that file, so it gives a rule's variable
with no default its value, and an output may not also set a variable it
captures. Every capture must be used in the output's path, so no two
files make the same output, and every `$name` in the path must be one
the output captures or sets. What a capture matched goes into the
command as it is, so a file name with spaces or shell metacharacters in
it needs the command to quote where it goes.

A `*` that is not a capture - one not followed by `{`, a name and then
`}` or `:`, as in `-I inc/*` or `cp *{.c,.h} dir` - is left for the
shell.

### Matching

`*{name}` matches one or more characters, never `/`. `**{name}`
matches one or more characters, `/` included, so a pattern can reach
into subdirectories:

```mb
@/$path.html = run pandoc content/**{path}.md -o %out
@/$dir/index/$name.html = copy content/**{dir}/*{name}.md
```

The first lays out `content/blog/2024/intro.md` as
`@/blog/2024/intro.html`. A pattern with a `**` capture, or a capture
before its last `/`, lists every directory beneath the part before its
first capture, so a file added anywhere beneath `content/` declares its
output.

Where a path can be split more than one way, each capture takes as
little as it can, from the left. In `2024-01-02-my-post.md`, `year`,
`month` and `day` take one piece each and `name` takes `my-post`. In
`content/a/b/c.md`, the second pattern above gives `dir` as `a/b` and
`name` as `c`, as `name` cannot hold a `/`.

`*{name:regex}` and `**{name:regex}` capture only text the regular
expression matches in full. It is an ECMAScript regular expression, as
in JavaScript, and may hold balanced braces. A file that no split
matches is skipped:

```mb
@/$year/$month/$day/$name.html = run pandoc posts/*{year:\d{4}}-*{month:\d\d}-*{day:\d\d}-*{name}.md -o %out
```

Without them, `posts/about-us-page-v2.md` would become
`@/about/us/page/v2.html`; with them it declares nothing. A
`*{name:regex}` still never holds a `/`, whatever the expression allows.

Precisely, a path is matched as by the first match of one regular
expression built from the pattern, left to right: its text matched
literally, `*{name}` as `([^/]+?)`, `**{name}` as `(.+?)`, and a
constraint as its own expression in a group. An expression's own
quantifiers decide how much it takes, so `**{dir:.+}` takes as much as
it can.

A path is an output only if a file maps to it. Opening
`@/2024/01/02-x/post.html` finds nothing, even with
`posts/2024-01-02-x-post.md` present, as that file is
`@/2024/01/02/x-post.html`.

### Outputs as Sources

A source pattern under `@/` matches other outputs instead, whichever rule
declares them:

```mb
@/gen/$name.md = capture python render.py src/*{name}.txt
@/site/$name.html = run pandoc @/gen/*{name}.md -o %out
```

Generated and hand-written files can share a directory, and rules may
overlap:

```mb
@/pkg/$name.py = copy pkg/*{name}.py
@/pkg/${name}_pb2.py = run ./gen_pb2.sh pkg/*{name}.proto %out
```

A path that two rules actually produce, given the files that exist, is a
conflict. It still appears, but nothing builds it and opening it fails
with an I/O error (`EIO`, or `STATUS_IO_DEVICE_ERROR` on Windows), like a
failed build. No rule takes precedence - not even a rule naming the path
outright over a pattern - and every other path is unaffected. A
`status` output (see [Generated Files](#generated-files)) names the path,
both rules and the files they matched:

```text
@/site/index.html is claimed by more than one rule:
    build.makebelieve:1: @/site/$name.html = run pandoc src/*{name}.md -o %out (matching src/index.md)
    build.makebelieve:2: @/site/index.html = run ./gen.sh
```

Conflicts come and go with the files that cause them. With the two rules
above, `@/site/index.html` builds until `src/index.md` is created, fails
while it exists, and builds again once it is removed. Whatever read the
path is rebuilt when it becomes a conflict or stops being one, as it is
for any other change. A rule that would make a file of a directory that
another rule's output is in, such as `@/out/$name.foo` making
`@/out/x.foo` beside `@/out/x.foo/y`, conflicts with every output in
that directory.

The manifest itself is still rejected when two rules name the same path
outright, or when a rule names a path inside another rule's output.

Nor may a pattern over outputs be able to produce something it matches
itself, directly or through other patterns, since its outputs would
never end - `@/gen/$name.md.md = copy @/gen/*{name}.md`. This is
decided from the patterns' shapes alone, each capture standing for any
text it could hold, so a pattern is rejected even if its captures'
expressions would keep it from matching what it produces.

## Imports

Another manifest's outputs can be put in a directory of outputs by
assigning it `import` and the manifest's path:

```mb
@/ = import extra.makebelieve
@/blog/ = import blog/build.makebelieve
```

The imported manifest is written like any other, but every `@/` in it
stands for the directory it is imported to - in `blog/build.makebelieve`,
`@/index.html` is `@/blog/index.html` - and everything it declares must be
inside that directory. The directory ends in `/`, and is `@/` itself to
put the outputs beside the importer's. The path is relative to the
importing manifest's working directory (below), and must stay inside the
manifest's directory.

An imported manifest's working directory is the directory it is in:
its source paths - what it copies and what its patterns match - are
relative to it, and its commands run in it. `%cwd`, set on an indented
line under the import, gives it another, relative to the importer's
working directory:

```mb
@/blog/ = import rules/blog.makebelieve
    %cwd = posts
```

Whatever a command reads in the manifest's directory is still one of its
inputs, wherever it runs.

The other indented lines under an import set variables of the manifest it
imports, as they do for an output using a rule. An imported manifest's
outputs expand those variables on their own lines - their paths, and
their commands or the arguments they give a rule - and in the values
their indented lines set, as they do the variables they set themselves;
any other `$name` is still the shell's. A rule's body has only what it is
given, so an output hands on what it needs:

```mb
@/blog/ = import blog/build.makebelieve
    css = @/style.css
    templates = ../templates
```

```mb
!page = run pandoc --css $style %in -o %out

@/index.html = run pandoc --css $css --template $templates/post.html index.md -o %out
@/about.html = !page about.md
    style = $css
```

A value is text, put in as it is, so a source path in one is written as
the imported manifest sees it, from its working directory. A `@/` in a
value names an output as the importing manifest sees it: `@/style.css`
above is the importer's, not `@/blog/style.css`. Values are how an
imported manifest reaches anything outside its working directory or its
directory of outputs. Setting a variable the imported manifest never
uses is an error.

An imported manifest can use the rules declared above its import, but
not declare one of them again, and the rules it declares are its own.
It can import other manifests in turn, beneath its own directory, but
not one that imports it.

An import whose path has a capture imports every file it matches, each
to the directory its captures name, and sets each captured name as a
variable of the manifest it imports:

```mb
@/posts/$name/ = import posts/*{name}.makebelieve
```

With `posts/2026-11-26.makebelieve` present, its outputs are under
`@/posts/2026-11-26/`, where it can use `$name`, and they appear and
disappear as such files do.

A change to any imported manifest, or a file appearing or disappearing
where an import's pattern matches, is applied as an edit to the manifest
is. Its problems are reported in the file and line they are on, as is
each rule claiming a path that another, in any of the files, claims
too.

### Generated manifests

An import can name an output, so that one command writes the rules for
others:

```mb
@/gen/blog.makebelieve = capture ./list-posts.sh
@/blog/ = import @/gen/blog.makebelieve
```

Its working directory is the directory it is in, among the outputs -
`@/gen/` here - so its relative paths name outputs beside it and its
commands run in that directory of the mount; `%cwd` gives it a source
directory instead. It has no rules until it is built, and looking in its
directory of outputs - `@/blog/` - waits for that, building it if need
be. The directory itself is there for as long as the import is, empty if
the manifest declares nothing, so listing the directory it is in shows it
without building the manifest. The manifest is rebuilt as soon as
anything it read changes, and looks wait for that too, so what is there
always follows what it last built. One generated manifest may declare
another, for it or any other manifest to import, and looking in the
directory the second fills waits for both.

A `copy` of an output in a generated manifest's directory of outputs
waits for the manifest too. Whether that output is declared is not known
before then, so one that turns out not to be fails the copy's build, not
the manifest the copy is in.

A generated manifest whose build fails, or which has problems of its
own, keeps the rules it last had - or none, if it never had any - and
the problems are reported, as for an edit, until it is built without
them; the rest of the manifest is applied all the same. An output a
pattern matches cannot be imported.

## Serving

The manifest in the current directory is served from a build directory
with:

```sh
makebelieve mount <directory>
```

The outputs are served at `<directory>/mount`, and what has been built is
kept in the hidden `<directory>/.makebelieve` (see [Resuming](#resuming)).
`<directory>` must not overlap the source directory.

This runs in the foreground and serves the outputs until stopped, either
by Ctrl+C or, from another terminal, by:

```sh
makebelieve unmount <directory>
```

`unmount` signals the instance serving from that directory to shut down
and blocks until it has fully torn down.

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
[Directory Expansion](#directory-expansion)), as `status` shows it, and
again if the rules claiming it change:

```text
makebelieve: @/site/index.html is claimed by more than one rule:
    build.makebelieve:1: @/site/$name.html = run pandoc src/*{name}.md -o %out (matching src/index.md)
    build.makebelieve:2: @/site/index.html = run ./gen.sh
```

From anywhere else, a `status` output holds the same report for every
output that is failing now, along with what is still building.

By default, at most one build per core holds a place to run at a time;
`-j <builds>` sets another limit:

```sh
makebelieve mount -j 2 <directory>
```

Options may also follow the directory: `makebelieve mount <directory> -j 2`.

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

A generated manifest (see [Generated manifests](#generated-manifests)) is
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

### Per-output build modes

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
[directory output](#directory-outputs). It does nothing for a `tracing` or
`status` output while serving, as nobody builds one. A
[generated manifest](#generated-manifests) is kept up to date whatever its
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
kept (see [Resuming](#resuming)). One that is out of date starts building as
soon as it becomes `all`.

## Building Once

To build everything once and keep the results as ordinary files - on CI,
say - without leaving anything served:

```sh
makebelieve build <directory> --output <outdir>
```

This mounts at `<directory>/mount` as `mount` does, opens every output,
other than those that are `%build = requested` (below) - building each that
is not already up to date in `<directory>/.makebelieve` (see
[Resuming](#resuming)) - copies it to the same path beneath `<outdir>`, then
unmounts and exits. Nothing is built unasked, as with `--build=requested`,
but for outputs that are `%build = all`; instead as many outputs, and
directories, are opened at once as may build at once, so they still build in
parallel. A failed build is reported as `mount` reports it, its output is
not copied, and `build` exits with a non-zero status once the rest are. It
is built only once: whatever else opens it - a copy of it, or a command
reading it - fails as it did, rather than running its command again. So does
Ctrl+C, or `makebelieve unmount <directory>`, which stops it early.

An output's `%build` (see [Per-output build modes](#per-output-build-modes))
applies here too:

- `requested` outputs are neither opened nor copied. One that another output
  reads is built for it, but still not copied, so what is in `<outdir>` does
  not depend on what happened to be built. A directory holding nothing else is
  left out as well. This goes for `tracing` and `status` outputs too.
- `all` outputs start building when the mount comes up, before anything opens
  them, and are copied as any other.
- `predicted` outputs are opened and copied as if they had no `%build`.

A [generated manifest](#generated-manifests) is built whatever its `%build`,
to find the outputs it declares, but a `requested` one is not itself copied.

`<outdir>` is created if it does not exist, must be empty if it does, and
must not overlap the source directory or `<directory>`. `-j <builds>`
limits builds as it does for `mount`, and options may follow the
directory: `makebelieve build <directory> -j 2 --output=<outdir>`.

## Dependencies

`deps` prints what an output was last built from, as a tree, in the style of
`cargo tree`. It reads what is kept in the build directory, so it works
whether or not that directory is mounted, and never builds anything:

```text
$ makebelieve deps ../output @/site/index.html
@/site/index.html
├── @/site/index.md
│   └── index.txt
└── template.html
```

Outputs are named `@/path`, and anything else by its path from the manifest's
directory. Only what has been built is known: an output that has not been
built since it last went out of date has no dependencies to print, and is an
error to ask about.

- `-i`, `--invert`: print what depends on each path instead, which may be a
  source file, a directory, a missing path or an output.
- `--depth <n>`: go at most `n` steps, so `--depth 1` is direct dependencies.
- `--prefix <style>`: `indent`, the default, draws the tree; `depth` puts each
  path's distance before it; `none` prints a sorted list of every path once,
  for scripts.
- `--charset <charset>`: `utf8`, the default, draws with box-drawing
  characters; `ascii` uses `|`, `-` and a backtick, for terminals or pipes that
  mangle them.
- `--no-dedupe`: repeat what is beneath a path each time it appears. Otherwise
  it is printed once, and later appearances are marked `(*)`.
- `--all`: include directories that were only looked at, and paths found
  missing, marked `(directory)` and `(missing)`. A directory that was listed
  is always included, marked `(listed)`.

```sh
makebelieve deps --prefix none ../output @/site/index.html  # every input
makebelieve deps -i ../output index.txt                     # what it affects
```

## Resuming

Every successful build is kept in the build directory's `.makebelieve`,
beside its `mount` - `makebelieve mount ../output` keeps builds in
`../output/.makebelieve`. With each output it keeps the command that built
it and what each input looked like: a source file's modification time and
size, a directory's entries if it was listed, or that one was there if it
was only looked at, that nothing was there, or the content of an output
- or of a file in a [directory output](#directory-outputs) - read through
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
