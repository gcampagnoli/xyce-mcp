# xyce-mcp

[Model Context Protocol](https://modelcontextprotocol.io) server (stdio) that runs SPICE
simulations with [Xyce](https://xyce.sandia.gov/), written to be exposed to the clients by
[mcp-proxy-server](https://github.com/gcampagnoli/mcp-proxy-server). It is the Xyce sibling of
[ngspice-mcp](https://github.com/gcampagnoli/ngspice-mcp).

## Tools

| Tool | What it does |
|---|---|
| `xyce_info` | Xyce version and capabilities, allowed directories, limits |
| `simulate` | runs a netlist given as text, with extra files (models, subcircuits, data) |
| `simulate_file` | runs a netlist already on the server (e.g. uploaded with `proxy__upload`) |

Results are JSON: plots with their vectors (decimated to `max_points`; min, max and last from
every point; AC data as dB and phase, magnitude and phase, or re/im), `.measure` results,
Xyce errors and warnings, and the text of the other outputs (`.four`, `.fft`, `.sens`, ...).

* Without `.print` lines every node voltage and source current comes back, named as Xyce names
  them (`OUT`, `V1#branch`); `vectors` also accepts `v(out)` and `i(v1)`.
* With `.print` lines only what they list comes back, expressions and lead currents included.
* Every step of a `.step` sweep is a plot of its own.
* A `.noise` analysis without `.print noise` gets `.print noise onoise inoise`.
* Every default output file goes to a temporary directory; `simulate_file` with
  `save_outputs` copies them next to the netlist.

## Parallel simulations

With `processes` above 1, `simulate` and `simulate_file` run Xyce under Open MPI:

```sh
mpirun -np 8 --bind-to core --report-bindings Xyce circuit.cir
```

The result reports `processes` and the `bindings` printed by `mpirun`. The default is 1 (Xyce
alone): parallel runs pay off on large circuits only. A request above `--max-processes` (the
physical cores) is reduced to it. When the server runs as root, `--allow-run-as-root` is added.

`--bind-to core` pins every run starting from the same cores: if several parallel simulations
may run at the same time, start the server with `--bind-to none`.

## Build

C++17, CMake and [nlohmann/json](https://github.com/nlohmann/json); Xyce and, for parallel runs,
Open MPI at run time.

```sh
cmake -S . -B build
cmake --build build
ctest --test-dir build          # uses the installed Xyce, skipped without it
```

On Gentoo use `sci-electronics/xyce-mcp` of the
[gentoo-mcp-lab](https://github.com/gcampagnoli/gentoo-mcp-lab) overlay.

## With mcp-proxy-server

The installation puts `xyce.json` in `/etc/mcp-proxy-server/mcp-available.d`:

```sh
mcp-proxy-services enable xyce   # tools xyce__simulate, xyce__simulate_file, ...
```

`simulate_file` works on the proxy's shared folder (`upload_dir` in `mcp-proxy-server.json`,
read at every call).

## Timeouts

The server sets no timeout: a simulation runs until Xyce ends, unless a call passes
`timeout_s`. mcp-proxy-server has its own, which cannot be disabled: `xyce.json` sets
`request_timeout_ms` to its maximum, 24 hours. A simulation that never ends is stopped by
restarting the service.

## Options

```
--xyce PATH          Xyce executable (default: Xyce from PATH, or $XYCE_MCP_XYCE)
--root DIR           directory whose netlists simulate_file may run (repeatable)
--proxy-config FILE  mcp-proxy-server.json: its upload_dir is a root too
--include-dir DIR    extra directory netlists may .include from (repeatable)
--mpirun PATH        mpirun executable (default: mpirun from PATH)
--processes N        default MPI processes per simulation (1: without mpirun)
--max-processes N    largest number a client may ask for (the physical cores)
--bind-to WHAT       mpirun --bind-to (default core)
--timeout S          default simulation timeout (0: none)
--max-timeout S      largest timeout a client may ask for (0: no limit)
--max-points N       default points returned per vector (500)
--allow-unsafe       skip the path checks: only for trusted clients
```

## Security

Netlists may come from remote clients, and Xyce reads and writes the files they name. The
server refuses paths that leave the netlist's directory and the allowed directories, also in
included netlists. This is a filter, **not a sandbox**: run it under an unprivileged account.

## License

AGPL-3.0-or-later.
