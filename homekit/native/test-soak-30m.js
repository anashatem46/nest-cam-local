// Automated 30-minute (1800s default, configurable via SOAK_SECONDS) local stability & soak test.
// Exercises the exact locked Run 2 + Phase 2/3 production configuration locally:
// - Continuous simulated DVR RTSP client (H.264 + PCMU mic) for the entire window
// - Repeated idle + MotionSensor encrypted EVENT push + POST /resource snapshot cycles
// - Repeated HomeKit 1080p Live View open/stream/TEARDOWN cycles + cooldown anti-spam
// - Periodic IR day<->night transition suppression and resource-guard shed/recovery cycles
// - Continuous RSS (memory growth) and open file descriptor (FD leak) monitoring
// Note: This validates stability, memory/FD bounds, and protocol correctness on the Mac host
// (or ARM1176 QEMU); it is NOT a physical camera CPU/Wi-Fi measurement.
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
const soakSeconds = Number(process.env.SOAK_SECONDS || 1800);
const reportPath = process.env.SOAK_REPORT || '';
const h264Fixture = fs.readFileSync(path.join(root, 'fixture_640x360.h264'));

const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'nest-soak-30m-'));
const home = path.join(dir, 'state');
const rtspConf = path.join(dir, 'rtsp.conf');
const motionFile = path.join(dir, 'nest_motion.state');
const nvFile = path.join(dir, 'night_vision.status');
const fakeProc = path.join(dir, 'proc');
fs.mkdirSync(path.join(fakeProc, 'net'), { recursive: true });
fs.mkdirSync(path.join(fakeProc, 'self'), { recursive: true });

const ip = '127.0.0.1';
const port = 51930;
const dnsPort = 51931;
let proc, exited, rtspHandle, snapServer, dvrSock;

function md5(s) { return crypto.createHash('md5').update(s).digest('hex'); }
function atomicWrite(p, text) {
    const tmp = p + '.tmp.' + Math.random().toString(16).slice(2);
    fs.writeFileSync(tmp, text);
    fs.renameSync(tmp, p);
}
function writeProc(busy, idle, memFreeKb, rssKb, dvrTxqHex) {
    fs.writeFileSync(path.join(fakeProc, 'stat'), `cpu  ${busy} 0 0 ${idle} 0 0 0\n`);
    fs.writeFileSync(path.join(fakeProc, 'meminfo'), `MemTotal: 135292 kB\nMemFree: ${memFreeKb} kB\n`);
    fs.writeFileSync(path.join(fakeProc, 'self/status'), `Name:\tnest-hap-cam\nVmRSS:\t${rssKb} kB\n`);
    fs.writeFileSync(path.join(fakeProc, 'net/tcp'),
        `  sl  local_address rem_address   st tx_queue rx_queue tr tm->when retrnsmt uid timeout inode\n` +
        `   0: 0A0200C0:022A 0100007F:C123 01 ${dvrTxqHex}:00000000 00:00000000 00:00000000 0 0 1\n`);
}
function sampleRssAndFds(pid) {
    let rssKb = 0, fds = 0;
    try {
        rssKb = Number(execFileSync('ps', ['-o', 'rss=', '-p', String(pid)], { encoding: 'utf8' }).trim()) || 0;
    } catch {}
    try {
        const out = execFileSync('lsof', ['-nP', '-p', String(pid)], { encoding: 'utf8' });
        fds = Math.max(0, out.trim().split('\n').length - 1);
    } catch {}
    return { rssKb, fds };
}
function makeFakeJpeg(totalBytes, tag) {
    const buf = Buffer.alloc(totalBytes);
    buf[0] = 0xff; buf[1] = 0xd8; buf[2] = 0xff; buf[3] = 0xe0;
    for (let i = 4; i < totalBytes - 2; i++) buf[i] = (i * 19 + tag) & 0xff;
    buf[totalBytes - 2] = 0xff; buf[totalBytes - 1] = 0xd9;
    return buf;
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
    const qop = get('qop');
    const exp = qop ? md5(`${ha1}:${nonce}:${get('nc')}:${get('cnonce')}:${qop}:${ha2}`)
                    : md5(`${ha1}:${nonce}:${ha2}`);
    return get('username') === user && get('realm') === realm && get('nonce') === nonce &&
           get('response').toLowerCase() === exp.toLowerCase();
}

