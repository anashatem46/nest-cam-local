"""Build the IP-only ADK light (nest-hap) and camera (nest-hap-cam) binaries."""
import hashlib
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import shutil
import subprocess as sp
import sys

src = Path(__file__).resolve().parent
media = src.parent / 'media'
root = src.parent / 'build/native'
root.mkdir(parents=True, exist_ok=True)
args = set(sys.argv[1:])
arm = 'arm' in args
only_light = 'light' in args
only_cam = 'cam' in args
out = root / ('arm' if arm else 'intel')
out.mkdir(exist_ok=True)


def dependency(name, url, sha, folder):
    archive = root / (name + '.tar.gz')
    if not archive.exists():
        sp.run(['curl', '-fLsS', 'https://codeload.github.com/' + url,
                '-o', archive], check=True)
    if hashlib.sha256(archive.read_bytes()).hexdigest() != sha:
        sys.exit('Unexpected source hash for ' + name)
    if not (root / folder).exists():
        sp.run(['tar', '-C', root, '-xf', archive], check=True)
    return root / folder


adk = dependency('adk', 'apple/HomeKitADK/tar.gz/refs/heads/master',
                 '8cd8c2870a94e77568b877907ec59fc0c6ad3c5529521014a4a3005392ffbbc8',
                 'HomeKitADK-master')
tls = dependency('tls', 'Mbed-TLS/mbedtls/tar.gz/refs/tags/v2.28.10',
                 '0f2e0525903a89ae1d39ce439d858be66933bda54c5b6102b72a29ed8fe7c088',
                 'mbedtls-2.28.10')
srtp = dependency('srtp', 'cisco/libsrtp/tar.gz/refs/tags/v2.6.0',
                  'bf641aa654861be10570bfc137d1441283822418e9757dc71ebb69a6cf84ea6b',
                  'libsrtp-2.6.0')
opus = dependency('opus', 'xiph/opus/tar.gz/refs/tags/v1.5.2',
                  '9480e329e989f70d69886ded470c7f8cfe6c0667cc4196d4837ac9e668fb7404',
                  'opus-1.5.2')
pal = adk / 'PAL/POSIX'
app = adk / 'Applications/Lightbulb'


def write_if_changed(dest, text):
    if not dest.exists() or dest.read_text() != text:
        dest.write_text(text)
    return dest


def adapt(path, changes, dest_name=None):
    data = path.read_text()
    for before, after in changes.items():
        assert before in data, before
        data = data.replace(before, after)
    return write_if_changed(out / (dest_name or path.name), data)


def find_ffmpeg():
    found = shutil.which('ffmpeg')
    if found:
        return found
    sys.exit('ffmpeg not found for synthetic camera fixture generation')


