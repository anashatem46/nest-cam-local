// End-to-end offline verification for Native HomeKit Two-Way Audio (Speaker / Talkback):
// - Speaker service (0x113) with Mute (0x11A, default false) and Volume (0x119, default 100)
// - Authenticated ONVIF backchannel RTSP negotiation (Require: www.onvif.org/ver20/backchannel)
// - Exact per-track RFC 2617 Digest URI verification on SETUP .../track3 (interleaved=4-5)
// - Inbound RFC 3711 SRTP (AES-128 20ms & AES-256 60ms multi-frame) Opus -> 8 kHz PCM16 -> PCMU
// - Real 440 Hz tone energy & spectral verification on decoded track3 PCMU frames
// - Forged/tampered SRTP packet rejection (0 frames emitted)
// - Speaker.Mute suppression & clean burst restart (RTP marker bit = 1)
// - Speaker.Volume attenuation (25% vs 100%, and 0% silence)
// - Single-talker speaker exclusivity across concurrent HAP slots (session.c talk())
// - Simultaneous video + mic + speaker + TEARDOWN cleanup with 0 leaked sockets
const assert = require('node:assert/strict');
const { spawn, execFileSync } = require('node:child_process');
const crypto = require('node:crypto');
const dgram = require('node:dgram');
const { once } = require('node:events');
const fs = require('node:fs');
const net = require('node:net');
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

const h264Fixture = fs.readFileSync(path.join(root, 'fixture_640x360.h264'));
const opusOggFixture = fs.readFileSync(path.join(root, 'fixture_16k_440hz.opus'));

const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'nest-talkback-test-'));
const home = path.join(dir, 'state');
const rtspConf = path.join(dir, 'rtsp.conf');
const ip = '127.0.0.1';
const port = 51930;
const dnsPort = 51931;
let proc, exited, rtspServer;

// ---- Extract real 20 ms 440 Hz Opus frames from fixture_16k_440hz.opus ----
function extractOggOpusFrames(ogg) {
    const pkts = [];
    let cur = [];
    let pos = 0;
    while (pos + 27 <= ogg.length) {
        assert.equal(ogg.subarray(pos, pos + 4).toString('ascii'), 'OggS');
        const nseg = ogg[pos + 26];
        let p = pos + 27 + nseg;
        for (let i = 0; i < nseg; i++) {
            const s = ogg[pos + 27 + i];
            cur.push(ogg.subarray(p, p + s));
            p += s;
            if (s < 255) {
                pkts.push(Buffer.concat(cur));
                cur = [];
            }
        }
        pos = p;
    }
    return pkts.filter((b) => !b.subarray(0, 8).equals(Buffer.from('OpusHead')) &&
                              !b.subarray(0, 8).equals(Buffer.from('OpusTags'))).slice(1);
}
const opusFrames = extractOggOpusFrames(opusOggFixture);
assert(opusFrames.length >= 45, `Expected >=45 Opus frames, got ${opusFrames.length}`);

// Pack 3 x 20ms Opus frames into one RFC 6716 code-3 VBR 60ms packet
function packOpus60ms(f0, f1, f2) {
    const b0 = f0.subarray(1), b1 = f1.subarray(1), b2 = f2.subarray(1);
    return Buffer.concat([
        Buffer.from([(f0[0] & 0xfc) | 0x03, 0x83, b0.length, b1.length]),
        b0, b1, b2,
    ]);
}

function parseAnnexB(buf) {
    const nals = [];
    let i = 0;
    while (i < buf.length) {
        let sc = 0;
        if (i + 4 <= buf.length && buf[i] === 0 && buf[i + 1] === 0 && buf[i + 2] === 0 && buf[i + 3] === 1) sc = 4;
        else if (i + 3 <= buf.length && buf[i] === 0 && buf[i + 1] === 0 && buf[i + 2] === 1) sc = 3;
        else { i++; continue; }
        const start = i + sc;
        let j = start;
        while (j < buf.length) {
            if (j + 4 <= buf.length && buf[j] === 0 && buf[j + 1] === 0 && buf[j + 2] === 0 && buf[j + 3] === 1) break;
            if (j + 3 <= buf.length && buf[j] === 0 && buf[j + 1] === 0 && buf[j + 2] === 1) break;
            j++;
        }
        const nal = buf.subarray(start, j);
        const kind = nal[0] & 31;
        nals.push({ data: nal, isLast: kind === 1 || kind === 5 });
        i = j;
    }
    return nals;
}
const fixtureNals = parseAnnexB(h264Fixture);

function ulawToPcm16(u) {
    u = (~u) & 0xff;
    let t = ((u & 0x0f) << 3) + 0x84;
    t <<= (u & 0x70) >> 4;
    return (u & 0x80) ? (0x84 - t) : (t - 0x84);
}

function pcm16ToUlaw(sample) {
    const BIAS = 0x84, CLIP = 32635;
    let sign = (sample < 0) ? 0x80 : 0;
    let mag = Math.min(Math.abs(sample), CLIP) + BIAS;
    let exp = 7;
    for (let mask = 0x4000; (mag & mask) === 0 && exp > 0; exp--, mask >>= 1) {}
    const mant = (mag >> (exp + 3)) & 0x0f;
    return (~(sign | (exp << 4) | mant)) & 0xff;
}

function makePcmuFrame(sampleOffset) {
    const out = Buffer.alloc(160);
    for (let i = 0; i < 160; i++) {
        const s = Math.round(12000 * Math.sin(2 * Math.PI * 660 * (sampleOffset + i) / 8000));
        out[i] = pcm16ToUlaw(s);
    }
    return out;
}

function goertzelMag(samples, sampleRate, freq) {
    const w = (2 * Math.PI * freq) / sampleRate;
    const coeff = 2 * Math.cos(w);
    let s0 = 0, s1 = 0, s2 = 0;
    for (let i = 0; i < samples.length; i++) {
        s0 = samples[i] + coeff * s1 - s2;
        s2 = s1;
        s1 = s0;
    }
    return Math.sqrt(s1 * s1 + s2 * s2 - coeff * s1 * s2) / samples.length;
}

function rms(samples) {
    let sum = 0;
    for (let i = 0; i < samples.length; i++) sum += samples[i] * samples[i];
    return Math.sqrt(sum / Math.max(1, samples.length));
}

// ---- Mock Authenticated nest_rtsp Server with ONVIF Backchannel track3 ----
function md5(s) {
    return crypto.createHash('md5').update(s).digest('hex');
}

