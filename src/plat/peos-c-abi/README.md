# The PEOS C library ABI snapshot

The headers msga's C++ core is compiled against for PEOS (personal-os): libc's C headers and
libcompat's, as personal-os's SDK lists them in its `lib/c-abi` (copied here as `c-abi`: a line
`c-abi N`, then `SHA256  path` for each header). Nothing else of the SDK is read when the core
is built outside the OS (`src/plat/cmake/peos-core.cmake`, `scripts/make-peos-prebuilt.sh`).

Never edited by hand. `scripts/peos-c-abi.sh check` verifies every file against its sum;
`scripts/peos-c-abi.sh refresh <sdk>` copies them again from a newer SDK when personal-os raises
`N` or changes a listed header.
