// End-to-end controller verification for the standalone native HomeKit IP camera (nest-hap-cam):
// discovery (ci=17), plaintext denial (/accessories & /resource), Pair Setup, encrypted /resource
// JPEG snapshot, SetupEndpoints + SelectedRTPStreamConfiguration TLV8 negotiation, real RFC 3711
// SRTP/SRTCP decryption & HMAC-SHA1-80 verification (AES-128 & AES-256), H.264 SPS/PPS/IDR/FU-A
// depacketization, inbound SRTCP RR keepalive, suspend/resume, repeated sessions, disconnect cleanup,
// paired restart persistence, and pairing revocation.
const assert = require('node:assert/strict');
const { spawn, execFileSync } = require('node:child_process');
const crypto = require('node:crypto');
const dgram = require('node:dgram');
const { once } = require('node:events');
const fs = require('node:fs');
const os = require('node:os');
const path = require('node:path');
const { setTimeout: delay } = require('node:timers/promises');

const root = path.resolve(__dirname, '../build/native');
const { HttpClient } = require(root + '/controller/node_modules/hap-controller');
const dns = require(root + '/controller/node_modules/dns-packet');
const bin = process.env.NEST_BIN || (root + '/intel/nest-hap-cam');
const runner = process.env.NEST_RUNNER ? process.env.NEST_RUNNER.split(' ').filter(Boolean) : [];
const runCmd = runner[0] || bin;
const runArgs = (args) => (runner.length ? [...runner.slice(1), bin, ...args] : args);
const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'nest-cam-test-'));
const home = path.join(dir, 'state');
const ip = '127.0.0.1';
const port = 51930;
const dnsPort = 51931;
let proc, exited;

// ---- Minimal TLV8 encode/decode helpers ----

function tlvEncode(entries) {
    const parts = [];
    for (const [type, val] of entries) {
        const buf = Buffer.isBuffer(val) ? val : Buffer.from(val);
        if (buf.length === 0) {
            parts.push(Buffer.from([type, 0]));
            continue;
        }
        for (let off = 0; off < buf.length; off += 255) {
            const slice = buf.subarray(off, Math.min(off + 255, buf.length));
            parts.push(Buffer.from([type, slice.length]), slice);
        }
    }
    return Buffer.concat(parts);
}

function tlvDecode(buf) {
    const out = [];
    let i = 0;
    while (i < buf.length) {
        assert(i + 2 <= buf.length, 'Truncated TLV8');
        const type = buf[i];
        const len = buf[i + 1];
        i += 2;
        assert(i + len <= buf.length, 'Truncated TLV8 value');
        const slice = buf.subarray(i, i + len);
        if (out.length > 0 && out[out.length - 1][0] === type && out[out.length - 1][2] === 255) {
            out[out.length - 1][1] = Buffer.concat([out[out.length - 1][1], slice]);
            out[out.length - 1][2] = len;
        } else {
            out.push([type, slice, len]);
        }
        i += len;
    }
    return out.map(([t, v]) => [t, v]);
}

function tlvMap(buf) {
    const m = new Map();
    for (const [t, v] of tlvDecode(buf)) {
        if (!m.has(t)) m.set(t, v);
    }
    return m;
}

const u8 = (n) => Buffer.from([n]);
const u16le = (n) => { const b = Buffer.alloc(2); b.writeUInt16LE(n, 0); return b; };
const u32le = (n) => { const b = Buffer.alloc(4); b.writeUInt32LE(n >>> 0, 0); return b; };
const f32le = (n) => { const b = Buffer.alloc(4); b.writeFloatLE(n, 0); return b; };

// ---- Independent RFC 3711 SRTP / SRTCP Crypto Verification (Node crypto) ----

function deriveKey(masterKey, masterSalt, label, outLen) {
    const x = Buffer.alloc(14, 0);
    masterSalt.copy(x, 0, 0, 14);
    x[7] ^= label;
    const iv = Buffer.concat([x, Buffer.alloc(2, 0)]);
    const alg = masterKey.length === 32 ? 'aes-256-ctr' : 'aes-128-ctr';
    const cipher = crypto.createCipheriv(alg, masterKey, iv);
    return Buffer.concat([cipher.update(Buffer.alloc(outLen, 0)), cipher.final()]);
}

