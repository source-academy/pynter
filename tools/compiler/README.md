# pvmc

Runs the SVML compiler of an old [js-slang](https://github.com/source-academy/js-slang) release
(current releases do not include it, so keep the dependency below 1.0). It compiles plain Source
(`.js`) and writes a `.svm` file, which the Pynter runner accepts:

```
yarn install
node pvmc.js myprogram.js
```

PVML, Pynter's bytecode format, has diverged from SVML: a program that builds an array or list
literal does not run correctly. For Python (SICPy) programs, use the compiler of
[py-slang](https://github.com/source-academy/py-slang). See
[Compiling your own programs](../../docs/development.md#compiling-your-own-programs).