def generate_cam_fixtures():
    header = root / 'cam_fixtures.h'
    h264_path = root / 'fixture_640x360.h264'
    jpg_path = root / 'fixture_640x360.jpg'
    opus_path = root / 'fixture_16k_440hz.opus'
    if not h264_path.exists() or not jpg_path.exists() or not opus_path.exists():
        ff = find_ffmpeg()
        sp.run([ff, '-hide_banner', '-loglevel', 'error', '-f', 'lavfi',
                '-i', 'testsrc2=size=640x360:rate=30:duration=1',
                '-c:v', 'libopenh264', '-profile:v', 'constrained_baseline',
                '-pix_fmt', 'yuv420p', '-g', '30', '-b:v', '240k',
                '-f', 'h264', '-y', str(h264_path)], check=True)
        sp.run([ff, '-hide_banner', '-loglevel', 'error', '-f', 'lavfi',
                '-i', 'testsrc2=size=640x360:rate=1:duration=1',
                '-frames:v', '1', '-q:v', '8',
                '-f', 'image2', '-y', str(jpg_path)], check=True)
        sp.run([ff, '-hide_banner', '-loglevel', 'error', '-f', 'lavfi',
                '-i', 'sine=frequency=440:sample_rate=16000:duration=1',
                '-c:a', 'libopus', '-ar', '16000', '-ac', '1', '-b:a', '24k',
                '-frame_duration', '20', '-application', 'voip',
                '-f', 'ogg', '-y', str(opus_path)], check=True)
    if header.exists() and header.stat().st_mtime >= max(
            h264_path.stat().st_mtime, jpg_path.stat().st_mtime,
            opus_path.stat().st_mtime, (src / 'build.py').stat().st_mtime):
        return header

    raw = h264_path.read_bytes()
    nals = []
    i, n = 0, len(raw)
    while i < n:
        if raw[i:i+4] == b'\x00\x00\x00\x01':
            sc = 4
        elif raw[i:i+3] == b'\x00\x00\x01':
            sc = 3
        else:
            i += 1
            continue
        start = i + sc
        j = start
        while j < n and raw[j:j+4] != b'\x00\x00\x00\x01' and raw[j:j+3] != b'\x00\x00\x01':
            j += 1
        nals.append(raw[start:j])
        i = j

    packed = bytearray()
    entries = []
    au_count = 0
    for nal in nals:
        kind = nal[0] & 31
        is_last = 1 if kind in (1, 5) else 0
        if is_last:
            au_count += 1
        entries.append((len(packed), len(nal), is_last))
        packed.extend(nal)

    # Extract raw 20ms Opus frames from Ogg container (skip OpusHead/OpusTags and priming frame 0)
    ogg = opus_path.read_bytes()
    ogg_pkts, cur, pos_o = [], bytearray(), 0
    while pos_o + 27 <= len(ogg):
        assert ogg[pos_o:pos_o+4] == b'OggS', 'Invalid Ogg Opus fixture'
        nseg = ogg[pos_o+26]
        segs = ogg[pos_o+27:pos_o+27+nseg]
        p = pos_o + 27 + nseg
        for s in segs:
            cur.extend(ogg[p:p+s])
            p += s
            if s < 255:
                ogg_pkts.append(bytes(cur))
                cur.clear()
        pos_o = p
    opus_frames = [pkt for pkt in ogg_pkts if not pkt.startswith((b'OpusHead', b'OpusTags'))][1:]
    assert len(opus_frames) >= 45, f'Too few Opus frames: {len(opus_frames)}'
    opus_packed = bytearray()
    opus_entries = []
    for frm in opus_frames:
        assert len(frm) >= 2 and len(frm) < 252, 'Unexpected Opus frame length'
        opus_entries.append((len(opus_packed), len(frm)))
        opus_packed.extend(frm)

    jpg = jpg_path.read_bytes()
    assert jpg[:2] == b'\xff\xd8' and jpg[-2:] == b'\xff\xd9', 'Invalid JPEG fixture'

    def fmt_bytes(b):
        lines = []
        for k in range(0, len(b), 16):
            lines.append('    ' + ','.join(str(x) for x in b[k:k+16]) + ',')
        return '\n'.join(lines)

    text = [
        '#pragma once',
        '#include <stdint.h>',
        f'#define CAM_JPEG_LEN {len(jpg)}u',
        f'#define CAM_H264_NAL_COUNT {len(entries)}u',
        f'#define CAM_H264_AU_COUNT {au_count}u',
        f'#define CAM_OPUS_FRAME_COUNT {len(opus_entries)}u',
        'typedef struct { uint32_t offset; uint32_t length; uint8_t is_last_in_au; } cam_nal_t;',
        'typedef struct { uint16_t offset; uint16_t length; } cam_opus_t;',
        'static const uint8_t cam_jpeg_data[] = {',
        fmt_bytes(jpg),
        '};',
        'static const uint8_t cam_h264_data[] = {',
        fmt_bytes(packed),
        '};',
        'static const cam_nal_t cam_h264_nals[] = {',
        *[f'    {{{off}u, {ln}u, {last}u}},' for off, ln, last in entries],
        '};',
        'static const uint8_t cam_opus_data[] = {',
        fmt_bytes(opus_packed),
        '};',
        'static const cam_opus_t cam_opus_frames[] = {',
        *[f'    {{{off}u, {ln}u}},' for off, ln in opus_entries],
        '};',
        '',
    ]
    return write_if_changed(header, '\n'.join(text))


