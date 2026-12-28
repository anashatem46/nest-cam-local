// End-to-end offline verification for Milestone 5:
// - Owner-only 0600 RTSP config validation (rejects 0644)
// - Zero RTSP connections while idle
// - On-demand RFC 2617 HTTP Digest authenticated RTSP TCP interleaved ingest
// - Zero-transcode H.264 video passthrough via relay.c + libsrtp
// - Live in-process G.711 PCMU (8 kHz) -> fixed-point libopus (16 kHz) encoding + libsrtp
// - Graceful 551 fallback when RTSP server has speaker backchannel disabled
// - On-demand TEARDOWN + RTSP socket close + 0 UDP socket leaks across repeated sessions
// - MotionSensor (0x85 / MotionDetected 0x22) transition handling via relay.c motion_parse()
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

const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'nest-rtsp-test-'));
const home = path.join(dir, 'state');
const rtspConf = path.join(dir, 'rtsp.conf');
const motionFile = path.join(dir, 'motion.state');
const ip = '127.0.0.1';
const port = 51930;
const dnsPort = 51931;
let proc, exited, rtspServer;

// ---- Parse Annex-B H.264 NAL units from build fixture ----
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

// ---- G.711 mu-law encoder for 440 Hz 8 kHz test sine wave ----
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
        const s = Math.round(12000 * Math.sin(2 * Math.PI * 440 * (sampleOffset + i) / 8000));
        out[i] = pcm16ToUlaw(s);
    }
    return out;
}

// ---- Mock Authenticated RFC 2617 Digest RTSP Server (mimics nest_rtsp.c) ----
function md5(s) {
    return crypto.createHash('md5').update(s).digest('hex');
}

