# Bounded H.264 transport core

Run `sh homekit/media/check.sh` from the checkout. The native test uses
ASan and UBSan with generated packet bytes. The second step builds a
freestanding ARMv6 soft-float object. It does not link or run the object.

## Integration contract

Allocate one static zero-initialized source per authenticated local RTSP
connection. Strip the TCP interleaving envelope and route only the video
RTP channel into `relay_feed`. This parser specifically matches
`nest_rtsp.c` (PT 96, fixed 12-byte header, single NAL and FU-A, 1400
payload bytes, one timestamp per access unit). Reject other packetization
at negotiation. On upstream disconnect or SSRC change, reset source and
clients together and establish fresh session keys before resuming.

On READY call `relay_emit` once per negotiated client, before accepting
another packet. Initialize each client with synced=false, negotiated
dynamic PT, unique SSRC, randomized initial sequence, and **plaintext RTP
size** after subtracting transport and protection overhead. A callback
must protect the packet in place with a maintained SRTP library and send
without blocking, or return false. Only payload and tail may be modified.
The output sequence advances even on failure to avoid reusing SRTP
indices. A failed client waits for the next IDR with cached parameters.
Discard its state and keys on teardown. No plaintext network sender is
included. There are no threads, heap allocations or output queues here.

The single shared 192 KiB access unit buffer allows an entire damaged
frame to be dropped before fanout, at a cost of up to one frame of
collection latency and a copy. There are at most 64 NAL units per frame.
Profile compatibility, negotiated resolution, source restart and clock
discontinuities, SRTP rollover and RTCP sender reports remain integration
work. The fixed encoder is assumed to have one SPS/PPS pair. A malformed
or lost frame triggers recovery, but the code cannot repair an incompatible
SPS or infer a keyframe if upstream omits parameter sets. Confirm limits
on Camera 2 before deployment. The test checks packet reconstruction and
boundaries with synthetic payloads, without a decoder.

For motion, read the complete current `/tmp/nest_motion.state` on each
poll into a bounded buffer. Reject overlong files and pass actual length to
`motion_parse`. Only publish changes from valid records. On read failure
preserve the prior value and indicate a fault. Reopen after each atomic
rename. The producer writes transitions, so idle records can be old.
No file watcher or HAP characteristic is connected yet.

Build the replay binaries with `sh homekit/build.sh`, then run `python3 homekit/media/decode.py` with FFmpeg 6.0 including libopenh264
on PATH and its libraries available. This additional native test produces
30 synthetic 320×240 frames with AUDs, packetizes as Nest PT 96, relays
as PT 99 with a 1024-byte plaintext limit, and verifies decoded YUV420p
pixel equality and RTP markers, sequence, timestamps and SSRC. No sockets
or footage are involved.
