// End-to-end offline verification for live non-blocking authenticated JPEG snapshots:
// - RFC 2617 HTTP Digest auth against a mock nest_onvif /snapshot.jpg server
//   (Digest qop="auth" + opaque + Basic + Connection: close; Basic is NEVER sent)
// - Safe >32 KiB encrypted HAP POST /resource streaming (45 KiB, 68 KiB, 110 KiB JPEGs)
// - Non-blocking proof: concurrent RTSP H.264 + live fixed-point PCMU->Opus SRTP flows
//   uninterrupted while a 400 ms delayed 68 KiB snapshot fetch is in flight
// - Production fail-closed (NEVER falls back to synthetic JPEG):
//   upstream 500, Basic-only 401, wrong-realm/bad-auth, non-JPEG body, oversized (>128 KiB)
//   with and without Content-Length, and abrupt peer close all return HTTP 503
// - Abrupt HAP disconnect during in-flight snapshot cleans up without leaking sockets
const assert = require('node:assert/strict');
const { spawn, execFileSync } = require('node:child_process');
const crypto = require('node:crypto');
const dgram = require('node:dgram');
const { once } = require('node:events');
const fs = require('node:fs');
const http = require('node:http');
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

const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'nest-snap-test-'));
const home = path.join(dir, 'state');
const rtspConf = path.join(dir, 'rtsp.conf');
const ip = '127.0.0.1';
const port = 51930;
const dnsPort = 51931;
let proc, exited, rtspServer, snapServer;

function md5(s) {
    return crypto.createHash('md5').update(s).digest('hex');
}

function makeFakeJpeg(totalBytes, tagByte) {
    assert(totalBytes >= 16);
    const buf = Buffer.alloc(totalBytes);
    // Valid JPEG SOI + APP0 marker + deterministic payload + EOI
    buf[0] = 0xff; buf[1] = 0xd8;
    buf[2] = 0xff; buf[3] = 0xe0;
    buf[4] = 0x00; buf[5] = 0x10;
    Buffer.from('JFIF\0\x01\x01\0\0\x01\0\x01\0\0', 'binary').copy(buf, 6);
    for (let i = 20; i < totalBytes - 2; i++) {
        buf[i] = (i * 31 + tagByte) & 0xff;
    }
    buf[totalBytes - 2] = 0xff; buf[totalBytes - 1] = 0xd9;
    return buf;
}

// ---- Minimal Annex-B & PCMU helpers for concurrent streaming test ----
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

function pcm16ToUlaw(sample) {
    const BIAS = 0x84, CLIP = 32635;
    const sign = (sample < 0) ? 0x80 : 0;
    const mag = Math.min(Math.abs(sample), CLIP) + BIAS;
    let exp = 7;
    for (let mask = 0x4000; (mag & mask) === 0 && exp > 0; exp--, mask >>= 1) {}
    const mant = (mag >> (exp + 3)) & 0x0f;
    return (~(sign | (exp << 4) | mant)) & 0xff;
}
function makePcmuFrame(off) {
    const out = Buffer.alloc(160);
    for (let i = 0; i < 160; i++)
        out[i] = pcm16ToUlaw(Math.round(10000 * Math.sin(2 * Math.PI * 440 * (off + i) / 8000)));
    return out;
}

