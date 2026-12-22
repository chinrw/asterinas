# SPDX-License-Identifier: MPL-2.0
{
  buildEnv,
  cargo-binutils,
  cargo-expand,
  cargo-udeps,
  lychee,
  mdbook,
  mdbook-mermaid,
  typos,
}:

buildEnv {
  name = "asterinas-dev-tools";
  paths = [
    cargo-binutils
    cargo-expand
    cargo-udeps
    lychee
    mdbook
    mdbook-mermaid
    typos
  ];
  pathsToLink = [ "/bin" ];
}