function makeSrtpKeys(masterKey, masterSalt) {
    const keyLen = masterKey.length;
    return {
        rtpEnc: deriveKey(masterKey, masterSalt, 0x00, keyLen),
        rtpAuth: deriveKey(masterKey, masterSalt, 0x01, 20),
        rtpSalt: deriveKey(masterKey, masterSalt, 0x02, 14),
        rtcpEnc: deriveKey(masterKey, masterSalt, 0x03, keyLen),
        rtcpAuth: deriveKey(masterKey, masterSalt, 0x04, 20),
        rtcpSalt: deriveKey(masterKey, masterSalt, 0x05, 14),
    };
}

function srtpUnprotect(keys, pkt, roc = 0) {
    assert(pkt.length >= 12 + 10, 'SRTP packet too short');
    const authPart = pkt.subarray(0, pkt.length - 10);
    const tag = pkt.subarray(pkt.length - 10);
    const rocBuf = Buffer.alloc(4);
    rocBuf.writeUInt32BE(roc >>> 0, 0);
    const expected = crypto.createHmac('sha1', keys.rtpAuth).update(authPart).update(rocBuf).digest().subarray(0, 10);
    assert(crypto.timingSafeEqual(tag, expected), 'SRTP HMAC-SHA1-80 authentication failed');

    const seq = pkt.readUInt16BE(2);
    const ssrc = pkt.readUInt32BE(8);
    const idx = (BigInt(roc) << 16n) | BigInt(seq);

    const iv = Buffer.alloc(16, 0);
    keys.rtpSalt.copy(iv, 0, 0, 14);
    const ssrcXor = Buffer.alloc(4);
    ssrcXor.writeUInt32BE(ssrc >>> 0, 0);
    for (let i = 0; i < 4; i++) iv[4 + i] ^= ssrcXor[i];
    for (let i = 0; i < 6; i++) iv[8 + i] ^= Number((idx >> BigInt((5 - i) * 8)) & 0xffn);

    const csrcCount = pkt[0] & 0x0f;
    const hdrLen = 12 + csrcCount * 4;
    const alg = keys.rtpEnc.length === 32 ? 'aes-256-ctr' : 'aes-128-ctr';
    const decipher = crypto.createDecipheriv(alg, keys.rtpEnc, iv);
    const payload = Buffer.concat([decipher.update(authPart.subarray(hdrLen)), decipher.final()]);
    return {
        pt: pkt[1] & 0x7f,
        marker: (pkt[1] & 0x80) !== 0,
        seq,
        ts: pkt.readUInt32BE(4),
        ssrc,
        payload,
    };
}

function srtcpUnprotect(keys, pkt) {
    assert(pkt.length >= 8 + 4 + 10, 'SRTCP packet too short');
    const authPart = pkt.subarray(0, pkt.length - 10);
    const tag = pkt.subarray(pkt.length - 10);
    const expected = crypto.createHmac('sha1', keys.rtcpAuth).update(authPart).digest().subarray(0, 10);
    assert(crypto.timingSafeEqual(tag, expected), 'SRTCP HMAC-SHA1-80 authentication failed');

    const srtcpIndexWord = authPart.readUInt32BE(authPart.length - 4);
    const encrypted = (srtcpIndexWord & 0x80000000) !== 0;
    const srtcpIndex = srtcpIndexWord & 0x7fffffff;
    const ssrc = pkt.readUInt32BE(4);
    let body = authPart.subarray(8, authPart.length - 4);
    if (encrypted) {
        const iv = Buffer.alloc(16, 0);
        keys.rtcpSalt.copy(iv, 0, 0, 14);
        const ssrcXor = Buffer.alloc(4);
        ssrcXor.writeUInt32BE(ssrc >>> 0, 0);
        for (let i = 0; i < 4; i++) iv[4 + i] ^= ssrcXor[i];
        const idxBuf = Buffer.alloc(4);
        idxBuf.writeUInt32BE(srtcpIndex >>> 0, 0);
        for (let i = 0; i < 4; i++) iv[10 + i] ^= idxBuf[i];
        const alg = keys.rtcpEnc.length === 32 ? 'aes-256-ctr' : 'aes-128-ctr';
        const decipher = crypto.createDecipheriv(alg, keys.rtcpEnc, iv);
        body = Buffer.concat([decipher.update(body), decipher.final()]);
    }
    return { pt: pkt[1], ssrc, srtcpIndex, body };
}

