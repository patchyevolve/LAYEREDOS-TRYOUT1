# Networking development ISO

This guide covers the VM networking profile and native HTTPS client. It is not the general boot guide. For an installed guest start at [Secure Boot](UEFI_SECURE_BOOT.md); use [Verification](VERIFICATION.md) for the exact profiles that passed.

The qualification profile is QEMU TCG, q35, UEFI, NVMe, 512 MiB, with one and
two virtual CPUs. Use a new virtual disk. The HTTPS tests use a trusted host
RTC in UTC and a CPU profile that exposes RDRAND (`qemu64,+rdrand`). HTTPS fails
if the supported platform clock or CPU entropy is unavailable. This image has
not been qualified on physical hardware or against arbitrary public sites.

`run /https-get.elf [-4|-6] hostname [/path] [/ca-file]` fetches bounded
HTTP/1.x over authenticated TLS 1.3. The default trusted CA file is
`/ca-bundle.pem`. The tool requires the requested certificate hostname and
checks trust and validity; there is no verify bypass or HTTP fallback.
Responses with unsupported transfer encoding or over 64 KiB fail. DNS A/AAAA
queries use the IPv4 resolver provided by DHCP, or an explicit resolver via
the DNS API. This is not an IPv6-only DNS, browser, or complete Stage 8 image.

Mbed TLS 4.1.2 LTS, including TF-PSA-Crypto, is built from the maintainer's
checksum-pinned official source archive. The CA bundle is the dated 2026-12-03
curl extraction of Mozilla's trust anchors, under MPL-2.0. It does not include
Firefox-specific CA policies. Test private keys and fixture trust anchors are
not packaged. The CNAME/DNS and IPv6 fixture applications only contact the
reserved test addresses when run against the isolated test network.

See the bundled certificate bundle header and Mbed TLS license. The full
build command accepts the output directory, full commit, TLS source archive,
and pinned CA bundle. Each dependency digest is checked before use.
