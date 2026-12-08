#!/usr/bin/env python3
"""Differential test: run the same random command stream against a real
redis-server and against respstore, and compare every reply.

Standard library only (raw sockets + a tiny RESP2 parser), so it needs no
pip install. Starts both servers itself on scratch ports in a temp dir.

Known, intended differences (kept out of the command stream):
  - SELECT n for n != 0: respstore has a single keyspace (database 0 only).
  - Score formatting in Redis < 7.2 (see normalize()).

usage: scripts/differential_test.py [--respstore build/respstore]
                                    [--redis redis-server] [--steps N] [--seed S]
"""
import argparse
import os
import random
import shutil
import socket
import subprocess
import sys
import tempfile
import time


class Client:
    def __init__(self, port):
        self.sock = socket.create_connection(("127.0.0.1", port), timeout=5)
        self.buf = b""

    def _line(self):
        while b"\r\n" not in self.buf:
            chunk = self.sock.recv(65536)
            if not chunk:
                raise ConnectionError("server closed the connection")
            self.buf += chunk
        line, self.buf = self.buf.split(b"\r\n", 1)
        return line

    def _exact(self, n):
        while len(self.buf) < n:
            chunk = self.sock.recv(65536)
            if not chunk:
                raise ConnectionError("server closed the connection")
            self.buf += chunk
        data, self.buf = self.buf[:n], self.buf[n:]
        return data

    def read(self):
        line = self._line()
        t, rest = line[:1], line[1:]
        if t == b"+":
            return ("simple", rest.decode())
        if t == b"-":
            return ("error", rest.decode())
        if t == b":":
            return ("int", int(rest))
        if t == b"$":
            n = int(rest)
            if n < 0:
                return ("nil", None)
            data = self._exact(n + 2)[:-2]
            return ("bulk", data.decode(errors="replace"))
        if t == b"*":
            n = int(rest)
            if n < 0:
                return ("nil", None)
            return ("array", [self.read() for _ in range(n)])
        raise ValueError("bad reply: %r" % line)

    def cmd(self, *args):
        out = b"*%d\r\n" % len(args)
        for a in args:
            a = a.encode() if isinstance(a, str) else a
            out += b"$%d\r\n%s\r\n" % (len(a), a)
        self.sock.sendall(out)
        return self.read()


def wait_port(port, proc, timeout=10):
    deadline = time.time() + timeout
    while time.time() < deadline:
        if proc.poll() is not None:
            raise RuntimeError("server exited early")
        try:
            socket.create_connection(("127.0.0.1", port), timeout=0.2).close()
            return
        except OSError:
            time.sleep(0.05)
    raise RuntimeError("server did not open port %d" % port)


def free_port():
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    port = s.getsockname()[1]
    s.close()
    return port


KEYS = ["k%d" % i for i in range(6)]
FIELDS = ["f%d" % i for i in range(4)]


def random_command(rng):
    k = rng.choice(KEYS)
    f = rng.choice(FIELDS)
    v = rng.choice([str(rng.randint(-5, 100)), "v%d" % rng.randint(0, 50), ""])
    score = rng.choice(["1", "2.5", "-3", "0.1", "inf", "-inf", "1e300", "nan", "abc"])
    i1, i2 = str(rng.randint(-4, 4)), str(rng.randint(-4, 4))
    choices = [
        ("SET", k, v),
        ("SET", k, v, "NX"),
        ("SET", k, v, "XX"),
        ("SET", k, v, "EX", rng.choice(["100", "0", "-1", "9223372036854775807", "x"])),
        ("SET", k, v, "PX", "100000", "KEEPTTL"),
        ("GET", k),
        ("DEL", k, rng.choice(KEYS)),
        ("EXISTS", k),
        ("TYPE", k),
        ("INCR", k),
        ("DECR", k),
        ("APPEND", k, v),
        ("STRLEN", k),
        ("EXPIRE", k, rng.choice(["1000", "99999999999", "9223372036854775807", "-1", "x"])),
        ("PEXPIRE", k, "500000"),
        ("PERSIST", k),
        ("TTL", k),
        ("HSET", k, f, v),
        ("HSET", k, f, v, rng.choice(FIELDS), v),
        ("HGET", k, f),
        ("HDEL", k, f, rng.choice(FIELDS)),
        ("HEXISTS", k, f),
        ("HGETALL", k),
        ("LPUSH", k, v),
        ("RPUSH", k, v, v),
        ("LPOP", k),
        ("RPOP", k, str(rng.randint(0, 3))),
        ("LLEN", k),
        ("LRANGE", k, i1, i2),
        ("ZADD", k, score, f),
        ("ZINCRBY", k, score, f),
        ("ZSCORE", k, f),
        ("ZRANK", k, f),
        ("ZREM", k, f),
        ("ZRANGE", k, i1, i2, "WITHSCORES"),
        ("ECHO", v),
        ("PING",),
        ("INCRBY", k, rng.choice(["5", "-3", "abc", "07", "9223372036854775807"])),
        ("DECRBY", k, rng.choice(["2", "-9223372036854775808", "x"])),
        ("MSET", k, v, rng.choice(KEYS), v),
        ("MGET", k, rng.choice(KEYS), rng.choice(KEYS)),
        ("HLEN", k),
        ("ZCARD", k),
        ("DBSIZE",),
        ("KEYS", rng.choice(["*", "k[0-2]", "k?", "x*", "k[^1]"])),
        ("SELECT", rng.choice(["0", "x"])),
    ]
    if rng.random() < 0.002:
        return ("FLUSHALL",)
    return rng.choice(choices)