function srtcpProtectRR(keys, ssrc, index) {
    // Minimal 8-byte RTCP Receiver Report (V=2, RC=0, PT=201, length=1)
    const hdr = Buffer.alloc(8);
    hdr[0] = 0x80;
    hdr[1] = 201;
    hdr.writeUInt16BE(1, 2);
    hdr.writeUInt32BE(ssrc >>> 0, 4);
    const idxBuf = Buffer.alloc(4);
    idxBuf.writeUInt32BE((0x80000000 | (index & 0x7fffffff)) >>> 0, 0);
    const authPart = Buffer.concat([hdr, idxBuf]);
    const tag = crypto.createHmac('sha1', keys.rtcpAuth).update(authPart).digest().subarray(0, 10);
    return Buffer.concat([authPart, tag]);
}

// ---- Process & Discovery Helpers ----

async function start(...args) {
    proc = spawn(runCmd, runArgs([home, ip, ...args]), { stdio: ['ignore', 'ignore', 'pipe'] });
    exited = once(proc, 'exit');
    const line = await Promise.race([once(proc.stderr, 'data'), exited]);
    assert.match(String(line[0]), /Native HAP TCP 51930/);
    if (process.env.NEST_MEASURE)
        proc.stderr.pipe(process.stderr, { end: false });
}

async function stop() {
    if (proc && proc.exitCode === null) proc.kill('SIGTERM');
    assert.deepEqual(await exited, [0, null]);
}

async function discover(sf) {
    const sock = dgram.createSocket('udp4');
    try {
        const reply = once(sock, 'message');
        sock.send(dns.encode({ questions: [{ name: '_hap._tcp.local', type: 'PTR' }] }), dnsPort, ip);
        const { answers } = dns.decode((await reply)[0]);
        const value = (type) => answers.find((a) => a.type === type).data;
        assert.match(value('PTR'), /^Nest Native Cam /);
        assert.equal(value('SRV').port, port);
        assert.equal(value('A'), ip);
        const txt = value('TXT').map((b) => b.toString());
        assert(txt.includes('sf=' + sf), `Expected sf=${sf}, got ${txt}`);
        assert(txt.includes('ci=17'), `Expected ci=17 (IP Camera), got ${txt}`);
        return txt.find((s) => s.startsWith('id=')).slice(3);
    } finally {
        sock.close();
    }
}

function buildSetupEndpointsReq(sessionId, videoPort, audioPort, suite, vKey, vSalt, aKey, aSalt) {
    const addr = tlvEncode([
        [0x01, u8(0)], // IPv4
        [0x02, Buffer.from(ip, 'utf8')],
        [0x03, u16le(videoPort)],
        [0x04, u16le(audioPort)],
    ]);
    const vSrtp = tlvEncode([[0x01, u8(suite)], [0x02, vKey], [0x03, vSalt]]);
    const aSrtp = tlvEncode([[0x01, u8(suite)], [0x02, aKey], [0x03, aSalt]]);
    return tlvEncode([
        [0x01, sessionId],
        [0x03, addr],
        [0x04, vSrtp],
        [0x05, aSrtp],
    ]).toString('base64');
}