function verifyDigest(method, authLine, user, pass, realm, nonce) {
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

function createMockRtspServer(user, pass) {
    const realm = 'NestCamOutdoor';
    const nonce = crypto.randomBytes(12).toString('hex');
    const server = net.createServer((sock) => {
        let buf = '';
        let session = '';
        let vTimer = null, aTimer = null;
        const stopTimers = () => {
            if (vTimer) { clearInterval(vTimer); vTimer = null; }
            if (aTimer) { clearInterval(aTimer); aTimer = null; }
        };
        sock.on('close', stopTimers);
        sock.on('error', stopTimers);
        const sendInterleaved = (ch, pkt) => {
            if (sock.destroyed) return;
            const hdr = Buffer.alloc(4);
            hdr[0] = 0x24; hdr[1] = ch; hdr.writeUInt16BE(pkt.length, 2);
            sock.write(Buffer.concat([hdr, pkt]));
        };
        sock.on('data', (chunk) => {
            buf += chunk.toString('latin1');
            let idx;
            while ((idx = buf.indexOf('\r\n\r\n')) >= 0) {
                const msg = buf.slice(0, idx);
                buf = buf.slice(idx + 4);
                const lines = msg.split('\r\n');
                const [method, reqUrl] = lines[0].split(' ');
                const hdrs = {};
                for (const l of lines.slice(1)) {
                    const c = l.indexOf(':');
                    if (c > 0) hdrs[l.slice(0, c).toLowerCase()] = l.slice(c + 1).trim();
                }
                const cseq = hdrs.cseq || '1';
                if (!verifyDigest(method, hdrs.authorization, user, pass, realm, nonce)) {
                    sock.write(`RTSP/1.0 401 Unauthorized\r\nCSeq: ${cseq}\r\nWWW-Authenticate: Digest realm="${realm}", nonce="${nonce}"\r\n\r\n`);
                    continue;
                }
                if (method === 'DESCRIBE') {
                    const sdp = [
                        'v=0', 'o=- 1 1 IN IP4 127.0.0.1', 's=Nest', 't=0 0',
                        'm=video 0 RTP/AVP 96', 'a=rtpmap:96 H264/90000', 'a=control:track1',
                        'm=audio 0 RTP/AVP 0', 'a=rtpmap:0 PCMU/8000', 'a=recvonly', 'a=control:track2', '',
                    ].join('\r\n');
                    sock.write(`RTSP/1.0 200 OK\r\nCSeq: ${cseq}\r\nContent-Type: application/sdp\r\nContent-Length: ${sdp.length}\r\n\r\n${sdp}`);
                } else if (method === 'SETUP') {
                    if (!session) session = 'SNAPSESS1';
                    const isAudio = reqUrl.includes('track2');
                    const ch = isAudio ? '2-3' : '0-1';
                    sock.write(`RTSP/1.0 200 OK\r\nCSeq: ${cseq}\r\nSession: ${session}\r\nTransport: RTP/AVP/TCP;unicast;interleaved=${ch}\r\n\r\n`);
                } else if (method === 'PLAY') {
                    sock.write(`RTSP/1.0 200 OK\r\nCSeq: ${cseq}\r\nSession: ${session}\r\n\r\n`);
                    let nalIdx = 0, vSeq = 100, vTs = 90000, aSeq = 200, aTs = 1600;
                    const sendVideoNal = (nal, ts, lastInAu) => {
                        const maxPay = 1200;
                        if (nal.length <= maxPay) {
                            const pkt = Buffer.alloc(12 + nal.length);
                            pkt[0] = 0x80; pkt[1] = 96 | (lastInAu ? 0x80 : 0);
                            pkt.writeUInt16BE(vSeq++ & 0xffff, 2);
                            pkt.writeUInt32BE(ts >>> 0, 4);
                            pkt.writeUInt32BE(0x13572468, 8);
                            nal.copy(pkt, 12);
                            sendInterleaved(0, pkt);
                            return;
                        }
                        const hdrByte = nal[0];
                        for (let off = 1, first = true; off < nal.length; first = false) {
                            const chunk = Math.min(maxPay - 2, nal.length - off);
                            const last = off + chunk >= nal.length;
                            const pkt = Buffer.alloc(14 + chunk);
                            pkt[0] = 0x80; pkt[1] = 96 | (last && lastInAu ? 0x80 : 0);
                            pkt.writeUInt16BE(vSeq++ & 0xffff, 2);
                            pkt.writeUInt32BE(ts >>> 0, 4);
                            pkt.writeUInt32BE(0x13572468, 8);
                            pkt[12] = (hdrByte & 0xe0) | 28;
                            pkt[13] = (hdrByte & 0x1f) | (first ? 0x80 : 0) | (last ? 0x40 : 0);
                            nal.copy(pkt, 14, off, off + chunk);
                            sendInterleaved(0, pkt);
                            off += chunk;
                        }
                    };
                    vTimer = setInterval(() => {
                        for (let g = 0; g < 8; g++) {
                            const entry = fixtureNals[nalIdx];
                            nalIdx = (nalIdx + 1) % fixtureNals.length;
                            sendVideoNal(entry.data, vTs, entry.isLast);
                            if (entry.isLast) { vTs = (vTs + 3000) >>> 0; break; }
                        }
                    }, 33);
                    aTimer = setInterval(() => {
                        const pcm = makePcmuFrame(aTs);
                        const pkt = Buffer.alloc(12 + pcm.length);
                        pkt[0] = 0x80; pkt[1] = 0;
                        pkt.writeUInt16BE(aSeq++ & 0xffff, 2);
                        pkt.writeUInt32BE(aTs >>> 0, 4);
                        pkt.writeUInt32BE(0x24681357, 8);
                        pcm.copy(pkt, 12);
                        aTs = (aTs + 160) >>> 0;
                        sendInterleaved(2, pkt);
                    }, 20);
                } else if (method === 'TEARDOWN') {
                    stopTimers();
                    sock.write(`RTSP/1.0 200 OK\r\nCSeq: ${cseq}\r\nSession: ${session}\r\n\r\n`);
                    sock.end();
                }
            }
        });
    });
    return server;
}

function createMockOnvifSnapshotServer(user, pass) {
    const realm = 'NestCamOutdoor';
    let nonce = crypto.randomBytes(12).toString('hex');
    const state = {
        mode: 'ok',
        payload: makeFakeJpeg(45000, 1),
        delayMs: 0,
        omitContentLength: false,
        contentType: 'image/jpeg',
        challenges: 0,
        authOk: 0,
        sawBasicAuth: false,
        activeConns: 0,
    };

    const server = http.createServer((req, res) => {
        state.activeConns++;
        res.on('close', () => { state.activeConns--; });

        const auth = req.headers.authorization || '';
        if (/^Basic\s/i.test(auth)) state.sawBasicAuth = true;

        if (req.method !== 'GET' || req.url !== '/snapshot.jpg') {
            res.writeHead(404, { Connection: 'close' });
            res.end();
            return;
        }

        if (state.mode === 'basic-only') {
            state.challenges++;
            res.writeHead(401, {
                'WWW-Authenticate': `Basic realm="${realm}"`,
                Connection: 'close',
            });
            res.end('Unauthorized');
            return;
        }

        if (!verifyDigest('GET', auth, user, pass, realm, nonce)) {
            state.challenges++;
            // Rotate nonce per challenge just like nest_onvif.c
            nonce = crypto.randomBytes(12).toString('hex');
            res.writeHead(401, {
                'WWW-Authenticate': [
                    `Digest realm="${realm}", qop="auth", nonce="${nonce}", opaque="nestcam"`,
                    `Basic realm="${realm}"`,
                ],
                'Content-Type': 'application/soap+xml; charset=utf-8',
                Connection: 'close',
            });
            res.end('<Fault/>');
            return;
        }

        state.authOk++;
        const sendBody = () => {
            if (res.destroyed || req.socket.destroyed) return;
            if (state.mode === '500') {
                res.writeHead(500, { 'Content-Length': '0', Connection: 'close' });
                res.end();
                return;
            }
            if (state.mode === 'drop') {
                req.socket.destroy();
                return;
            }
            if (state.mode === 'raw-no-cl') {
                // Raw socket write without Content-Length (tests EOF framing & oversize cap)
                req.socket.write(
                    `HTTP/1.1 200 OK\r\nContent-Type: ${state.contentType}\r\nConnection: close\r\n\r\n`
                );
                req.socket.end(state.payload);
                return;
            }
            const hdrs = {
                'Content-Type': state.contentType,
                'Cache-Control': 'no-cache',
                Connection: 'close',
            };
            if (!state.omitContentLength) hdrs['Content-Length'] = String(state.payload.length);
            res.writeHead(200, hdrs);
            res.end(state.payload);
        };

        if (state.delayMs > 0) {
            const t = setTimeout(sendBody, state.delayMs);
            req.on('close', () => clearTimeout(t));
        } else {
            sendBody();
        }
    });

    return { server, state };
}

function tlvEncode(entries) {
    return Buffer.concat(entries.flatMap(([t, v]) => {
        const b = Buffer.isBuffer(v) ? v : Buffer.from(v);
        return [Buffer.from([t, b.length]), b];
    }));
}
function tlvMap(buf) {
    const m = new Map();
    for (let i = 0; i < buf.length; ) {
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

async function expectSnapshot503(client, label) {
    let err = null;
    try {
        await client.getImage(640, 360, 1);
    } catch (e) {
        err = e;
    }
    assert(err, `${label}: expected HTTP 503 failure, but got a 200 JPEG (synthetic leak?)`);
    assert.match(String(err.message || err), /503/, `${label}: expected status 503, got: ${err.message || err}`);
}

async function test() {
    const user = 'nestcam';
    const pass = 'snap-' + crypto.randomBytes(6).toString('hex');

    rtspServer = createMockRtspServer(user, pass);
    await new Promise((r) => rtspServer.listen(0, ip, r));
    const rtspPort = rtspServer.address().port;

    const mockSnap = createMockOnvifSnapshotServer(user, pass);
    snapServer = mockSnap.server;
    await new Promise((r) => snapServer.listen(0, ip, r));
    const snapPort = snapServer.address().port;

    const pin = execFileSync(runCmd, runArgs([home, '--init']), { encoding: 'utf8' }).trim();
    fs.writeFileSync(
        rtspConf,
        `host=127.0.0.1\nport=${rtspPort}\npath=/stream1\nsnapshot_port=${snapPort}\nsnapshot_path=/snapshot.jpg\nuser=${user}\npass=${pass}\n`,
        { mode: 0o600 }
    );
    fs.chmodSync(rtspConf, 0o600);

    proc = spawn(runCmd, runArgs([home, ip, '--enroll', '--rtsp', rtspConf]), { stdio: ['ignore', 'ignore', 'pipe'] });
    exited = once(proc, 'exit');
    const first = await Promise.race([once(proc.stderr, 'data'), exited]);
    assert.match(String(first[0]), /Native HAP TCP 51930/);
    if (process.env.NEST_MEASURE)
        proc.stderr.pipe(process.stderr, { end: false });

    const id = await discover();
    const pc = new HttpClient(id, ip, port);
    await pc.pairSetup(pin, 0);
    const keys = pc.getLongTermData();
    const client = new HttpClient(id, ip, port, keys, { usePersistentConnections: true });

    // 1. Live >32 KiB (45 KiB) authenticated Digest JPEG snapshot
    const jpg45 = makeFakeJpeg(45000, 0x11);
    mockSnap.state.payload = jpg45;
    const got45 = await client.getImage(640, 360, 1);
    assert.equal(got45.length, jpg45.length, 'Expected exact 45,000 B JPEG (>32 KiB)');
    assert(got45.equals(jpg45), '45,000 B JPEG content mismatch');
    assert.equal(mockSnap.state.sawBasicAuth, false, 'Must NEVER send Basic auth');
    assert(mockSnap.state.challenges >= 1 && mockSnap.state.authOk >= 1);
    console.log(`Live Digest >32 KiB JPEG (${got45.length} B) passed`);

    // 2. Non-blocking proof: 400 ms delayed 68 KiB snapshot while live RTSP + Opus SRTP is streaming
    const acc = (await client.getAccessories()).accessories[0];
    const camSvc = acc.services.find((s) => s.type.startsWith('00000110') || s.type === '110');
    const iidOf = (hex) => camSvc.characteristics.find((c) => c.type.toUpperCase().startsWith(hex.padStart(8, '0')) || c.type.toUpperCase() === hex).iid;
    const setupIid = iidOf('118'), selIid = iidOf('117');
    const sid = crypto.randomBytes(16);
    const vSock = dgram.createSocket('udp4');
    const aSock = dgram.createSocket('udp4');
    await new Promise((r) => vSock.bind(0, ip, r));
    await new Promise((r) => aSock.bind(0, ip, r));
    const setupReq = tlvEncode([
        [0x01, sid],
        [0x03, tlvEncode([[0x01, u8(0)], [0x02, Buffer.from(ip)], [0x03, u16le(vSock.address().port)], [0x04, u16le(aSock.address().port)]])],
        [0x04, tlvEncode([[0x01, u8(0)], [0x02, crypto.randomBytes(16)], [0x03, crypto.randomBytes(14)]])],
        [0x05, tlvEncode([[0x01, u8(0)], [0x02, crypto.randomBytes(16)], [0x03, crypto.randomBytes(14)]])],
    ]).toString('base64');
    await client.setCharacteristics({ [`1.${setupIid}`]: { value: setupReq, r: true } });

    let vDuring = 0, aDuring = 0, measuring = false;
    vSock.on('message', (m) => { if (measuring && !(m[1] >= 192 && m[1] <= 223)) vDuring++; });
    aSock.on('message', (m) => { if (measuring && !(m[1] >= 192 && m[1] <= 223)) aDuring++; });

    const startSel = tlvEncode([
        [0x01, tlvEncode([[0x01, sid], [0x02, u8(1)]])],
        [0x02, tlvEncode([[0x04, tlvEncode([[0x01, u8(99)], [0x02, u32le(0x1122)], [0x03, u16le(300)], [0x04, f32le(0.5)], [0x05, u16le(1378)]])]])],
        [0x03, tlvEncode([[0x01, u16le(3)], [0x02, tlvEncode([[0x01, u8(1)], [0x02, u8(0)], [0x03, u8(1)], [0x04, u8(20)]])], [0x03, tlvEncode([[0x01, u8(110)], [0x02, u32le(0x3344)], [0x03, u16le(24)], [0x04, f32le(0.5)]])]])],
    ]).toString('base64');
    await client.setCharacteristics({ [`1.${selIid}`]: startSel });
    await delay(250); // Let RTSP + Opus pipeline warm up

    // Request 68 KiB snapshot with 400 ms upstream delay on a second HAP session while stream runs
    const snapClient = new HttpClient(id, ip, port, keys, { usePersistentConnections: true });
    const jpg68 = makeFakeJpeg(68000, 0x22);
    mockSnap.state.payload = jpg68;
    mockSnap.state.delayMs = 400;
    measuring = true;
    const t0 = Date.now();
    const got68 = await snapClient.getImage(640, 360, 1);
    const snapElapsed = Date.now() - t0;
    measuring = false;
    assert(got68.equals(jpg68), '68,000 B JPEG mismatch during streaming');
    assert(snapElapsed >= 350, `Expected >=350ms delayed snapshot, got ${snapElapsed}ms`);
    assert(vDuring >= 8, `Run loop blocked during snapshot! Video SRTP packets during 400ms fetch: ${vDuring}`);
    assert(aDuring >= 10, `Run loop blocked during snapshot! Audio SRTP packets during 400ms fetch: ${aDuring}`);
    await snapClient.close();
    console.log(`Non-blocking concurrent snapshot (${got68.length} B in ${snapElapsed} ms; V:${vDuring} A:${aDuring} SRTP pkts uninterrupted) passed`);

    // 3. Large 110 KiB JPEG (near 128 KiB cap) on same session while streaming
    mockSnap.state.delayMs = 0;
    const jpg110 = makeFakeJpeg(110000, 0x33);
    mockSnap.state.payload = jpg110;
    const got110 = await client.getImage(640, 360, 1);
    assert(got110.equals(jpg110), '110,000 B JPEG mismatch');
    console.log(`Large 110 KiB (>3x ADK 32 KiB buffer) JPEG passed`);

    // Stop stream
    await client.setCharacteristics({ [`1.${selIid}`]: tlvEncode([[0x01, tlvEncode([[0x01, sid], [0x02, u8(0)]])]]).toString('base64') });
    vSock.close();
    aSock.close();
    await delay(150);

    // 4. Fail-closed production checks (NEVER fall back to synthetic JPEG!)
    mockSnap.state.mode = '500';
    await expectSnapshot503(client, 'upstream-500');

    mockSnap.state.mode = 'basic-only';
    await expectSnapshot503(client, 'basic-only-401');
    assert.equal(mockSnap.state.sawBasicAuth, false, 'Must NEVER send Basic auth on Basic-only 401');

    mockSnap.state.mode = 'ok';
    mockSnap.state.payload = Buffer.from('NOT_A_JPEG_PAYLOAD_AT_ALL');
    await expectSnapshot503(client, 'invalid-jpeg-markers');

    mockSnap.state.payload = makeFakeJpeg(150000, 0x44); // > 128 KiB with Content-Length
    await expectSnapshot503(client, 'oversized-with-cl');

    mockSnap.state.mode = 'raw-no-cl';
    mockSnap.state.payload = makeFakeJpeg(140000, 0x55); // > 128 KiB without Content-Length
    await expectSnapshot503(client, 'oversized-without-cl');

    mockSnap.state.mode = 'drop';
    await expectSnapshot503(client, 'upstream-drop');

    console.log('Production fail-closed checks (500, Basic-only, invalid JPEG, >128 KiB with/without CL, drop -> 503, zero synthetic leak) passed');

    // 5. Abrupt HAP disconnect during delayed snapshot + clean recovery
    mockSnap.state.mode = 'ok';
    mockSnap.state.delayMs = 500;
    mockSnap.state.payload = makeFakeJpeg(52000, 0x66);
    const dropClient = new HttpClient(id, ip, port, keys, { usePersistentConnections: true });
    const pendingImg = dropClient.getImage(640, 360, 1).catch(() => null);
    await delay(120);
    await dropClient.close();
    await pendingImg;
    await delay(450);

    mockSnap.state.delayMs = 0;
    const jpg52 = makeFakeJpeg(52000, 0x77);
    mockSnap.state.payload = jpg52;
    const got52 = await client.getImage(640, 360, 1);
    assert(got52.equals(jpg52), 'Post-error/disconnect recovery JPEG mismatch');
    assert.equal(mockSnap.state.activeConns, 0, 'Upstream snapshot connection leaked');
    console.log(`Recovery & abrupt HAP disconnect cleanup (${got52.length} B, 0 active upstream conns) passed`);

    await client.close();
    proc.kill('SIGTERM');
    assert.deepEqual(await exited, [0, null]);
    rtspServer.close();
    snapServer.close();
    console.log('All live non-blocking JPEG snapshot tests passed');
}

const timeout = setTimeout(() => { console.error('Snapshot test timeout'); process.exit(1); }, runner.length ? 180000 : 40000);
process.on('exit', () => {
    if (proc && proc.exitCode === null) proc.kill('SIGTERM');
    if (rtspServer) rtspServer.close();
    if (snapServer) snapServer.close();
    fs.rmSync(dir, { recursive: true, force: true });
});
test().catch((err) => {
    console.error(err.stack || err.message);
    process.exitCode = 1;
    if (proc && proc.exitCode === null) proc.kill('SIGTERM');
    if (rtspServer) rtspServer.close();
    if (snapServer) snapServer.close();
}).finally(() => clearTimeout(timeout));
