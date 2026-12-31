# Monocypher 4.0.2

From https://monocypher.org/download/monocypher-4.0.2.tar.gz (the same file as
the GitHub release, SHA-512
bf275d4c53ff94af6cdc723a4e002e9f080f4d1436c86c76bb37870b34807f1d7b32331d8ff8a1aeb369e946f3769021e03e63efac25b82efc5abf54dc084714):
`src/monocypher.{c,h}` and `src/optional/monocypher-ed25519.{c,h}` as they
are, and `LICENCE.md` (BSD-2-Clause or CC0-1.0, the user's choice).

Used by `support/netplay/member.cpp` for a member card's Ed25519 key and its
login signature (standard Ed25519 with SHA-512, as Go's `crypto/ed25519`).
