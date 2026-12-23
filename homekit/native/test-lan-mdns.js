// Validate LAN IPv4 multicast mDNS (PTR, SRV, TXT, A, dns-sd browse/resolve, goodbye)
// using an ephemeral temporary directory. Never touches ~/.nest-hap-synthetic or ~/.nest-native-dev.
const assert = require('node:assert/strict');
const { spawn, execFileSync } = require('node:child_process');
const { once } = require('node:events');
const dgram = require('node:dgram');
const fs = require('node:fs');
const os = require('node:os');
const path = require('node:path');
const { setTimeout: delay } = require('node:timers/promises');

const ip = process.argv[2];
const cam = process.argv[3] === 'cam';
if (!ip) {
    console.error('Usage: node native/test-lan-mdns.js <PRIVATE_IPV4> [cam]');
    process.exit(2);
}

const root = path.resolve(__dirname, '../build/native');
const dns = require(root + '/controller/node_modules/dns-packet');
const bin = root + (cam ? '/intel/nest-hap-cam' : '/intel/nest-hap');
const label = cam ? 'Nest Native Cam' : 'Nest Native Dev';
const expectPort = cam ? 51930 : 51928;
const expectCi = cam ? 'ci=17' : 'ci=5';
const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'nest-lan-mdns-'));
const home = path.join(dir, 'state');

let proc;
async function main() {
    const pin = execFileSync(bin, [home, '--init'], { encoding: 'utf8' }).trim();
    assert.match(pin, /^\d{3}-\d{2}-\d{3}$/);

    const mdns = dgram.createSocket({ type: 'udp4', reuseAddr: true });
    const packets = [];
    mdns.on('message', (msg) => {
        try {
            const p = dns.decode(msg);
            if (p.answers && p.answers.some((a) => a.name && a.name.includes(label))) {
                packets.push(p.answers);
            }
        } catch {}
    });
    await new Promise((res, rej) => mdns.bind(5353, (err) => (err ? rej(err) : res())));
    mdns.addMembership('224.0.0.251', ip);

    try {
        proc = spawn(bin, [home, ip, '--enroll'], { stdio: ['ignore', 'ignore', 'pipe'] });
        const exited = once(proc, 'exit');
        const firstLine = await Promise.race([once(proc.stderr, 'data'), exited]);
        assert.match(String(firstLine[0]), new RegExp(`Native HAP TCP ${expectPort}, enrollment open`));

        await delay(1500);
        assert(packets.length >= 2, `Expected >=2 multicast announcements, got ${packets.length}`);

        const latest = packets[packets.length - 1];
        const byType = (t) => latest.find((a) => a.type === t);
        const ptr = byType('PTR');
        const srv = byType('SRV');
        const txt = byType('TXT');
        const a = byType('A');
        assert(ptr && srv && txt && a, 'Missing PTR/SRV/TXT/A record');
        assert.match(ptr.data, new RegExp(`^${label} [0-9A-F]{6}\\._hap\\._tcp\\.local$`));
        assert.equal(srv.data.port, expectPort);
        assert.equal(a.data, ip);
        const txtStrs = txt.data.map((b) => b.toString());
        assert(txtStrs.includes('sf=1'), 'Expected sf=1 during enrollment');
        assert(txtStrs.includes(expectCi), `Expected ${expectCi}`);
        for (const rec of [ptr, srv, txt, a]) {
            assert.equal(rec.ttl, 120);
        }

        const instanceName = ptr.data.replace(/\._hap\._tcp\.local$/, '');
        const browse = spawn('dns-sd', ['-B', '_hap._tcp', 'local.']);
        let browseOut = '';
        browse.stdout.on('data', (d) => { browseOut += d.toString(); });
        await delay(1500);
        browse.kill('SIGTERM');
        assert(browseOut.includes(instanceName), 'dns-sd -B did not discover instance');

        const lookup = spawn('dns-sd', ['-L', instanceName, '_hap._tcp', 'local.']);
        let lookupOut = '';
        lookup.stdout.on('data', (d) => { lookupOut += d.toString(); });
        await delay(1500);
        lookup.kill('SIGTERM');
        assert(lookupOut.includes(`:${expectPort}`) && lookupOut.includes('sf=1') && lookupOut.includes(expectCi),
            'dns-sd -L did not resolve port/TXT');

        const countBeforeStop = packets.length;
        proc.kill('SIGTERM');
        assert.deepEqual(await exited, [0, null]);
        await delay(400);
        const goodbye = packets.slice(countBeforeStop);
        assert(goodbye.length >= 1, 'Expected mDNS goodbye packet on SIGTERM');
        for (const rec of goodbye[0]) {
            assert.equal(rec.ttl, 0, `Expected TTL=0 in goodbye for ${rec.type}`);
        }
        console.log(`LAN mDNS passed on ${ip}: PTR/SRV/TXT/A, dns-sd -B/-L, and TTL=0 goodbye verified`);
    } finally {
        mdns.close();
    }
}

main()
    .catch((err) => {
        console.error(err.stack || err.message);
        process.exitCode = 1;
        if (proc && proc.exitCode === null) proc.kill('SIGTERM');
    })
    .finally(() => fs.rmSync(dir, { recursive: true, force: true }));
