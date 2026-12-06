#!/bin/sh
set -eu
cc -std=c99 -Wall -Wextra -Werror -pedantic src/minibox-discoveryd/wsd_metadata.c src/minibox-discoveryd/wsd_print.c src/minibox-discoveryd/wsd_mtom.c src/minibox-discoveryd/wsd_raw_bridge.c src/minibox-discoveryd/wsd_identity.c src/minibox-discoveryd/wsd.c -o /tmp/minibox-wsd-cgi
cc -std=c99 -Wall -Wextra -Werror -pedantic tests/test-wsd-mtom.c src/minibox-discoveryd/wsd_mtom.c -o /tmp/test-wsd-mtom
cc -std=c99 -Wall -Wextra -Werror -pedantic tests/test-wsd-raw-bridge.c src/minibox-discoveryd/wsd_raw_bridge.c -o /tmp/test-wsd-raw-bridge
/tmp/test-wsd-raw-bridge
/tmp/test-wsd-mtom
cc -std=c99 -Wall -Wextra -Werror -pedantic -DMINIBOX_TEST_PRINT_SINK src/minibox-printerd/main.c src/minibox-printerd/http_body.c src/minibox-ipp/ipp.c src/minibox-raster/pwg_to_pcl_v2.c src/minibox-usb/m1522_presence.c -ljpeg -o /tmp/minibox-printerd
cc -std=c99 -Wall -Wextra -Werror -pedantic -DMINIBOX_TEST_SCAN_BACKEND src/minibox-scand/main.c src/minibox-scand/scan_session.c src/minibox-scand/scan_backend.c src/minibox-escl/escl.c src/minibox-discoveryd/wsd_identity.c src/minibox-printerd/http_body.c src/minibox-usb/m1522_presence.c -o /tmp/minibox-scand
USBROOT=$(mktemp -d)
mkdir -p "$USBROOT/1-1"
printf '03f0\n' >"$USBROOT/1-1/idVendor"
printf '4517\n' >"$USBROOT/1-1/idProduct"
export MINIBOX_USB_SYSFS_ROOT="$USBROOT"
trap 'rm -rf "$USBROOT"' EXIT INT TERM
MINIBOX_TEST_PRINT_FILE=/tmp/printed.bin /tmp/minibox-printerd 18631 >/tmp/printerd.log 2>&1 & P=$!
/tmp/minibox-scand 18080 >/tmp/scand.log 2>&1 & S=$!
trap 'kill $P $S 2>/dev/null || true; rm -rf "$USBROOT"' EXIT INT TERM
sleep 1
curl -fsS http://127.0.0.1:18631/health | grep -q 'printerd ok'
curl -fsSI http://127.0.0.1:18631/ipp/print 2>/dev/null | grep -qi '^Cache-Control: no-cache' || { curl -sS -D /tmp/ipp-cache.headers -o /dev/null http://127.0.0.1:18631/ipp/print; grep -qi '^Cache-Control: no-cache' /tmp/ipp-cache.headers; }
curl -fsS http://127.0.0.1:18080/health | grep -q 'scand ok'
command -v ipptool >/dev/null
python3 - <<'PY'
from pathlib import Path
def be32(v): return int(v).to_bytes(4,'big')
h=bytearray(1796)
h[:9]=b'PwgRaster'
h[276:280]=be32(300); h[280:284]=be32(300)
h[352:356]=be32(595); h[356:360]=be32(842)
h[372:376]=be32(8); h[376:380]=be32(2)
h[384:388]=be32(8); h[388:392]=be32(8); h[392:396]=be32(8)
h[396:400]=be32(0); h[400:404]=be32(18); h[420:424]=be32(1)
Path('tests/minibox-pwg.ras').write_bytes(
    b'RaS2'+bytes(h)+bytes([1,249,0,255,0,255,0,255,0,255]))
