# Instructions for AI agents

## Commands

Pynter is a C11 library built with CMake; the structure follows `sinter` (the Source VM) and the two share conventions.

* Build and test: `mkdir build && cd build && cmake .. && make -j4 && make test` (CTest runs the `.pvm` programs in `test_programs` on the runner and compares the output; 34 tests pass). CI also builds other configurations (see the matrix in `.github/workflows/ci.yml`), including `PYNTER_NANBOX32`, the compact 32-bit layout.
* A test is a PVML program with its expected output: `test_programs/<name>.pvm` and `<name>.out`, registered in `vm/test/CMakeLists.txt`. A program whose output depends on the NaN-box layout also has `<name>.out32` for `PYNTER_NANBOX32`; update both when a result changes.
* The `.pvm` files are bytecode compiled from the source next to them: Python by the PVML compiler of `py-slang`, Source (`.js`) by the SVML compiler that `tools/compiler` runs, whose array literals Pynter no longer decodes. Do not edit a `.pvm` by hand.
* The WebAssembly demo and the npm package are built by `publish-wasm-npm.yml` and `web.yml` (they need Emscripten); the Arduino library by `make_arduino_lib.sh`. The demo is in `devices/wasm/web` (Vite, Node from `.node-version`): build the WASM module first (`devices/wasm/README.md`), then `yarn lint`, `yarn build`, `yarn dev`.
* Implementation notes: `vm/docs/impl.md`.

## Comments

* Write no comment by default. Add one only to say why: a constraint, a non-obvious decision, a workaround, an invariant, or a trap.
* Never say what the code already says. Never tell history: no issue or pull request numbers (a TODO is the exception, below), review findings, "used to" or "previously". That belongs in the commit message and the pull request.
* No commented-out code. Delete it; git remembers.
* A TODO links an issue: `TODO(#123): ...`. This is the one place for an issue number in a comment, because the link is what keeps the TODO from rotting.
* When you change or delete code, fix or delete the comments about it.
* Leave alone when cleaning up comments: `c-viz/` and `ctowasm/external/wabt/` (submodules, owned by other repositories)
* Documentation comments on what `vm/include` exposes.
* Generated, never hand-edited: the `.pvm` files (compiled from the source next to them) and `build/`
* Leave alone when cleaning up comments: `devices/` (examples for other platforms) and `tools/compiler/` (runs an old js-slang compiler)
* To clean up existing comments, follow the guide <https://docs.sourceacademy.org/developer/comment-cleanup> (source: `app/developer/comment-cleanup.md` in the `docs` repository).
