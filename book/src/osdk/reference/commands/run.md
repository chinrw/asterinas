# cargo osdk run

## Overview

`cargo osdk run` is used to run the kernel with QEMU.
The usage is as follows:

```bash
cargo osdk run [OPTIONS]
```

## Options

Most options are the same as those of `cargo osdk build`.
Refer to the [documentation](build.md) of `cargo osdk build`
for more details.

Additionally, when running the kernel using QEMU, we can setup the QEMU as a
debug server using option `--gdb-server`. This option supports an additional
comma separated configuration list:

 - `addr=ADDR`: the network or unix socket address on which the GDB server listens
    (default: `.osdk-gdb-socket`, a local UNIX socket);
 - `wait-client`: let the GDB server wait for the GDB client before execution;
 - `vscode`: generate a '.vscode/launch.json' for debugging with Visual Studio Code
    (Requires [CodeLLDB](https://marketplace.visualstudio.com/items?itemName=vadimcn.vscode-lldb)).

See [Debug Command](debug.md) to interact with the GDB server in terminal.

Use `--coverage` to enable kernel coverage.
When the kernel reports a coverage buffer in the configured QEMU log,
OSDK asks QEMU to save it to `coverage.profraw` before shutdown.
A malformed record or an unconfirmed save fails the run.
If the kernel reports no buffer, OSDK leaves any existing file untouched.

## Examples

Start a GDB server on the Unix socket `.debug`:

```bash
cargo osdk run --gdb-server addr=.debug
```

Start a GDB server on TCP port 1234:

```bash
cargo osdk run --gdb-server addr=:1234
```

Wait for a GDB client and generate a VS Code launch configuration:

```bash
cargo osdk run --gdb-server wait-client,vscode,addr=:1234
```