PY
ipptool -tv -f tests/minibox-pwg.ras ipp://127.0.0.1:18631/ipp/print tests/ipp-driverless.test
# RFC 8010 framing regression: metadata operations must work with chunked
# transfer, not only with Content-Length. No print sink is opened.
python3 - <<'PY'
import socket
body = bytes([2,0,0,11,0,0,0,73,1,3])
request = (b'POST /ipp/print HTTP/1.1\r\nHost: 127.0.0.1:18631\r\n'
           b'Content-Type: application/ipp\r\nTransfer-Encoding: chunked\r\n'
           b'Connection: close\r\n\r\n'
           + (f'{len(body):X}\r\n'.encode() + body + b'\r\n0\r\n\r\n'))
with socket.create_connection(('127.0.0.1',18631), timeout=5) as conn:
    conn.sendall(request)
    conn.shutdown(socket.SHUT_WR)
    response = b''
    while True:
        data = conn.recv(8192)
        if not data: break
        response += data
headers, payload = response.split(b'\r\n\r\n',1)
assert b'HTTP/1.1 200 OK' in headers, headers
assert b'application/ipp' in headers, headers
assert payload[:8] == bytes([2,0,0,0,0,0,0,73]), payload[:12].hex()
assert b'printer-name' in payload, 'chunked metadata lost printer attributes'
PY
curl -fsS http://127.0.0.1:18080/eSCL/ScannerCapabilities >/tmp/escl-caps.xml
curl -fsS http://127.0.0.1:18080/eSCL/ScannerStatus >/tmp/escl-status.xml
python3 - <<'PY'
import xml.etree.ElementTree as ET
scan='http://schemas.hp.com/imaging/escl/2011/05/03'
pwg='http://www.pwg.org/schemas/2010/12/sm'
caps=ET.parse('/tmp/escl-caps.xml').getroot()
assert caps.tag==f'{{{scan}}}ScannerCapabilities'
assert caps.find(f'{{{pwg}}}Version').text=='2.63'
assert caps.find(f'{{{pwg}}}MakeAndModel').text=='M1522n NET'
assert caps.find(f'{{{scan}}}Platen/{{{scan}}}PlatenInputCaps') is not None
assert caps.find(f'{{{scan}}}Adf/{{{scan}}}AdfSimplexInputCaps') is not None
colors=[x.text for x in caps.findall('.//{%s}ColorMode'%scan)]
assert colors==['RGB24','Grayscale8','RGB24','Grayscale8'], colors
formats=[x.text for x in caps.findall('.//{%s}DocumentFormat'%pwg)]
assert formats==['image/jpeg','image/jpeg'], formats
status=ET.parse('/tmp/escl-status.xml').getroot()
assert status.find(f'{{{pwg}}}State').text=='Idle'
assert status.find(f'{{{scan}}}State') is None
PY
printf '\002\000\000\013\000\000\000\001\003' >/tmp/ipp.req
curl -fsS -o /tmp/ipp.out -H 'Content-Type: application/ipp' --data-binary @/tmp/ipp.req http://127.0.0.1:18631/ipp/print
python3 - <<'PY'
from pathlib import Path

data = Path('/tmp/ipp.out').read_bytes()
assert len(data) > 9, f'Get-Printer-Attributes response too short: {len(data)}'
assert data[:8] == b'\x02\x00\x00\x00\x00\x00\x00\x01', data[:8].hex()
assert data[8] == 0x01, f'expected mandatory operation-attributes group, got 0x{data[8]:02x}'
# Decode the first two operation attributes and demand their RFC 8011 order.
pos = 9
for expected_tag, expected_name, expected_value in (
    (0x47, b'attributes-charset', b'utf-8'),
    (0x48, b'attributes-natural-language', b'en'),
):
    tag = data[pos]
    pos += 1
    key_len = int.from_bytes(data[pos:pos+2], 'big')
    pos += 2
    key = data[pos:pos+key_len]
    pos += key_len
    value_len = int.from_bytes(data[pos:pos+2], 'big')
    pos += 2
    value = data[pos:pos+value_len]
    pos += value_len
    assert (tag, key, value) == (expected_tag, expected_name, expected_value), (tag, key, value)
