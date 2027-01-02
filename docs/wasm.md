# Experimental WebAssembly (Emscripten) Build

TDB includes an experimental WebAssembly target (`tdb_wasm`) compiling the zero-dependency C++23 core engine and C ABI v5 to `.wasm` + JS glue via Emscripten.

## Build

Requires the [Emscripten SDK](https://emscripten.org/) (`emcmake` / `emcc`):

```bash
emcmake cmake -B build/wasm -DCMAKE_BUILD_TYPE=Release -DTDB_BUILD_WASM=ON
cmake --build build/wasm -j 8
```

Artifacts produced in `build/wasm/`:
- `tdb_wasm.js` (modularized loader)
- `tdb_wasm.wasm`

## Minimal JavaScript Usage

```js
import createTdbModule from "./tdb_wasm.js";

const tdb = await createTdbModule();
// Uses Emscripten's virtual filesystem (MEMFS by default, or mount IDBFS for persistence).
const open = tdb.cwrap("tdb_open", "number", ["string", "number", "number"]);
// Open/query/close via exported C ABI functions:
// _tdb_abi_version, _tdb_open, _tdb_open_encrypted, _tdb_session_open,
// _tdb_session_exec, _tdb_free_result, _tdb_free_string,
// _tdb_session_close, _tdb_close, _tdb_backup_to
```

## Current Limitations

- **Filesystem:** Defaults to in-memory `MEMFS` (or explicit `IDBFS` mounting). Native POSIX `flock()` and `mmap()` are compiled out under `__EMSCRIPTEN__`.
- **Networking:** `src/server/wire_server.cpp` (`tdb serve`) is excluded because browsers cannot bind listening TCP sockets.
- **Status:** Experimental. Verify workloads carefully before production browser deployment.
