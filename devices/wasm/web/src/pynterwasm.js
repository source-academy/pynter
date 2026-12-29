import scriptUrl from "../../build/pynterwasm.js?url";
import pynterwasmModule from "../../build/pynterwasm.wasm?url";

// The Emscripten output is also published to npm, so it is not built as an ES
// module for the demo's sake: it is loaded as a script that defines a global.
const loadScript = () =>
  new Promise((resolve, reject) => {
    const script = document.createElement("script");
    script.src = scriptUrl;
    script.onload = resolve;
    script.onerror = () => reject(new Error(`could not load ${scriptUrl}`));
    document.head.appendChild(script);
  });

// Adapted from https://gist.github.com/surma/b2705b6cca29357ebea1c9e6e15684cc

const future = async (props) => {
  await loadScript();
  const module = await window.pynterwasm({
    locateFile(path) {
      if (path.endsWith(".wasm")) {
        return pynterwasmModule;
      }
      return path;
    },
    ...props,
  });

  if (!module.cwrap) {
    console.error("module has no cwrap", module);
    throw new Error("module has no cwrap");
  }
  const alloc_heap = module.cwrap("siwasm_alloc_heap", null, ["number"]);
  const alloc = module.cwrap("siwasm_alloc", "number", ["number"]);
  const free = module.cwrap("siwasm_free", null, ["number"]);
  const run = module.cwrap("siwasm_run", null, ["number", "number"]);
  return {
    module,
    alloc_heap,
    alloc,
    free,
    run,
  };
};

export default future;
