# c11-ios

Clean-room C11 client for iOS device services, behind a stable C ABI.
It is the transport and services layer of the [iosdrv](../iosdrv) stand, and it
replaces the Go implementations we used to import from go-ios.

**Clean-room**: no go-ios source is copied. Protocol constants and observed
behaviour are the reference; the code here is written from scratch.

## Status

| Milestone | Scope | State |
|---|---|---|
| M1 | usbmuxd framing, ListDevices, lockdown handshake, pairing/TLS, StartService, RSD handshake, userspace QUIC tunnel | in progress — ListDevices works |
| M2 | DTX codec, accessibility tree | not started |
| M3 | instruments: screenshot, process control, syslog, crash reports | not started |
| M4 | installationproxy, install/uninstall | not started |
| M5 | device process: HID, RTP, HTTP Control API | not started |
| M6 | WebRTC publisher (libwebrtc) | not started |

## Build

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build
./build/c11-ios-list
```

macOS only for now. Transport uses Apple frameworks (CoreFoundation for plist
parsing). The open stack (OpenSSL/nghttp2/ngtcp2 or quiche) is a documented
later option, not a current goal.

## ABI

- Opaque `c11_ios *`, created with `c11_ios_create`.
- Calls are asynchronous; callbacks run on the library's single serialized
  loop thread. Do not block in a callback, do not destroy the handle from one.
- Strings handed to callbacks are borrowed and valid only for the call.
- Errors are negative codes plus `c11_ios_last_error`.

## License

MIT. See [LICENSE](LICENSE).
