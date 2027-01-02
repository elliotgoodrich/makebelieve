# Imports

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

## Generated manifests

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