def as_score(text):
    try:
        return float(text)
    except ValueError:
        return text


def normalize(cmd, reply):
    """Make replies comparable where Redis leaves the order unspecified,
    where TTL values legitimately differ by the time between two calls, and
    for score formatting: Redis before 7.2 prints scores with %.17g
    (0.1 -> 0.10000000000000001) while 7.2+ prints the shortest round-trip
    form (0.1), which respstore follows. Scores are compared by value."""
    kind, value = reply
    if cmd[0] in ("ZSCORE", "ZINCRBY") and kind == "bulk":
        return (kind, as_score(value))
    if cmd[0] == "ZRANGE" and kind == "array":
        return (kind, [(m[1], as_score(sc[1])) for m, sc in zip(value[0::2], value[1::2])])
    if cmd[0] == "KEYS" and kind == "array":
        return (kind, sorted(value))
    if cmd[0] == "HGETALL" and kind == "array":
        pairs = sorted(zip(value[0::2], value[1::2]))
        return (kind, pairs)
    if cmd[0] == "TTL" and kind == "int" and value > 0:
        return (kind, "positive")
    if kind == "error":
        # Compare the error class (first word), not the exact wording.
        return (kind, value.split(" ")[0])
    return reply


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--respstore", default="build/respstore")
    ap.add_argument("--redis", default="redis-server")
    ap.add_argument("--steps", type=int, default=20000)
    ap.add_argument("--seed", type=int, default=int(time.time()))
    args = ap.parse_args()

    if shutil.which(args.redis) is None:
        print("redis-server not found; skipping differential test")
        return 0

    tmp = tempfile.mkdtemp(prefix="respstore_diff_")
    rport, sport = free_port(), free_port()
    redis = subprocess.Popen([args.redis, "--port", str(rport), "--save", "", "--appendonly", "no",
                              "--dir", tmp], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    ours = subprocess.Popen([os.path.abspath(args.respstore), "--port", str(sport), "--dir", tmp,
                             "--appendfsync", "no"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        wait_port(rport, redis)
        wait_port(sport, ours)
        a, b = Client(rport), Client(sport)
        rng = random.Random(args.seed)
        print("differential test: %d steps, seed %d, redis %s" %
              (args.steps, args.seed, a.cmd("INFO", "server")[1].split("redis_version:")[1].split("\r\n")[0]))
        for step in range(args.steps):
            cmd = random_command(rng)
            ra, rb = normalize(cmd, a.cmd(*cmd)), normalize(cmd, b.cmd(*cmd))
            if ra != rb:
                print("MISMATCH at step %d: %s" % (step, " ".join(cmd)))
                print("  redis:     %r" % (ra,))
                print("  respstore: %r" % (rb,))
                return 1
        print("OK: %d commands, every reply matched real Redis" % args.steps)
        return 0
    finally:
        redis.kill()
        ours.kill()
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
