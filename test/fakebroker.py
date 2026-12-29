"""Tiny MQTT-over-WebSocket broker (:9001/mqtt) and ntfy look-alike (:9002) for tests, with spec-like behaviour."""
import asyncio, json, http, sys
from websockets.asyncio.server import serve
subs = {}; ntfy = {}
def enc(n):
    r = b''
    while True:
        d = n & 127; n >>= 7; r += bytes([d | (128 if n else 0)])
        if not n: return r
async def mqtt(ws):
    assert ws.subprotocol == 'mqtt'
    buf = b''; mine = []
    try:
        async for m in ws:
            assert isinstance(m, bytes); buf += m
            while len(buf) > 1:
                n = 0; i = 1; sh = 0
                while True:
                    d = buf[i]; n |= (d & 127) << sh; sh += 7; i += 1
                    if d < 128: break
                if len(buf) < i + n: break
                t, body, buf = buf[0], buf[i:i+n], buf[i+n:]
                if t == 0x10: assert body[:7] == b'\0\4MQTT\4'; await ws.send(b'\x20\2\0\0')
                elif t == 0x82:
                    l = int.from_bytes(body[2:4], 'big'); k = body[4:4+l]; subs.setdefault(k, set()).add(ws); mine.append(k); await ws.send(b'\x90\3' + body[:2] + b'\0')
                elif t == 0x30:
                    l = int.from_bytes(body[:2], 'big'); p = b'\x30' + enc(len(body)) + body
                    for w in list(subs.get(body[2:2+l], ())): await w.send(p[:50]); await w.send(p[50:])   # split on purpose
                elif t == 0xC0: await ws.send(b'\xd0\0')
    finally:
        for k in mine: subs[k].discard(ws)
async def ntfy_ws(ws):
    t = ws.request.path.split('/')[1]; ntfy.setdefault(t, set()).add(ws)
    await ws.send(json.dumps({"id": "a", "time": 1, "event": "open", "topic": t}, separators=(',', ':')))
    try: await ws.wait_closed()
    finally: ntfy[t].discard(ws)
async def ntfy_http(r, w):
    # plain HTTP front: POST publishes; everything else is refused
    try:
        h = (await r.readuntil(b'\r\n\r\n')).decode(); path = h.split()[1].strip('/')
        n = [int(l.split(':')[1]) for l in h.split('\r\n') if l.lower().startswith('content-length')][0]; b = (await r.readexactly(n)).decode()
        for s in list(ntfy.get(path, ())): await s.send(json.dumps({"id": "b", "time": 2, "event": "message", "topic": path, "message": b}, separators=(',', ':')))
        w.write(b'HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\n{}'); await w.drain()
    finally: w.close()
async def front(r, w):
    # route by method: GET upgrade -> :9003 websocket server, POST -> publish
    first = await r.readexactly(4)
    if first == b'POST':
        rr = asyncio.StreamReader(); rr.feed_data(first)
        async def pump():
            while d := await r.read(4096): rr.feed_data(d)
            rr.feed_eof()
        asyncio.create_task(pump()); return await ntfy_http(rr, w)
    r2, w2 = await asyncio.open_connection('127.0.0.1', 9003); w2.write(first)
    async def cp(a, b):
        try:
            while d := await a.read(4096): b.write(d); await b.drain()
        except Exception: pass
        b.close()
    await asyncio.gather(cp(r, w2), cp(r2, w))
async def main():
    async with serve(mqtt, '127.0.0.1', 9001, subprotocols=['mqtt']), serve(ntfy_ws, '127.0.0.1', 9003):
        s = await asyncio.start_server(front, '127.0.0.1', 9002); await s.serve_forever()
asyncio.run(main())
