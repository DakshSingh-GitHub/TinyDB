# TinyDB

TinyDB is a C++20 database-engine project. This initial milestone only establishes
the build, test, and command-line scaffolding; it intentionally contains no
database implementation.

## Requirements

- CMake 3.24 or later
- A C++20 compiler
- Ninja (for the supplied presets)
- Internet access on the first test-enabled configure, so CMake can download the
  pinned GoogleTest dependency

## Build and test

From the repository root:

```sh
cmake --preset dev
cmake --build --preset dev
ctest --preset dev
```

Run the CLI:

```sh
./build/dev/tinydb_cli
```

To build with AddressSanitizer and UndefinedBehaviorSanitizer (Clang or GCC):

```sh
cmake --preset sanitizers
cmake --build --preset sanitizers
ctest --preset sanitizers
```

To omit tests and the GoogleTest download:

```sh
cmake -S . -B build/minimal -G Ninja -DBUILD_TESTING=OFF
cmake --build build/minimal
```
