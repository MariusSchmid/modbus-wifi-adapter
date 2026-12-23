"""Small TCP relay for the Docker-based Home Assistant test instance.

Docker Desktop on Windows (WSL2 bridge/host networking) cannot reach the LAN in this setup,
so the HA container connects to host.docker.internal:1502 and this relay forwards the bytes
to the Modbus adapter (default 192.168.0.84:502).

Usage: python tcp_relay.py [adapter_ip] [adapter_port] [listen_port]
"""
import asyncio
import sys

ADAPTER_IP = sys.argv[1] if len(sys.argv) > 1 else "192.168.0.84"
ADAPTER_PORT = int(sys.argv[2]) if len(sys.argv) > 2 else 502
LISTEN_PORT = int(sys.argv[3]) if len(sys.argv) > 3 else 1502


async def pipe(reader: asyncio.StreamReader, writer: asyncio.StreamWriter):
    try:
        while True:
            data = await reader.read(4096)
            if not data:
                break
            writer.write(data)
            await writer.drain()
    except (ConnectionError, asyncio.CancelledError):
        pass
    finally:
        try:
            writer.close()
        except Exception:
            pass


async def handle(client_reader, client_writer):
    try:
        up_reader, up_writer = await asyncio.wait_for(
            asyncio.open_connection(ADAPTER_IP, ADAPTER_PORT), timeout=5
        )
        print(f"relay: connected client -> {ADAPTER_IP}:{ADAPTER_PORT}", flush=True)
    except Exception as exc:  # noqa: BLE001
        print(f"relay: upstream connect failed: {exc}", flush=True)
        client_writer.close()
        return
    await asyncio.gather(pipe(client_reader, up_writer), pipe(up_reader, client_writer))


async def main():
    server = await asyncio.start_server(handle, "0.0.0.0", LISTEN_PORT)
    print(f"relay: listening on 0.0.0.0:{LISTEN_PORT} -> {ADAPTER_IP}:{ADAPTER_PORT}", flush=True)
    async with server:
        await server.serve_forever()


if __name__ == "__main__":
    asyncio.run(main())
