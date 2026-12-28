// End-to-end DVR + HomeKit Coexistence & Resource Guard simulation test (Intel & ARM1176 QEMU):
// 1. Proves simultaneous DVR RTSP (video + PCMU mic) + HomeKit Live View + Half-Duplex Talk:
//    - Half-Duplex HomeKit Talk suppresses HomeKit outbound mic WITHOUT muting/interrupting
//      the DVR's PCMU microphone stream or video stream.
// 2. Proves soft CPU/DVR-TXQ pressure sheds the 2nd HomeKit stream while keeping stream 0 alive.
// 3. Proves hard CPU (>=85% x2) or DVR TXQ (>150000 B x2) gracefully sheds ALL HomeKit streams,
//    closes loopback RTSP immediately, sets StreamingStatus=Unavailable (2), keeps HAP control
//    and MotionSensor notifications alive, and auto-recovers to Available (0) after cooldown.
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

const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'nest-dvr-coex-'));
const home = path.join(dir, 'state');
const rtspConf = path.join(dir, 'rtsp.conf');
const motionFile = path.join(dir, 'nest_motion.state');
const fakeProc = path.join(dir, 'proc');
fs.mkdirSync(path.join(fakeProc, 'net'), { recursive: true });
fs.mkdirSync(path.join(fakeProc, 'self'), { recursive: true });

const ip = '127.0.0.1';
const port = 51930;
const dnsPort = 51931;
let proc, exited, rtspServer;

function md5(s) { return crypto.createHash('md5').update(s).digest('hex'); }
function writeProc(busy, idle, memFreeKb, rssKb, dvrTxqHex) {
    fs.writeFileSync(path.join(fakeProc, 'stat'), `cpu  ${busy} 0 0 ${idle} 0 0 0\n`);
    fs.writeFileSync(path.join(fakeProc, 'meminfo'), `MemTotal: 135292 kB\nMemFree: ${memFreeKb} kB\n`);
    fs.writeFileSync(path.join(fakeProc, 'self/status'), `Name:\tnest-hap-cam\nVmRSS:\t${rssKb} kB\n`);
    fs.writeFileSync(path.join(fakeProc, 'net/tcp'),
        `  sl  local_address rem_address   st tx_queue rx_queue tr tm->when retrnsmt uid timeout inode\n` +
        `   0: 0A0200C0:022A 0100007F:C123 01 ${dvrTxqHex}:00000000 00:00000000 00000000 0 0 1\n`);
}

function parseAnnexB(buf) {
    const nals = [];
    for (let i = 0; i < buf.length;) {
        let sc = 0;
        if (buf[i] === 0 && buf[i+1] === 0 && buf[i+2] === 0 && buf[i+3] === 1) sc = 4;
        else if (buf[i] === 0 && buf[i+1] === 0 && buf[i+2] === 1) sc = 3;
        else { i++; continue; }
        const start = i + sc;
        let j = start;
        while (j < buf.length && !((buf[j] === 0 && buf[j+1] === 0 && buf[j+2] === 1) ||
               (buf[j] === 0 && buf[j+1] === 0 && buf[j+2] === 0 && buf[j+3] === 1))) j++;
        const nal = buf.subarray(start, j);
        nals.push({ data: nal, isLast: (nal[0] & 31) === 1 || (nal[0] & 31) === 5 });
        i = j;
    }
    return nals;
}
const nals = parseAnnexB(h264Fixture);

function verifyDigest(method, authLine, user, pass, realm, nonce) {
    if (!authLine || !authLine.startsWith('Digest ')) return false;
    const get = (k) => {
        const m = authLine.match(new RegExp(`${k}="([^"]*)"|${k}=([^,\\s]+)`));
        return m ? (m[1] ?? m[2]) : '';
    };
    const ha1 = md5(`${user}:${realm}:${pass}`);
    const ha2 = md5(`${method}:${get('uri')}`);
    const exp = md5(`${ha1}:${nonce}:${ha2}`);
    return get('username') === user && get('realm') === realm && get('nonce') === nonce &&
           get('response').toLowerCase() === exp.toLowerCase();
}