# Generate libsrtp config.h for target architecture (Mbed TLS backend, no GCM).
write_if_changed(out / 'config.h', f'''#pragma once
#define PACKAGE_VERSION "2.6.0"
#define PACKAGE_STRING "libsrtp2 2.6.0"
#define MBEDTLS 1
#define {"CPU_RISC" if arm else "CPU_CISC"} 1
#define SIZEOF_UNSIGNED_LONG {4 if arm else 8}
#define SIZEOF_UNSIGNED_LONG_LONG 8
#define HAVE_ARPA_INET_H 1
#define HAVE_INTTYPES_H 1
#define HAVE_NETINET_IN_H 1
#define HAVE_STDINT_H 1
#define HAVE_STDLIB_H 1
#define HAVE_SYS_SOCKET_H 1
#define HAVE_SYS_TYPES_H 1
#define HAVE_UNISTD_H 1
#define HAVE_UINT8_T 1
#define HAVE_UINT16_T 1
#define HAVE_UINT32_T 1
#define HAVE_UINT64_T 1
#define HAVE_INT32_T 1
#define HAVE_INLINE 1
''')

# Common adapted ADK platform files (no Bonjour daemon, IPv6 or wildcard listener).
adapt(pal / 'HAPPlatformServiceDiscovery+Init.h', {
    '#include <dns_sd.h>': 'typedef void *DNSServiceRef, *TXTRecordRef;'})
tcp = adapt(pal / 'HAPPlatformTCPStreamManager.c', {
    '#include <errno.h>': '#include <errno.h>\n#include <arpa/inet.h>\nextern struct in_addr bind_ip;',
    'PF_INET6': 'PF_INET', 'AF_INET6': 'AF_INET', 'sockaddr_in6': 'sockaddr_in',
    'sin6_': 'sin_', 'in6addr_any': 'bind_ip'})
setup = adapt(adk / 'HAP/HAPPairingPairSetup.c', {
    '#include "HAP+Internal.h"': '#include "HAP+Internal.h"\nextern bool native_enrolling(void);',
    'if (!server->pairSetup.sessionThatIsCurrentlyPairing || HAPAccessoryServerIsPaired(server_))':
    'if (!native_enrolling() || !server->pairSetup.sessionThatIsCurrentlyPairing || HAPAccessoryServerIsPaired(server_))'})

# Shared ADK + Mbed TLS + native discovery units
common_units = [tcp, app / 'DB.c', adk / 'PAL/Crypto/MbedTLS/HAPMbedTLS.c',
                adk / 'PAL/Mock/HAPPlatformMFiHWAuth.c', src / 'discovery.c']
for folder in ['HAP', 'PAL', 'External/JSON', 'External/HTTP', 'External/Base64']:
    for p in (adk / folder).glob('*.c'):
        if p.name in ('HAPPairingPairSetup.c', 'HAPIPAccessoryServer.c'):
            continue
        common_units.append(p)
common_units.append(setup)
common_units.append(pal / 'HAPPlatform.c')
for module in ('AccessorySetup AccessorySetupDisplay AccessorySetupNFC '
               'Abort Clock Log MFiTokenAuth RunLoop').split():
    common_units.append(pal / ('HAPPlatform' + module + '.c'))
for module in ('aes aesni bignum chacha20 chachapoly constant_time ecdh ecp ecp_curves '
               'hkdf md md5 pkcs5 platform_util poly1305 ripemd160 sha1 sha256 sha512 '
               'ctr_drbg hmac_drbg entropy entropy_poll timing').split():
    common_units.append(tls / 'library' / (module + '.c'))

cc = ([sys.executable, '-m', 'ziglang', 'cc', '-target', 'arm-linux-musleabi',
       '-mcpu=arm1176jz_s', '-mfloat-abi=soft'] if arm else ['clang', '-arch', 'x86_64'])
base_flags = ['-Oz', '-ffunction-sections', '-fdata-sections', '-DIP=1',
              '-DHAP_LOG_LEVEL=0', '-DHAP_ENABLE_DEVELOPMENT_ONLY_CODE=0',
              '-DMBEDTLS_NO_PLATFORM_ENTROPY',
              '-Wno-nullability-completeness', '-Wno-deprecated-declarations']
