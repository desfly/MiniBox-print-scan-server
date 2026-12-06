import socket,sys,time
host='127.0.0.1'; port=18631
doc=(b'MiniBox-STREAM-0123456789\n'*4096)
body = (b'\x02\x00\x00\x02\x00\x00\x00\x33\x01'
        b'\x49\x00\x0fdocument-format\x00\x18application/octet-stream\x03'
        + doc)
head=(b'POST /ipp/print HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Type: application/ipp\r\nContent-Length: '+str(len(body)).encode()+b'\r\nConnection: close\r\n\r\n')
s=socket.create_connection((host,port))
wire=head+body
for i in range(0,len(wire),997):
    s.sendall(wire[i:i+997])
    if i<5000: time.sleep(0.001)
resp=b''
while True:
    x=s.recv(4096)
    if not x: break
    resp+=x
s.close()
header, ipp = resp.split(b'\r\n\r\n', 1)
if b'200 OK' not in header or ipp[2:4] != b'\x00\x00':
    sys.exit(f'Print-Job failed: {resp!r}')
open('/tmp/large.expected','wb').write(doc)
print(len(doc))
