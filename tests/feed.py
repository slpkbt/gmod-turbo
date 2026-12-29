"""Windows feed integration tests. Local cases require pip install cryptography."""
import base64
import hashlib
import http.server
import io
import json
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import threading
import warnings
import zipfile

ROOT = Path(__file__).resolve().parents[1]
CSP = Path(os.environ['WINDIR']) / 'Microsoft.NET/Framework64/v4.0.30319/csc.exe'
EXE = 'GModTurbo.Update.exe'
PACKAGE, MANIFEST, SIGNATURE = 'GModTurbo-x64.zip', 'turbo-update.json', 'turbo-update.sig'
BIN = 'GModTurbo-x64/bin/win64/'
NAMES = ['d3d9.dll', 'd3d9_dxvk.dll', 'gmodturbo_probe.exe', EXE, 'gmod_turbo.ini', 'dxvk.conf']
API = '/releases?per_page=100&page=1'
WEB = '/download/v7.1.0/'


def build(work, lab):
    binary = work / 'feed.exe'
    subprocess.run([CSP, '/nologo', '/platform:x64', '/out:' + str(binary),
                    '/r:System.IO.Compression.dll', '/r:System.Web.Extensions.dll',
                    *(['/define:TURBO_LAB'] if lab else []),
                    *sorted((ROOT / 'updater').glob('Feed*.cs')), ROOT / 'tests/feed.cs'], check=True)
    return binary


def sha(data):
    return hashlib.sha256(data).hexdigest()


def package(case):
    # Tiny, inert PE header fixtures. Real payloads belong to the end-to-end game test.
    contents = {}
    for name in NAMES:
        data = bytearray(256)
        struct.pack_into('<2s58xI4sH16xHH', data, 0, b'MZ', 64, b'PE\0\0',
                         0x14c if case == 'x86' else 0x8664,
                         0x2000 if name.endswith('.dll') else 0, 0x20b)
        contents[name] = bytes(data) if name.endswith(('.dll', '.exe')) else name.encode()
    checks = {name.lower(): sha(data) for name, data in contents.items()}
    lines = ''.join(f'{sha(data)}  bin/win64/{name}\r\n' for name, data in contents.items())
    if case == 'hash':
        contents['dxvk.conf'] += b'x'
    if case == 'missing':
        contents.pop(EXE)
    stream = io.BytesIO()
    with zipfile.ZipFile(stream, 'w', zipfile.ZIP_DEFLATED) as archive:
        archive.writestr('GModTurbo-x64/payload.sha256', lines)
        archive.writestr('GModTurbo-x64/install.ps1', b'placeholder')
        for name, data in contents.items():
            archive.writestr(BIN + name, data)
        if case in ('extra', 'traversal', 'duplicate'):
            with warnings.catch_warnings():
                warnings.simplefilter('ignore', UserWarning)
                archive.writestr(BIN + dict(extra='foreign.dll', traversal='../foreign.dll',
                                           duplicate='dxvk.conf')[case], b'x')
        if case == 'link':
            link = zipfile.ZipInfo('GModTurbo-x64/LICENSE')
            link.external_attr = 0o120777 << 16
            archive.writestr(link, b'../../x')
    return stream.getvalue(), checks


