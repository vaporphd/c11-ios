# Architecture and constraints

## Transport choice

macOS-only first: plist parsing uses CoreFoundation, and the userspace tunnel
will use Network.framework QUIC. This is a deliberate scope cut, not a
permanent decision.

**Later option (not scheduled):** open stack — OpenSSL or mbedTLS for TLS,
nghttp2 for HTTP/2, ngtcp2 or quiche for QUIC. That buys Linux support at the
cost of four dependencies and their build systems. Revisit only if the stand
must run off macOS.

## Found on 2026-12-06: lockdown over usbmuxd is refused on iOS 17+

`usbmuxd` accepts a `Connect` to port 62078 and answers `Number=1` (observed
with both this client and a raw Python plist client, while `go-ios info`
works). go-ios reaches lockdown through the RSD tunnel on iOS 17+, so the same
is true here: **the userspace QUIC tunnel is the prerequisite for lockdown,
DTX and instruments**, not the other way round.

Consequence for the plan: milestone M1c (QUIC tunnel) comes before M1b
(lockdown/pairing/TLS). Until M1c lands, the only device operation available
without go-ios is `ListDevices`.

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
