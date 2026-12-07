# c11-ios

Clean-room C11 client for iOS device services, behind a stable C ABI.
It is the transport and services layer of the [iosdrv](../iosdrv) stand, and it
replaces the Go implementations we used to import from go-ios.

**Clean-room**: no go-ios source is copied. Protocol constants and observed
behaviour are the reference; the code here is written from scratch.

## Status

| Milestone | Scope | State |
|---|---|---|
| M1 | usbmuxd framing, ListDevices, RSD handshake (HTTP/2 + XPC), tunnel, lockdown/pairing/TLS | done live — the native tunnel comes from `remotepairingd`, the RSD handshake yields 85 services; the QUIC userspace tunnel remains optional (docs/tunnel-design.md) |
| M1-diff | compare list/services with go-ios | list done |
| M3 | CoreDevice services, instruments, AX | screen capture, process list, launch/terminate work; DTX live; `c11-ios-ax` walks the accessibility tree; `c11-ios-axp` reads AXP frames |
| M4 | installationproxy, install/uninstall | list, uninstall, AFC read/write (87 KB IPA round trip) and Install all work live |
| M5 | device process: HID, RTP, HTTP Control API | HID live (Indigo digitizer, buttons, keyboard); HTTP Control API phase 1 live: `/health`, `/touch`, `/button`, `/key`, `/text`, `/screenshot`, `/apps` |
| M6 | WebRTC publisher (libwebrtc) | prebuilt WebRTC M138 (macOS), H.264 decode + re-encode, offer/answer and ICE over the screen-room WS; test pattern and real AUs verified with viewcheck |
| M7 | device process in C | RTP depacketizer, the CoreDeviceProxy packet tunnel (UDP only), the screen stream (start/stop, Annex-B AUs, RTCP RR/PLI) and `c11-ios-device`: Control API, `/codec`, `/stream.au`, `/health` and the libwebrtc publisher in one binary. Live: console renders, recording works, 0 dropped datagrams |

## Control API

`c11-ios-control <udid> [host:port]` serves a loopback HTTP/1.1 API:

| Method | Path | Body | Response |
|---|---|---|---|
| GET | `/health` | — | `{"status":"ok","uptime":N,"version":"..."}` |
| GET | `/screenshot` | — | PNG |
| GET | `/apps` | — | `[{"bundle_id","name","version"}]` |
| POST | `/button` | `{"name":"home","state":"press"}` | 204 |
| POST | `/touch` | `{"type":"contact\|release\|tap","x":0..65535,"y":0..65535}` | 204 |
| POST | `/key` | `{"usages":[4,5]}` | 204 |
| POST | `/text` | `{"text":"ASCII"}` | 204 |

Errors are `{"error":"..."}` with 400/404/405/503. Device calls are serialized;
the HID session opens on first input (the first touch pays a ~1 s digitizer
warm-up). `/tree`, `/syslog`, `/crash` and app control are the next phase.

## WebRTC publisher

`scripts/fetch-webrtc.sh` downloads the macOS slice of the prebuilt WebRTC
framework into `build/webrtc` (BSD, 41 MB, not committed). With the framework
present, CMake builds `libc11_publisher.a` and `c11-ios-publisher`:

```sh
scripts/fetch-webrtc.sh
cmake -S . -B build && cmake --build build
./build/c11-ios-publisher 'ws://127.0.0.1:7420/v1/devices/<udid>/screen?role=publisher' 1170 2532 60 --pattern
./build/c11-ios-publisher '...' 1170 2532 60 --aus file.bin --loop
```

The publisher answers viewer offers, decodes Annex-B H.264 with VideoToolbox and
feeds the raw frames to libwebrtc, which re-encodes them per viewer.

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

## Tools

```sh
./build/c11-ios-rsd --native <udid>       # tunnel + RSD service table
./build/c11-ios-screenshot <udid> out.png # CoreDevice screen capture
./build/c11-ios-rotate <udid> left        # CoreDevice devicecontrol
./build/c11-ios-processes <udid>          # CoreDevice appservice process list
./build/c11-ios-launch <udid> <bundle>    # launch; --terminate for SIGKILL
./build/c11-ios-dtx <udid>                # Instruments DTX process list
./build/c11-ios-dtx <udid> <service> <selector>  # generic DTX probe
./build/c11-ios-ax <udid> [moves] [--json] # a11y focus walk + attributes
./build/c11-ios-axp <udid> [max] [--json]  # AXP tree with frames
./build/c11-ios-apps <udid>               # installation_proxy list (lockdown)
./build/c11-ios-apps --install <udid> <path-on-device>
```

## ABI

- Opaque `c11_ios *`, created with `c11_ios_create`.
- Calls are asynchronous; callbacks run on the library's single serialized
  loop thread. Do not block in a callback, do not destroy the handle from one.
- Strings handed to callbacks are borrowed and valid only for the call.
- Errors are negative codes plus `c11_ios_last_error`.
- `c11_ios_ax_tree` walks the accessibility tree (DTX, no WDA) and hands each
  element to the callback on the loop thread; strings are borrowed.

## License

MIT. See [LICENSE](LICENSE).

## Checks

```sh
make test                 # abi, h2, xpc, xpc-writer, bplist, rsd, axp, rtp, ipv6, ustun, screen tests
make xcframework          # universal static library + header
PATH="$HOME/go/bin:$PATH" ./scripts/diff-list.sh   # list matches go-ios
```

See [docs/architecture.md](docs/architecture.md) for the transport decision and
the iOS 17+ lockdown/tunnel constraint.
