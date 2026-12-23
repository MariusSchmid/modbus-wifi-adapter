"""Quick Modbus TCP probe used to validate the adapter/emulator through the relay."""
import socket
import struct
import sys

HOST = sys.argv[1] if len(sys.argv) > 1 else "host.docker.internal"
PORT = int(sys.argv[2]) if len(sys.argv) > 2 else 1502
UNIT = int(sys.argv[3]) if len(sys.argv) > 3 else 247


def read_holding(sock, addr, qty, tid):
    req = struct.pack(">HHHBBHH", tid, 0, 6, UNIT, 3, addr, qty)
    sock.sendall(req)
    hdr = sock.recv(7)
    if len(hdr) < 7:
        raise RuntimeError("short header")
    rtid, pid, length, runit = struct.unpack(">HHHB", hdr[:7])
    body = b""
    while len(body) < length - 1:
        chunk = sock.recv(length - 1 - len(body))
        if not chunk:
            break
        body += chunk
    func = body[0]
    if func & 0x80:
        raise RuntimeError(f"exception 0x{body[1]:02X}")
    bc = body[1]
    data = body[2:2 + bc]
    return list(struct.unpack(f">{bc // 2}H", data))


with socket.create_connection((HOST, PORT), timeout=5) as s:
    model_regs = read_holding(s, 30000, 16, 1)
    model = "".join(chr(r) for r in model_regs if 0x20 <= r < 0x7F).strip()
    sn = "".join(chr(r) for r in read_holding(s, 39018, 16, 2) if 0x20 <= r < 0x7F)
    pn = read_holding(s, 39053, 2, 3)
    pn_kw = (pn[0] << 16 | pn[1]) / 1000
    grid_v = read_holding(s, 39123, 3, 4)
    pv = read_holding(s, 39118, 2, 5)
    pv_w = pv[0] << 16 | pv[1]
    load = read_holding(s, 39225, 2, 6)
    load_w = load[0] << 16 | load[1]
    batt = read_holding(s, 39230, 2, 7)
    batt_w = batt[0] << 16 | batt[1]
    soc = read_holding(s, 31038, 1, 8)[0] / 10
    batv = read_holding(s, 31034, 1, 9)[0] / 10
    temp = read_holding(s, 39141, 1, 10)[0] / 10
    freq = read_holding(s, 39139, 1, 11)[0] / 100
    print(f"model={model!r} sn={sn!r} rated_power={pn_kw}kW")
    print(f"grid={[v/10 for v in grid_v]}V freq={freq}Hz pv={pv_w}W load={load_w}W battery={batt_w}W")
    print(f"soc={soc}% bat_v={batv}V internal_temp={temp}C")
    # write/read-back test on a setting register
    req = struct.pack(">HHHBBHH", 12, 0, 6, UNIT, 6, 46611, 25)
    s.sendall(req)
    resp = s.recv(12)
    print("write FC6 echo ok" if len(resp) >= 12 else "write FC6 failed", "readback=", read_holding(s, 46611, 1, 13))
