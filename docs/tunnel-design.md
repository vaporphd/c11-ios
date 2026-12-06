# M1c — userspace QUIC tunnel: design notes

Goal: reach the device's RSD service without go-ios. Everything else (lockdown,
DTX, instruments, installationproxy) sits behind this.

## Sequence observed in go-ios (reference for behaviour, not code)

1. **Discover the device address.** Browse mDNS `_remoted._tcp` on every local
   interface over IPv6, connect to each candidate, perform an RSD handshake and
   keep the address whose handshake reports our UDID. The scoped IPv6 address
   looks like `fe80::…%en7`.
2. **RSD handshake on that address.** It returns the service table, including
   the private tunnel service port (`com.apple.internal.devicecompute.
   CoreDeviceProxy`-adjacent; go-ios calls it the untrusted tunnel service).
3. **Tunnel listener.** Over an HTTP/2 + XPC connection to that service, ask the
   device to create a tunnel listener. The reply carries a port, a private key
   and a public key.
4. **QUIC connect.** Dial the listener port over QUIC with a client certificate
   generated from the returned key pair and verification disabled. The tunnel
   then carries TCP (and, for the media path, UDP) to the device.
5. **Publish the local proxy.** A local TCP port accepts target
   `address:port` preambles and forwards them through the tunnel; this is the
   `userspaceTunPort` other components use.

## Mapping to Apple frameworks

| Step | Framework |
|---|---|
| mDNS browse | `Network.framework` `NWBrowser` (`_remoted._tcp`, IPv6) |
| RSD handshake | `NWConnection` + length-prefixed plist (`CoreFoundation`) |
| HTTP/2 + XPC | `NWConnection` with `NWProtocolHTTP2` or a minimal framing client |
| QUIC | `NWProtocolQUIC` options; datagrams enabled |
| Client certificate | `Security.framework`: build `SecIdentity` from the generated RSA key + self-signed cert |

## Risks

- `NWProtocolQUIC` exposes QUIC streams; the tunnel also needs **datagrams**
  for the media path. Verify early that datagram support is available and
  interoperable, or keep the media path on the existing Go/go-ios tunnel until
  M5.
- Client identity construction from a raw RSA key in C requires creating a
  `SecKey` and a certificate, then combining them; this is the least documented
  part. A short spike is warranted before committing to the full step.
- mDNS discovery may return several candidates (USB and Wi-Fi); the RSD UDID
  check is the disambiguator.

## Acceptance for M1c

- `c11-ios-tunnel` prints the discovered address, the RSD service table and the
  local proxy port.
- A request through the local proxy reaches a device service (lockdown on
  62078) and returns a plist.
- `scripts/diff-list.sh` still matches, and a new diff compares the RSD service
  table with the Go implementation.

## Blocker observed on 2026-12-06 (macOS 27.2, iPhone 12 / iOS 27.0.1)

Bonjour finds `ncm._remoted._tcp` and reports `fe80::306f:53ff:fee7:331b`
on interface index 30 (`anri0`, an Apple relay interface). Connecting to that
address from C, Python and `nc` fails (`ECONNREFUSED`, and `connectx` says
`Operation not permitted`); Go's dialer reports a socket that is "not
connected" on the first read. `ios.FindDeviceInterfaceAddress` from go-ios also
times out in the same state, although an already established tunnel keeps
working.

Conclusion: the advertised endpoint is not directly dialable from a normal
process here. Before implementing QUIC, the discovery step must find the
device's address on the real USB/NCM interface (or use a supported API such as
`NWPathMonitor`/`nw_connection` with the interface bound), and the result must
be verified with a live RSD handshake.