base_includes = ['-I' + str(d) for d in [
    out, root, src, media, app, pal, adk / 'HAP', adk / 'PAL',
    adk / 'External/JSON', adk / 'External/HTTP', adk / 'External/Base64',
    tls / 'include', srtp / 'include', srtp / 'crypto/include',
    opus / 'include', opus / 'celt', opus / 'silk', opus / 'silk/fixed', opus / 'src']]


def compile_unit(spec):
    path, obj_name, extra_flags = spec
    obj = out / obj_name
    deps = [path, src / 'build.py', src / 'native.h']
    if path.name == 'camera.c':
        deps.extend([root / 'cam_fixtures.h', src / 'talk_rx.h', src / 'talk_pacer.h',
                     src / 'motion_filter.h', src / 'resource_guard.h'])
    if path.name == 'talk_pacer.c':
        deps.append(src / 'talk_pacer.h')
    if not obj.exists() or obj.stat().st_mtime < max(p.stat().st_mtime for p in deps):
        extra = list(extra_flags)
        if arm and path.name == 'HAPPlatformLog.c':
            extra.append('-D_POSIX_C_SOURCE=200809L')
        sp.run([*cc, *base_flags, *base_includes, *extra, '-c', str(path), '-o', str(obj)], check=True)
    return obj


link = ['-static', '-Wl,--gc-sections', '-s'] if arm else ['-Wl,-dead_strip']


def build_target(bin_name, specs):
    with ThreadPoolExecutor(4) as pool:
        objects = list(pool.map(compile_unit, specs))
    sp.run([*cc, *link, *[str(o) for o in objects], '-lm', '-o', str(out / bin_name)], check=True)


# 1. Light target (nest-hap) — Milestone 1/2 baseline preserved unchanged
if not only_cam:
    main_light = adapt(app / 'Main.c', {
        '#include "App.h"': '#include "App.h"\n#include "native.h"',
        'kHAPNetworkPort_Any': '51928',
        'kHAPIPSessionStorage_DefaultNumElements': '8',
        '    InitializePlatform();': '''    native_open(argc, argv);
    InitializePlatform();
    native_setup(&platform.keyValueStore);''',
        '    HAPPlatformRunLoopRun();': '''    native_watch(&accessoryServer);
    HAPPlatformRunLoopRun();'''}, 'Main.c')
    bulb = adapt(app / 'App.c', {
        '"Acme Light Bulb"': '"Nest Native Dev"', '"Acme"': '"Native Lab"',
        '"LightBulb1,1"': '"A0005 Dev"', '"099DB48E9E28"': 'native_serial',
        '#include "App.h"': '#include "App.h"\n#include "native.h"'}, 'App.c')
    light_specs = [(p, p.name + '.o', []) for p in common_units] + [
        (adk / 'HAP/HAPIPAccessoryServer.c', 'HAPIPAccessoryServer.c.o', []),
        (main_light, 'Main.c.o', []),
        (bulb, 'App.c.o', []),
        (src / 'state.c', 'state.c.o', ['-DNATIVE_HAP_PORT=51928']),
    ]
    build_target('nest-hap', light_specs)

def parse_mk_list(mk_path, var_name):
    lines = mk_path.read_text().splitlines()
    items, active = [], False
    for line in lines:
        s = line.strip()
        if not active:
            if s.startswith(var_name + ' ='):
                active = True
                rest = s.split('=', 1)[1].strip()
                if rest and rest != '\\':
                    items.extend(rest.rstrip('\\').split())
                if not s.endswith('\\'):
                    break
        else:
            if s:
                items.extend(s.rstrip('\\').split())
            if not s.endswith('\\'):
                break
    return [x for x in items if x.endswith('.c')]