function createBackchannelRtspServer(user, pass) {
    const realm = 'NestCamOutdoor';
    const nonce = crypto.randomBytes(16).toString('hex');
    const stats = {
        connections: 0,
        activeSockets: 0,
        describeWithBackchannel: 0,
        setupTracks: [],
        track3ExactUriVerified: 0,
        plays: 0,
        teardowns: 0,
        speakerFrames: [],
        invalidSpeakerFrames: 0,
    };

    function verifyDigest(method, reqUrl, authLine, requireExactUri) {
        if (!authLine || !authLine.startsWith('Digest ')) return false;
        const get = (k) => {
            const m = authLine.match(new RegExp(`${k}="([^"]*)"|${k}=([^,\\s]+)`));
            return m ? (m[1] ?? m[2]) : '';
        };
        const u = get('username'), r = get('realm'), n = get('nonce'), uri = get('uri'), resp = get('response');
        if (u !== user || r !== realm || n !== nonce || !uri || !resp) return false;
        if (requireExactUri && uri !== reqUrl) return false;
        const ha1 = md5(`${user}:${realm}:${pass}`);
        const ha2 = md5(`${method}:${uri}`);
        const qop = get('qop');
        const expected = qop
            ? md5(`${ha1}:${nonce}:${get('nc')}:${get('cnonce')}:${qop}:${ha2}`)
            : md5(`${ha1}:${nonce}:${ha2}`);
        return resp.toLowerCase() === expected.toLowerCase();
    }

    const server = net.createServer((sock) => {
        stats.connections++;
        stats.activeSockets++;
        let rxBuf = Buffer.alloc(0);
        let session = '';
        let backchannel = false;
        let playing = false;
        let setupAudio = false;
        let setupSpeaker = false;
        let speakerChan = 4;
        let vTimer = null, aTimer = null;
        let nalIdx = 0, vSeq = 1, vTs = 90000;
        let aSeq = 1, aTs = 0, aOff = 0;

        function sendInterleaved(ch, rtp) {
            if (sock.destroyed) return;
            const hdr = Buffer.alloc(4);
            hdr[0] = 0x24;
            hdr[1] = ch;
            hdr.writeUInt16BE(rtp.length, 2);
            sock.write(Buffer.concat([hdr, rtp]));
        }

        function sendVideoNal(nal, ts, lastInAu) {
            const maxPay = 1200;
            if (nal.length <= maxPay) {
                const pkt = Buffer.alloc(12 + nal.length);
                pkt[0] = 0x80;
                pkt[1] = 96 | (lastInAu ? 0x80 : 0);
                pkt.writeUInt16BE(vSeq++ & 0xffff, 2);
                pkt.writeUInt32BE(ts >>> 0, 4);
                pkt.writeUInt32BE(0x13572468, 8);
                nal.copy(pkt, 12);
                sendInterleaved(0, pkt);
                return;
            }
            const hdrByte = nal[0];
            let off = 1, first = true;
            while (off < nal.length) {
                const chunk = Math.min(maxPay - 2, nal.length - off);
                const last = off + chunk >= nal.length;
                const pkt = Buffer.alloc(14 + chunk);
                pkt[0] = 0x80;
                pkt[1] = 96 | (last && lastInAu ? 0x80 : 0);
                pkt.writeUInt16BE(vSeq++ & 0xffff, 2);
                pkt.writeUInt32BE(ts >>> 0, 4);
                pkt.writeUInt32BE(0x13572468, 8);
                pkt[12] = (hdrByte & 0xe0) | 28;
                pkt[13] = (hdrByte & 0x1f) | (first ? 0x80 : 0) | (last ? 0x40 : 0);
                nal.copy(pkt, 14, off, off + chunk);
                sendInterleaved(0, pkt);
                off += chunk;
                first = false;
            }
        }

        function stopTimers() {
            if (vTimer) { clearInterval(vTimer); vTimer = null; }
            if (aTimer) { clearInterval(aTimer); aTimer = null; }
        }

        sock.on('close', () => { stopTimers(); stats.activeSockets--; });
        sock.on('error', () => { stopTimers(); });

        sock.on('data', (chunk) => {
            rxBuf = Buffer.concat([rxBuf, chunk]);
            while (rxBuf.length > 0) {
                if (rxBuf[0] === 0x24) {
                    // RFC 2326 interleaved binary frame ($ + ch + len16 + payload)
                    if (rxBuf.length < 4) break;
                    const ch = rxBuf[1];
                    const flen = rxBuf.readUInt16BE(2);
                    if (rxBuf.length < 4 + flen) break;
                    const rtp = rxBuf.subarray(4, 4 + flen);
                    rxBuf = rxBuf.subarray(4 + flen);
                    if (playing && setupSpeaker && ch === speakerChan) {
                        if (rtp.length === 172 && (rtp[0] >> 6) === 2 && (rtp[1] & 0x7f) === 0) {
                            stats.speakerFrames.push({
                                marker: (rtp[1] & 0x80) !== 0,
                                seq: rtp.readUInt16BE(2),
                                ts: rtp.readUInt32BE(4),
                                ssrc: rtp.readUInt32BE(8),
                                pcmu: Buffer.from(rtp.subarray(12)),
                            });
                        } else {
                            stats.invalidSpeakerFrames++;
                        }
                    } else {
                        stats.invalidSpeakerFrames++;
                    }
                    continue;
                }

                const eoh = rxBuf.indexOf('\r\n\r\n');
                if (eoh === -1) break;
                const reqStr = rxBuf.subarray(0, eoh).toString('latin1');
                rxBuf = rxBuf.subarray(eoh + 4);
                const lines = reqStr.split('\r\n');
                const [method, url] = lines[0].split(' ');
                const hdr = (name) => {
                    const l = lines.find((x) => x.toLowerCase().startsWith(name.toLowerCase() + ':'));
                    return l ? l.slice(name.length + 1).trim() : '';
                };
                const cseq = hdr('CSeq') || '1';
                const auth = hdr('Authorization');
                const reqHdr = hdr('Require');

                if (reqHdr && reqHdr !== 'www.onvif.org/ver20/backchannel') {
                    sock.write(`RTSP/1.0 551 Option Not Supported\r\nCSeq: ${cseq}\r\nUnsupported: ${reqHdr}\r\n\r\n`);
                    continue;
                }

                if (method === 'OPTIONS') {
                    sock.write(`RTSP/1.0 200 OK\r\nCSeq: ${cseq}\r\nPublic: OPTIONS, DESCRIBE, SETUP, PLAY, TEARDOWN\r\n\r\n`);
                    continue;
                }

                const isTrack3 = method === 'SETUP' && url.endsWith('/track3');
                if (!verifyDigest(method, url, auth, isTrack3)) {
                    sock.write(`RTSP/1.0 401 Unauthorized\r\nCSeq: ${cseq}\r\nWWW-Authenticate: Digest realm="${realm}", nonce="${nonce}"\r\n\r\n`);
                    continue;
                }
                if (isTrack3) stats.track3ExactUriVerified++;

                if (method === 'DESCRIBE') {
                    backchannel = reqHdr === 'www.onvif.org/ver20/backchannel';
                    if (backchannel) stats.describeWithBackchannel++;
                    const base = url.endsWith('/') ? url : `${url}/`;
                    const sdpLines = [
                        'v=0',
                        'o=- 0 0 IN IP4 0.0.0.0',
                        's=NestCamOutdoor',
                        'c=IN IP4 0.0.0.0',
                        't=0 0',
                        'a=control:*',
                        'm=video 0 RTP/AVP 96',
                        'a=rtpmap:96 H264/90000',
                        'a=fmtp:96 packetization-mode=1',
                        `a=control:${base}track1`,
                        'm=audio 0 RTP/AVP 0',
                        'a=rtpmap:0 PCMU/8000',
                        'a=recvonly',
                        `a=control:${base}track2`,
                    ];
                    if (backchannel) {
                        sdpLines.push(
                            'm=audio 0 RTP/AVP 0',
                            'a=rtpmap:0 PCMU/8000',
                            'a=sendonly',
                            `a=control:${base}track3`,
                        );
                    }
                    sdpLines.push('');
                    const sdp = sdpLines.join('\r\n');
                    sock.write(`RTSP/1.0 200 OK\r\nCSeq: ${cseq}\r\nContent-Base: ${base}\r\nContent-Type: application/sdp\r\nContent-Length: ${sdp.length}\r\n\r\n${sdp}`);
                } else if (method === 'SETUP') {
                    if (!session) session = 'cafebabe';
                    const track = url.split('/').pop();
                    if (track === 'track3' && !backchannel) {
                        sock.write(`RTSP/1.0 404 Not Found\r\nCSeq: ${cseq}\r\n\r\n`);
                        continue;
                    }
                    stats.setupTracks.push(track);
                    let ch = '0-1';
                    if (track === 'track2') { setupAudio = true; ch = '2-3'; }
                    if (track === 'track3') { setupSpeaker = true; speakerChan = 4; ch = '4-5'; }
                    sock.write(`RTSP/1.0 200 OK\r\nCSeq: ${cseq}\r\nTransport: RTP/AVP/TCP;unicast;interleaved=${ch}\r\nSession: ${session}\r\n\r\n`);
                } else if (method === 'PLAY') {
                    stats.plays++;
                    playing = true;
                    sock.write(`RTSP/1.0 200 OK\r\nCSeq: ${cseq}\r\nSession: ${session}\r\nRange: npt=0.000-\r\n\r\n`);
                    vTimer = setInterval(() => {
                        while (true) {
                            const nal = fixtureNals[nalIdx];
                            nalIdx = (nalIdx + 1) % fixtureNals.length;
                            sendVideoNal(nal.data, vTs, nal.isLast);
                            if (nal.isLast) break;
                        }
                        vTs = (vTs + 3000) >>> 0;
                    }, 33);
                    if (setupAudio) {
                        aTimer = setInterval(() => {
                            const pcm = makePcmuFrame(aOff);
                            aOff += 160;
                            const pkt = Buffer.alloc(12 + pcm.length);
                            pkt[0] = 0x80;
                            pkt[1] = 0;
                            pkt.writeUInt16BE(aSeq++ & 0xffff, 2);
                            pkt.writeUInt32BE(aTs >>> 0, 4);
                            pkt.writeUInt32BE(0x24681357, 8);
                            pcm.copy(pkt, 12);
                            aTs = (aTs + 160) >>> 0;
                            sendInterleaved(2, pkt);
                        }, 20);
                    }
                } else if (method === 'TEARDOWN') {
                    stats.teardowns++;
                    playing = false;
                    stopTimers();
                    sock.write(`RTSP/1.0 200 OK\r\nCSeq: ${cseq}\r\nSession: ${session}\r\n\r\n`);
                    sock.end();
                }
            }
        });
    });
    return { server, stats };
}

