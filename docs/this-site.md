# This website

These pages are Markdown files, turned into a website by
[pandoc](https://pandoc.org) under makebelieve. This is the whole manifest:

```include
build.makebelieve
```

- `!page` is a [rule](rules.md), so the long pandoc command is written once.
- `*{name}.md` is a [pattern](patterns.md): adding a Markdown file adds a page.
- `%build = requested` keeps the status report out of what is
  [published](build.md), as nothing asks for it there.

Nothing lists what a page is made from. Every page reads the template, the
filter and the navigation, so editing any of those rebuilds them all, and editing
one Markdown file rebuilds one page. This page also reads `build.makebelieve`, to
show it above, so it alone follows an edit to that.

## Work on it

With `makebelieve`, `pandoc` and Python on your `PATH`, from the repository:

```sh
cd docs
makebelieve mount ../build/site
```

and in another terminal, also in `docs`:

```sh
python -m http.server --bind 127.0.0.1 --directory ../build/site/mount 8000
```

Open <http://127.0.0.1:8000>. Each page is built as you visit it. Edit its
Markdown, reload, and the reload waits for the new page. If one will not load,
<http://127.0.0.1:8000/status.txt> says why.

Use a server, as above, over opening the files directly. Chrome asks a file's
size before opening it, which for an output not yet built
[is not known](../COMPAT.md#chrome).

A new page also needs a line in
[`site/nav.yaml`](../docs/site/nav.yaml), which puts the pages in order. Without
one it fails to build, and the status report says so.

## Publish it

Stop the mount, and then, in `docs`,

```sh
makebelieve build ../build/site --output ../build/site-dist
```

builds whatever is out of date and writes the website to `build/site-dist`. A
[workflow](../.github/workflows/pages.yaml) runs the same command on GitHub, and
publishes the result, whenever `docs/` changes.
