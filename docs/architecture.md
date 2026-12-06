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

## AFC framing (2026-12-06)

Response packets put the payload in `entire_length`: `this_length` covers only
the leading fragment, which is often the 40-byte header alone (a 19-byte file
read arrives as `entire_length=59, this_length=40`). Reading
`this_length - 40` bytes leaves the body queued and desynchronises every later
packet — this was the real cause of the "bad magic" and bogus status errors.

`GET_FILE_INFO` returns a stream of C strings, so `st_size` is followed by a
decimal string, not a `uint64`.

`FILE_WRITE_OFFSET` (0x28) counts only `handle+offset` in `this_length`
(56 bytes); the file data follows in the stream. `FILE_READ` (0x0f) takes
`handle+size`; read until a short packet.

Install is `installation_proxy` `Install` with `ClientOptions` empty and a
top-level `PackagePath` pointing at a complete file staged with AFC. Partial or
zero-byte uploads surface as `MissingPackagePath`.

## Live RSD (2026-12-06)

On macOS the iOS 17+ tunnel is available without root through
`com.apple.CoreDevice.remotepairingd`: a small XPC conversation
(`BrowseRequest`, `InitiatePairingCommand`, `CreateAssertionCommand`) returns
the tunnel IP and an assertion that keeps it alive. `remoted` owns the RSD
listener, so the port is discovered from its established TCP connection
(`nettop`), not fixed.

The HTTP/2 init must match devicectl exactly: SETTINGS (max streams 100,
initial window 16 MiB), a connection WINDOW_UPDATE, HEADERS on streams 1 and 3
with **END_HEADERS = 0x4**, the empty request, the term frame, and the
INIT_HANDSHAKE frame. The RSD peer info only arrives after the client sends its
`Handshake` dictionary. Connections on remoted's tunnel must present remoted's
UUID (`remotectl dumpstate`), otherwise iOS tears down the advertised services.

Service channels reuse the same init. Requests need
`WANTING_REPLY = 0x10000`; without it the device answers
`RST_STREAM(STREAM_CLOSED)`. Streaming replies stop at a 64 KiB window unless
the client returns credits with per-frame WINDOW_UPDATEs.

## DTX (2026-12-06)

DTX carries Instruments and the accessibility audit daemon. A message is a
32-byte fragment header, a 16-byte payload header, the primitive-dictionary aux
arguments and an NSKeyedArchiver payload. DISPATCH payloads archive the
selector name; a multi-fragment message's first fragment declares the total
size and carries no body.

The client announces `com.apple.private.DTXBlockCompression=0` and
`DTXConnection=1` via `_notifyOfPublishedCapabilities:`; the device replies
with its own capability notification, which the client acknowledges.
`dtservicehub` needs no check-in, while `.shim.remote` services (the
accessibility daemon) answer the RSD check-in with two framed plists
(`RSDCheckin`, `StartService`) before DTX starts.

NSKeyedArchiver UIDs index the `$objects` array, not the binary plist object
table — a distinction that silently corrupts archives when mixed up.

## Accessibility over DTX (2026-12-06)

The AX daemon is a `.shim.remote` DTX service. After the two-plist check-in,
the flow is: `deviceSetAppMonitoringEnabled:`, `deviceInspectorSetMonitoredEventType:`,
then repeated `deviceInspectorMoveWithOptions:` (direction 4 = next). Each move
publishes a `hostInspectorCurrentElementChanged:` DISPATCH whose first argument
is an archived `AXAuditInspectorFocus_v1`.

Two NSKeyedArchiver rules cost time and are now encoded: UID 0 always means
`$null` (never a class), and passthrough values are
`{"ObjectType":"passthrough","Value":X}` wrappers that must be unwrapped
recursively. `c11-ios-ax` prints caption and platform identifier per focused
element, matching a reference client's output.

Element attributes come from `deviceElement:valueForAttribute:` with the
focused element's `PlatformElementValue_v1` bytes wrapped as an
`AXAuditElement_v1` archive and the attribute name wrapped as
`AXAuditElementAttribute_v1`. `c11-ios-ax --json` prints caption, platform
identifier, label, value and identifier per element.

## AXP tree with frames (2026-12-06)

The audit inspector returns no geometry (`Frame`, `Role` and `Enabled` all
come back empty), so the frames live in AccessibilityPlatformTranslation.
`remoteAXService` is a native DTX service (no check-in). The flow:

1. `clientNeedsAccessibility:` with an archived `true`.
2. Wait for the first `processDataFromRemoteDevice:` push; some builds drop a
   request that arrives before the subscription is active.
3. `processDataFromHost:` with an archived `AXPTranslatorRequest`. DTX wraps
   arguments as archived objects, so the request archive travels as the root
   `NSData` of an outer archive — sending it bare gets no answer.
4. Request type 4 returns the frontmost app's `AXPTranslationObject`; type 5
   returns an `NSDictionary` of element attributes keyed by AXP attribute
   number. Frame 21 is an `NSValue` holding `NSStringFromRect`; children come
   from navigation order 9 (fallback 8).

`c11-ios-axp` walks the frontmost app and prints role, label, identifier and
frame per element. The archive builder keeps plain integers/bools plain and
uses UIDs only for references, matching what `NSKeyedArchiver` writes.
Apple writes some IDs as 128-bit integers, so the plist reader keeps the low
word of a 16-byte integer.
