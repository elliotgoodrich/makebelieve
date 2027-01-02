# Inputs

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
