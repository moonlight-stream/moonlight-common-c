# Experimental Mac gesture events (MGT1)

This proposal carries **recognized gestures**, not raw contacts or pointer
coordinates. It is independent of touchscreen, pen and gamepad touch input.
The SDP name and packet magic are provisional. Do not send to an unmodified
host. This version targets matching little-endian macOS peers.

## Negotiation and delivery

The Sunshine DESCRIBE response must contain exactly one complete line
`a=x-ss-general.macGestureEvents:1`. Missing, ambiguous and unknown versions
are unsupported. Query `LiSupportsMacGestureEvents()` during streaming. Capture
requires a separate user opt-in; do not consume an event on enqueue failure.

`LiSendMacGestureEvent(data, 296)` copies one record. A zero return value means
it entered the input queue, not that the host has acted on it. Use `(NULL, 0)`
on focus loss, capture teardown or a failed update in an active sequence.
The host should also cancel pending phases on disconnect. A repeated cancel
with no pending phases has no visible effect.

Events use the reliable mouse channel, in FIFO order with clicks. Updates
can be incremental, so the sender does not merge them. A cancel can use one
extra queue entry if normal input is full. It cannot skip queued updates,
consume multiple extra entries, reopen a draining queue or guarantee delivery
on a failed connection. Normal packets do not get access to this slot.

## Wire layout

The standard input header starts with the **big-endian** uint32 length of the
remaining bytes (300 for a record, 4 for cancellation), then the four ASCII
bytes `MGT1`. An empty payload cancels all pending gesture families. Otherwise
all offsets below are relative to the start of the **little-endian** payload.
Binary64 means IEEE 754 double precision. There is no padding.

| Offset | Representation | Contents |
| ---: | --- | --- |
| 0 | uint32 | Quartz family: 22 (precise scroll), 29, 30 or 31 |
| 4 | uint32 | Reserved, zero |
| 8 | 12 × int64 | Fields 110, 115, 117, 121, 122, 123, 132, 133, 134, 135, 136, 138 |
| 104 | 15 × binary64 | Fields 113, 114, 116, 118, 119, 120, 124, 125, 126, 129, 130, 131, 139, 140, 142 |
| 224 | 9 × binary64 | Axis 1/2 delta, fixed-point delta, point delta, scroll phase, momentum phase, continuous flag |

Zero unused fields: scroll events use the last array only; the other families
use the first two arrays. Fields 110 and 132 are subtype and phase. For
rotation and magnification, field 114 is a delta: a host-generated cancel
must not apply the last delta again. Real terminal frames retain their values.
These field identifiers are specific to macOS and some are undocumented.

The core checks the negotiated version and record size, not Quartz semantics.
Endpoints must filter families, subtypes, phases and numeric values. Build new
events locally; never deserialize a remote native archive, accept process IDs
or use a remote HID attachment. Do not forward replayed events.

## Offline regression test

With the regular submodules and default OpenSSL build dependencies installed:

```sh
cmake -S tests -B build-tests -DCMAKE_BUILD_TYPE=Debug
cmake --build build-tests --parallel 2
ctest --test-dir build-tests --output-on-failure
```

The test drives the real queue without a network connection, event tap or
system input. The companion applications need separate integration tests.