# 2. Camera target (nest-hap-cam) — Milestone 3/5 native camera with /resource + libsrtp + libopus + RTSP + Motion
if not only_light:
    generate_cam_fixtures()
    main_cam = adapt(app / 'Main.c', {
        '#include "App.h"': '#include "App.h"\n#include "native.h"',
        'kHAPNetworkPort_Any': '51930',
        'kHAPIPSessionStorage_DefaultNumElements': '8',
        'kAttributeCount': '44',
        '    InitializePlatform();': '''    native_open(argc, argv);
    InitializePlatform();
    native_setup(&platform.keyValueStore);''',
        '    HAPPlatformRunLoopRun();': '''    native_watch(&accessoryServer);
    HAPPlatformRunLoopRun();'''}, 'MainCam.c')
    ip_srv_cam = adapt(adk / 'HAP/HAPIPAccessoryServer.c', {
        'static void post_resource(HAPIPSessionDescriptor* session HAP_UNUSED) {\n}': '''static void handle_io_progression(HAPIPSessionDescriptor* session);
extern bool native_resource_is_image_request(const char* body, size_t len);
extern bool native_resource_is_live(void);
extern void native_resource_get_synthetic_jpeg(const uint8_t** data, size_t* len);
extern bool snapshot_client_fetch(void (*cb)(bool, const uint8_t*, size_t, void*), void* ctx);
extern void snapshot_client_cancel(void);

static HAPIPSessionDescriptor* g_res_session = NULL;
static bool g_res_pending = false;
static bool g_res_streaming = false;
static const uint8_t* g_res_data = NULL;
static size_t g_res_len = 0;
static size_t g_res_off = 0;
static char g_res_hdr[160];
static size_t g_res_hdr_len = 0;
static size_t g_res_hdr_off = 0;

static void res_abort_session(HAPIPSessionDescriptor* session) {
    if (session && session == g_res_session) {
        g_res_session = NULL;
        g_res_pending = false;
        g_res_streaming = false;
        g_res_data = NULL;
        g_res_len = 0;
        g_res_off = 0;
        g_res_hdr_len = 0;
        g_res_hdr_off = 0;
        snapshot_client_cancel();
    }
}

static bool res_pump_chunk(HAPIPSessionDescriptor* session) {
    size_t rem_hdr = g_res_hdr_len - g_res_hdr_off;
    size_t rem_body = g_res_len - g_res_off;
    if (rem_hdr == 0 && rem_body == 0) {
        return false;
    }
    HAPIPByteBufferClear(&session->outboundBuffer);
    size_t chunk_cap = 16384;
    size_t max_plain = session->outboundBuffer.capacity > 512 ? session->outboundBuffer.capacity - 512 : 1024;
    if (chunk_cap > max_plain) {
        chunk_cap = max_plain;
    }
    size_t used = 0;
    if (rem_hdr > 0) {
        size_t take = rem_hdr < (chunk_cap - used) ? rem_hdr : (chunk_cap - used);
        HAPRawBufferCopyBytes(&session->outboundBuffer.data[used], &g_res_hdr[g_res_hdr_off], take);
        g_res_hdr_off += take;
        used += take;
    }
    if (rem_body > 0 && used < chunk_cap) {
        size_t take = rem_body < (chunk_cap - used) ? rem_body : (chunk_cap - used);
        HAPRawBufferCopyBytes(&session->outboundBuffer.data[used], &g_res_data[g_res_off], take);
        g_res_off += take;
        used += take;
    }
    session->outboundBuffer.position = used;
    HAPIPByteBufferFlip(&session->outboundBuffer);
    if (session->securitySession.type == kHAPIPSecuritySessionType_HAP && session->securitySession.isSecured) {
        HAPIPSecurityProtocolEncryptData(
                HAPNonnull(session->server), &session->securitySession._.hap, &session->outboundBuffer);
    }
    session->state = kHAPIPSessionState_Writing;
    return true;
}

static void res_send_503(HAPIPSessionDescriptor* session, bool async_resume) {
    static const char k503[] = "HTTP/1.1 503 Service Unavailable\\r\\nContent-Length: 0\\r\\n\\r\\n";
    if (!async_resume) {
        write_msg(&session->outboundBuffer, k503);
        return;
    }
    HAPIPByteBufferClear(&session->outboundBuffer);
    write_msg(&session->outboundBuffer, k503);
    HAPIPByteBufferFlip(&session->outboundBuffer);
    if (session->securitySession.type == kHAPIPSecuritySessionType_HAP && session->securitySession.isSecured) {
        HAPIPSecurityProtocolEncryptData(
                HAPNonnull(session->server), &session->securitySession._.hap, &session->outboundBuffer);
    }
    session->state = kHAPIPSessionState_Writing;
    handle_io_progression(session);
}

static void res_start_jpeg_stream(
        HAPIPSessionDescriptor* session, const uint8_t* jpeg, size_t len, bool async_resume) {
    HAPError herr = HAPStringWithFormat(
            g_res_hdr,
            sizeof g_res_hdr,
            "HTTP/1.1 200 OK\\r\\n"
            "Content-Type: image/jpeg\\r\\n"
            "Content-Length: %zu\\r\\n\\r\\n",
            len);
    if (herr) {
        g_res_session = NULL;
        res_send_503(session, async_resume);
        return;
    }
    g_res_hdr_len = HAPStringGetNumBytes(g_res_hdr);
    g_res_hdr_off = 0;
    g_res_data = jpeg;
    g_res_len = len;
    g_res_off = 0;
    g_res_streaming = true;
    (void)res_pump_chunk(session);
    if (async_resume) {
        handle_io_progression(session);
    }
}

static void on_res_snapshot_done(bool ok, const uint8_t* jpeg, size_t len, void* ctx) {
    HAPIPSessionDescriptor* session = (HAPIPSessionDescriptor*) ctx;
    if (!session || session != g_res_session || !g_res_pending) {
        return;
    }
    g_res_pending = false;
    if (!session->tcpStreamIsOpen || !session->server) {
        g_res_session = NULL;
        return;
    }
    if (!ok || !jpeg || len < 4) {
        g_res_session = NULL;
        res_send_503(session, true);
        return;
    }
    res_start_jpeg_stream(session, jpeg, len, true);
}

static void post_resource(HAPIPSessionDescriptor* session) {
    if (!session->httpContentLength.isDefined ||
        session->httpContentLength.value > session->inboundBuffer.position - session->httpReaderPosition) {
        write_msg(&session->outboundBuffer, kHAPIPAccessoryServerResponse_BadRequest);
        return;
    }
    const char* reqBody = &session->inboundBuffer.data[session->httpReaderPosition];
    size_t reqLen = session->httpContentLength.value;
    if (!native_resource_is_image_request(reqBody, reqLen)) {
        write_msg(&session->outboundBuffer, kHAPIPAccessoryServerResponse_BadRequest);
        return;
    }
    if (g_res_session != NULL) {
        res_send_503(session, false);
        return;
    }
    if (native_resource_is_live()) {
        g_res_session = session;
        g_res_pending = true;
        if (!snapshot_client_fetch(on_res_snapshot_done, session)) {
            g_res_session = NULL;
            g_res_pending = false;
            res_send_503(session, false);
        }
        return;
    }
    const uint8_t* jpeg = NULL;
    size_t jlen = 0;
    native_resource_get_synthetic_jpeg(&jpeg, &jlen);
    if (!jpeg || jlen < 4) {
        res_send_503(session, false);
        return;
    }
    g_res_session = session;
    res_start_jpeg_stream(session, jpeg, jlen, false);
}''',
        'static void CloseSession(HAPIPSessionDescriptor* session);':
        'static void CloseSession(HAPIPSessionDescriptor* session);\nstatic void res_abort_session(HAPIPSessionDescriptor* session);',
        '    HAPLogDebug(&logObject, "session:%p:closing", (const void*) session);':
        '    HAPLogDebug(&logObject, "session:%p:closing", (const void*) session);\n    res_abort_session(session);',
        '        if ((session->state == kHAPIPSessionState_Reading) && (session->inboundBuffer.position == 0) &&\n'
        '            (session->numEventNotificationFlags > 0)) {':
        '        if ((session->state == kHAPIPSessionState_Reading) && (session->inboundBuffer.position == 0) &&\n'
        '            (session->numEventNotificationFlags > 0) && !(session == g_res_session && g_res_pending)) {',
        '        if (session->accessorySerializationIsInProgress) {\n'
        '            // Session is already prepared for writing\n'
        '            HAPAssert(session->outboundBuffer.data);\n'
        '            HAPAssert(session->outboundBuffer.position <= session->outboundBuffer.limit);\n'
        '            HAPAssert(session->outboundBuffer.limit <= session->outboundBuffer.capacity);\n'
        '            HAPAssert(session->state == kHAPIPSessionState_Writing);\n'
        '        } else {':
        '        if (session->accessorySerializationIsInProgress ||\n'
        '            (session == g_res_session && (g_res_pending || g_res_streaming))) {\n'
        '            // Session is already prepared for writing or awaiting async live snapshot\n'
        '        } else {',
        '            if (session->numEventNotificationFlags > 0) {\n'
        '                HAPAssert(session->securitySession.type == kHAPIPSecuritySessionType_HAP);\n'
        '                schedule_event_notifications(session->server);\n'
        '            }':
        '            if (session->numEventNotificationFlags > 0 && !(session == g_res_session && g_res_pending)) {\n'
        '                HAPAssert(session->securitySession.type == kHAPIPSecuritySessionType_HAP);\n'
        '                schedule_event_notifications(session->server);\n'
        '            }',
        '        HAPPlatformTCPStreamEvent interests = { .hasBytesAvailable = (session->state == kHAPIPSessionState_Reading),\n'
        '                                                .hasSpaceAvailable = (session->state == kHAPIPSessionState_Writing) };\n'
        '        if ((session->state == kHAPIPSessionState_Reading) || (session->state == kHAPIPSessionState_Writing)) {':
        '        bool res_paused = (session == g_res_session && g_res_pending);\n'
        '        HAPPlatformTCPStreamEvent interests = { .hasBytesAvailable = !res_paused && (session->state == kHAPIPSessionState_Reading),\n'
        '                                                .hasSpaceAvailable = !res_paused && (session->state == kHAPIPSessionState_Writing) };\n'
        '        if (!res_paused && ((session->state == kHAPIPSessionState_Reading) || (session->state == kHAPIPSessionState_Writing))) {',
        '            } else if (session->accessorySerializationIsInProgress) {\n'
        '                handle_accessory_serialization(session);\n'
        '            } else {':
        '            } else if (session->accessorySerializationIsInProgress) {\n'
        '                handle_accessory_serialization(session);\n'
        '            } else if (session == g_res_session && g_res_streaming) {\n'
        '                if (!res_pump_chunk(session)) {\n'
        '                    g_res_streaming = false;\n'
        '                    g_res_session = NULL;\n'
        '                    g_res_data = NULL;\n'
        '                    g_res_len = 0;\n'
        '                    HAPIPByteBufferClear(b);\n'
        '                    handle_output_completion(session);\n'
        '                }\n'
        '            } else {',
    }, 'HAPIPAccessoryServerCam.c')
    aes_icm_mbedtls = adapt(srtp / 'crypto/cipher/aes_icm_mbedtls.c', {
        '    case SRTP_AES_ICM_192_KEY_LEN_WSALT:\n'
        '        (*c)->algorithm = SRTP_AES_ICM_192;\n'
        '        (*c)->type = &srtp_aes_icm_192;\n'
        '        icm->key_size = SRTP_AES_192_KEY_LEN;\n'
        '        break;':
        '#ifdef GCM\n'
        '    case SRTP_AES_ICM_192_KEY_LEN_WSALT:\n'
        '        (*c)->algorithm = SRTP_AES_ICM_192;\n'
        '        (*c)->type = &srtp_aes_icm_192;\n'
        '        icm->key_size = SRTP_AES_192_KEY_LEN;\n'
        '        break;\n'
        '#endif',
        'const srtp_cipher_type_t srtp_aes_icm_192 = {':
        '#ifdef GCM\nconst srtp_cipher_type_t srtp_aes_icm_192 = {',
        '    &srtp_aes_icm_192_test_case_0,        /* */\n'
        '    SRTP_AES_ICM_192                      /* */\n'
        '};':
        '    &srtp_aes_icm_192_test_case_0,        /* */\n'
        '    SRTP_AES_ICM_192                      /* */\n'
        '};\n#endif',
    }, 'aes_icm_mbedtls.c')
    srtp_files = [
        'srtp/srtp.c',
        'crypto/cipher/cipher.c',
        'crypto/cipher/cipher_test_cases.c',
        'crypto/cipher/null_cipher.c',
        'crypto/hash/auth.c',
        'crypto/hash/auth_test_cases.c',
        'crypto/hash/null_auth.c',
        'crypto/hash/hmac_mbedtls.c',
        'crypto/kernel/alloc.c',
        'crypto/kernel/crypto_kernel.c',
        'crypto/kernel/err.c',
        'crypto/kernel/key.c',
        'crypto/math/datatypes.c',
        'crypto/replay/rdb.c',
        'crypto/replay/rdbx.c',
    ]
    opus_files = (
        ['src/opus.c', 'src/opus_encoder.c', 'src/opus_decoder.c', 'src/repacketizer.c', 'src/extensions.c']
        + parse_mk_list(opus / 'silk_sources.mk', 'SILK_SOURCES')
        + parse_mk_list(opus / 'silk_sources.mk', 'SILK_SOURCES_FIXED')
        + parse_mk_list(opus / 'celt_sources.mk', 'CELT_SOURCES')
    )
    opus_flags = [
        '-DOPUS_BUILD=1', '-DFIXED_POINT=1', '-DDISABLE_FLOAT_API=1',
        '-DUSE_ALLOCA=1', '-DHAVE_LRINT=1', '-DHAVE_LRINTF=1',
        '-Wno-sign-compare', '-Wno-unused-variable', '-Wno-unused-function',
        '-Wno-tautological-constant-out-of-range-compare',
    ]
    cam_specs = [(p, p.name + '.o', []) for p in common_units] + [
        (ip_srv_cam, 'HAPIPAccessoryServerCam.c.o', []),
        (main_cam, 'MainCam.c.o', []),
        (src / 'state.c', 'state_cam.c.o', ['-DNATIVE_HAP_PORT=51930']),
        (src / 'camera.c', 'camera.c.o', []),
        (src / 'talk_pacer.c', 'talk_pacer.c.o', []),
        (src / 'rtsp_client.c', 'rtsp_client.c.o', []),
        (src / 'snapshot_client.c', 'snapshot_client.c.o', []),
        (media / 'relay.c', 'relay.c.o', []),
        (media / 'session.c', 'session.c.o', []),
        (media / 'talkback.c', 'talkback.c.o', []),
        (aes_icm_mbedtls, 'srtp_aes_icm_mbedtls.c.o',
         ['-DHAVE_CONFIG_H', '-Wno-unused-function', '-I' + str(srtp / 'crypto/cipher')]),
        *[(srtp / f, 'srtp_' + Path(f).name + '.o', ['-DHAVE_CONFIG_H', '-Wno-unused-function'])
          for f in srtp_files],
        *[(opus / f, 'opus_' + Path(f).name + '.o', opus_flags) for f in opus_files],
    ]
    build_target('nest-hap-cam', cam_specs)
    if arm:
        build_target('test-entropy', [
            (src / 'test-entropy.c', 'test-entropy.c.o', []),
            (src / 'state.c', 'state_cam.c.o', ['-DNATIVE_HAP_PORT=51930']),
            (tls / 'library/entropy.c', 'entropy.c.o', []),
            (tls / 'library/entropy_poll.c', 'entropy_poll.c.o', []),
            (tls / 'library/timing.c', 'timing.c.o', []),
            (tls / 'library/ctr_drbg.c', 'ctr_drbg.c.o', []),
            (tls / 'library/sha512.c', 'sha512.c.o', []),
            (tls / 'library/aes.c', 'aes.c.o', []),
            (tls / 'library/aesni.c', 'aesni.c.o', []),
            (tls / 'library/platform_util.c', 'platform_util.c.o', []),
        ])