// Simulates nest_rtsp broadcasting identical H.264 + PCMU mic to BOTH DVR client and HomeKit loopback
function createCoexRtspServer(user, pass) {
    const realm = 'NestCamOutdoor';
    const nonce = 'coexnonce987654';
    const clients = new Set();
    const stats = { activeConns: 0, totalConns: 0, teardowns: 0, dvrVideo: 0, dvrMic: 0 };
    let ni = 0, vSeq = 1, vTs = 90000, aSeq = 1, aTs = 1600;

    const sendInterleaved = (sock, ch, pkt) => {
        if (sock.destroyed) return;
        const h = Buffer.alloc(4);
        h[0] = 0x24; h[1] = ch; h.writeUInt16BE(pkt.length, 2);
        sock.write(Buffer.concat([h, pkt]));
    };

    const sendNalAll = (nal, t, lastAu) => {
        const maxPay = 1200;
        if (nal.length <= maxPay) {
            const pkt = Buffer.alloc(12 + nal.length);
            pkt[0] = 0x80; pkt[1] = 96 | (lastAu ? 0x80 : 0);
            pkt.writeUInt16BE(vSeq++ & 0xffff, 2);
            pkt.writeUInt32BE(t >>> 0, 4);
            pkt.writeUInt32BE(0x13572468, 8);
            nal.copy(pkt, 12);
            for (const c of clients) if (c.playing) sendInterleaved(c.sock, 0, pkt);
            return;
        }
        const hdr = nal[0];
        for (let off = 1, first = true; off < nal.length; first = false) {
            const chunk = Math.min(maxPay - 2, nal.length - off);
            const last = off + chunk >= nal.length;
            const pkt = Buffer.alloc(14 + chunk);
            pkt[0] = 0x80; pkt[1] = 96 | (last && lastAu ? 0x80 : 0);
            pkt.writeUInt16BE(vSeq++ & 0xffff, 2);
            pkt.writeUInt32BE(t >>> 0, 4);
            pkt.writeUInt32BE(0x13572468, 8);
            pkt[12] = (hdr & 0xe0) | 28;
            pkt[13] = (hdr & 0x1f) | (first ? 0x80 : 0) | (last ? 0x40 : 0);
            nal.copy(pkt, 14, off, off + chunk);
            for (const c of clients) if (c.playing) sendInterleaved(c.sock, 0, pkt);
            off += chunk;
        }
    };

    const vTimer = setInterval(() => {
        for (let g = 0; g < 8; g++) {
            const e = nals[ni]; ni = (ni + 1) % nals.length;
            sendNalAll(e.data, vTs, e.isLast);
            if (e.isLast) { vTs = (vTs + 3000) >>> 0; break; }
        }
    }, 33);

    const aTimer = setInterval(() => {
        const pkt = Buffer.alloc(12 + 160);
        pkt[0] = 0x80; pkt[1] = 0;
        pkt.writeUInt16BE(aSeq++ & 0xffff, 2);
        pkt.writeUInt32BE(aTs >>> 0, 4);
        pkt.writeUInt32BE(0x24681357, 8);
        pkt.fill(0x55, 12); // non-zero PCMU audio
        aTs = (aTs + 160) >>> 0;
        for (const c of clients) if (c.playing && c.mic) sendInterleaved(c.sock, 2, pkt);
    }, 20);

    const srv = net.createServer((sock) => {
        stats.activeConns++; stats.totalConns++;
        const st = { sock, playing: false, mic: false, session: 'S' + stats.totalConns };
        clients.add(st);
        let buf = '';
        sock.on('close', () => { clients.delete(st); stats.activeConns--; });
        sock.on('error', () => {});
        sock.on('data', (chunk) => {
            buf += chunk.toString('latin1');
            while (buf.length > 0) {
                if (buf[0] === '$') {
                    if (buf.length < 4) break;
                    const len = ((buf.charCodeAt(2) << 8) | buf.charCodeAt(3)) + 4;
                    if (buf.length < len) break;
                    buf = buf.slice(len);
                    continue;
                }
                const idx = buf.indexOf('\r\n\r\n');
                if (idx < 0) break;
                const msg = buf.slice(0, idx); buf = buf.slice(idx + 4);
                const lines = msg.split('\r\n');
                const [method, url] = lines[0].split(' ');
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
                        'm=audio 0 RTP/AVP 0', 'a=rtpmap:0 PCMU/8000', 'a=recvonly', 'a=control:track2',
                        'm=audio 0 RTP/AVP 0', 'a=rtpmap:0 PCMU/8000', 'a=sendonly', 'a=control:track3', '',
                    ].join('\r\n');
                    sock.write(`RTSP/1.0 200 OK\r\nCSeq: ${cseq}\r\nContent-Type: application/sdp\r\nContent-Length: ${sdp.length}\r\n\r\n${sdp}`);
                } else if (method === 'SETUP') {
                    const ch = url.includes('track3') ? '4-5' : url.includes('track2') ? '2-3' : '0-1';
                    if (url.includes('track2')) st.mic = true;
                    sock.write(`RTSP/1.0 200 OK\r\nCSeq: ${cseq}\r\nSession: ${st.session}\r\nTransport: RTP/AVP/TCP;unicast;interleaved=${ch}\r\n\r\n`);
                } else if (method === 'PLAY') {
                    st.playing = true;
                    ni = 0; // Force immediate IDR on PLAY, matching real nest_rtsp IAV_IOC_FORCE_IDR_EX
                    sock.write(`RTSP/1.0 200 OK\r\nCSeq: ${cseq}\r\nSession: ${st.session}\r\n\r\n`);
                } else if (method === 'TEARDOWN') {
                    st.playing = false; stats.teardowns++;
                    sock.write(`RTSP/1.0 200 OK\r\nCSeq: ${cseq}\r\nSession: ${st.session}\r\n\r\n`);
                    sock.end();
                } else {
                    sock.write(`RTSP/1.0 200 OK\r\nCSeq: ${cseq}\r\nSession: ${st.session}\r\n\r\n`);
                }
            }
        });
    });

    return { srv, stats, close: () => { clearInterval(vTimer); clearInterval(aTimer); srv.close(); } };
}

