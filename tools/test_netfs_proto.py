#!/usr/bin/env python3
"""Wire-protocol test for the C netfs-server (no GamePad needed).

Starts build/netfs-server on 127.0.0.1:<port> against a temp dir and
exercises the framed binary protocol end to end. Handles/cookies are
per-connection, so sessions reuse one socket like the real client.
"""
import os, socket, struct, subprocess, sys, tempfile, time, shutil

VER = 1
CMD_AUTH, CMD_PING, CMD_STAT, CMD_OPENDIR, CMD_READDIR, CMD_FREEDIR = 1,2,3,4,5,6
CMD_OPEN, CMD_READ, CMD_CLOSE, CMD_WRITE, CMD_DELETE = 7,8,9,10,11

PORT = 18734
ROOT = tempfile.mkdtemp(prefix="nfs-test-")
os.makedirs(os.path.join(ROOT, "sub"))
with open(os.path.join(ROOT, "file.txt"), "w") as f:
    f.write("hello netfs " * 100)          # 1200 bytes
with open(os.path.join(ROOT, "sub", "nested.bin"), "wb") as f:
    f.write(bytes(range(256)) * 4)

SRV = os.path.join(os.path.dirname(__file__), "..", "build", "netfs-server")
if not os.path.exists(SRV):
    sys.exit("build/netfs-server missing — run make first")

class Conn:
    def __init__(self, port=PORT):
        self.s = socket.create_connection(("127.0.0.1", port), 5)
    def req(self, cmd, payload=b""):
        self.s.sendall(struct.pack("<BBHI", cmd, VER, 0, len(payload))
                       + payload)
        hdr = b""
        while len(hdr) < 8:
            chunk = self.s.recv(8 - len(hdr))
            if not chunk: raise ConnectionError("closed")
            hdr += chunk
        status, ver, _, ln = struct.unpack("<BBHI", hdr)
        data = b""
        while len(data) < ln:
            chunk = self.s.recv(ln - len(data))
            if not chunk: raise ConnectionError("closed")
            data += chunk
        return status, data
    def close(self):
        self.s.close()

def start(extra):
    p = subprocess.Popen(
        [SRV, "--root", ROOT, "--host", "127.0.0.1", "--port", str(PORT)]
        + extra,
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    for _ in range(50):
        try:
            socket.create_connection(("127.0.0.1", PORT), 0.1).close()
            return p
        except OSError:
            time.sleep(0.1)
    p.kill()
    sys.exit("server did not start")

fails = []
def check(name, cond, extra=""):
    print(("PASS" if cond else "FAIL"), name, extra)
    if not cond:
        fails.append(name)

srv = start(["--read-write"])
try:
    c = Conn()

    st, _ = c.req(CMD_PING)
    check("PING", st == 0)

    st, d = c.req(CMD_STAT, b"/file.txt")
    check("STAT file", st == 0 and len(d) == 9 and d[0] == 0)
    if st == 0:
        size = struct.unpack("<Q", d[1:9])[0]
        check("STAT size", size == 1200, f"size={size}")

    st, d = c.req(CMD_STAT, b"/sub")
    check("STAT dir", st == 0 and d and d[0] == 1)

    st, _ = c.req(CMD_STAT, b"/nope")
    check("STAT missing ENOENT", st == 2, f"status={st}")

    st, _ = c.req(CMD_STAT, b"/../etc/passwd")
    check("STAT escape EACCES", st == 13, f"status={st}")

    # OPENDIR + READDIR + FREEDIR on one connection
    st, d = c.req(CMD_OPENDIR, b"/")
    check("OPENDIR /", st == 0 and len(d) == 4)
    cookie = struct.unpack("<I", d)[0] if st == 0 else 0
    names = []
    if cookie:
        while True:
            st, d = c.req(CMD_READDIR, struct.pack("<II", cookie, 64))
            check("READDIR status", st == 0, f"st={st}")
            if st != 0: break
            nxt = struct.unpack("<I", d[-4:])[0]
            body = d[:-4]
            i = 0
            while i + 10 <= len(body):
                nl = body[i]
                typ = body[i+1]
                nm = body[i+10:i+10+nl].decode()
                names.append((nm, typ))
                i += 10 + nl
            if nxt == 0:
                break
            cookie = nxt
        c.req(CMD_FREEDIR, struct.pack("<I", cookie))
    check("READDIR entries",
          ("file.txt", 0) in names and ("sub", 1) in names, str(names))

    # OPEN + READ + CLOSE on one connection
    st, d = c.req(CMD_OPEN, b"/file.txt\x00")
    check("OPEN file", st == 0 and len(d) == 13)
    if st == 0:
        hid, typ, sz = struct.unpack("<IBQ", d[:13])
        check("OPEN handle", typ == 0 and sz == 1200)
        st, d = c.req(CMD_READ, struct.pack("<IQI", hid, 0, 100))
        check("READ", st == 0 and d == (b"hello netfs " * 100)[:100],
              f"got {len(d)}B st={st}")
        st, _ = c.req(CMD_CLOSE, struct.pack("<I", hid))
        check("CLOSE", st == 0)

    # write path (read-write mode)
    st, d = c.req(CMD_OPEN, b"/newfile.bin\x03")  # bit0 write + bit1 create
    check("OPEN write", st == 0 and len(d) == 13)
    if st == 0:
        hid = struct.unpack("<I", d[:4])[0]
        payload = b"netfs-write-test" * 10
        st, _ = c.req(CMD_WRITE, struct.pack("<IQ", hid, 0) + payload)
        check("WRITE", st == 0)
        st, _ = c.req(CMD_CLOSE, struct.pack("<I", hid))
        check("CLOSE2", st == 0)
    st, d = c.req(CMD_STAT, b"/newfile.bin")
    check("STAT written", st == 0 and len(d) == 9 and
          struct.unpack("<Q", d[1:9])[0] == len(b"netfs-write-test"*10))
    st, _ = c.req(CMD_DELETE, b"/newfile.bin")
    check("DELETE", st == 0)
    st, _ = c.req(CMD_STAT, b"/newfile.bin")
    check("DELETE gone", st == 2)
    c.close()
finally:
    srv.terminate()
    srv.wait(timeout=5)

# --- token-protected instance ---
srv = start(["--token", "s3cret"])
try:
    c = Conn()
    st, _ = c.req(CMD_STAT, b"/file.txt")
    check("no-auth EPERM", st == 1, f"status={st}")   # EPERM = 1
    st, _ = c.req(CMD_AUTH, b"\x06s3cret")
    check("AUTH ok", st == 0, f"status={st}")
    st, _ = c.req(CMD_PING)
    check("PING after AUTH", st == 0)
    c.close()

    c2 = Conn()
    st, _ = c2.req(CMD_AUTH, b"\x05s3cre")   # wrong token
    check("AUTH bad token", st != 0, f"status={st}")
    c2.close()
finally:
    srv.terminate()
    srv.wait(timeout=5)

shutil.rmtree(ROOT, ignore_errors=True)
print()
if fails:
    print("FAILED:", fails)
    sys.exit(1)
print("all protocol tests passed")
