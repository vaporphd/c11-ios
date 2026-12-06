# Architecture and constraints

## Transport choice

macOS-only first: plist parsing uses CoreFoundation, and the userspace tunnel
will use Network.framework QUIC. This is a deliberate scope cut, not a
permanent decision.

**Later option (not scheduled):** open stack — OpenSSL or mbedTLS for TLS,
nghttp2 for HTTP/2, ngtcp2 or quiche for QUIC. That buys Linux support at the
cost of four dependencies and their build systems. Revisit only if the stand
must run off macOS.

## Correction (2026-12-06): lockdown works over usbmuxd, the framing was wrong

The earlier `Number=1` on `Connect` was our bug, not a device restriction:

1. usbmuxd dispatches on the plist `MessageType`; the header request field must
   be **8** for every plist request, including `Connect` and `ReadPairRecord`
   (we sent the classic value 2).
2. Lockdown **starts in plaintext**: connect to port 62078, send `StartSession`
   (with `HostID`/`SystemBUID` from the pair record), read the reply, and only
   then, when `EnableSessionSSL` is true, run TLS on the same socket.
3. TLS identity comes from the pair record: `HostCertificate` + `HostPrivateKey`
   (PKCS#8, unwrap to PKCS#1 for Security.framework), root from
   `RootCertificate`.
4. Values are read with `Request: GetValue`, not `QueryType` (`QueryType`
   returns the daemon type only).

Consequence: **lockdown, pairing and anything served through `StartService`
(installationproxy, afc, zipconduit) do not need the RSD tunnel.** The QUIC
tunnel is still required for DTX-based services (accessibility tree,
instruments, process control) and for the media path.

## ABI contract

- `c11_ios *` is opaque; one handle owns one serialized loop thread.
- Every callback runs on that thread. Do not block inside a callback, do not
  call `c11_ios_destroy` from one, and do not call back into the library from a
  callback expecting re-entrancy (queue the work instead).
- Strings passed to callbacks are borrowed for the duration of the call.
- `c11_ios_destroy` drains the loop, so no callback runs after it returns.
- Error codes are negative; `c11_ios_last_error` returns the message for the
  last failure on the handle.

## Packaging

`cmake --install` installs `libc11_ios.a` and `c11_ios.h`.
`scripts/make-xcframework.sh` builds a universal static library for arm64 +
x86_64 for Swift/SPM consumers. Go links the static library through cgo.
