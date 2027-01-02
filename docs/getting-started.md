# Getting started

Build makebelieve, write a manifest of a few lines, and watch its outputs follow
what you edit.

## Install

makebelieve is built from source, with CMake and a C++23 compiler: GCC 14,
Clang 19 or a current Visual Studio.

On Ubuntu 24.04, install FUSE's headers first:

```sh
sudo apt install libfuse3-dev pkg-config g++-14 ninja-build cmake
git clone https://github.com/elliotgoodrich/makebelieve.git
cd makebelieve
cmake -B build -G Ninja -DCMAKE_C_COMPILER=gcc-14 -DCMAKE_CXX_COMPILER=g++-14 -DCMAKE_BUILD_TYPE=Release
cmake --build build --target makebelieve
```

On Windows, install [WinFsp](https://winfsp.dev/) first, from an elevated
prompt, as it includes a driver. Then build from a Visual Studio developer
prompt:

```sh
choco install winfsp -y
git clone https://github.com/elliotgoodrich/makebelieve.git
cd makebelieve
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build --target makebelieve
```

Either way the program is in `build/src`. Put that directory on your `PATH` to
follow the rest of this page. [`CONTRIBUTING.md`](../CONTRIBUTING.md) has more
on setting up, including under WSL.

## Write a manifest

Make a directory called `letter` with two files in it, `greeting.txt`:

```text
Dear reader,
```

and `body.txt`:

```text
It is raining here.
```

Beside them, write `build.makebelieve`:

```mb
@/letter.txt = capture cmake -E cat greeting.txt body.txt
```

`@/letter.txt` is an output, and `capture` makes it out of whatever the command
prints. The commands on this page use `cmake -E`, as you have CMake and it works
the same under `sh` and Windows' `cmd`, but any command will do.

## Mount it

From the `letter` directory:

```sh
makebelieve mount ../letter-out
```

This keeps running until you press Ctrl+C. The directory it is given must be
outside the one the manifest is in. In another terminal, also in `letter`, read
the output:

```sh
$ cat ../letter-out/mount/letter.txt
Dear reader,
It is raining here.
```

Now change `body.txt` to say `The sun is out.` and read it again:

```sh
$ cat ../letter-out/mount/letter.txt
Dear reader,
The sun is out.
```

Nothing in the manifest says that the letter depends on `body.txt`. makebelieve
saw the command read it.

## Make an output for every file

Add a second line to `build.makebelieve`, leaving the mount running:

```mb
@/letter.txt = capture cmake -E cat greeting.txt body.txt
@/sums/$name.sha256 = capture cmake -E sha256sum *{name}.txt
```

`*{name}` matches each `.txt` file, and `$name` is what it matched:

```sh
$ ls ../letter-out/mount/sums
body.sha256  greeting.sha256
```

Add another `.txt` file and its output appears. [Patterns](patterns.md) has the
rest.

## Find out what went wrong

Reading an output whose build failed gives an I/O error. The reason is printed in
the terminal running the mount, and is also in a `status` output, if you
declare one:

```mb
@/status.txt = status
```

Rename `body.txt`, read `letter.txt`, and then read `status.txt` to see the
command, its exit status and what it printed. Once `body.txt` is back, the
letter builds again and the status is empty.

## Build everything and stop

To write every output to an ordinary directory, for a CI job or to publish it,
stop the mount and run:

```sh
makebelieve build ../letter-out --output ../letter-dist
```

It exits with an error if any build failed. See [Building once](build.md).