function buildSelectedRtpReq(sessionId, cmd, opts = {}) {
    const ctrl = tlvEncode([[0x01, sessionId], [0x02, u8(cmd)]]);
    const entries = [[0x01, ctrl]];
    if (cmd === 1 || cmd === 4) {
        const rtpParams = tlvEncode([
            [0x01, u8(opts.pt ?? 99)],
            [0x02, u32le(opts.ssrc ?? 0x11223344)],
            [0x03, u16le(opts.bitrate ?? 299)],
            [0x04, f32le(opts.rtcpInterval ?? 0.5)],
            [0x05, u16le(opts.mtu ?? 1378)],
        ]);
        const video = tlvEncode([[0x04, rtpParams]]);
        entries.push([0x02, video]);
        const audioCodecParams = tlvEncode([
            [0x01, u8(1)],
            [0x02, u8(0)],
            [0x03, u8(1)],
            [0x04, u8(opts.audioPtime ?? 20)],
        ]);
        const audioRtpParams = tlvEncode([
            [0x01, u8(opts.audioPt ?? 110)],
            [0x02, u32le(opts.audioSsrc ?? 0x55667788)],
            [0x03, u16le(24)],
            [0x04, f32le(opts.audioRtcpInterval ?? 0.5)],
        ]);
        const audio = tlvEncode([
            [0x01, u16le(3)],
            [0x02, audioCodecParams],
            [0x03, audioRtpParams],
        ]);
        entries.push([0x03, audio]);
    }
    return tlvEncode(entries).toString('base64');
}

function parseSetupEndpointsResp(b64) {
    const top = tlvMap(Buffer.from(b64, 'base64'));
    const status = top.get(0x02)[0];
    if (status !== 0) return { status, sessionId: top.get(0x01) };
    const addr = tlvMap(top.get(0x03));
    const vSrtp = tlvMap(top.get(0x04));
    const aSrtp = tlvMap(top.get(0x05));
    return {
        status,
        sessionId: top.get(0x01),
        ip: addr.get(0x02).toString('utf8'),
        videoPort: addr.get(0x03).readUInt16LE(0),
        audioPort: addr.get(0x04).readUInt16LE(0),
        videoSuite: vSrtp.get(0x01)[0],
        videoKey: vSrtp.get(0x02),
        videoSalt: vSrtp.get(0x03),
        audioKey: aSrtp.get(0x02),
        audioSalt: aSrtp.get(0x03),
        videoSSRC: top.get(0x06).readUInt32LE(0),
        audioSSRC: top.get(0x07).readUInt32LE(0),
    };
}

