#!/usr/bin/env python3
import socket
from pathlib import Path

HOST = ("127.0.0.1", 18631)
SINK = Path("/tmp/printed.bin")

def attr(tag, name, value):
    if isinstance(value, str):
        value = value.encode()
    name = name.encode()
    return bytes([tag]) + len(name).to_bytes(2, "big") + name + len(value).to_bytes(2, "big") + value

def ipp(op, request_id, attrs=b"", document=b""):
    common = (
        b"\x01"
        + attr(0x47, "attributes-charset", "utf-8")
        + attr(0x48, "attributes-natural-language", "en")
    )
    return b"\x02\x00" + op.to_bytes(2, "big") + request_id.to_bytes(4, "big") + common + attrs + b"\x03" + document

def request(body, chunked=False, expect=False, path=b"/ipp/print"):
    s = socket.create_connection(HOST, timeout=5)
    if chunked:
        head = (
            b"POST " + path + b" HTTP/1.1\r\n"
            b"Host: minibox\r\n"
            b"Content-Type: application/ipp\r\n"
            b"Transfer-Encoding: chunked\r\n"
            b"Connection: close\r\n\r\n"
        )
        s.sendall(head)
        for offset in range(0, len(body), 37):
            chunk = body[offset : offset + 37]
            s.sendall(f"{len(chunk):X}\r\n".encode() + chunk + b"\r\n")
        s.sendall(b"0\r\n\r\n")
    else:
        head = (
            b"POST " + path + b" HTTP/1.1\r\n"
            b"Host: minibox\r\n"
            b"Content-Type: application/ipp\r\n"
            b"Content-Length: " + str(len(body)).encode() + b"\r\n"
            b"Connection: close\r\n\r\n"
        )
        if expect:
            s.sendall(head.replace(b"Connection: close", b"Expect: 100-continue\r\nConnection: close"))
            interim = b""
            while not interim.endswith(b"\r\n\r\n"):
                part = s.recv(1)
                assert part, interim
                interim += part
            assert interim == b"HTTP/1.1 100 Continue\r\n\r\n", interim
            s.sendall(body)
        else:
            s.sendall(head + body)
    response = b""
    while True:
        part = s.recv(4096)
        if not part:
            break
        response += part
    s.close()
    return response

def reply_ipp(response, status=0):
    header, data = response.split(b"\r\n\r\n", 1)
    assert b"200 OK" in header and int.from_bytes(data[2:4], "big") == status, response
    return data

def job_value(data, name):
    start = data.index(name) + len(name)
    size = int.from_bytes(data[start:start + 2], "big")
    return data[start + 2:start + 2 + size]

printer = attr(0x45, "printer-uri", "ipp://127.0.0.1:18631/ipp/print")
create = reply_ipp(request(ipp(0x0005, 101, printer), expect=True))
first = job_value(create, b"job-id")
job_uri = job_value(create, b"job-uri")
assert job_uri.startswith(b"ipp://127.0.0.1:18631/ipp/print/jobs/")
uri = attr(0x45, "job-uri", job_uri)
second = job_value(reply_ipp(request(ipp(0x0005, 102, printer))), b"job-id")
assert first != second
assert reply_ipp(request(ipp(0x000a, 103, printer))).count(b"job-id") == 2
job_path = b"/ipp/print/jobs/" + str(int.from_bytes(first, "big")).encode()
job_id = attr(0x21, "job-id", first)
second_id = attr(0x21, "job-id", second)
last = attr(0x22, "last-document", b"\x01")
unknown = attr(0x21, "job-id", b"\x7f\xff\xff\xff")
document = Path("tests/minibox-pwg.ras").read_bytes()

before = SINK.read_bytes()
for chunked in (False, True):
    reply_ipp(request(ipp(0x0006, 103, printer + unknown + last, document), chunked), 0x0406)
    assert SINK.read_bytes() == before
reply_ipp(request(ipp(0x0008, 104, printer + second_id)))
assert int.from_bytes(job_value(reply_ipp(request(ipp(0x0009, 105, uri), path=job_path)), b"job-state"), "big") == 3
reply_ipp(request(ipp(0x0006, 106, printer + job_id + last, document), chunked=True))
printed = SINK.read_bytes()
assert b"ENTER LANGUAGE=PCLXL" in printed
assert int.from_bytes(job_value(reply_ipp(request(ipp(0x0009, 107, uri))), b"job-state"), "big") == 9
reply_ipp(request(ipp(0x0006, 108, printer + job_id + last, document)), 0x0404)
reply_ipp(request(ipp(0x0006, 109, printer + second_id + last, document)), 0x0404)
assert SINK.read_bytes() == printed
print("Windows IPP job identity, chunked PWG, cancellation and HTTP 100 Continue: OK")