assert data[pos] == 0x04, f'missing printer-attributes group at {pos}'
for value in (
    b'printer-name',
    b'M1522n NET',
    b'printer-make-and-model',
    b'HP LaserJet M1522n',
    b'printer-uri-supported',
    b'operations-supported',
    b'ipp-versions-supported',
    b'image/pwg-raster',
    b'pwg-raster-document-resolution-supported',
    b'pwg-raster-document-type-supported',
    b'sgray_8',
):
    assert value in data, f'missing IPP attribute/value: {value!r}'
assert b'ipp://127.0.0.1:18631/ipp/print' in data, 'printer URI does not match the connected address and port'
assert b'black_1' not in data, 'black_1 must not be advertised: Windows otherwise rasterizes grayscale to 1-bit'
assert b'srgb_8' not in data, 'srgb_8 must not be advertised by a monochrome printer contract'
assert data[-1:] == b'\x03', 'IPP response missing end-of-attributes tag'
PY
# A PDF is NOT supported by this raw USB bridge. Neither Print-Job nor
# Validate-Job may advertise success, and unsupported bytes must not reach USB.
python3 - <<'PY'
from pathlib import Path
def build(op):
    key=b'document-format'
    value=b'application/pdf'
    attrs=(bytes((2,0,0,op,0,0,0,19,1,0x49))+
           len(key).to_bytes(2,'big')+key+
           len(value).to_bytes(2,'big')+value+b'\x03')
    return attrs + (b'%PDF-1.4\nnot a printer language\n' if op == 2 else b'')
Path('/tmp/unsupported-print.req').write_bytes(build(2))
Path('/tmp/unsupported-validate.req').write_bytes(build(4))
PY
rm -f /tmp/printed.bin
curl -fsS -o /tmp/unsupported-print.out -H 'Content-Type: application/ipp' --data-binary @/tmp/unsupported-print.req http://127.0.0.1:18631/ipp/print
curl -fsS -o /tmp/unsupported-validate.out -H 'Content-Type: application/ipp' --data-binary @/tmp/unsupported-validate.req http://127.0.0.1:18631/ipp/print
python3 - <<'PY'
from pathlib import Path
for label in ('print','validate'):
    wire=Path('/tmp/unsupported-'+label+'.out').read_bytes()
    assert len(wire)>9 and wire[2:4]==b'\x04\x0a', (label,wire.hex())
assert not Path('/tmp/printed.bin').exists(), 'unsupported document was sent to the print sink'
PY
# Explicitly request octet-stream for the legacy RAW/PCL5 print regression.
# A request without document-format legitimately uses the advertised PWG default.
python3 - <<'PY'
from pathlib import Path
key = b'document-format'
value = b'application/octet-stream'
ipp = (bytes((2,0,0,2,0,0,0,2,1,0x49)) +
       len(key).to_bytes(2,'big') + key +
       len(value).to_bytes(2,'big') + value + b'\x03')
Path('/tmp/print.req').write_bytes(ipp + b'\x1bEHello MiniBox\x0c\x1bE')
PY
printf '\033EHello MiniBox\014\033E' >/tmp/document.expected
curl -fsS -o /tmp/print.out -H 'Content-Type: application/ipp' --data-binary @/tmp/print.req http://127.0.0.1:18631/ipp/print
cmp /tmp/document.expected /tmp/printed.bin
# Android-style driverless path: accept image/pwg-raster and map it to
# documented PCL XL raster semantics. srgb_8 stays eRGB/e8Bit DirectPixel so
# the M1522 performs its own monochrome rendering/halftoning.
# Physical acceptance remains a hardware test after the host-side contract is green.
python3 - <<'PY'
from pathlib import Path
def be32(v): return int(v).to_bytes(4,'big')
h=bytearray(1796)
h[:9]=b'PwgRaster'
h[276:280]=be32(300); h[280:284]=be32(300)
h[352:356]=be32(595); h[356:360]=be32(842)
h[372:376]=be32(8); h[376:380]=be32(2)
h[384:388]=be32(8); h[388:392]=be32(24); h[392:396]=be32(24)
h[396:400]=be32(0); h[400:404]=be32(19); h[420:424]=be32(3)
# one RGB row repeated twice: 4 white pixels followed by 4 black pixels
raster=b'RaS2'+bytes(h)+bytes([1,3,255,255,255,3,0,0,0])
key=b'document-format'; value=b'image/pwg-raster'
ipp=(bytes((2,0,0,2,0,0,0,55,1,0x49))+
     len(key).to_bytes(2,'big')+key+
     len(value).to_bytes(2,'big')+value+b'\x03'+raster)
