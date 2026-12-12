// Run a wasm32-wasi binary (a `zig test` for the guest's 32-bit target) under
// node's WASI, passing its arguments and exit code through.
//
//   node run_wasi.mjs <module.wasm> [args...]
import { readFile } from "node:fs/promises";
import { WASI } from "node:wasi";
import { argv, env, exit } from "node:process";

const path = argv[2];
const wasi = new WASI({ version: "preview1", args: [path, ...argv.slice(3)], env, returnOnExit: true });
const module = await WebAssembly.compile(await readFile(path));
const instance = await WebAssembly.instantiate(module, wasi.getImportObject());
exit(wasi.start(instance));