async function runStreamSession(client, iids, suite, testSuspendResume, audioPtime = 20, micMuteIid = null) {
    const keyLen = suite === 1 ? 32 : 16;
    const sid = crypto.randomBytes(16);
    const ctrlVKey = crypto.randomBytes(keyLen);
    const ctrlVSalt = crypto.randomBytes(14);
    const ctrlAKey = crypto.randomBytes(keyLen);
    const ctrlASalt = crypto.randomBytes(14);

    const vSock = dgram.createSocket('udp4');
    const aSock = dgram.createSocket('udp4');
    await new Promise((res) => vSock.bind(0, ip, res));
    await new Promise((res) => aSock.bind(0, ip, res));
    const vPort = vSock.address().port;
    const aPort = aSock.address().port;

    try {
        // 1. SetupEndpoints write-response ("r": true) AND readback
        const reqB64 = buildSetupEndpointsReq(sid, vPort, aPort, suite, ctrlVKey, ctrlVSalt, ctrlAKey, ctrlASalt);
        const wr = await client.setCharacteristics({ [`1.${iids.setup}`]: { value: reqB64, r: true } });
        const wrVal = wr && wr.characteristics && wr.characteristics[0] && wr.characteristics[0].value;
        const setupGet = await client.getCharacteristics([`1.${iids.setup}`]);
        const readVal = setupGet.characteristics[0].value;
        assert.equal(wrVal, readVal, 'Write-response ("r": true) must match SetupEndpoints readback');
        const resp = parseSetupEndpointsResp(readVal);
        assert.equal(resp.status, 0, 'SetupEndpoints must succeed');
        assert(resp.sessionId.equals(sid));
        assert.equal(resp.ip, ip);
        assert(resp.videoPort > 0 && resp.audioPort > 0);
        assert.equal(resp.videoSuite, suite);
        assert.equal(resp.videoKey.length, keyLen);
        assert.equal(resp.videoSalt.length, 14);
        assert(resp.videoSSRC !== 0 && resp.audioSSRC !== 0);

        const accKeys = makeSrtpKeys(resp.videoKey, resp.videoSalt);
        const ctrlKeys = makeSrtpKeys(ctrlVKey, ctrlVSalt);
        const accAudioKeys = makeSrtpKeys(resp.audioKey, resp.audioSalt);
        const ctrlAudioKeys = makeSrtpKeys(ctrlAKey, ctrlASalt);

        let rtpCount = 0;
        let rtcpCount = 0;
        let lastSeq = null;
        const nalTypes = new Set();
        let sawFuA = false;
        let fuBuf = null;
        let fuType = 0;

        let audioRtpCount = 0;
        let audioRtcpCount = 0;
        let lastAudioSeq = null;
        let lastAudioTs = null;
        const expectedAudioStep = audioPtime === 60 ? 960 : 320;

        vSock.on('message', (msg) => {
            const ptByte = msg[1];
            if (ptByte >= 192 && ptByte <= 223) {
                const sr = srtcpUnprotect(accKeys, msg);
                assert.equal(sr.pt, 200); // RTCP Sender Report
                assert.equal(sr.ssrc, resp.videoSSRC);
                rtcpCount++;
                return;
            }
            const rtp = srtpUnprotect(accKeys, msg, 0);
            assert.equal(rtp.pt, 99);
            assert.equal(rtp.ssrc, resp.videoSSRC);
            if (lastSeq !== null) {
                assert.equal(rtp.seq, (lastSeq + 1) & 0xffff, 'RTP sequence gap');
            }
            lastSeq = rtp.seq;
            rtpCount++;

            const nalHdr = rtp.payload[0];
            const nalType = nalHdr & 0x1f;
            if (nalType === 28) {
                sawFuA = true;
                const fuHdr = rtp.payload[1];
                const start = (fuHdr & 0x80) !== 0;
                const end = (fuHdr & 0x40) !== 0;
                if (start) {
                    fuType = fuHdr & 0x1f;
                    fuBuf = rtp.payload.subarray(2);
                } else if (fuBuf) {
                    fuBuf = Buffer.concat([fuBuf, rtp.payload.subarray(2)]);
                }
                if (end && fuBuf) {
                    nalTypes.add(fuType);
                    fuBuf = null;
                }
            } else {
                nalTypes.add(nalType);
            }
        });

        aSock.on('message', (msg) => {
            const ptByte = msg[1];
            if (ptByte >= 192 && ptByte <= 223) {
                const sr = srtcpUnprotect(accAudioKeys, msg);
                assert.equal(sr.pt, 200);
                assert.equal(sr.ssrc, resp.audioSSRC);
                audioRtcpCount++;
                return;
            }
            const rtp = srtpUnprotect(accAudioKeys, msg, 0);
            assert.equal(rtp.pt, 110);
            assert.equal(rtp.ssrc, resp.audioSSRC);
            if (lastAudioSeq !== null) {
                assert.equal(rtp.seq, (lastAudioSeq + 1) & 0xffff, 'Audio RTP sequence gap');
                assert.equal((rtp.ts - lastAudioTs) >>> 0, expectedAudioStep, 'Audio RTP timestamp step mismatch');
            }
            lastAudioSeq = rtp.seq;
            lastAudioTs = rtp.ts;
            if (audioPtime === 60) {
                assert.equal(rtp.payload[0] & 0x03, 3, 'Expected Opus code-3 multi-frame packet for 60ms');
                assert.equal(rtp.payload[1], 0x83, 'Expected VBR 3-frame count byte for 60ms');
            } else {
                assert.equal(rtp.payload[0] & 0x03, 0, 'Expected single-frame Opus packet for 20ms');
            }
            audioRtpCount++;
        });

        // 2. START_SESSION
        await client.setCharacteristics({
            [`1.${iids.selected}`]: buildSelectedRtpReq(sid, 1, {
                pt: 99, mtu: 1378, rtcpInterval: 0.5, audioPt: 110, audioPtime, audioRtcpInterval: 0.5,
            }),
        });
        const stActive = await client.getCharacteristics([`1.${iids.status}`]);
        assert.equal(tlvMap(Buffer.from(stActive.characteristics[0].value, 'base64')).get(0x01)[0], 1, 'StreamingStatus must be In Use');

        // Wait ~1.15s for >30 video frames + Opus audio frames + >=1 video & audio SRTCP SR
        await delay(1150);
        // Send authenticated Video & Audio SRTCP Receiver Reports to exercise feedback()
        vSock.send(srtcpProtectRR(ctrlKeys, 0x11223344, 1), resp.videoPort, ip);
        aSock.send(srtcpProtectRR(ctrlAudioKeys, 0x55667788, 1), resp.audioPort, ip);
        await delay(150);

        assert(rtpCount >= 25, `Expected >=25 SRTP video packets, got ${rtpCount}`);
        assert(rtcpCount >= 1, `Expected >=1 video SRTCP SR, got ${rtcpCount}`);
        assert(audioRtpCount >= (audioPtime === 60 ? 12 : 35), `Expected Opus SRTP packets, got ${audioRtpCount}`);
        assert(audioRtcpCount >= 1, `Expected >=1 audio SRTCP SR, got ${audioRtcpCount}`);
        assert(nalTypes.has(7) && nalTypes.has(8) && nalTypes.has(5) && nalTypes.has(1),
            `Missing expected H.264 NAL types (need 7,8,5,1), got ${[...nalTypes]}`);
        assert(sawFuA, 'Expected FU-A fragmentation for IDR frame');

        if (micMuteIid !== null) {
            await client.setCharacteristics({ [`1.${micMuteIid}`]: true });
            await delay(120);
            const mutedAudio = audioRtpCount;
            const mutedVideo = rtpCount;
            await delay(250);
            assert.equal(audioRtpCount, mutedAudio, 'Audio SRTP continued while Microphone.Mute=true');
            assert(rtpCount > mutedVideo, 'Video SRTP stopped when only Microphone was muted');
            await client.setCharacteristics({ [`1.${micMuteIid}`]: false });
            await delay(250);
            assert(audioRtpCount > mutedAudio + 3, 'Audio SRTP did not resume after unmuting');
        }

        if (testSuspendResume) {
            // 3. SUSPEND -> verify stream pauses -> RESUME -> verify fresh packets
            await client.setCharacteristics({ [`1.${iids.selected}`]: buildSelectedRtpReq(sid, 2) });
            await delay(150);
            const pausedCount = rtpCount;
            const pausedAudio = audioRtpCount;
            await delay(250);
            assert.equal(rtpCount, pausedCount, 'Video SRTP continued while suspended');
            assert.equal(audioRtpCount, pausedAudio, 'Audio SRTP continued while suspended');

            await client.setCharacteristics({ [`1.${iids.selected}`]: buildSelectedRtpReq(sid, 3) });
            await delay(1100);
            assert(rtpCount > pausedCount + 5, 'Video did not resume after RESUME_SESSION');
            assert(audioRtpCount > pausedAudio + 5, 'Audio did not resume after RESUME_SESSION');
        }

        // 4. END_SESSION -> verify Available and silence
        await client.setCharacteristics({ [`1.${iids.selected}`]: buildSelectedRtpReq(sid, 0) });
        const stAfter = await client.getCharacteristics([`1.${iids.status}`]);
        assert.equal(tlvMap(Buffer.from(stAfter.characteristics[0].value, 'base64')).get(0x01)[0], 0, 'StreamingStatus must return to Available');
        await delay(150);
        const stoppedCount = rtpCount;
        const stoppedAudio = audioRtpCount;
        await delay(250);
        assert.equal(rtpCount, stoppedCount, 'Video SRTP continued after END_SESSION');
        assert.equal(audioRtpCount, stoppedAudio, 'Audio SRTP continued after END_SESSION');

        return { rtpCount, rtcpCount, audioRtpCount, audioRtcpCount, nalTypes: [...nalTypes].sort((a, b) => a - b) };
    } finally {
        vSock.close();
        aSock.close();
    }
}