Path('/tmp/pwg-print.req').write_bytes(ipp)
PY
curl -fsS -o /tmp/pwg-print.out -H 'Content-Type: application/ipp' --data-binary @/tmp/pwg-print.req http://127.0.0.1:18631/ipp/print
python3 - <<'PY'
from pathlib import Path
wire=Path('/tmp/pwg-print.out').read_bytes()
assert len(wire)>9 and wire[2:4]==b'\x00\x00', wire.hex()
out=Path('/tmp/printed.bin').read_bytes()
assert b'@PJL ENTER LANGUAGE=PCLXL' in out
assert b') HP-PCL XL;2;1;' in out
assert b'\xc0\x02\xf8\x03\x6a' in out, out.hex()  # ColorSpace=eRGB; SetColorSpace
assert b'\xc0\x02\xf8\x65\xb1\xfa' in out, out.hex()  # CompressMode=eJPEG; ReadImage
assert b'\xff\xd8\xff\xe0' in out and b'JFIF' in out, out.hex()
PY
# With document-format omitted, RFC 8011 selects advertised image/pwg-raster.
# Exercise the live Print-Job path, not only the small IPP parser unit test.
python3 - <<'PY'
from pathlib import Path
explicit=Path('/tmp/pwg-print.req').read_bytes()
group=explicit.index(b'document-format')-3
assert explicit[group]==0x49
name_len=int.from_bytes(explicit[group+1:group+3],'big')
val_len_pos=group+3+name_len
val_len=int.from_bytes(explicit[val_len_pos:val_len_pos+2],'big')
end=val_len_pos+2+val_len
assert explicit[end]==3
default=explicit[:group] + b'\x03' + explicit[end+1:]
Path('/tmp/pwg-default-print.req').write_bytes(default)
PY
curl -fsS -o /tmp/pwg-default-print.out -H 'Content-Type: application/ipp' --data-binary @/tmp/pwg-default-print.req http://127.0.0.1:18631/ipp/print
python3 - <<'PY'
from pathlib import Path
wire=Path('/tmp/pwg-default-print.out').read_bytes()
assert len(wire)>9 and wire[2:4]==b'\x00\x00',wire.hex()
out=Path('/tmp/printed.bin').read_bytes()
assert b'@PJL ENTER LANGUAGE=PCLXL' in out, 'omitted format did not produce PCL XL'
assert b'JFIF' in out, 'omitted format did not encode JPEG'
PY
# The HP USB submission boundaries must not depend on the HTTP framing.
python3 - <<'PY'
from pathlib import Path
from random import Random
from re import findall
from struct import pack_into
from urllib.request import Request, urlopen

small = Path('/tmp/pwg-default-print.req').read_bytes()
raster_offset = small.index(b'RaS2')
header = bytearray(Path('tests/minibox-pwg.ras').read_bytes()[4:1800])
for offset in (372, 376, 392):
    pack_into('>I', header, offset, 1024)
rng = Random(1522)
rows = bytearray()
for _ in range(1024):
    rows.append(0)  # PWG row repeat count minus one.
    pixels = rng.randbytes(1024)
    for offset in range(0, len(pixels), 128):
        rows.append(129)  # A run of 128 literal bytes.
        rows.extend(pixels[offset:offset + 128])