class Fixture(http.server.BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def do_GET(self):
        self.server.requests.append(self.path)
        code, headers, data = self.server.routes.get(self.path, (404, {}, b''))
        self.send_response(code)
        for name, value in headers.items():
            self.send_header(name, value)
        if 'Content-Length' not in headers:
            self.send_header('Content-Length', str(len(data)))
        self.end_headers()
        self.wfile.write(data)


def release(tag='v7.1.0', size=100, **extra):
    assets = [dict(name=k, size=v, state='uploaded')
              for k, v in [(PACKAGE, size), (SIGNATURE, 384), (MANIFEST, 160)]]
    return dict(dict(tag_name=tag, published_at='2026-12-29T06:15:00Z', body='Changes',
                     assets=assets, draft=False, prerelease=False), **extra)


def feed(items, headers=None):
    return 200, headers or {}, json.dumps(items).encode()


def run(work):
    from cryptography.hazmat.primitives import hashes
    from cryptography.hazmat.primitives.asymmetric import padding, rsa

    binary = build(work, True)
    key = rsa.generate_private_key(public_exponent=65537, key_size=3072)
    modulus = base64.b64encode(key.public_key().public_numbers().n.to_bytes(384, 'big')).decode()
    (work / 'public.xml').write_text(
        f'<RSAKeyValue><Modulus>{modulus}</Modulus><Exponent>AQAB</Exponent></RSAKeyValue>')
    stage = work / 'stage'
    stage.mkdir()
    server = http.server.ThreadingHTTPServer(('127.0.0.1', 0), Fixture)
    server.requests, server.routes = [], {}
    url = 'http://127.0.0.1:' + str(server.server_port)
    threading.Thread(target=server.serve_forever, daemon=True).start()

    def check(label, *expected, current='7.0.0', channel='stable', mode='manual',
              action='check', fails=False):
        result = subprocess.run([binary, action, work, url, current, channel, mode],
                                capture_output=True, timeout=35)
        out = (result.stdout + result.stderr).decode('utf-8', 'replace')
        assert result.returncode == int(fails) and all(x in out for x in expected), (label, out)
        print('PASS', label)
        return out

    with server:
        server.routes[API] = feed([
            release('v7.1.0+one'), release('v7.10.0'), release('v7.2.0'), release('v7.12.0-alpha'),
            release('v7.12.0-beta'), release('v7.12.0-rc.2'), release('v7.12.0-rc.10'),
            release('v7.11.0', prerelease=True), release('v8.0.0', draft=True),
            release('v9.0.0', assets=[]), release('v8.3.2', published_at=None),
            release('v8.00.0'), release('v8.0.0-01'), release('v8.1.0+'), release('../v8.0.0')])
        check('stable', 'offer=7.10.0', 'date=2026-12-29 notes=Changes')
        check('preview from cache', 'cache hit', 'offer=7.12.0-rc.10', channel='preview', mode='auto')
        check('same precedence', 'offer=none', current='7.10.0+two', mode='auto')
        assert server.requests == [API]
        server.routes[API] = feed([release('v7.12.0-beta.1'), release('v7.12.0-beta.foo')])
        check('manual bypass, numeric prerelease', 'offer=7.12.0-beta.foo', channel='preview')
        server.routes[API] = feed([release('v7.12.0'), release('v7.12.0-rc.1')])
        check('prerelease to stable', 'offer=7.12.0', channel='preview', current='7.12.0-rc.2')
        server.routes[API] = feed([release('v7.12.0', prerelease=True)])
        check('GitHub prerelease flag', 'offer=none')
        check('experimental opt-in', 'offer=7.12.0', channel='preview')
        server.routes[API] = feed([release('v8.2.0')], {'Link': '<ignored>; rel="next"'})
        server.routes[API[:-1] + '2'] = feed([release('v10000000000000000000000.0.0')])
        check('pagination, large identifiers', 'offer=10000000000000000000000.0.0')
        (work / 'releases-v1.json').write_text('[')
        server.routes[API] = feed([release()])
        check('corrupt cache', 'feed HTTP 200', mode='auto')
        server.routes[API] = (302, {'Location': 'http://127.0.0.1:1/other'}, b'')
        check('redirect', 'Unexpected update host', fails=True)

        for case, error in {
            'signature': 'Invalid manifest signature',
            'target': 'Incompatible release manifest',
            'version': 'Incompatible release manifest',
            'size': 'Incompatible release manifest',
            'damaged': 'Package SHA-256 mismatch',
            'short': 'Incomplete',
            'interrupted': 'Exception',
            'malformed': 'InvalidDataException',
            'traversal': 'Unexpected or duplicate',
            'duplicate': 'Unexpected or duplicate',
            'extra': 'Unexpected or duplicate',
            'link': 'Unexpected or duplicate',
            'missing': 'Missing GModTurbo.Update.exe',
            'hash': 'Payload SHA-256 mismatch',
            'x86': 'Expected x64 PE',
            'valid': 'verified and extracted six payload files'
        }.items():
            data, expected = package(case)
            if case == 'malformed':
                data = b'not a ZIP'
            manifest = json.dumps(dict(schema=1, version='7.1.1' if case == 'version' else '7.1.0',
                                       target='win32' if case == 'target' else 'win64',
                                       size=len(data) + (case == 'size'), sha256=sha(data))).encode()
            signature = key.sign(manifest, padding.PKCS1v15(), hashes.SHA256())
            server.requests.clear()
            server.routes[API] = feed([release(size=len(data))])
            if case == 'signature':
                signature = b'\x00' * 384
            if case == 'damaged':
                data = b'x' + data[1:]
            if case == 'short':
                data = data[:-25]
            for name, body in [(PACKAGE, data), (SIGNATURE, signature), (MANIFEST, manifest)]:
                server.routes[WEB + name] = 200, {}, body
            if case == 'interrupted':
                server.routes[WEB + PACKAGE] = 200, {'Content-Length': str(len(data))}, data[:len(data) // 2]
            out = check(case, error, action='download', fails=case != 'valid')
            if case == 'interrupted':
                assert 'verified signed manifest' in out and 'verified package' not in out
                assert 'IOException' in out or 'Incomplete data' in out, out
            assert (WEB + PACKAGE in server.requests) == (case not in ['signature', 'target', 'version', 'size'])
            if case == 'valid':
                assert json.loads(out.splitlines()[-1]) == expected
                assert {p.name.lower(): sha(p.read_bytes()) for p in stage.iterdir()} == expected
            else:
                assert not list(stage.iterdir()), case
        server.routes[API] = (429, {'Retry-After': '300'}, b'')
        check('HTTP 429', 'RateLimited', fails=True)
        count = len(server.requests)
        check('backoff across processes', 'RateLimited', fails=True)
        assert len(server.requests) == count
        (work / 'releases-rate.utc').unlink()
        server.routes[API] = (403, {'X-RateLimit-Remaining': '0', 'X-RateLimit-Reset': '1999999999'}, b'')
        check('HTTP 403', 'RateLimited', fails=True)
        (work / 'releases-rate.utc').unlink()
        server.shutdown()
    check('offline', 'WebException', fails=True)


if __name__ == '__main__':
    with tempfile.TemporaryDirectory() as directory:
        path = Path(directory)
        if sys.argv[1:] in (['--live'], ['--legacy']):
            subprocess.run([build(path, False), sys.argv[1][2:], path], check=True)
        else:
            run(path)
