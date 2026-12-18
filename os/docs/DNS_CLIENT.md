# Native IPv4 DNS query

`dns_lookup4_at(name, resolver, result, timeout_ms)` asks a caller-selected
IPv4 resolver for a direct A record. It returns the four address bytes on
success and reports a missing name separately from a timeout. Use a
lowercase fully qualified name; the caller picks the resolver explicitly.

This is a small DNS transport, not the system's default resolver. It checks
that the reply matches the expected source, transaction, question and answer
owner. It does not provide aliases, search suffixes, caching, IPv6 resolution,
or encrypted/authenticated DNS.

`bash tools/run_dns_gate.sh OUT_DIR` makes a disposable installed VM and
checks a local A response and NXDOMAIN over an isolated Ethernet fixture.
The test has no route to the public Internet.