body = small[:raster_offset] + b'RaS2' + header + rows
log = Path('/tmp/printerd.log')
block = 256 * 1024
previous = None
for framing in ('length', 'chunked'):
    start = log.stat().st_size
    data = body if framing == 'length' else (
        body[offset:offset + 8192] for offset in range(0, len(body), 8192)
    )
    request = Request('http://127.0.0.1:18631/ipp/print', data=data,
                      headers={'Content-Type': 'application/ipp'})
    with urlopen(request, timeout=20) as reply:
        wire = reply.read()
    assert len(wire) > 9 and wire[2:4] == b'\x00\x00', wire.hex()
    printed = Path('/tmp/printed.bin').read_bytes()
    assert printed.endswith(b'\x1b%-12345X@PJL EOJ\n\x1b%-12345X')
    writes = [int(n) for n in findall(rb'minibox-test-sink: write_bytes=(\d+)',
                                      log.read_bytes()[start:])]
    full, tail = divmod(len(printed), block)
    assert full and tail and writes == [block] * full + [tail], writes
    if previous is not None:
        assert printed == previous, 'HTTP framing changed the PCL XL stream'
    previous = printed
    print(f'PWG {framing} USB blocks: {writes}')
PY
python3 tests/test-windows-ipp-job.py
python3 tests/test-large-print.py >/tmp/large.size
[ "$(cat /tmp/large.size)" -gt 65536 ]
cmp /tmp/large.expected /tmp/printed.bin
cat >/tmp/scan.xml <<'EOF'
<?xml version="1.0"?><scan:ScanSettings xmlns:scan="http://schemas.hp.com/imaging/escl/2011/05/03"><scan:InputSource>Platen</scan:InputSource><scan:XResolution>300</scan:XResolution><scan:ColorMode>RGB24</scan:ColorMode></scan:ScanSettings>
EOF
python3 - <<'PY'
import socket, time
body = open('/tmp/scan.xml', 'rb').read()
head = (b'POST /eSCL/ScanJobs HTTP/1.1\r\nHost: minibox\r\nContent-Type: text/xml\r\nContent-Length: ' + str(len(body)).encode() + b'\r\nConnection: close\r\n\r\n')
s = socket.create_connection(('127.0.0.1', 18080))
wire = head + body
for offset in range(0, len(wire), 17):
    s.sendall(wire[offset:offset + 17])
    time.sleep(.001)
response = b''
while True:
    chunk = s.recv(4096)
    if not chunk: break
    response += chunk
