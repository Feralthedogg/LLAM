<!--
Copyright 2026 Feralthedogg
SPDX-License-Identifier: Apache-2.0
Licensed under the Apache License, Version 2.0.
See LICENSE.
-->

# magic2 upstream provenance

This directory is based on a vendored snapshot of the upstream repository:

- Source: https://github.com/Feralthedogg/magic2
- Ref: `main`
- Base pinned commit: `b890268b2be97a73977c73a2110b5b5f0af65500`
- Upstream license: MIT; see [`LICENSE`](LICENSE)
- Snapshot date: 2026-09-21

The upstream files retain their original MIT license and notices. This metadata
file records the source and base pin for LLAM's vendoring workflow; it is not
part of the upstream snapshot. LLAM's private adapter consumes the vendored
single-header implementation through `src/internal/magic2.h`, whose bytes are
verified against `magic2.h` in this directory.

LLAM applies a local lifetime-admission fix on top of the base pin for graph
requests and CPU executor APIs. Its regression is
`tests/test_lifetime_races.c`. The vendored header and private adapter header
remain byte-identical; this patched header is not byte-identical to the base
upstream commit.