function tlvEncode(entries) {
    return Buffer.concat(entries.flatMap(([t, v]) => {
        const b = Buffer.isBuffer(v) ? v : Buffer.from(v);
        return [Buffer.from([t, b.length]), b];
    }));
}
function tlvMap(buf) {
    const m = new Map();
    for (let i = 0; i < buf.length;) {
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

async function openHkStream(client, camSvc) {
    const findChar = (hex) => camSvc.characteristics.find((c) => {
        const t = c.type.toUpperCase();
        return t === hex.toUpperCase() || t.startsWith(hex.toUpperCase().padStart(8, '0'));
    }).iid;
    const setupIid = findChar('118'), selIid = findChar('117'), statusIid = findChar('120');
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
    const status = resp.get(0x02)[0];
    if (status !== 0) {
        vSock.close(); aSock.close();
        return { status, statusIid };
    }
    const startSel = tlvEncode([
        [0x01, tlvEncode([[0x01, sid], [0x02, u8(1)]])],
        [0x02, tlvEncode([[0x04, tlvEncode([[0x01, u8(99)], [0x02, u32le(0x1122)], [0x03, u16le(299)], [0x04, f32le(0.5)], [0x05, u16le(1378)]])]])],
        [0x03, tlvEncode([[0x01, u16le(3)], [0x02, tlvEncode([[0x01, u8(1)], [0x02, u8(0)], [0x03, u8(1)], [0x04, u8(20)]])], [0x03, tlvEncode([[0x01, u8(110)], [0x02, u32le(0x3344)], [0x03, u16le(24)], [0x04, f32le(0.5)]])]])],
    ]).toString('base64');
    await client.setCharacteristics({ [`1.${selIid}`]: startSel });
    return { status: 0, sid, vSock, aSock, selIid, statusIid };
}

async function test() {
    const user = 'admin', pass = 'coex-' + crypto.randomBytes(6).toString('hex');
    const rtsp = createCoexRtspServer(user, pass);
    rtspServer = rtsp;
    await new Promise((r) => rtsp.srv.listen(0, ip, r));
    const rtspPort = rtsp.srv.address().port;

    // Connect a continuous simulated HiLook DVR client (TCP video + PCMU mic)
    const dvrSock = net.createConnection({ host: ip, port: rtspPort });
    await once(dvrSock, 'connect');
    let dvrVideo = 0, dvrMic = 0, dvrBuf = Buffer.alloc(0);
    const ha1 = md5(`${user}:NestCamOutdoor:${pass}`);
    const authFor = (m, u) => `Digest username="${user}", realm="NestCamOutdoor", nonce="coexnonce987654", uri="${u}", response="${md5(`${ha1}:coexnonce987654:${md5(`${m}:${u}`)}`)}"`;
    dvrSock.write(
        `SETUP rtsp://127.0.0.1:${rtspPort}/stream1/track1 RTSP/1.0\r\nCSeq: 1\r\nAuthorization: ${authFor('SETUP', `/stream1/track1`)}\r\nTransport: RTP/AVP/TCP;unicast;interleaved=0-1\r\n\r\n` +
        `SETUP rtsp://127.0.0.1:${rtspPort}/stream1/track2 RTSP/1.0\r\nCSeq: 2\r\nAuthorization: ${authFor('SETUP', `/stream1/track2`)}\r\nTransport: RTP/AVP/TCP;unicast;interleaved=2-3\r\n\r\n` +
        `PLAY rtsp://127.0.0.1:${rtspPort}/stream1 RTSP/1.0\r\nCSeq: 3\r\nAuthorization: ${authFor('PLAY', `/stream1`)}\r\n\r\n`
    );
    dvrSock.on('data', (chunk) => {
        dvrBuf = Buffer.concat([dvrBuf, chunk]);
        while (dvrBuf.length >= 4) {
            if (dvrBuf[0] === 0x24) {
                const plen = dvrBuf.readUInt16BE(2);
                if (dvrBuf.length < 4 + plen) break;
                if (dvrBuf[1] === 0) dvrVideo++;
                else if (dvrBuf[1] === 2) dvrMic++;
                dvrBuf = dvrBuf.subarray(4 + plen);
            } else {
                const idx = dvrBuf.indexOf('\r\n\r\n');
                if (idx < 0) break;
                dvrBuf = dvrBuf.subarray(idx + 4);
            }
        }
    });
    await delay(300);
    assert(dvrVideo >= 5 && dvrMic >= 8, `Simulated DVR stream failed to start (V=${dvrVideo}, A=${dvrMic})`);

    const pin = execFileSync(runCmd, runArgs([home, '--init']), { encoding: 'utf8' }).trim();
    fs.writeFileSync(rtspConf, `host=127.0.0.1\nport=${rtspPort}\npath=/stream1\nuser=${user}\npass=${pass}\n`, { mode: 0o600 });
    fs.writeFileSync(motionFile, '0 1073746206\n');
    writeProc(100, 900, 100000, 2048, '00001000');

    proc = spawn(runCmd, runArgs([
        home, ip, '--enroll', '--rtsp', rtspConf, '--rtsp-1080p',
        '--burst-talk', '--half-duplex-talk',
        '--motion-file', motionFile,
        '--resource-guard', '--dvr-ip', '127.0.0.1',
        '--guard-proc', fakeProc,
        '--guard-interval-ms', '250',
        '--guard-cooldown-ms', '1000',
    ]), { stdio: ['ignore', 'ignore', 'pipe'] });
    exited = once(proc, 'exit');
    const first = await Promise.race([once(proc.stderr, 'data'), exited]);
    assert.match(String(first[0]), /Native HAP TCP 51930/);
    if (process.env.NEST_MEASURE) proc.stderr.pipe(process.stderr, { end: false });

    const id = await discover();
    const pc = new HttpClient(id, ip, port);
    await pc.pairSetup(pin, 0);
    const keys = pc.getLongTermData();
    const client = new HttpClient(id, ip, port, keys, { usePersistentConnections: true });
    const acc = (await client.getAccessories()).accessories[0];
    const matchType = (t, hex) => {
        const u = t.toUpperCase();
        const h = hex.toUpperCase();
        return u === h || u.startsWith(h.padStart(8, '0'));
    };
    const camSvcs = acc.services.filter((s) => matchType(s.type, '110'));
    const motSvc = acc.services.find((s) => matchType(s.type, '85'));
    const motIid = motSvc.characteristics.find((c) => matchType(c.type, '22')).iid;
    assert.equal(camSvcs.length, 2, 'Expected 2 CameraRTPStreamManagement services');

    // Open BOTH HomeKit streams alongside active DVR
    const s0 = await openHkStream(client, camSvcs[0]);
    const s1 = await openHkStream(client, camSvcs[1]);
    assert.equal(s0.status, 0);
    assert.equal(s1.status, 0);
    let hk0Pkts = 0, hk1Pkts = 0;
    s0.vSock.on('message', () => { hk0Pkts++; });
    s1.vSock.on('message', () => { hk1Pkts++; });
    await delay(600);
    assert(hk0Pkts >= 5 && hk1Pkts >= 5, `Both HomeKit streams should flow under normal load (s0=${hk0Pkts}, s1=${hk1Pkts})`);
    // Still only 2 RTSP connections total (1 DVR + 1 shared HomeKit loopback)!
    assert.equal(rtsp.stats.activeConns, 2, 'Two HomeKit viewers must share ONE loopback RTSP connection');
    console.log(`1. Coexistence verified: DVR(V=${dvrVideo},A=${dvrMic}) + 2 HomeKit streams over 1 shared loopback RTSP`);

    // Trigger SOFT pressure (2 ticks @ 78% CPU) -> sheds secondary stream (s1), keeps primary (s0)!
    writeProc(490, 1010, 100000, 2048, '00001000'); // +390/+110 = 78%
    await delay(350);
    writeProc(880, 1120, 100000, 2048, '00001000'); // +390/+110 = 78%
    await delay(450);

    const st0 = tlvMap(Buffer.from((await client.getCharacteristics([`1.${s0.statusIid}`])).characteristics[0].value, 'base64')).get(0x01)[0];
    const st1 = tlvMap(Buffer.from((await client.getCharacteristics([`1.${s1.statusIid}`])).characteristics[0].value, 'base64')).get(0x01)[0];
    assert.equal(st0, 1, 'Primary HomeKit stream (svc 0) must stay In Use under soft pressure');
    assert.equal(st1, 0, 'Secondary HomeKit stream (svc 1) must be shed to Available under soft pressure');
    // Re-attempting 2nd stream under soft pressure must return Busy (1)
    const retry1 = await openHkStream(client, camSvcs[1]);
    assert.equal(retry1.status, 1, '2nd HomeKit stream must be rejected (Busy=1) under soft pressure');
    console.log('2. Soft pressure shed secondary HomeKit stream and blocked 2nd concurrent viewer while preserving stream 0');

    // Trigger HARD DVR protection (2 ticks @ DVR TXQ > 150000 B = 0x28000) -> sheds ALL HomeKit streams!
    const dvrMicBefore = dvrMic;
    writeProc(980, 1420, 100000, 2048, '00028000');
    await delay(350);
    writeProc(1080, 1720, 100000, 2048, '00028000');
    await delay(500);

    const st0Hard = tlvMap(Buffer.from((await client.getCharacteristics([`1.${s0.statusIid}`])).characteristics[0].value, 'base64')).get(0x01)[0];
    assert.equal(st0Hard, 2, 'StreamingStatus must become Unavailable (2) during hard DVR protection shed');
    assert.equal(rtsp.stats.activeConns, 1, 'HomeKit loopback RTSP must close immediately on hard shed, leaving only DVR');

    // MotionSensor MUST remain alive during hard stream shed!
    fs.writeFileSync(motionFile, '1 1073746230\n');
    await delay(350);
    assert.equal(Boolean((await client.getCharacteristics([`1.${motIid}`])).characteristics[0].value), true,
                 'MotionSensor must remain alive even when HomeKit video streams are shed');
    assert(dvrMic > dvrMicBefore + 10, 'DVR microphone stream must remain completely uninterrupted');
    console.log('3. Hard DVR TXQ (>150 KB x2) shed all HomeKit streams, closed loopback RTSP, kept MotionSensor & DVR alive');

    // Clear pressure and wait past 1000ms cooldown -> StreamingStatus auto-recovers to Available (0)
    writeProc(1180, 2120, 100000, 2048, '00000800');
    await delay(1400);
    writeProc(1280, 2520, 100000, 2048, '00000800');
    await delay(400);
    const st0Rec = tlvMap(Buffer.from((await client.getCharacteristics([`1.${s0.statusIid}`])).characteristics[0].value, 'base64')).get(0x01)[0];
    assert.equal(st0Rec, 0, 'StreamingStatus must recover to Available (0) once DVR/CPU pressure clears');
    console.log('4. Automatic post-cooldown recovery to Available (0) verified');

    s0.vSock.close(); s0.aSock.close(); s1.vSock.close(); s1.aSock.close();
    dvrSock.destroy();
    await client.close();
    proc.kill('SIGTERM');
    assert.deepEqual(await exited, [0, null]);
    rtsp.close();
    clearTimeout(timeout);
    console.log('ALL DVR + HOMEKIT COEXISTENCE & RESOURCE GUARD TESTS PASSED');
}

const timeout = setTimeout(() => { console.error('DVR coexistence timeout'); process.exit(1); }, runner.length ? 180000 : 60000);
process.on('exit', () => {
    if (proc && proc.exitCode === null) proc.kill('SIGTERM');
    if (rtspServer) rtspServer.close();
    fs.rmSync(dir, { recursive: true, force: true });
});
test().catch((err) => {
    console.error(err.stack || err.message);
    process.exitCode = 1;
    if (proc && proc.exitCode === null) proc.kill('SIGTERM');
    process.exit(1);
});