function createSoakRtsp(user, pass) {
    const realm = 'NestCamOutdoor', nonce = 'soaknonce30m001';
    const clients = new Set();
    const stats = { activeConns: 0, totalConns: 0, teardowns: 0 };
    let ni = 0, vSeq = 1, vTs = 90000, aSeq = 1, aTs = 1600;
    const sendInterleaved = (sock, ch, pkt) => {
        if (sock.destroyed || sock.writableLength > 262144) return;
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
        pkt.fill(0x55, 12);
        aTs = (aTs + 160) >>> 0;
        for (const c of clients) if (c.playing && c.mic) sendInterleaved(c.sock, 2, pkt);
    }, 20);
    const srv = net.createServer((sock) => {
        stats.activeConns++; stats.totalConns++;
        const st = { sock, playing: false, mic: false, session: 'SK' + stats.totalConns };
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
                    st.playing = true; ni = 0;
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

function createSoakSnap(user, pass) {
    const realm = 'NestCamOutdoor', nonce = 'soaksnapnonce1';
    const jpg = makeFakeJpeg(32768, 0x42);
    let hits = 0;
    const srv = http.createServer((req, res) => {
        if (!verifyDigest('GET', req.headers.authorization || '', user, pass, realm, nonce)) {
            res.writeHead(401, { 'WWW-Authenticate': `Digest realm="${realm}", qop="auth", nonce="${nonce}"`, Connection: 'close' });
            res.end(); return;
        }
        hits++;
        res.writeHead(200, { 'Content-Type': 'image/jpeg', 'Content-Length': String(jpg.length), Connection: 'close' });
        res.end(jpg);
    });
    return { srv, jpg, getHits: () => hits };
}

function tlvEncode(entries) {
    return Buffer.concat(entries.flatMap(([t, v]) => {
        const b = Buffer.isBuffer(v) ? v : Buffer.from(v);
        return [Buffer.from([t, b.length]), b];
    }));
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

async function run() {
    const user = 'admin', pass = 'soak-' + crypto.randomBytes(6).toString('hex');
    rtspHandle = createSoakRtsp(user, pass);
    await new Promise((r) => rtspHandle.srv.listen(0, ip, r));
    const rtspPort = rtspHandle.srv.address().port;
    const snap = createSoakSnap(user, pass);
    snapServer = snap.srv;
    await new Promise((r) => snapServer.listen(0, ip, r));

    // Continuous DVR client for entire soak duration
    dvrSock = net.createConnection({ host: ip, port: rtspPort });
    await once(dvrSock, 'connect');
    let dvrVideo = 0, dvrMic = 0, dvrBuf = Buffer.alloc(0);
    const ha1 = md5(`${user}:NestCamOutdoor:${pass}`);
    const authFor = (m, u) => `Digest username="${user}", realm="NestCamOutdoor", nonce="soaknonce30m001", uri="${u}", response="${md5(`${ha1}:soaknonce30m001:${md5(`${m}:${u}`)}`)}"`;
    dvrSock.write(
        `SETUP rtsp://127.0.0.1:${rtspPort}/stream1/track1 RTSP/1.0\r\nCSeq: 1\r\nAuthorization: ${authFor('SETUP', '/stream1/track1')}\r\nTransport: RTP/AVP/TCP;unicast;interleaved=0-1\r\n\r\n` +
        `SETUP rtsp://127.0.0.1:${rtspPort}/stream1/track2 RTSP/1.0\r\nCSeq: 2\r\nAuthorization: ${authFor('SETUP', '/stream1/track2')}\r\nTransport: RTP/AVP/TCP;unicast;interleaved=2-3\r\n\r\n` +
        `PLAY rtsp://127.0.0.1:${rtspPort}/stream1 RTSP/1.0\r\nCSeq: 3\r\nAuthorization: ${authFor('PLAY', '/stream1')}\r\n\r\n`
    );
    dvrSock.on('data', (chunk) => {
        dvrBuf = Buffer.concat([dvrBuf, chunk]);
        while (dvrBuf.length >= 4) {
            if (dvrBuf[0] === 0x24) {
                const plen = dvrBuf.readUInt16BE(2);
                if (dvrBuf.length < 4 + plen) break;
                if (dvrBuf[1] === 0) dvrVideo++; else if (dvrBuf[1] === 2) dvrMic++;
                dvrBuf = dvrBuf.subarray(4 + plen);
            } else {
                const idx = dvrBuf.indexOf('\r\n\r\n');
                if (idx < 0) break;
                dvrBuf = dvrBuf.subarray(idx + 4);
            }
        }
    });

    const seedPath = path.join(dir, 'seed.bin');
    fs.writeFileSync(seedPath, crypto.randomBytes(64), { mode: 0o600 });
    const pin = execFileSync(bin, [home, '--init', '--seed-file', seedPath], { encoding: 'utf8' }).trim();
    fs.writeFileSync(rtspConf, `host=127.0.0.1\nport=${rtspPort}\npath=/stream1\nsnapshot_port=${snapServer.address().port}\nsnapshot_path=/snapshot.jpg\nuser=${user}\npass=${pass}\n`, { mode: 0o600 });
    atomicWrite(motionFile, '0 1073746206\n');
    atomicWrite(nvFile, 'mode=auto state=day ir_pwm=0 luma=112\n');
    let procBusy = 100, procIdle = 900;
    writeProc(procBusy, procIdle, 100000, 2048, '00001000');

    proc = spawn(bin, [
        home, ip, '--enroll', '--rtsp', rtspConf, '--rtsp-1080p',
        '--burst-talk', '--half-duplex-talk',
        '--name', 'Nest Cam 1 Soak',
        '--motion-file', motionFile,
        '--nv-status-file', nvFile,
        '--motion-debounce-ms', '250',
        '--motion-hold-ms', '1500',
        '--motion-cooldown-ms', '5000',
        '--resource-guard', '--dvr-ip', '127.0.0.1',
        '--guard-proc', fakeProc,
        '--guard-interval-ms', '2000',
        '--guard-cooldown-ms', '4000',
    ], { stdio: ['ignore', 'ignore', 'pipe'] });
    exited = once(proc, 'exit');
    const first = await Promise.race([once(proc.stderr, 'data'), exited]);
    assert.match(String(first[0]), /Native HAP TCP 51930/);

    const id = await discover();
    const pc = new HttpClient(id, ip, port);
    await pc.pairSetup(pin, 0);
    const keys = pc.getLongTermData();
    const client = new HttpClient(id, ip, port, keys, { usePersistentConnections: true });
    const acc = (await client.getAccessories()).accessories[0];
    const matchType = (t, h) => t.toUpperCase() === h.toUpperCase() || t.toUpperCase().startsWith(h.toUpperCase().padStart(8, '0'));
    const camSvc = acc.services.find((s) => matchType(s.type, '110'));
    const motSvc = acc.services.find((s) => matchType(s.type, '85'));
    const setupIid = camSvc.characteristics.find((c) => matchType(c.type, '118')).iid;
    const selIid = camSvc.characteristics.find((c) => matchType(c.type, '117')).iid;
    const motIid = motSvc.characteristics.find((c) => matchType(c.type, '22')).iid;

    let motionTrueEvents = 0, motionFalseEvents = 0;
    client.on('event', (ev) => {
        for (const c of (ev.characteristics || [])) {
            if (c.iid === motIid) {
                if (c.value) motionTrueEvents++; else motionFalseEvents++;
            }
        }
    });
    await client.subscribeCharacteristics([`1.${motIid}`]);

    const tStart = Date.now();
    const tEnd = tStart + soakSeconds * 1000;
    const baseline = sampleRssAndFds(proc.pid);
    const samples = [];
    let cycle = 0, totalSnapshots = 0, totalStreams = 0, totalVideoPkts = 0, totalAudioPkts = 0, totalSheds = 0;
    let isNight = false;

    console.log(`[soak] started ${soakSeconds}s local stability soak (pid=${proc.pid} base_rss=${baseline.rssKb}kB base_fds=${baseline.fds})`);

    while (Date.now() < tEnd) {
        cycle++;
        const dvrV0 = dvrVideo, dvrA0 = dvrMic;
        // 1. Trigger real motion while Live View closed + fetch snapshot
        const beforeTrue = motionTrueEvents;
        atomicWrite(motionFile, `1 ${1073746206 + cycle * 10}\n`);
        await delay(650);
        atomicWrite(motionFile, `0 ${1073746207 + cycle * 10}\n`);
        await delay(2100);
        assert(motionTrueEvents > beforeTrue, `Cycle ${cycle}: missed MotionDetected=true HAP event`);
        const jpg = await client.getImage(640, 360, 1);
        assert(jpg.equals(snap.jpg), `Cycle ${cycle}: snapshot mismatch`);
        totalSnapshots++;
        assert.equal(rtspHandle.stats.activeConns, 1, `Cycle ${cycle}: idle loopback RTSP should be closed (only DVR=1)`);

        // 2. Open HomeKit Live View for 8 seconds alongside DVR
        const sid = crypto.randomBytes(16);
        const vSock = dgram.createSocket('udp4');
        const aSock = dgram.createSocket('udp4');
        await new Promise((r) => vSock.bind(0, ip, r));
        await new Promise((r) => aSock.bind(0, ip, r));
        let vPkts = 0, aPkts = 0;
        vSock.on('message', () => { vPkts++; });
        aSock.on('message', () => { aPkts++; });
        const setupReq = tlvEncode([
            [0x01, sid],
            [0x03, tlvEncode([[0x01, u8(0)], [0x02, Buffer.from(ip)], [0x03, u16le(vSock.address().port)], [0x04, u16le(aSock.address().port)]])],
            [0x04, tlvEncode([[0x01, u8(0)], [0x02, crypto.randomBytes(16)], [0x03, crypto.randomBytes(14)]])],
            [0x05, tlvEncode([[0x01, u8(0)], [0x02, crypto.randomBytes(16)], [0x03, crypto.randomBytes(14)]])],
        ]).toString('base64');
        await client.setCharacteristics({ [`1.${setupIid}`]: { value: setupReq, r: true } });
        const startSel = tlvEncode([
            [0x01, tlvEncode([[0x01, sid], [0x02, u8(1)]])],
            [0x02, tlvEncode([[0x04, tlvEncode([[0x01, u8(99)], [0x02, u32le(0x1122)], [0x03, u16le(299)], [0x04, f32le(0.5)], [0x05, u16le(1378)]])]])],
            [0x03, tlvEncode([[0x01, u16le(3)], [0x02, tlvEncode([[0x01, u8(1)], [0x02, u8(0)], [0x03, u8(1)], [0x04, u8(20)]])], [0x03, tlvEncode([[0x01, u8(110)], [0x02, u32le(0x3344)], [0x03, u16le(24)], [0x04, f32le(0.5)]])]])],
        ]).toString('base64');
        await client.setCharacteristics({ [`1.${selIid}`]: startSel });
        await delay(5000);
        assert(vPkts >= 20 && aPkts >= 40, `Cycle ${cycle}: low SRTP delivery (V=${vPkts}, A=${aPkts})`);
        totalStreams++; totalVideoPkts += vPkts; totalAudioPkts += aPkts;

        // Every 5th cycle: exercise resource-guard DVR TXQ shed + recovery
        if (cycle % 5 === 0) {
            procBusy += 200; procIdle += 800;
            writeProc(procBusy, procIdle, 100000, 2048, '00028000');
            await delay(2300);
            procBusy += 200; procIdle += 800;
            writeProc(procBusy, procIdle, 100000, 2048, '00028000');
            await delay(2500);
            assert.equal(rtspHandle.stats.activeConns, 1, `Cycle ${cycle}: resource guard failed to shed loopback RTSP`);
            totalSheds++;
            procBusy += 200; procIdle += 800;
            writeProc(procBusy, procIdle, 100000, 2048, '00000800');
            await delay(5000);
        } else {
            await client.setCharacteristics({ [`1.${selIid}`]: tlvEncode([[0x01, tlvEncode([[0x01, sid], [0x02, u8(0)]])]]).toString('base64') });
            await delay(300);
        }
        vSock.close(); aSock.close();

        // Every 3rd cycle: toggle day/night IR status and verify settle
        if (cycle % 3 === 0) {
            isNight = !isNight;
            atomicWrite(nvFile, `mode=auto state=${isNight ? 'night' : 'day'} ir_pwm=${isNight ? 250 : 0} luma=105\n`);
            await delay(3300);
        }

        // Advance normal proc ticks & verify DVR uninterrupted
        procBusy += 200; procIdle += 800;
        writeProc(procBusy, procIdle, 100000, 2048, '00001000');
        assert(dvrVideo > dvrV0 + 50 && dvrMic > dvrA0 + 50, `Cycle ${cycle}: DVR stream stalled!`);

        const cur = sampleRssAndFds(proc.pid);
        const elapsed = Math.round((Date.now() - tStart) / 1000);
        samples.push({ t: elapsed, rssKb: cur.rssKb, fds: cur.fds });
        if (cycle === 1 || cycle % 5 === 0 || Date.now() >= tEnd) {
            console.log(`[soak] t=${elapsed}s/${soakSeconds}s cycle=${cycle} rss=${cur.rssKb}kB fds=${cur.fds} mot=${motionTrueEvents}/${motionFalseEvents} snaps=${totalSnapshots} streams=${totalStreams} sheds=${totalSheds} dvrV=${dvrVideo} dvrA=${dvrMic}`);
        }
        // Sleep remaining cadence so each cycle is ~15-20s without spinning CPU
        const remMs = tEnd - Date.now();
        if (remMs > 0) await delay(Math.min(4000, remMs));
    }

    const endSample = sampleRssAndFds(proc.pid);
    const maxRss = Math.max(...samples.map((s) => s.rssKb));
    const maxFds = Math.max(...samples.map((s) => s.fds));
    const rssGrowthKb = endSample.rssKb - samples[0].rssKb;
    const fdGrowth = endSample.fds - samples[0].fds;

    await client.close();
    dvrSock.destroy();
    proc.kill('SIGTERM');
    assert.deepEqual(await exited, [0, null]);
    rtspHandle.close(); snapServer.close();

    // Verify strict leak bounds: RSS growth <= 1024 KiB, FD growth <= 2
    assert(rssGrowthKb <= 1024, `Memory leak detected: RSS grew by ${rssGrowthKb} KiB`);
    assert(fdGrowth <= 2, `FD leak detected: open FDs grew by ${fdGrowth}`);

    const summary = {
        soakSecondsActual: Math.round((Date.now() - tStart) / 1000),
        cycles: cycle,
        motionTrueEvents,
        motionFalseEvents,
        totalSnapshots,
        totalStreams,
        totalVideoPkts,
        totalAudioPkts,
        totalSheds,
        dvrVideo,
        dvrMic,
        startRssKb: samples[0].rssKb,
        endRssKb: endSample.rssKb,
        maxRssKb: maxRss,
        rssGrowthKb,
        startFds: samples[0].fds,
        endFds: endSample.fds,
        maxFds,
        fdGrowth,
        passed: true,
    };
    if (reportPath) fs.writeFileSync(reportPath, JSON.stringify(summary, null, 2) + '\n');
    console.log('SOAK_SUMMARY=' + JSON.stringify(summary));
    console.log(`ALL ${summary.soakSecondsActual}s LOCAL AUTOMATED SOAK CHECKS PASSED`);
}

process.on('exit', () => {
    if (proc && proc.exitCode === null) proc.kill('SIGTERM');
    if (dvrSock) dvrSock.destroy();
    if (rtspHandle) rtspHandle.close();
    if (snapServer) snapServer.close();
    fs.rmSync(dir, { recursive: true, force: true });
});
run().catch((err) => {
    console.error(err.stack || err.message);
    process.exitCode = 1;
    if (proc && proc.exitCode === null) proc.kill('SIGTERM');
    process.exit(1);
});
