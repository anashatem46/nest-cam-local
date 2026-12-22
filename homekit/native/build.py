"""Build the IP-only ADK sample with the A0005 platform adapters."""
import hashlib
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import subprocess as sp
import sys

src = Path(__file__).resolve().parent
root = src.parent / 'build/native'
root.mkdir(parents=True, exist_ok=True)
arm = sys.argv[1:] == ['arm']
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
pal = adk / 'PAL/POSIX'
app = adk / 'Applications/Lightbulb'


def adapt(path, changes):
    data = path.read_text()
    for before, after in changes.items():
        assert before in data, before
        data = data.replace(before, after)
    dest = out / path.name
    if not dest.exists() or dest.read_text() != data:
        dest.write_text(data)
    return dest


# No Bonjour daemon, IPv6 or wildcard listener required.
adapt(pal / 'HAPPlatformServiceDiscovery+Init.h', {
    '#include <dns_sd.h>': 'typedef void *DNSServiceRef, *TXTRecordRef;'})
tcp = adapt(pal / 'HAPPlatformTCPStreamManager.c', {
    '#include <errno.h>': '#include <errno.h>\n#include <arpa/inet.h>\nextern struct in_addr bind_ip;',
    'PF_INET6': 'PF_INET', 'AF_INET6': 'AF_INET', 'sockaddr_in6': 'sockaddr_in',
    'sin6_': 'sin_', 'in6addr_any': 'bind_ip'})
main = adapt(app / 'Main.c', {
    '#include "App.h"': '#include "App.h"\n#include "native.h"',
    'kHAPNetworkPort_Any': '51928',
    'kHAPIPSessionStorage_DefaultNumElements': '8',
    '    InitializePlatform();': '''    native_open(argc, argv);
    InitializePlatform();
    native_setup(&platform.keyValueStore);''',
    '    HAPPlatformRunLoopRun();': '''    native_watch(&accessoryServer);
    HAPPlatformRunLoopRun();'''})
bulb = adapt(app / 'App.c', {
    '"Acme Light Bulb"': '"Nest Native Dev"', '"Acme"': '"Native Lab"',
    '"LightBulb1,1"': '"A0005 Dev"', '"099DB48E9E28"': 'native_serial',
    '#include "App.h"': '#include "App.h"\n#include "native.h"'})
units = [tcp, main, bulb, app/'DB.c', adk/'PAL/Crypto/MbedTLS/HAPMbedTLS.c',
         adk/'PAL/Mock/HAPPlatformMFiHWAuth.c', *src.glob('*.c')]
for folder in ['HAP', 'PAL', 'External/JSON', 'External/HTTP', 'External/Base64']:
    units.extend((adk / folder).glob('*.c'))
setup = adapt(adk/'HAP/HAPPairingPairSetup.c', {
    '#include "HAP+Internal.h"': '#include "HAP+Internal.h"\nextern bool native_enrolling(void);',
    'if (!server->pairSetup.sessionThatIsCurrentlyPairing || HAPAccessoryServerIsPaired(server_))':
    'if (!native_enrolling() || !server->pairSetup.sessionThatIsCurrentlyPairing || HAPAccessoryServerIsPaired(server_))'})
units[units.index(adk/'HAP/HAPPairingPairSetup.c')] = setup
units.append(pal / 'HAPPlatform.c')
for module in (' AccessorySetup AccessorySetupDisplay AccessorySetupNFC '
               'Abort Clock Log MFiTokenAuth RunLoop').split():
    units.append(pal / ('HAPPlatform' + module + '.c'))
for module in ('aes bignum chacha20 chachapoly constant_time ecdh ecp ecp_curves '
               'hkdf md md5 pkcs5 platform_util poly1305 ripemd160 sha1 sha256 sha512 '
               'ctr_drbg hmac_drbg entropy entropy_poll').split():
    units.append(tls / 'library' / (module + '.c'))
cc = ([sys.executable, '-m', 'ziglang', 'cc', '-target', 'arm-linux-musleabi',
       '-mcpu=arm1176jz_s', '-mfloat-abi=soft'] if arm else ['clang', '-arch', 'x86_64'])
flags = ['-Oz', '-ffunction-sections', '-fdata-sections', '-DIP=1',
         '-DHAP_LOG_LEVEL=0', '-DHAP_ENABLE_DEVELOPMENT_ONLY_CODE=0',
         '-Wno-nullability-completeness', '-Wno-deprecated-declarations']
flags += ['-I'+str(d) for d in [out, src, app, pal, adk/'HAP', adk/'PAL',
          adk/'External/JSON', adk/'External/HTTP', adk/'External/Base64', tls/'include']]


def compile_unit(path):
    obj = out / (path.name + '.o')
    if not obj.exists() or obj.stat().st_mtime < max(
            p.stat().st_mtime for p in [path, src/'build.py', src/'native.h']):
        extra = ['-D_POSIX_C_SOURCE=200809L'] if arm and path.name == 'HAPPlatformLog.c' else []
        sp.run([*cc, *flags, *extra, '-c', path, '-o', obj], check=True)
    return obj


with ThreadPoolExecutor(4) as pool:
    objects = list(pool.map(compile_unit, units))
link = ['-static', '-Wl,--gc-sections', '-s'] if arm else ['-Wl,-dead_strip']
sp.run([*cc, *link, *objects, '-lm', '-o', out/'nest-hap'], check=True)
