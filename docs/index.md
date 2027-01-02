# A build system you use by opening files

Say which files you want and the commands that make them. **makebelieve** shows
them as a folder straight away, builds each one when something opens it, and
builds it again when what it was made from changes.

Write a `build.makebelieve` file:

```mb
@/hello.txt = capture printf "hello world\n"
@/style.css = copy style.css
@/$name.html = run pandoc *{name}.md -o %out
```

Serve it, and every output is already there to list. Nothing has run yet:

```sh
$ makebelieve mount ../output &
$ ls ../output/mount
about.html  hello.txt  index.html  style.css
```

Open one, with any program, and its command runs before the read returns:

```sh
$ cat ../output/mount/hello.txt
hello world
```

## What you get

- **No dependencies to declare.** makebelieve watches what each command reads,
  lists and fails to find, and rebuilds when any of it changes. See
  [Inputs](inputs.md).
- **Only the work you need.** An output nobody opens is never built, unless you
  [ask for everything](mount.md).
- **Nothing stale.** Opening an output that is out of date waits for the new
  one.
- **Nothing lost.** Builds are kept between runs, so stopping, or a crash, costs
  no rebuilding. See [Resuming](resuming.md).
- **Any tool can read it.** The outputs are files in a folder, on Linux and on
  Windows. A few programs are [known to have trouble](../COMPAT.md).

It suits work where you edit, look, and edit again, such as a static website.
[This website](this-site.md) is built that way.

## Where to go next

[Getting started](getting-started.md) goes from nothing to a working build.
[Outputs](outputs.md) is the first page of the reference.