// ---- TLV8 & RFC 3711 SRTP (AES-128 & AES-256 protect + unprotect) ----
function tlvEncode(entries) {
    const parts = [];
    for (const [type, val] of entries) {
        const buf = Buffer.isBuffer(val) ? val : Buffer.from(val);
        parts.push(Buffer.from([type, buf.length]), buf);
    }
    return Buffer.concat(parts);
}
function tlvMap(buf) {
    const m = new Map();
    let i = 0;
    while (i < buf.length) {
        const t = buf[i], l = buf[i + 1];
        if (!m.has(t)) m.set(t, buf.subarray(i + 2, i + 2 + l));
        i += 2 + l;
    }
    return m;
}
const u8 = (n) => Buffer.from([n]);
const u16le = (n) => { const b = Buffer.alloc(2); b.writeUInt16LE(n, 0); return b; };
const u32le = (n) => { const b = Buffer.alloc(4); b.writeUInt32LE(n >>> 0, 0); return b; };
const f32le = (n) => { const b = Buffer.alloc(4); b.writeFloatLE(n, 0); return b; };

function deriveKey(k, s, label, outLen) {
    const alg = k.length === 32 ? 'aes-256-ctr' : 'aes-128-ctr';
    const x = Buffer.alloc(14, 0);
    s.copy(x, 0, 0, 14);
    x[7] ^= label;
    const c = crypto.createCipheriv(alg, k, Buffer.concat([x, Buffer.alloc(2, 0)]));
    return Buffer.concat([c.update(Buffer.alloc(outLen, 0)), c.final()]);
}
function makeSrtpKeys(k, s) {
    return {
        alg: k.length === 32 ? 'aes-256-ctr' : 'aes-128-ctr',
        rtpEnc: deriveKey(k, s, 0, k.length),
        rtpAuth: deriveKey(k, s, 1, 20),
        rtpSalt: deriveKey(k, s, 2, 14),
    };
}
function srtpProtect(keys, pt, seq, ts, ssrc, payload, marker = false) {
    const hdr = Buffer.alloc(12);
    hdr[0] = 0x80;
    hdr[1] = (pt & 0x7f) | (marker ? 0x80 : 0);
    hdr.writeUInt16BE(seq & 0xffff, 2);
    hdr.writeUInt32BE(ts >>> 0, 4);
    hdr.writeUInt32BE(ssrc >>> 0, 8);
    const iv = Buffer.alloc(16, 0);
    keys.rtpSalt.copy(iv, 0, 0, 14);
    const sb = Buffer.alloc(4); sb.writeUInt32BE(ssrc >>> 0, 0);
    for (let i = 0; i < 4; i++) iv[4 + i] ^= sb[i];
    iv[12] ^= (seq >> 8) & 0xff; iv[13] ^= seq & 0xff;
    const enc = crypto.createCipheriv(keys.alg, keys.rtpEnc, iv);
    const body = Buffer.concat([enc.update(payload), enc.final()]);
    const authPart = Buffer.concat([hdr, body]);
    const tag = crypto.createHmac('sha1', keys.rtpAuth).update(authPart).update(Buffer.alloc(4)).digest().subarray(0, 10);
    return Buffer.concat([authPart, tag]);
}
function srtpUnprotect(keys, pkt) {
    const authPart = pkt.subarray(0, pkt.length - 10);
    const tag = pkt.subarray(pkt.length - 10);
    const expected = crypto.createHmac('sha1', keys.rtpAuth).update(authPart).update(Buffer.alloc(4)).digest().subarray(0, 10);
    assert(crypto.timingSafeEqual(tag, expected), 'SRTP HMAC failed');
    const seq = pkt.readUInt16BE(2), ssrc = pkt.readUInt32BE(8);
    const iv = Buffer.alloc(16, 0);
    keys.rtpSalt.copy(iv, 0, 0, 14);
    const sb = Buffer.alloc(4); sb.writeUInt32BE(ssrc >>> 0, 0);
    for (let i = 0; i < 4; i++) iv[4 + i] ^= sb[i];
    iv[12] ^= (seq >> 8) & 0xff; iv[13] ^= seq & 0xff;
    const dec = crypto.createDecipheriv(keys.alg, keys.rtpEnc, iv);
    return { pt: pkt[1] & 0x7f, seq, ts: pkt.readUInt32BE(4), ssrc, payload: Buffer.concat([dec.update(authPart.subarray(12)), dec.final()]) };
}

