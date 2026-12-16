# OSDK User Reference

The Asterinas OSDK is a command line tool that can be used
as a subcommand of Cargo.
The common usage of OSDK is:

```bash
cargo osdk <COMMAND>
```

You can use `cargo osdk -h`
to see the full list of available commands.
For the specific usage of a subcommand,
you can use `cargo osdk help <COMMAND>`.

## Manifest

The [OSDK manifest](manifest.md) configures how OSDK builds and runs a project.
[Running a prebuilt kernel](commands/run-prebuilt.md) requires neither
`Cargo.toml` nor `OSDK.toml`.

You can override individual settings on the command line.
For example, to use a different QEMU executable without editing `OSDK.toml`:

```bash
cargo osdk run --qemu-exe /usr/local/qemu-kvm
```
