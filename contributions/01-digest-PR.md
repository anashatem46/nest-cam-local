# RTSP — support HiLook and LIVE555 Digest URIs during track setup

I ran into two authentication failures while connecting a HiLook recorder and VLC to a Nest Cam Indoor. HiLook signed the stream path on DESCRIBE. LIVE555 successfully described the stream, then signed the full presentation URL when setting up a track. The server compared the signed URI literally with the request URL and returned 401 in both cases.

This change verifies the Digest against the URI the client signed. It accepts the request URL or its exact path and query. For SETUP, it also accepts the presentation path or URL for the video and advertised microphone tracks from an authenticated /stream1 DESCRIBE on the same connection. The speaker still requires a signature for its own track.

The SDP uses absolute track controls for the canonical stream URL so clients can resolve tracks without changing the presentation URL. Content-Base and the generated controls omit userinfo.

## Tests

I ran the production request handler in a host fixture with synthetic credentials. The direct comparisons used the original d4480ec snapshot.

| Request | Before | After |
| --- | --- | --- |
| HiLook path-signed DESCRIBE | 401 | 200 |
| LIVE555 DESCRIBE then aggregate-signed video SETUP | 200 → 401 | 200 → 200 |

The TCP suite also exercises exact track signatures, a missing or mismatched DESCRIBE context, wrong credentials, authority and query mismatches, session checks, and both accepted and rejected speaker requests. Run it with `TEST_TCP_ONLY=1 python3 tests/test_digest.py`. The full suite runs with `python3 tests/test_digest.py` and needs UDP loopback access.

I previously tested the local implementation with a HiLook recorder and VLC on hardware. The extracted patch still needs a fresh UDP run and a build against a pinned main checkout. I’d especially appreciate feedback from anyone using an RTSP proxy that rewrites control URLs.
