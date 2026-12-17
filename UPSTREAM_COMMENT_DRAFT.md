# GitHub drafts

Unposted. Use the first reply on #8. The rest are independent follow-ups for the corresponding reviews, subject to the checks in [the comparison](UPSTREAM_COMPARISON.md).

## Reply on #8

Thanks for bringing the audio fixes together and for the credit! I’m glad to see the GPIO change in the WebUSB installer too. My Indoor recordings showed a silent right channel, so taking the left sample directly makes sense here.

I also ran into a separate RTSP Digest issue with HiLook and VLC. Both could sign the presentation URI when setting up a track. I have a focused fix with regression tests that keeps the speaker track bound to its own URI. Would you be interested in reviewing that separately?

## Digest

On my setup, HiLook signed the presentation path and VLC’s LIVE555 client signed the full presentation URL. Comparing either one literally with the track URL caused a 401 even with valid credentials.

The fix accepts those forms for video and advertised mic SETUP on the connection that described the stream. I’ve included tests for both clients, changed targets, missing DESCRIBE and speaker SETUP. I verified streaming with the local build on hardware and ran the extracted TCP tests in memory.

## Push events

My recorder used WS-BaseNotification Subscribe for motion events. Adding Notify alongside PullPoint got motion transitions into its local alarm log, and I saw it renew the subscription every minute.

The draft tightens the callback rules compared with the build I tested on the recorder. It requires authentication and keeps the callback and lease management on the subscribing peer. That excludes clients using a separate callback host. Would that restriction work for the NVRs you’re targeting? I’d like to test a second consumer before proposing broader support.

## Profile tokens — hold until reproduced on current main

In the version I started from, several Media requests with an unknown ProfileToken still returned success. I put together a small dispatcher test and a change that returns a profile fault while keeping the token optional where the operation allows it. I’d keep this separate from event delivery.

## JPEG — hold for ARM benchmarks

I tried reducing repeated NV12 reads during JPEG encoding. Five host fixtures produced byte-identical output. The tradeoff is 48 KiB of static storage. I’d like to compare snapshot time and audio continuity on ARM at the same snapshot interval before suggesting this change.

## Speaker — hold for matched recordings

I’ve been testing a short fade-in when speaker playback starts or recovers from an underrun. It lasts 40 samples at 8 kHz and leaves the mixer settings alone. The mock covers partial writes and recovery. I’d like to compare recordings to see whether it reduces clicks without cutting into short sounds.