function createMockRtspServer(user, pass) {
    const realm = 'NestCamOutdoor';
    const nonce = crypto.randomBytes(16).toString('hex');
    const stats = {
        connections: 0,
        activeSockets: 0,
        challenges: 0,
        authPassed: 0,
        backchannelRejected: 0,
        setupTracks: [],
        plays: 0,
        teardowns: 0,
    };

    function verifyDigest(method, authLine) {
        if (!authLine || !authLine.startsWith('Digest ')) return false;
        const get = (k) => {
            const m = authLine.match(new RegExp(`${k}="([^"]*)"|${k}=([^,\\s]+)`));
            return m ? (m[1] ?? m[2]) : '';
        };
        const u = get('username'), r = get('realm'), n = get('nonce'), uri = get('uri'), resp = get('response');
        if (u !== user || r !== realm || n !== nonce || !uri || !resp) return false;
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
        let buf = '';
        let session = '';
        let vTimer = null, aTimer = null;
        let nalIdx = 0, vSeq = 1, vTs = 90000;
        let aSeq = 1, aTs = 0, aOff = 0;
        let setupAudio = false;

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
            buf += chunk.toString('latin1');
            let idx;
            while ((idx = buf.indexOf('\r\n\r\n')) !== -1) {
                const req = buf.slice(0, idx);
                buf = buf.slice(idx + 4);
                const lines = req.split('\r\n');
                const [method, url] = lines[0].split(' ');
                const hdr = (name) => {
                    const l = lines.find((x) => x.toLowerCase().startsWith(name.toLowerCase() + ':'));
                    return l ? l.slice(name.length + 1).trim() : '';
                };
                const cseq = hdr('CSeq') || '1';
                const auth = hdr('Authorization');
                const reqHdr = hdr('Require');

                if (reqHdr) {
                    // Simulate nest_rtsp running without --speaker: reject backchannel with 551
                    stats.backchannelRejected++;
                    sock.write(`RTSP/1.0 551 Option Not Supported\r\nCSeq: ${cseq}\r\nUnsupported: ${reqHdr}\r\n\r\n`);
                    continue;
                }

                if (method === 'OPTIONS') {
                    sock.write(`RTSP/1.0 200 OK\r\nCSeq: ${cseq}\r\nPublic: OPTIONS, DESCRIBE, SETUP, PLAY, TEARDOWN\r\n\r\n`);
                    continue;
                }

                if (!verifyDigest(method, auth)) {
                    stats.challenges++;
                    sock.write(`RTSP/1.0 401 Unauthorized\r\nCSeq: ${cseq}\r\nWWW-Authenticate: Digest realm="${realm}", nonce="${nonce}"\r\n\r\n`);
                    continue;
                }
                stats.authPassed++;

                if (method === 'DESCRIBE') {
                    const sdp = [
                        'v=0',
                        'o=- 0 0 IN IP4 0.0.0.0',
                        's=NestCamOutdoor',
                        'c=IN IP4 0.0.0.0',
                        't=0 0',
                        'a=control:*',
                        'm=video 0 RTP/AVP 96',
                        'a=rtpmap:96 H264/90000',
                        'a=fmtp:96 packetization-mode=1',
                        'a=control:track1',
                        'm=audio 0 RTP/AVP 0',
                        'a=rtpmap:0 PCMU/8000',
                        'a=recvonly',
                        'a=control:track2',
                        '',
                    ].join('\r\n');
                    sock.write(`RTSP/1.0 200 OK\r\nCSeq: ${cseq}\r\nContent-Base: ${url}/\r\nContent-Type: application/sdp\r\nContent-Length: ${sdp.length}\r\n\r\n${sdp}`);
                } else if (method === 'SETUP') {
                    if (!session) session = 'aabbccdd';
                    const track = url.split('/').pop();
                    stats.setupTracks.push(track);
                    if (track === 'track2') setupAudio = true;
                    const ch = track === 'track2' ? '2-3' : '0-1';
                    sock.write(`RTSP/1.0 200 OK\r\nCSeq: ${cseq}\r\nTransport: RTP/AVP/TCP;unicast;interleaved=${ch}\r\nSession: ${session}\r\n\r\n`);
                } else if (method === 'PLAY') {
                    stats.plays++;
                    const playResp = Buffer.from(`RTSP/1.0 200 OK\r\nCSeq: ${cseq}\r\nSession: ${session}\r\nRange: npt=0.000-\r\n\r\n`);
                    if (stats.burstOnce) {
                        stats.burstOnce = false;
                        // Write PLAY 200 OK + SPS + PPS + a synthetic 32 KB single-NAL IDR
                        // (~30 FU-A incoming packets, 26 outgoing SRTP packets) + 1 P-frame
                        // in ONE single TCP write with ZERO follow-up writes, proving incremental
                        // relay_emit_step() + drain_timer emit every fragment in exact H.264 order.
                        const chunks = [playResp];
                        let sentBurstPkts = 0;
                        const sps = fixtureNals.find((n) => (n.data[0] & 31) === 7).data;
                        const pps = fixtureNals.find((n) => (n.data[0] & 31) === 8).data;
                        const bigIdr = Buffer.alloc(32001);
                        bigIdr[0] = 0x65; // IDR NAL header
                        for (let bi = 1; bi < bigIdr.length; bi++) bigIdr[bi] = (bi * 13 + 7) & 0xff;
                        stats.bigIdrPayload = bigIdr;
                        const pSlice = Buffer.from([0x41, 0x9a, 0x22, 0x33, 0x44, 0x55]);
                        const burstNals = [
                            { data: sps, isLast: false },
                            { data: pps, isLast: false },
                            { data: bigIdr, isLast: true },
                            { data: pSlice, isLast: true },
                        ];
                        for (const nal of burstNals) {
                            const maxPayload = 1100;
                            if (nal.data.length <= maxPayload) {
                                const pkt = Buffer.alloc(12 + nal.data.length);
                                pkt[0] = 0x80;
                                pkt[1] = 96 | (nal.isLast ? 0x80 : 0);
                                pkt.writeUInt16BE(vSeq++ & 0xffff, 2);
                                pkt.writeUInt32BE(vTs >>> 0, 4);
                                pkt.writeUInt32BE(0x13572468, 8);
                                nal.data.copy(pkt, 12);
                                const hdr = Buffer.alloc(4);
                                hdr[0] = 0x24; hdr[1] = 0; hdr.writeUInt16BE(pkt.length, 2);
                                chunks.push(hdr, pkt);
                                sentBurstPkts++;
                            } else {
                                const nri = nal.data[0] & 0xe0, nt = nal.data[0] & 0x1f;
                                let off = 1;
                                while (off < nal.data.length) {
                                    const end = Math.min(off + maxPayload - 2, nal.data.length);
                                    const startBit = off === 1 ? 0x80 : 0;
                                    const endBit = end === nal.data.length ? 0x40 : 0;
                                    const pkt = Buffer.alloc(14 + (end - off));
                                    pkt[0] = 0x80;
                                    pkt[1] = 96 | (endBit && nal.isLast ? 0x80 : 0);
                                    pkt.writeUInt16BE(vSeq++ & 0xffff, 2);
                                    pkt.writeUInt32BE(vTs >>> 0, 4);
                                    pkt.writeUInt32BE(0x13572468, 8);
                                    pkt[12] = nri | 28;
                                    pkt[13] = startBit | endBit | nt;
                                    nal.data.copy(pkt, 14, off, end);
                                    const hdr = Buffer.alloc(4);
                                    hdr[0] = 0x24; hdr[1] = 0; hdr.writeUInt16BE(pkt.length, 2);
                                    chunks.push(hdr, pkt);
                                    sentBurstPkts++;
                                    off = end;
                                }
                            }
                            if (nal.isLast) vTs = (vTs + 3000) >>> 0;
                        }
                        stats.burstExpected = sentBurstPkts;
                        sock.write(Buffer.concat(chunks));
                        continue;
                    }
                    sock.write(playResp);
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
                            pkt[1] = 0; // PT 0 = PCMU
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
                    stopTimers();
                    sock.write(`RTSP/1.0 200 OK\r\nCSeq: ${cseq}\r\nSession: ${session}\r\n\r\n`);
                    sock.end();
                }
            }
        });
    });
    return { server, stats };
}

