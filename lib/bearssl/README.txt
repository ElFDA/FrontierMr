BearSSL 0.6 (https://bearssl.org/), MIT licence (LICENSE.txt), by Thomas Pornin.

Only inc/ and src/ of bearssl-0.6.tar.gz, unchanged. The tarball's SHA-256,
6705bba1714961b41a728dfc5debbe348d2966c117649392f8c8139efc83ff14, is the one
FreeBSD's port and Void Linux's package list.

Netplay uses it for TLS to the netplay server (support/netplay/http_req.cpp):
TLS 1.2, the server's certificate kept by its fingerprint. The Makefile builds
it as a static library, so only what is used goes into the MiSTer binary.