async function discover() {
    const sock = dgram.createSocket('udp4');
    try {
        const reply = once(sock, 'message');
        sock.send(dns.encode({ questions: [{ name: '_hap._tcp.local', type: 'PTR' }] }), dnsPort, ip);
        const { answers } = dns.decode((await reply)[0]);
        const txt = answers.find((a) => a.type === 'TXT').data.map((b) => b.toString());
        return txt.find((s) => s.startsWith('id=')).slice(3);
    } finally { sock.close(); }
}

async function startStream(client, setupIid, selIid, suite, ptime, sampleRateCode = 1) {
    const sid = crypto.randomBytes(16);
    const vSock = dgram.createSocket('udp4');
    const aSock = dgram.createSocket('udp4');
    await new Promise((r) => vSock.bind(0, ip, r));
    await new Promise((r) => aSock.bind(0, ip, r));

    const keyLen = suite === 1 ? 32 : 16;
    const ctrlVKey = crypto.randomBytes(keyLen), ctrlVSalt = crypto.randomBytes(14);
    const ctrlAKey = crypto.randomBytes(keyLen), ctrlASalt = crypto.randomBytes(14);

    const req = tlvEncode([
        [0x01, sid],
        [0x03, tlvEncode([[0x01, u8(0)], [0x02, Buffer.from(ip)], [0x03, u16le(vSock.address().port)], [0x04, u16le(aSock.address().port)]])],
        [0x04, tlvEncode([[0x01, u8(suite)], [0x02, ctrlVKey], [0x03, ctrlVSalt]])],
        [0x05, tlvEncode([[0x01, u8(suite)], [0x02, ctrlAKey], [0x03, ctrlASalt]])],
    ]).toString('base64');
    await client.setCharacteristics({ [`1.${setupIid}`]: { value: req, r: true } });
    const resp = tlvMap(Buffer.from((await client.getCharacteristics([`1.${setupIid}`])).characteristics[0].value, 'base64'));
    assert.equal(resp.get(0x02)[0], 0, 'SetupEndpoints failed');

    const accAddr = tlvMap(resp.get(0x03));
    const accAudioPort = accAddr.get(0x04).readUInt16LE(0);
    const vSrtp = tlvMap(resp.get(0x04)), aSrtp = tlvMap(resp.get(0x05));
    const accVKeys = makeSrtpKeys(vSrtp.get(0x02), vSrtp.get(0x03));
    const accAKeys = makeSrtpKeys(aSrtp.get(0x02), aSrtp.get(0x03));
    const ctrlAKeys = makeSrtpKeys(ctrlAKey, ctrlASalt);

    let vPkts = 0, aPkts = 0, lastATs = null;
    const micPayloads = [];
    const micTimesMs = [];
    const expectedTick = (sampleRateCode === 2 ? 480 : 320) * (ptime === 60 ? 3 : 1);
    vSock.on('message', (m) => { if (m[1] < 192 || m[1] > 223) { srtpUnprotect(accVKeys, m); vPkts++; } });
    aSock.on('message', (m) => {
        if (m[1] < 192 || m[1] > 223) {
            const r = srtpUnprotect(accAKeys, m);
            if (lastATs !== null) assert.equal((r.ts - lastATs) >>> 0, expectedTick, `Expected audio RTP tick ${expectedTick}`);
            lastATs = r.ts;
            if (ptime === 60) {
                assert.equal(r.payload[0] & 0x03, 3, '60ms Opus packet must use RFC 6716 code 3');
                assert.equal(r.payload[1], 0x83, '60ms Opus packet must be VBR 3-frame (0x83)');
            } else {
                assert.equal(r.payload[0] & 0x03, 0, '20ms Opus packet must be single-frame code 0');
            }
            micPayloads.push(Buffer.from(r.payload));
            micTimesMs.push(Date.now());
            aPkts++;
        }
    });

    const startSel = tlvEncode([
        [0x01, tlvEncode([[0x01, sid], [0x02, u8(1)]])],
        [0x02, tlvEncode([[0x04, tlvEncode([[0x01, u8(99)], [0x02, u32le(0x1122)], [0x03, u16le(300)], [0x04, f32le(0.5)], [0x05, u16le(1378)]])]])],
        [0x03, tlvEncode([[0x01, u8(3)], [0x02, tlvEncode([[0x01, u8(1)], [0x02, u8(0)], [0x03, u8(sampleRateCode)], [0x04, u8(ptime)]])], [0x03, tlvEncode([[0x01, u8(110)], [0x02, u32le(0x3344)], [0x03, u16le(24)], [0x04, f32le(0.5)]])]])],
    ]).toString('base64');
    await client.setCharacteristics({ [`1.${selIid}`]: startSel });

    return {
        sid, vSock, aSock, accAudioPort, ctrlAKeys, micPayloads, micTimesMs,
        counts: () => ({ vPkts, aPkts }),
        stop: async () => {
            const endSel = tlvEncode([[0x01, tlvEncode([[0x01, sid], [0x02, u8(0)]])]]).toString('base64');
            await client.setCharacteristics({ [`1.${selIid}`]: endSel });
            vSock.close();
            aSock.close();
        },
    };
}

