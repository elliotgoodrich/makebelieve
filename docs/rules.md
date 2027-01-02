# Rules and variables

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
[Patterns](patterns.md)):

```mb
@/out/$name.o = !cc src/*{name}.cpp
```

## Variables

The indented `variable = value` lines under a rule give its variables
default values, and those under an output set them for that output. A
variable with no default must be set, or captured (see
[Patterns](patterns.md)), by every output using the rule. A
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
[Imports](imports.md)) and its argument, if it takes one.

## Comments and indentation

Lines starting with `#` are comments. Any number of spaces or tabs at
the start of a line, at least one, indents it. Only variables, and the
settings `%build` (see [Per-output build modes](mount.md#per-output-build-modes))
and `%cwd` (see [Imports](imports.md)), are indented: every other line starts
at the left margin.
