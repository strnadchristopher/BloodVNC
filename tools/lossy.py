#!/usr/bin/env python3
"""A bad network for tests: forwards TCP and UDP on one local port to another.

usage: lossy.py LISTEN_PORT HOST_PORT LOSS_PERCENT DELAY_MS
Loss applies to UDP in both directions. Delay is one way and applies to both protocols.
Send SIGUSR1 to stop all UDP, which leaves TCP as the only path.
"""
import asyncio, random, signal, sys

listen, target = int(sys.argv[1]), int(sys.argv[2])
loss, delay = float(sys.argv[3]) / 100, float(sys.argv[4]) / 1000
blocked = False
count = [0, 0]


def block(*_):
    global blocked
    blocked = True


class Back(asyncio.DatagramProtocol):
    def __init__(self, front, peer):
        self.front, self.peer = front, peer

    def datagram_received(self, data, _):
        later(self.front, data, self.peer)


def later(transport, data, addr=None):
    count[0] += 1
    if blocked or random.random() < loss:
        count[1] += 1
        return
    asyncio.get_running_loop().call_later(delay, transport.sendto, data, addr)


class Front(asyncio.DatagramProtocol):
    def __init__(self):
        self.backs = {}

    def connection_made(self, transport):
        self.transport = transport

    def datagram_received(self, data, addr):
        asyncio.ensure_future(self.forward(data, addr))

    async def forward(self, data, addr):
        if addr not in self.backs:
            self.backs[addr] = asyncio.ensure_future(
                asyncio.get_running_loop().create_datagram_endpoint(lambda: Back(self.transport, addr), remote_addr=("127.0.0.1", target)))
        later((await self.backs[addr])[0], data)


async def pump(reader, writer):
    loop = asyncio.get_running_loop()
    try:
        while data := await reader.read(65536):
            loop.call_later(delay, writer.write, data)
    except ConnectionError:
        pass
    loop.call_later(delay, writer.close)


async def serve(reader, writer):
    try:
        r, w = await asyncio.open_connection("127.0.0.1", target)
    except OSError:
        writer.close()
        return
    await asyncio.gather(pump(reader, w), pump(r, writer))


async def main():
    loop = asyncio.get_running_loop()
    loop.add_signal_handler(signal.SIGUSR1, block)
    stop = asyncio.Event()
    loop.add_signal_handler(signal.SIGTERM, stop.set)
    await loop.create_datagram_endpoint(Front, local_addr=("127.0.0.1", listen))
    await asyncio.start_server(serve, "127.0.0.1", listen)
    print("ready", flush=True)
    await stop.wait()
    print(f"udp packets {count[0]} dropped {count[1]}", flush=True)


asyncio.run(main())