async function test() {
    const user = 'nesttalk';
    const pass = 'talk-' + crypto.randomBytes(6).toString('hex');
    const mock = createBackchannelRtspServer(user, pass);
    rtspServer = mock.server;
    await new Promise((res) => rtspServer.listen(0, ip, res));
    const rtspPort = rtspServer.address().port;

    const pin = execFileSync(runCmd, runArgs([home, '--init']), { encoding: 'utf8' }).trim();
    fs.writeFileSync(rtspConf, `host=127.0.0.1\nport=${rtspPort}\npath=/stream1\nuser=${user}\npass=${pass}\n`, { mode: 0o600 });
    fs.chmodSync(rtspConf, 0o600);

    proc = spawn(runCmd, runArgs([home, ip, '--enroll', '--rtsp', rtspConf]), { stdio: ['ignore', 'ignore', 'pipe'] });
    exited = once(proc, 'exit');
    let stderrBuf = '';
    proc.stderr.on('data', (d) => { stderrBuf += String(d); });
    const first = await Promise.race([once(proc.stderr, 'data'), exited]);
    assert.match(String(first[0]), /Native HAP TCP 51930/);
    if (process.env.NEST_MEASURE)
        proc.stderr.pipe(process.stderr, { end: false });

    const id = await discover();
    const pc = new HttpClient(id, ip, port);
    await pc.pairSetup(pin, 0);
    const keys = pc.getLongTermData();
    const client = new HttpClient(id, ip, port, keys, { usePersistentConnections: true });

    // 1. Verify HAP /accessories layout matches HAP-NodeJS/Scrypted/go2rtc iOS expectations:
    //    - Strictly ascending service IIDs
    //    - CameraRTPStreamManagement primary=false, SetupEndpoints initial value ""
    //    - SupportedAudioStreamConfiguration: 1-byte Opus (0x03) + 16 kHz & 24 kHz VBR
    //    - Microphone (0x112) & Speaker (0x113) both expose Mute (0x11A) + Volume (0x119)
    const acc = (await client.getAccessories()).accessories[0];
    for (let i = 1; i < acc.services.length; i++) {
        assert(acc.services[i].iid > acc.services[i - 1].iid,
            `Service IIDs must be strictly ascending: ${acc.services.map((s) => s.iid)}`);
    }
    const normType = (t) => t.toUpperCase().replace(/^0+/, '').split('-')[0];
    const camSvcs = acc.services.filter((s) => normType(s.type) === '110');
    const micSvc = acc.services.find((s) => normType(s.type) === '112');
    const spkSvc = acc.services.find((s) => normType(s.type) === '113');
    assert.equal(camSvcs.length, 2, 'Expected 2 CameraRTPStreamManagement services');
    for (const s of camSvcs) {
        assert.equal(Boolean(s.primary), false, 'CameraRTPStreamManagement must not be marked primary=true');
        const setupChar = s.characteristics.find((c) => normType(c.type) === '118');
        assert.equal(setupChar.value, '', 'SetupEndpoints initial value in /accessories must be empty');
        const audioCfgChar = s.characteristics.find((c) => normType(c.type) === '115');
        const audioTop = tlvMap(Buffer.from(audioCfgChar.value, 'base64'));
        const codecCfg = tlvMap(audioTop.get(0x01));
        assert.equal(codecCfg.get(0x01).length, 1, 'AudioCodecType TLV must be 1 byte (HAP-NodeJS/Aqara G3)');
        assert.equal(codecCfg.get(0x01)[0], 3, 'AudioCodecType must be Opus (3)');
        // Verify both 16 kHz (0x01) and 24 kHz (0x02) sample rates are advertised
        const paramsBuf = codecCfg.get(0x02);
        const srs = [];
        for (let off = 0; off < paramsBuf.length;) {
            const t = paramsBuf[off], l = paramsBuf[off + 1];
            if (t === 0x03 && l === 1) srs.push(paramsBuf[off + 2]);
            off += 2 + l;
        }
        assert.deepEqual(srs, [1, 2], `Expected [16kHz, 24kHz] sample rates [1, 2], got ${JSON.stringify(srs)}`);
    }
    assert(micSvc, 'Expected Microphone (0x112) service');
    assert(spkSvc, 'Expected Speaker (0x113) service for Apple Home Talk button');

    const iidOf = (svc, hex) => svc.characteristics.find((c) => normType(c.type) === hex.toUpperCase()).iid;
    const micMuteIid = iidOf(micSvc, '11A');
    const micVolIid = iidOf(micSvc, '119');
    const spkMuteIid = iidOf(spkSvc, '11A');
    const spkVolIid = iidOf(spkSvc, '119');
    const initVals = (await client.getCharacteristics([`1.${micMuteIid}`, `1.${micVolIid}`, `1.${spkMuteIid}`, `1.${spkVolIid}`])).characteristics;
    assert.equal(Boolean(initVals[0].value), false, 'Microphone.Mute must default to false');
    assert.equal(Number(initVals[1].value), 100, 'Microphone.Volume must default to 100');
    assert.equal(Boolean(initVals[2].value), false, 'Speaker.Mute must default to false');
    assert.equal(Number(initVals[3].value), 100, 'Speaker.Volume must default to 100');
    console.log('HAP /accessories verified (ascending IIDs, primary=false, 1B Opus 16+24kHz, empty SetupEndpoints, Mic+Speaker Mute/Volume)');

    // 2. Round 1: AES-128-CM-HMAC-SHA1-80, 20ms Opus frames + Mute + Volume + Forged SRTP + Exclusivity
    const s0 = await startStream(client, iidOf(camSvcs[0], '118'), iidOf(camSvcs[0], '117'), 0, 20);
    await delay(350); // allow RTSP DESCRIBE/SETUP(track1,track2,track3)/PLAY to settle

    assert.equal(mock.stats.describeWithBackchannel, 1, 'Expected DESCRIBE with ONVIF backchannel header');
    assert(mock.stats.setupTracks.includes('track3'), 'Expected SETUP on track3 speaker backchannel');
    assert.equal(mock.stats.track3ExactUriVerified, 1, 'Expected exact per-track Digest URI on SETUP track3');

    // 2a. Send forged SRTP packets (tampered HMAC tag) -> must produce 0 speaker frames
    const badPkt = srtpProtect(s0.ctrlAKeys, 110, 1, 320, 0x77770001, opusFrames[0]);
    badPkt[badPkt.length - 1] ^= 0xff;
    for (let i = 0; i < 5; i++) s0.aSock.send(badPkt, s0.accAudioPort, ip);
    await delay(150);
    assert.equal(mock.stats.speakerFrames.length, 0, 'Forged SRTP packets must be rejected');

    // 2b. Send 25 real 20ms 440 Hz Opus SRTP packets @ Volume=100
    let seq = 10, ts = 3200;
    const ssrc0 = 0x77770001;
    for (let i = 0; i < 25; i++) {
        const pkt = srtpProtect(s0.ctrlAKeys, 110, seq++, ts, ssrc0, opusFrames[i % opusFrames.length]);
        ts = (ts + 320) >>> 0;
        s0.aSock.send(pkt, s0.accAudioPort, ip);
        await delay(12);
    }
    await delay(200);
    assert.equal(mock.stats.invalidSpeakerFrames, 0, 'Received invalid interleaved speaker frame');
    assert(mock.stats.speakerFrames.length >= 20, `Expected >=20 PCMU frames on track3, got ${mock.stats.speakerFrames.length}`);
    assert.equal(mock.stats.speakerFrames[0].marker, true, 'First frame of talk burst must have RTP marker bit');
    for (let i = 1; i < mock.stats.speakerFrames.length; i++) {
        const prev = mock.stats.speakerFrames[i - 1];
        const cur = mock.stats.speakerFrames[i];
        assert.equal((cur.seq - prev.seq) & 0xffff, 1, 'Speaker RTP sequence must increment by 1');
        assert.equal((cur.ts - prev.ts) >>> 0, 160, 'Speaker RTP timestamp must advance by 160 (20ms @ 8kHz)');
    }

    // Decode received 8 kHz G.711 mu-law frames and verify strong 440 Hz spectral peak!
    const samplesFull = [];
    for (const f of mock.stats.speakerFrames.slice(3)) { // skip first 3 priming frames
        for (let j = 0; j < f.pcmu.length; j++) samplesFull.push(ulawToPcm16(f.pcmu[j]));
    }
    const rms100 = rms(samplesFull);
    const mag440 = goertzelMag(samplesFull, 8000, 440);
    const mag1200 = goertzelMag(samplesFull, 8000, 1200);
    assert(rms100 > 2000, `Expected strong decoded 440 Hz RMS (>2000), got ${rms100.toFixed(1)}`);
    assert(mag440 > mag1200 * 5, `Expected dominant 440 Hz tone (440Hz=${mag440.toFixed(1)} vs 1200Hz=${mag1200.toFixed(1)})`);
    console.log(`AES-128 20ms talkback passed (${mock.stats.speakerFrames.length} PCMU frames, RMS=${rms100.toFixed(0)}, 440Hz/1200Hz=${(mag440 / Math.max(1, mag1200)).toFixed(1)}x)`);

    // 2c. Test single-talker exclusivity: open slot 1 while slot 0 actively holds speaker
    const s1 = await startStream(client, iidOf(camSvcs[1], '118'), iidOf(camSvcs[1], '117'), 0, 20);
    const beforeExcl = mock.stats.speakerFrames.length;
    for (let i = 0; i < 6; i++) {
        // Slot 1 tries to inject talk audio while slot 0 holds active speaker (<1000ms idle)
        const pkt1 = srtpProtect(s1.ctrlAKeys, 110, 1 + i, 320 * (1 + i), 0x88880002, opusFrames[i]);
        s1.aSock.send(pkt1, s1.accAudioPort, ip);
        await delay(10);
    }
    await delay(120);
    assert.equal(mock.stats.speakerFrames.length, beforeExcl, 'Second slot must not hijack active speaker');
    await s1.stop();
    console.log('Single-talker speaker exclusivity verified');

    // 2d. Test Speaker.Volume attenuation (25% and 0%)
    await client.setCharacteristics({ [`1.${spkVolIid}`]: 25 });
    const startVol25 = mock.stats.speakerFrames.length;
    for (let i = 0; i < 15; i++) {
        const pkt = srtpProtect(s0.ctrlAKeys, 110, seq++, ts, ssrc0, opusFrames[(25 + i) % opusFrames.length]);
        ts = (ts + 320) >>> 0;
        s0.aSock.send(pkt, s0.accAudioPort, ip);
        await delay(12);
    }
    await delay(150);
    const vol25Frames = mock.stats.speakerFrames.slice(startVol25);
    assert(vol25Frames.length >= 12, 'Expected frames at Volume=25');
    const samples25 = [];
    for (const f of vol25Frames.slice(2)) {
        for (let j = 0; j < f.pcmu.length; j++) samples25.push(ulawToPcm16(f.pcmu[j]));
    }
    const rms25 = rms(samples25);
    assert(rms25 > 400 && rms25 < rms100 * 0.45, `Expected Volume=25 RMS (~25% of ${rms100.toFixed(0)}), got ${rms25.toFixed(0)}`);

    await client.setCharacteristics({ [`1.${spkVolIid}`]: 0 });
    const startVol0 = mock.stats.speakerFrames.length;
    for (let i = 0; i < 5; i++) {
        const pkt = srtpProtect(s0.ctrlAKeys, 110, seq++, ts, ssrc0, opusFrames[i]);
        ts = (ts + 320) >>> 0;
        s0.aSock.send(pkt, s0.accAudioPort, ip);
        await delay(10);
    }
    await delay(120);
    const vol0Samples = [];
    for (const f of mock.stats.speakerFrames.slice(startVol0)) {
        for (let j = 0; j < f.pcmu.length; j++) vol0Samples.push(ulawToPcm16(f.pcmu[j]));
    }
    assert(vol0Samples.length >= 480 && rms(vol0Samples) < 10, `Expected silence at Volume=0, got RMS=${rms(vol0Samples).toFixed(1)}`);
    await client.setCharacteristics({ [`1.${spkVolIid}`]: 100 });
    console.log(`Speaker.Volume attenuation verified (100%=${rms100.toFixed(0)}, 25%=${rms25.toFixed(0)}, 0%=${rms(vol0Samples).toFixed(1)})`);

    // 2e. Test Speaker.Mute = true suppresses frames, and Mute = false resumes with marker=true
    await client.setCharacteristics({ [`1.${spkMuteIid}`]: true });
    const countMuted = mock.stats.speakerFrames.length;
    for (let i = 0; i < 8; i++) {
        const pkt = srtpProtect(s0.ctrlAKeys, 110, seq++, ts, ssrc0, opusFrames[i]);
        ts = (ts + 320) >>> 0;
        s0.aSock.send(pkt, s0.accAudioPort, ip);
        await delay(10);
    }
    await delay(150);
    assert.equal(mock.stats.speakerFrames.length, countMuted, 'Speaker.Mute=true must suppress all track3 output');

    await client.setCharacteristics({ [`1.${spkMuteIid}`]: false });
    const beforeResume = mock.stats.speakerFrames.length;
    for (let i = 0; i < 5; i++) {
        const pkt = srtpProtect(s0.ctrlAKeys, 110, seq++, ts, ssrc0, opusFrames[i]);
        ts = (ts + 320) >>> 0;
        s0.aSock.send(pkt, s0.accAudioPort, ip);
        await delay(12);
    }
    await delay(150);
    assert(mock.stats.speakerFrames.length >= beforeResume + 4, 'Speaker must resume after Mute=false');
    assert.equal(mock.stats.speakerFrames[beforeResume].marker, true, 'Resumed talk burst must set RTP marker bit');

    // Verify simultaneous video + mic also worked throughout
    const c0 = s0.counts();
    assert(c0.vPkts >= 15 && c0.aPkts >= 20, `Expected simultaneous video (${c0.vPkts}) + mic (${c0.aPkts}) SRTP packets`);
    await s0.stop();
    await delay(300);
    assert.equal(mock.stats.activeSockets, 0, 'RTSP socket did not close after Round 1');
    console.log(`Speaker.Mute suppression/resume + simultaneous 2-way media verified (V:${c0.vPkts}, Mic:${c0.aPkts})`);

    // 3. Round 2: End-to-end 24 kHz / 20 ms (AES-128) — verify real 24 kHz mic encoding (660 Hz, tick=480,
    //    ~20 ms pacing) AND closed-loop 24 kHz Opus decode back to 8 kHz PCMU track3 (660 Hz fidelity!)
    const s24_20 = await startStream(client, iidOf(camSvcs[0], '118'), iidOf(camSvcs[0], '117'), 0, 20, 2);
    await delay(900);
    assert(s24_20.micPayloads.length >= 25, `Expected >=25 24kHz/20ms mic packets, got ${s24_20.micPayloads.length}`);
    const dt24_20 = (s24_20.micTimesMs[s24_20.micTimesMs.length - 1] - s24_20.micTimesMs[0]) / (s24_20.micTimesMs.length - 1);
    assert(dt24_20 >= 14 && dt24_20 <= 32, `Expected ~20ms packet pacing for 24kHz/20ms, got ${dt24_20.toFixed(1)}ms`);

    const before24_20 = mock.stats.speakerFrames.length;
    const loop24_20 = s24_20.micPayloads.slice(3, 28); // 25 steady-state 24 kHz 20ms Opus frames (660 Hz)
    let seq24a = 200, ts24a = 4800;
    for (const pay of loop24_20) {
        const pkt = srtpProtect(s24_20.ctrlAKeys, 110, seq24a++, ts24a, 0xaaaa0001, pay);
        ts24a = (ts24a + 480) >>> 0;
        s24_20.aSock.send(pkt, s24_20.accAudioPort, ip);
        await delay(10);
    }
    await delay(200);
    const out24_20 = mock.stats.speakerFrames.slice(before24_20);
    assert.equal(out24_20.length, loop24_20.length, `Expected ${loop24_20.length} PCMU frames from 24kHz/20ms loop, got ${out24_20.length}`);
    const pcm24_20 = [];
    for (const f of out24_20.slice(3)) {
        for (let j = 0; j < f.pcmu.length; j++) pcm24_20.push(ulawToPcm16(f.pcmu[j]));
    }
    const rms24_20 = rms(pcm24_20);
    const mag660_20 = goertzelMag(pcm24_20, 8000, 660);
    const mag1200_20 = goertzelMag(pcm24_20, 8000, 1200);
    assert(rms24_20 > 3000, `Expected strong 660 Hz RMS from 24kHz/20ms loopback (>3000), got ${rms24_20.toFixed(1)}`);
    assert(mag660_20 > mag1200_20 * 10, `Expected dominant 660 Hz tone in 24kHz/20ms loopback (${mag660_20.toFixed(1)} vs ${mag1200_20.toFixed(1)})`);
    await s24_20.stop();
    await delay(300);
    assert.equal(mock.stats.activeSockets, 0, 'RTSP socket did not close after 24kHz/20ms round');
    console.log(`End-to-end 24kHz/20ms encode+decode passed (tick=480, pacing=${dt24_20.toFixed(1)}ms, RMS=${rms24_20.toFixed(0)}, 660Hz/1200Hz=${(mag660_20 / Math.max(1, mag1200_20)).toFixed(1)}x)`);

    // 4. Round 3: End-to-end 24 kHz / 60 ms (AES-256) — verify code-3 60ms bundling (tick=1440, ~60ms pacing)
    //    AND closed-loop 24 kHz 60ms multi-frame Opus decode back to 3x20ms PCMU (660 Hz fidelity!)
    const s24_60 = await startStream(client, iidOf(camSvcs[0], '118'), iidOf(camSvcs[0], '117'), 1, 60, 2);
    await delay(1000);
    assert(s24_60.micPayloads.length >= 10, `Expected >=10 24kHz/60ms mic packets, got ${s24_60.micPayloads.length}`);
    const dt24_60 = (s24_60.micTimesMs[s24_60.micTimesMs.length - 1] - s24_60.micTimesMs[0]) / (s24_60.micTimesMs.length - 1);
    assert(dt24_60 >= 45 && dt24_60 <= 85, `Expected ~60ms packet pacing for 24kHz/60ms, got ${dt24_60.toFixed(1)}ms`);

    const before24_60 = mock.stats.speakerFrames.length;
    const loop24_60 = s24_60.micPayloads.slice(2, 10); // 8 x 60ms = 24 x 20ms steady-state frames
    let seq24b = 300, ts24b = 14400;
    for (const pay of loop24_60) {
        const pkt = srtpProtect(s24_60.ctrlAKeys, 110, seq24b++, ts24b, 0xbbbb0002, pay);
        ts24b = (ts24b + 1440) >>> 0;
        s24_60.aSock.send(pkt, s24_60.accAudioPort, ip);
        await delay(25);
    }
    await delay(200);
    const out24_60 = mock.stats.speakerFrames.slice(before24_60);
    assert.equal(out24_60.length, loop24_60.length * 3, `Expected ${loop24_60.length * 3} PCMU frames from 24kHz/60ms loop, got ${out24_60.length}`);
    assert.equal(out24_60[0].marker, true, 'First 20ms frame from 24kHz/60ms packet must have marker bit');
    assert.equal(out24_60[1].marker, false, 'Subsequent frames from 24kHz/60ms packet must not set marker bit');
    const pcm24_60 = [];
    for (const f of out24_60.slice(3)) {
        for (let j = 0; j < f.pcmu.length; j++) pcm24_60.push(ulawToPcm16(f.pcmu[j]));
    }
    const rms24_60 = rms(pcm24_60);
    const mag660_60 = goertzelMag(pcm24_60, 8000, 660);
    const mag1200_60 = goertzelMag(pcm24_60, 8000, 1200);
    assert(rms24_60 > 3000, `Expected strong 660 Hz RMS from 24kHz/60ms loopback (>3000), got ${rms24_60.toFixed(1)}`);
    assert(mag660_60 > mag1200_60 * 10, `Expected dominant 660 Hz tone in 24kHz/60ms loopback (${mag660_60.toFixed(1)} vs ${mag1200_60.toFixed(1)})`);
    await s24_60.stop();
    await delay(300);
    assert.equal(mock.stats.activeSockets, 0, 'RTSP socket did not close after 24kHz/60ms round');
    console.log(`End-to-end 24kHz/60ms AES-256 encode+decode passed (tick=1440, pacing=${dt24_60.toFixed(1)}ms, ${out24_60.length} PCMU frames, RMS=${rms24_60.toFixed(0)}, 660Hz/1200Hz=${(mag660_60 / Math.max(1, mag1200_60)).toFixed(1)}x)`);

    // 5. Round 4: Verify 16 kHz / 60 ms (AES-256) bundling (tick=960, ~60ms pacing) + 16kHz 60ms fixture decode
    const s16_60 = await startStream(client, iidOf(camSvcs[0], '118'), iidOf(camSvcs[0], '117'), 1, 60, 1);
    await delay(800);
    assert(s16_60.micPayloads.length >= 8, `Expected >=8 16kHz/60ms mic packets, got ${s16_60.micPayloads.length}`);
    const dt16_60 = (s16_60.micTimesMs[s16_60.micTimesMs.length - 1] - s16_60.micTimesMs[0]) / (s16_60.micTimesMs.length - 1);
    assert(dt16_60 >= 45 && dt16_60 <= 85, `Expected ~60ms packet pacing for 16kHz/60ms, got ${dt16_60.toFixed(1)}ms`);
    const before16_60 = mock.stats.speakerFrames.length;
    let seq16_60 = 400, ts16_60 = 9600;
    for (let i = 0; i < 6; i++) {
        const f60 = packOpus60ms(opusFrames[3 * i], opusFrames[3 * i + 1], opusFrames[3 * i + 2]);
        const pkt = srtpProtect(s16_60.ctrlAKeys, 110, seq16_60++, ts16_60, 0x99990003, f60);
        ts16_60 = (ts16_60 + 960) >>> 0;
        s16_60.aSock.send(pkt, s16_60.accAudioPort, ip);
        await delay(25);
    }
    await delay(200);
    const out16_60 = mock.stats.speakerFrames.slice(before16_60);
    assert.equal(out16_60.length, 18, `Expected 6 x 60ms = 18 x 20ms PCMU frames, got ${out16_60.length}`);
    const pcm16_60 = [];
    for (const f of out16_60.slice(3)) {
        for (let j = 0; j < f.pcmu.length; j++) pcm16_60.push(ulawToPcm16(f.pcmu[j]));
    }
    assert(goertzelMag(pcm16_60, 8000, 440) > goertzelMag(pcm16_60, 8000, 1200) * 5,
        'Expected clean 440 Hz tone from 16kHz/60ms code-3 Opus talkback');
    await s16_60.stop();
    await delay(300);
    assert.equal(mock.stats.activeSockets, 0, 'RTSP socket did not close after 16kHz/60ms round');
    assert.equal(mock.stats.invalidSpeakerFrames, 0, 'Zero invalid interleaved frames expected');
    assert.equal(mock.stats.teardowns, 4, 'Expected TEARDOWN on all 4 sessions');
    console.log(`End-to-end 16kHz/60ms AES-256 encode+decode passed (tick=960, pacing=${dt16_60.toFixed(1)}ms, 18 PCMU frames, RMS=${rms(pcm16_60).toFixed(0)})`);

    await client.close();
    proc.kill('SIGTERM');
    assert.deepEqual(await exited, [0, null]);
    assert.match(stderrBuf, /\[hap\] talkback\(release\): .*toc=0x[0-9a-f]{2} mode\(silk=\d+ hyb=\d+ celt=\d+\) avgB=\d+/,
        'Expected inbound Opus TOC and codec-mode diagnostic in stderr');

    // 6. Round 5: Verify optional --half-duplex-talk fallback (off by default, opt-in pauses mic during active talkback and resumes after idle)
    proc = spawn(runCmd, runArgs([home, ip, '--rtsp', rtspConf, '--half-duplex-talk']), { stdio: ['ignore', 'ignore', 'pipe'] });
    exited = once(proc, 'exit');
    const firstHd = await Promise.race([once(proc.stderr, 'data'), exited]);
    assert.match(String(firstHd[0]), /Native HAP TCP 51930/);
    if (process.env.NEST_MEASURE)
        proc.stderr.pipe(process.stderr, { end: false });
    const clientHd = new HttpClient(id, ip, port, keys, { usePersistentConnections: true });
    const sHd = await startStream(clientHd, iidOf(camSvcs[0], '118'), iidOf(camSvcs[0], '117'), 0, 20, 2);
    await delay(400);
    const micPre = sHd.counts().aPkts;
    assert(micPre >= 8, `Expected normal mic packets before talkback in half-duplex mode, got ${micPre}`);
    const spkBeforeHd = mock.stats.speakerFrames.length;
    const micAtTalkStart = sHd.counts().aPkts;
    let seqHd = 500, tsHd = 4800;
    for (let i = 0; i < 20; i++) {
        const pkt = srtpProtect(sHd.ctrlAKeys, 110, seqHd++, tsHd, 0xdddd0001, opusFrames[i % opusFrames.length]);
        tsHd = (tsHd + 480) >>> 0;
        sHd.aSock.send(pkt, sHd.accAudioPort, ip);
        await delay(20);
    }
    const micDuringTalk = sHd.counts().aPkts - micAtTalkStart;
    assert(micDuringTalk <= 3, `Expected mic paused during active half-duplex talkback, got ${micDuringTalk} packets`);
    assert(mock.stats.speakerFrames.length - spkBeforeHd >= 18, `Expected speaker frames delivered in half-duplex mode`);
    // Wait >400ms idle and confirm mic resumes automatically
    await delay(700);
    const micAfterResume = sHd.counts().aPkts - (micAtTalkStart + micDuringTalk);
    assert(micAfterResume >= 5, `Expected mic to resume automatically after half-duplex talkback idle, got ${micAfterResume}`);
    await sHd.stop();
    await delay(300);
    assert.equal(mock.stats.activeSockets, 0, 'RTSP socket did not close after half-duplex round');
    assert.equal(mock.stats.teardowns, 5, 'Expected TEARDOWN on all 5 sessions');
    console.log(`Optional --half-duplex-talk verified (mic pre=${micPre}, during=${micDuringTalk}, resumed=${micAfterResume})`);

    await clientHd.close();
    proc.kill('SIGTERM');
    assert.deepEqual(await exited, [0, null]);
    rtspServer.close();
    console.log('ALL native HomeKit two-way audio (Speaker/SRTP/Opus 16+24kHz 20+60ms/RTSP track3 + half-duplex) checks passed');
}

const timeout = setTimeout(() => { console.error('Talkback test timeout'); process.exit(1); }, runner.length ? 180000 : 45000);
process.on('exit', () => {
    if (proc && proc.exitCode === null) proc.kill('SIGTERM');
    if (rtspServer) rtspServer.close();
    fs.rmSync(dir, { recursive: true, force: true });
});
test().catch((err) => {
    console.error(err.stack || err.message);
    if (proc && proc.exitCode === null) proc.kill('SIGTERM');
    if (rtspServer) rtspServer.close();
    process.exit(1);
}).finally(() => clearTimeout(timeout));
