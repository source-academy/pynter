# Pynter

[![Coverage Status](https://coveralls.io/repos/github/source-academy/pynter/badge.svg?branch=main)](https://coveralls.io/github/source-academy/pynter?branch=main)
[![npm](https://img.shields.io/npm/v/@sourceacademy/pynter-wasm.svg)](https://www.npmjs.com/package/@sourceacademy/pynter-wasm)

**Target: Python (SICPy) Chapter 3.** Pynter is a native VM that runs the bytecode py-slang's PVML
compiler produces for Python §3.

## Build and test

We use the CMake build system. A compiler that supports C11 is _required_, which excludes MSVC.

```sh
mkdir build && cd build
cmake .. -DCMAKE_BUILD_TYPE=Release
make -j8
make test
runner/runner ../test_programs/hello_world.pvm
```

## Documentation

- [Working on Pynter](docs/development.md): the supported Python, fault codes, devices, build options and memory layout.
- [Source Academy documentation](https://docs.sourceacademy.org).

## Origins

Pynter (**Py**thon and Si**nter**) is a fork of [Sinter](https://github.com/source-academy/sinter).