async function test() {
    const pin = execFileSync(runCmd, runArgs([home, '--init']), { encoding: 'utf8' }).trim();
    assert.match(pin, /^\d{3}-\d{2}-\d{3}$/);

    await start('--enroll');
    const id = await discover(1);

    // Plaintext denial on both /accessories and /resource
    const accPlain = await fetch(`http://${ip}:${port}/accessories`);
    assert.equal(accPlain.status, 470);
    const resPlain = await fetch(`http://${ip}:${port}/resource`, {
        method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({ 'resource-type': 'image', 'image-width': 640, 'image-height': 360 }),
    });
    assert.equal(resPlain.status, 470);

    // Pair Setup
    const pairClient = new HttpClient(id, ip, port);
    await pairClient.pairSetup(pin, 0);
    const keys = pairClient.getLongTermData();
    assert.equal(await discover(0), id);

    // Persistent verified HAP session
    const client = new HttpClient(id, ip, port, keys, { usePersistentConnections: true });
    const db = (await client.getAccessories()).accessories[0];
    const camSvcs = db.services.filter((s) => s.type.startsWith('00000110') || s.type === '110');
    const micSvcs = db.services.filter((s) => s.type.startsWith('00000112') || s.type === '112');
    assert.equal(camSvcs.length, 2, 'Expected 2 CameraRTPStreamManagement services');
    assert.equal(micSvcs.length, 1, 'Expected 1 Microphone service');

    const findIid = (svc, shortHex) => {
        const padded = shortHex.padStart(8, '0');
        const c = svc.characteristics.find((ch) => ch.type.toUpperCase() === shortHex.toUpperCase() || ch.type.toUpperCase().startsWith(padded.toUpperCase()));
        assert(c, `Missing characteristic ${shortHex}`);
        return c.iid;
    };
    const slot0 = {
        supportedVideo: findIid(camSvcs[0], '114'),
        supportedAudio: findIid(camSvcs[0], '115'),
        supportedRtp: findIid(camSvcs[0], '116'),
        selected: findIid(camSvcs[0], '117'),
        setup: findIid(camSvcs[0], '118'),
        status: findIid(camSvcs[0], '120'),
    };
    const slot1 = {
        selected: findIid(camSvcs[1], '117'),
        setup: findIid(camSvcs[1], '118'),
        status: findIid(camSvcs[1], '120'),
    };

    // Verify Supported configs are non-empty valid TLV8
    const caps = await client.getCharacteristics([
        `1.${slot0.supportedVideo}`, `1.${slot0.supportedAudio}`, `1.${slot0.supportedRtp}`, `1.${slot0.status}`,
    ]);
    for (const c of caps.characteristics) {
        const raw = Buffer.from(c.value, 'base64');
        assert(raw.length > 0 && tlvDecode(raw).length > 0);
    }

    // Encrypted POST /resource JPEG snapshot
    const jpeg = await client.getImage(640, 360, 1);
    assert(jpeg.length > 1000, `Snapshot too small: ${jpeg.length}`);
    assert.equal(jpeg[0], 0xff);
    assert.equal(jpeg[1], 0xd8);
    assert.equal(jpeg[jpeg.length - 2], 0xff);
    assert.equal(jpeg[jpeg.length - 1], 0xd9);
    console.log(`Camera discovery (ci=17), pairing, /accessories and /resource JPEG (${jpeg.length} B) passed`);

    // Reject disabled SRTP (suite = 2)
    const badReq = buildSetupEndpointsReq(crypto.randomBytes(16), 40000, 40002, 2, Buffer.alloc(0), Buffer.alloc(0), Buffer.alloc(0), Buffer.alloc(0));
    await client.setCharacteristics({ [`1.${slot0.setup}`]: badReq });
    const badResp = parseSetupEndpointsResp((await client.getCharacteristics([`1.${slot0.setup}`])).characteristics[0].value);
    assert.equal(badResp.status, 2, 'Disabled SRTP suite must return Error');

    // Session 1: AES_CM_128_HMAC_SHA1_80 (20ms Opus) + Microphone.Mute + suspend/resume + SRTCP RR + clean END
    const micMuteIid = findIid(micSvcs[0], '11A');
    const countSockets = () => {
        if (process.platform === 'linux') {
            const udpInodes = new Set(
                fs.readFileSync(`/proc/${proc.pid}/net/udp`, 'utf8')
                    .trim().split('\n').slice(1)
                    .map((line) => line.trim().split(/\s+/)[9])
            );
            let n = 0;
            for (const f of fs.readdirSync(`/proc/${proc.pid}/fd`)) {
                try {
                    const m = fs.readlinkSync(`/proc/${proc.pid}/fd/${f}`).match(/^socket:\[(\d+)\]$/);
                    if (m && udpInodes.has(m[1])) n++;
                } catch {}
            }
            return n;
        }
        return execFileSync('lsof', ['-nP', '-a', '-p', String(proc.pid), '-iUDP'], { encoding: 'utf8' })
            .trim().split('\n').length - 1;
    };
    const udpBefore = countSockets();
    const s1 = await runStreamSession(client, slot0, 0, true, 20, micMuteIid);
    console.log(`SRTP AES-128 video+audio(20ms) + Mute passed (V:${s1.rtpCount}/${s1.rtcpCount}, A:${s1.audioRtpCount}/${s1.audioRtcpCount}, NALs [${s1.nalTypes}])`);

    // Session 2: repeated session on slot 1 with AES_CM_256_HMAC_SHA1_80 + 60ms packed Opus
    const s2 = await runStreamSession(client, slot1, 1, false, 60, null);
    console.log(`Repeated SRTP AES-256 video+audio(60ms) passed (V:${s2.rtpCount}/${s2.rtcpCount}, A:${s2.audioRtpCount}/${s2.audioRtcpCount})`);
    assert.equal(countSockets(), udpBefore, 'UDP socket leak detected after repeated stream sessions');

    // Disconnect cleanup test: start a stream, close HAP TCP abruptly without END_SESSION
    const sidDrop = crypto.randomBytes(16);
    const vSock = dgram.createSocket('udp4');
    await new Promise((res) => vSock.bind(0, ip, res));
    const dropReq = buildSetupEndpointsReq(sidDrop, vSock.address().port, vSock.address().port + 2, 0,
        crypto.randomBytes(16), crypto.randomBytes(14), crypto.randomBytes(16), crypto.randomBytes(14));
    await client.setCharacteristics({ [`1.${slot0.setup}`]: dropReq });
    await client.setCharacteristics({ [`1.${slot0.selected}`]: buildSelectedRtpReq(sidDrop, 1) });
    await delay(200);
    await client.close(); // abrupt HAP TCP close without END_SESSION
    await delay(300);
    vSock.close();

    // Reconnect and verify StreamingStatus returned to Available (0) and UDP sockets released
    const client2 = new HttpClient(id, ip, port, keys, { usePersistentConnections: true });
    const stDrop = await client2.getCharacteristics([`1.${slot0.status}`]);
    assert.equal(tlvMap(Buffer.from(stDrop.characteristics[0].value, 'base64')).get(0x01)[0], 0,
        'Stream must clean up automatically on HAP session disconnect');
    assert.equal(countSockets(), udpBefore, 'UDP socket leak detected after abrupt HAP disconnect');
    await client2.close();
    console.log(`Abrupt HAP disconnect and UDP socket cleanup passed (UDP sockets steady at ${udpBefore})`);

    // Restart persistence + snapshot + pairing removal
    await stop();
    await start();
    assert.equal(await discover(0), id);
    const client3 = new HttpClient(id, ip, port, keys, { usePersistentConnections: true });
    const jpeg2 = await client3.getImage(640, 360, 1);
    assert(jpeg2.equals(jpeg), 'Snapshot must match after paired restart');
    await client3.removePairing(keys.iOSDevicePairingID);
    await client3.close();
    await delay(700);
    assert.equal(proc.exitCode, 0, 'Camera server must exit cleanly after final admin removal');
    console.log('Restart persistence, post-restart snapshot and pairing removal passed');
}

const timeout = setTimeout(() => { console.error('Camera test timeout'); process.exit(1); }, runner.length ? 180000 : 35000);
process.on('exit', () => {
    if (proc && proc.exitCode === null) proc.kill('SIGTERM');
    fs.rmSync(dir, { recursive: true, force: true });
});
test().catch((err) => {
    console.error(err.stack || err.message);
    process.exitCode = 1;
    if (proc && proc.exitCode === null) proc.kill('SIGTERM');
}).finally(() => clearTimeout(timeout));