s.close()
assert b'201 Created' in response, response
open('/tmp/scan.headers', 'wb').write(response.split(b'\r\n\r\n', 1)[0] + b'\r\n')
PY
grep -qi '^Location: /eSCL/ScanJobs/1' /tmp/scan.headers
for suffix in '' /Incorrect /NextDocumentExtra; do
    [ "$(curl -sS -o /dev/null -w '%{http_code}' "http://127.0.0.1:18080/eSCL/ScanJobs/1$suffix")" = 404 ]
done
code=$(curl -sS -D /tmp/next.headers -o /tmp/next.out -w '%{http_code}' http://127.0.0.1:18080/eSCL/ScanJobs/1/NextDocument); [ "$code" = 200 ]
grep -qi '^Content-Type: image/jpeg' /tmp/next.headers
printf '\377\330MINIBOX\377\331' >/tmp/next.expected
cmp /tmp/next.expected /tmp/next.out
# A real backend-open failure must return 503 AND release the eSCL job state,
# so the next valid ScanJobs POST does not become permanently stuck at 409.
MINIBOX_TEST_SCAN_OPEN_FAIL=1 /tmp/minibox-scand 18081 >/tmp/scand-open-fail.log 2>&1 & F=$!
trap 'kill $P $S $F 2>/dev/null || true; rm -rf "$USBROOT"' EXIT INT TERM
sleep 1
code=$(curl -sS -D /tmp/failed-job1.headers -o /tmp/failed-job1.out -w '%{http_code}' -H 'Content-Type: text/xml' --data-binary @/tmp/scan.xml http://127.0.0.1:18081/eSCL/ScanJobs)
[ "$code" = 201 ]
grep -qi '^Location: /eSCL/ScanJobs/1' /tmp/failed-job1.headers
code=$(curl -sS -o /tmp/failed-next.out -w '%{http_code}' http://127.0.0.1:18081/eSCL/ScanJobs/1/NextDocument)
[ "$code" = 503 ]
grep -q 'M1522 scan backend unavailable' /tmp/failed-next.out
code=$(curl -sS -D /tmp/failed-job2.headers -o /tmp/failed-job2.out -w '%{http_code}' -H 'Content-Type: text/xml' --data-binary @/tmp/scan.xml http://127.0.0.1:18081/eSCL/ScanJobs)
[ "$code" = 201 ]
grep -qi '^Location: /eSCL/ScanJobs/2' /tmp/failed-job2.headers
grep -q 'stage=backend-open' /tmp/scand-open-fail.log
code=$(curl -sS -o /dev/null -w '%{http_code}' -X DELETE http://127.0.0.1:18081/eSCL/ScanJobs/2)
[ "$code" = 200 ]
code=$(curl -sS -o /dev/null -w '%{http_code}' -H 'Content-Type: text/xml' --data-binary @/tmp/scan.xml http://127.0.0.1:18081/eSCL/ScanJobs)
[ "$code" = 201 ]
# Failure on the *first image read* must not produce HTTP 200 or a fake JPEG.
MINIBOX_TEST_SCAN_READ_FAIL=1 /tmp/minibox-scand 18082 >/tmp/scand-read-fail.log 2>&1 & R=$!
trap 'kill $P $S $F $R 2>/dev/null || true; rm -rf "$USBROOT"' EXIT INT TERM
sleep 1
code=$(curl -sS -D /tmp/read-job1.headers -o /tmp/read-job1.out -w '%{http_code}' -H 'Content-Type: text/xml' --data-binary @/tmp/scan.xml http://127.0.0.1:18082/eSCL/ScanJobs)
[ "$code" = 201 ]
code=$(curl -sS -D /tmp/read-next.headers -o /tmp/read-next.out -w '%{http_code}' http://127.0.0.1:18082/eSCL/ScanJobs/1/NextDocument)
[ "$code" = 503 ]
grep -qi '^Content-Type: text/plain' /tmp/read-next.headers
grep -q 'M1522 scan backend unavailable' /tmp/read-next.out
grep -q 'stage=image-read' /tmp/scand-read-fail.log
code=$(curl -sS -D /tmp/read-job2.headers -o /tmp/read-job2.out -w '%{http_code}' -H 'Content-Type: text/xml' --data-binary @/tmp/scan.xml http://127.0.0.1:18082/eSCL/ScanJobs)
[ "$code" = 201 ]
grep -qi '^Location: /eSCL/ScanJobs/2' /tmp/read-job2.headers
# A discovery/port probe with no print bytes must never open the USB device.
# The test sink truncates its output on USB open, so retain the existing file
# and check that an empty TCP session leaves it untouched.
python3 - <<'PY'
from pathlib import Path
import socket
p=Path('/tmp/printed.bin')
before=p.read_bytes()
with socket.create_connection(('127.0.0.1',19100),timeout=5):
    pass
import time
time.sleep(.1)
assert p.read_bytes()==before, 'Empty RAW probe unexpectedly claimed USB'
PY
# RAW TCP test: a Windows HP PCL6 job must reach USB unchanged.
# The test server uses port 19100 to avoid privileged/default port 9100.
python3 - <<'PY'
import socket
from pathlib import Path
payload = (b'\x1b%-12345X@PJL ENTER LANGUAGE=PCLXL\n'
           b') HP-PCL XL;2;1;Comment regression\n'
           + bytes([0xd1,0x58,0x02,0x58,0x02,0xf8,0x89,0x41,0x42])
           + b'\x1b%-12345X@PJL EOJ\n\x1b%-12345X')
with socket.create_connection(('127.0.0.1',19100),timeout=5) as sock:
    sock.sendall(payload)
Path('/tmp/expected-raw-pclxl.bin').write_bytes(payload)
PY
cmp /tmp/expected-raw-pclxl.bin /tmp/printed.bin
grep -q 'raw9100 bytes=' /tmp/printerd.log
echo 'MFP server transport contract OK'