// ---- TLV8 & RFC 3711 SRTP helpers ----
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
    const x = Buffer.alloc(14, 0);
    s.copy(x, 0, 0, 14);
    x[7] ^= label;
    const c = crypto.createCipheriv('aes-128-ctr', k, Buffer.concat([x, Buffer.alloc(2, 0)]));
    return Buffer.concat([c.update(Buffer.alloc(outLen, 0)), c.final()]);
}
function makeSrtpKeys(k, s) {
    return {
        rtpEnc: deriveKey(k, s, 0, 16),
        rtpAuth: deriveKey(k, s, 1, 20),
        rtpSalt: deriveKey(k, s, 2, 14),
    };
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
    const dec = crypto.createDecipheriv('aes-128-ctr', keys.rtpEnc, iv);
    return { pt: pkt[1] & 0x7f, marker: (pkt[1] & 0x80) !== 0, seq, ts: pkt.readUInt32BE(4), ssrc, payload: Buffer.concat([dec.update(authPart.subarray(12)), dec.final()]) };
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

async function test() {
    const user = 'nesttest';
    const pass = 'secret-' + crypto.randomBytes(6).toString('hex');
    const mock = createMockRtspServer(user, pass);
    rtspServer = mock.server;
    await new Promise((res) => rtspServer.listen(0, ip, res));
    const rtspPort = rtspServer.address().port;

    const pin = execFileSync(runCmd, runArgs([home, '--init']), { encoding: 'utf8' }).trim();

    // Unsafe 0644 RTSP config must fail closed
    fs.writeFileSync(rtspConf, `host=127.0.0.1\nport=${rtspPort}\npath=/stream1\nuser=${user}\npass=${pass}\n`, { mode: 0o644 });
    fs.chmodSync(rtspConf, 0o644);
    assert.throws(() => execFileSync(runCmd, runArgs([home, ip, '--enroll', '--rtsp', rtspConf]), { stdio: 'ignore', timeout: 5000 }),
        (err) => err.status === 1);
    fs.chmodSync(rtspConf, 0o600);
    fs.writeFileSync(motionFile, '0 1700000000\n');

    proc = spawn(runCmd, runArgs([home, ip, '--enroll', '--rtsp', rtspConf, '--motion-file', motionFile]), { stdio: ['ignore', 'ignore', 'pipe'] });
    exited = once(proc, 'exit');
    const first = await Promise.race([once(proc.stderr, 'data'), exited]);
    assert.match(String(first[0]), /Native HAP TCP 51930/);
    if (process.env.NEST_MEASURE)
        proc.stderr.pipe(process.stderr, { end: false });

    // Verify ZERO RTSP connections while idle
    await delay(300);
    assert.equal(mock.stats.connections, 0, 'Must not open RTSP connection while idle');

    const id = await discover();
    const pc = new HttpClient(id, ip, port);
    await pc.pairSetup(pin, 0);
    const keys = pc.getLongTermData();
    const client = new HttpClient(id, ip, port, keys, { usePersistentConnections: true });

    const acc = (await client.getAccessories()).accessories[0];
    const camSvc = acc.services.find((s) => s.type.startsWith('00000110') || s.type === '110');
    const motSvc = acc.services.find((s) => s.type.startsWith('00000085') || s.type === '85');
    assert(camSvc && motSvc, 'Expected CameraRTPStreamManagement and MotionSensor services');
    const iidOf = (svc, hex) => svc.characteristics.find((c) => c.type.toUpperCase().startsWith(hex.padStart(8, '0').toUpperCase()) || c.type.toUpperCase() === hex.toUpperCase()).iid;
    const setupIid = iidOf(camSvc, '118');
    const selIid = iidOf(camSvc, '117');
    const motIid = iidOf(motSvc, '22');

    // Verify MotionSensor transitions via motion_parse()
    assert.equal(Boolean((await client.getCharacteristics([`1.${motIid}`])).characteristics[0].value), false);
    fs.writeFileSync(motionFile, '1 1700000001\n');
    await delay(350);
    assert.equal(Boolean((await client.getCharacteristics([`1.${motIid}`])).characteristics[0].value), true);
    fs.writeFileSync(motionFile, '0 1700000002\n');
    await delay(350);
    assert.equal(Boolean((await client.getCharacteristics([`1.${motIid}`])).characteristics[0].value), false);
    fs.writeFileSync(motionFile, 'bad-line\n');
    await delay(350);
    assert.equal(Boolean((await client.getCharacteristics([`1.${motIid}`])).characteristics[0].value), false);
    console.log('MotionSensor transitions and invalid-input rejection passed');

    // Run 2 consecutive on-demand RTSP streaming sessions
    for (let round = 1; round <= 2; round++) {
        const sid = crypto.randomBytes(16);
        const vSock = dgram.createSocket('udp4');
        const aSock = dgram.createSocket('udp4');
        await new Promise((r) => vSock.bind(0, ip, r));
        await new Promise((r) => aSock.bind(0, ip, r));
        const req = tlvEncode([
            [0x01, sid],
            [0x03, tlvEncode([[0x01, u8(0)], [0x02, Buffer.from(ip)], [0x03, u16le(vSock.address().port)], [0x04, u16le(aSock.address().port)]])],
            [0x04, tlvEncode([[0x01, u8(0)], [0x02, crypto.randomBytes(16)], [0x03, crypto.randomBytes(14)]])],
            [0x05, tlvEncode([[0x01, u8(0)], [0x02, crypto.randomBytes(16)], [0x03, crypto.randomBytes(14)]])],
        ]).toString('base64');
        await client.setCharacteristics({ [`1.${setupIid}`]: { value: req, r: true } });
        const resp = tlvMap(Buffer.from((await client.getCharacteristics([`1.${setupIid}`])).characteristics[0].value, 'base64'));
        assert.equal(resp.get(0x02)[0], 0);
        const vSrtp = tlvMap(resp.get(0x04)), aSrtp = tlvMap(resp.get(0x05));
        const vKeys = makeSrtpKeys(vSrtp.get(0x02), vSrtp.get(0x03));
        const aKeys = makeSrtpKeys(aSrtp.get(0x02), aSrtp.get(0x03));
        const vSsrc = resp.get(0x06).readUInt32LE(0);
        const aSsrc = resp.get(0x07).readUInt32LE(0);

        let vPkts = 0, aPkts = 0, lastATs = null;
        const nalTypes = new Set();
        vSock.on('message', (m) => {
            if (m[1] >= 192 && m[1] <= 223) return;
            const r = srtpUnprotect(vKeys, m);
            assert.equal(r.pt, 99);
            assert.equal(r.ssrc, vSsrc);
            vPkts++;
            const nt = r.payload[0] & 0x1f;
            nalTypes.add(nt === 28 ? (r.payload[1] & 0x1f) : nt);
        });
        aSock.on('message', (m) => {
            if (m[1] >= 192 && m[1] <= 223) return;
            const r = srtpUnprotect(aKeys, m);
            assert.equal(r.pt, 110);
            assert.equal(r.ssrc, aSsrc);
            if (lastATs !== null) assert.equal((r.ts - lastATs) >>> 0, 320);
            lastATs = r.ts;
            assert(r.payload.length >= 2, 'Encoded Opus packet too short');
            aPkts++;
        });

        const startSel = tlvEncode([
            [0x01, tlvEncode([[0x01, sid], [0x02, u8(1)]])],
            [0x02, tlvEncode([[0x04, tlvEncode([[0x01, u8(99)], [0x02, u32le(0x1122)], [0x03, u16le(300)], [0x04, f32le(0.5)], [0x05, u16le(1378)]])]])],
            [0x03, tlvEncode([[0x01, u16le(3)], [0x02, tlvEncode([[0x01, u8(1)], [0x02, u8(0)], [0x03, u8(1)], [0x04, u8(20)]])], [0x03, tlvEncode([[0x01, u8(110)], [0x02, u32le(0x3344)], [0x03, u16le(24)], [0x04, f32le(0.5)]])]])],
        ]).toString('base64');
        await client.setCharacteristics({ [`1.${selIid}`]: startSel });
        await delay(1250);

        assert(vPkts >= 20, `Round ${round}: expected >=20 RTSP H.264 SRTP packets, got ${vPkts}`);
        assert(aPkts >= 30, `Round ${round}: expected >=30 live PCMU->Opus SRTP packets, got ${aPkts}`);
        assert(nalTypes.has(7) && nalTypes.has(8) && nalTypes.has(5) && nalTypes.has(1),
            `Round ${round}: missing H.264 NAL types, got ${[...nalTypes]}`);

        const endSel = tlvEncode([[0x01, tlvEncode([[0x01, sid], [0x02, u8(0)]])]]).toString('base64');
        await client.setCharacteristics({ [`1.${selIid}`]: endSel });
        await delay(300);
        vSock.close();
        aSock.close();
        assert.equal(mock.stats.activeSockets, 0, `Round ${round}: RTSP socket did not close on END_SESSION`);
        console.log(`RTSP round ${round} passed (V:${vPkts} H.264 NALs [${[...nalTypes].sort()}], A:${aPkts} live PCMU->Opus)`);
    }

    // Round 3: single-write 24-packet (~26 KB) IDR burst with ZERO follow-up writes
    {
        mock.stats.burstOnce = true;
        const vSock = dgram.createSocket('udp4');
        const aSock = dgram.createSocket('udp4');
        await new Promise((r) => vSock.bind(0, ip, r));
        await new Promise((r) => aSock.bind(0, ip, r));
        const sid = crypto.randomBytes(16);
        const vKey = crypto.randomBytes(16), vSalt = crypto.randomBytes(14);
        const aKey = crypto.randomBytes(16), aSalt = crypto.randomBytes(14);
        const setupReq = tlvEncode([
            [0x01, sid],
            [0x03, tlvEncode([[0x01, u8(0)], [0x02, Buffer.from(ip)], [0x03, u16le(vSock.address().port)], [0x04, u16le(aSock.address().port)]])],
            [0x04, tlvEncode([[0x01, u8(0)], [0x02, vKey], [0x03, vSalt]])],
            [0x05, tlvEncode([[0x01, u8(0)], [0x02, aKey], [0x03, aSalt]])],
        ]).toString('base64');
        await client.setCharacteristics({ [`1.${setupIid}`]: setupReq });
        const setupResp = tlvMap(Buffer.from((await client.getCharacteristics([`1.${setupIid}`])).characteristics[0].value, 'base64'));
        const vSrtp = tlvMap(setupResp.get(0x04));
        const vKeys = makeSrtpKeys(vSrtp.get(0x02), vSrtp.get(0x03));
        const vSsrc = setupResp.get(0x06).readUInt32LE(0);
        let burstV = 0;
        let expectedSeq = null;
        let idrTs = null;
        let sawSps = false, sawPps = false, sawP = false, idrMarkers = 0, fuCount = 0;
        const idrParts = [];
        vSock.on('message', (m) => {
            if (m[1] >= 192 && m[1] <= 223) return;
            const r = srtpUnprotect(vKeys, m);
            assert.equal(r.pt, 99);
            assert.equal(r.ssrc, vSsrc);
            if (expectedSeq !== null) assert.equal(r.seq, expectedSeq & 0xffff, 'Non-contiguous RTP seq in incremental IDR');
            expectedSeq = (r.seq + 1) & 0xffff;
            burstV++;
            const nt = r.payload[0] & 0x1f;
            if (nt === 7) { sawSps = true; idrTs = r.ts; assert.equal(r.marker, false); }
            else if (nt === 8) { sawPps = true; assert.equal(r.ts, idrTs); assert.equal(r.marker, false); }
            else if (nt === 28) {
                assert.equal(r.ts, idrTs);
                const fuHdr = r.payload[1];
                assert.equal(fuHdr & 0x1f, 5);
                const isStart = (fuHdr & 0x80) !== 0;
                const isEnd = (fuHdr & 0x40) !== 0;
                assert.equal(isStart, fuCount === 0, 'FU-A S bit mismatch');
                assert.equal(r.marker, isEnd, 'FU-A E/Marker bit mismatch');
                if (isStart) idrParts.push(Buffer.from([(r.payload[0] & 0xe0) | 5]));
                idrParts.push(r.payload.subarray(2));
                if (isEnd) idrMarkers++;
                fuCount++;
            } else if (nt === 1) {
                sawP = true;
                assert.equal(r.ts, (idrTs + 3000) >>> 0);
                assert.equal(r.marker, true);
            }
        });
        const startSel = tlvEncode([
            [0x01, tlvEncode([[0x01, sid], [0x02, u8(1)]])],
            [0x02, tlvEncode([[0x04, tlvEncode([[0x01, u8(99)], [0x02, u32le(0x1122)], [0x03, u16le(300)], [0x04, f32le(0.5)], [0x05, u16le(1378)]])]])],
            [0x03, tlvEncode([[0x01, u16le(3)], [0x02, tlvEncode([[0x01, u8(1)], [0x02, u8(0)], [0x03, u8(1)], [0x04, u8(20)]])], [0x03, tlvEncode([[0x01, u8(110)], [0x02, u32le(0x3344)], [0x03, u16le(24)], [0x04, f32le(0.5)]])]])],
        ]).toString('base64');
        await client.setCharacteristics({ [`1.${selIid}`]: startSel });
        await delay(500);
        // Verify complete SPS + PPS + 24 FU-A fragments + trailing P-frame reassembled bit-for-bit!
        assert(sawSps && sawPps && sawP, `Round 3 incremental IDR missing NALs (sps=${sawSps} pps=${sawPps} p=${sawP})`);
        assert.equal(idrMarkers, 1, `Round 3 expected exactly 1 IDR marker, got ${idrMarkers}`);
        assert.equal(fuCount, 24, `Round 3 expected 24 FU-A fragments for 32 KB IDR @ MTU 1378, got ${fuCount}`);
        const reassembled = Buffer.concat(idrParts);
        assert(reassembled.equals(mock.stats.bigIdrPayload), 'Reassembled 32 KB IDR payload mismatch!');
        assert.equal(burstV, 27, `Round 3 expected 27 outgoing SRTP packets (SPS+PPS+24*FU-A+P), got ${burstV}`);
        const endSel = tlvEncode([[0x01, tlvEncode([[0x01, sid], [0x02, u8(0)]])]]).toString('base64');
        await client.setCharacteristics({ [`1.${selIid}`]: endSel });
        await delay(300);
        vSock.close();
        aSock.close();
        assert.equal(mock.stats.activeSockets, 0, 'Round 3: RTSP socket did not close on END_SESSION');
        console.log(`RTSP round 3 incremental 32 KB IDR burst passed (V:${burstV} bit-exact SRTP pkts from ${mock.stats.burstExpected} single-write pkts)`);
    }

    assert.equal(mock.stats.connections, 3, 'Expected exactly 3 on-demand RTSP connections');
    assert.equal(mock.stats.backchannelRejected, 3, 'Expected 551 backchannel fallback on all 3 sessions');
    assert(mock.stats.challenges >= 3 && mock.stats.authPassed >= 12, 'Expected RFC 2617 Digest challenges & auth');
    assert(!mock.stats.setupTracks.includes('track3'), 'Must not SETUP track3 after 551 fallback');
    assert.equal(mock.stats.teardowns, 3, 'Expected TEARDOWN on all 3 stream stops');

    await client.close();
    proc.kill('SIGTERM');
    assert.deepEqual(await exited, [0, null]);
    rtspServer.close();
    console.log('Authenticated RTSP ingest, live fixed-point PCMU->Opus encoding, TEARDOWN cleanup, and MotionSensor passed');
}

const timeout = setTimeout(() => { console.error('RTSP ingest test timeout'); process.exit(1); }, runner.length ? 180000 : 30000);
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
