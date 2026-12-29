#!/usr/bin/env python3
"""Network fuzzer for the snapcastc TCP control port, in the style of the
deus rex reports: a live server is poked with mutated protocol lines over a
real socket. Run the server under ASan (see docs/fuzzing.md) to turn memory
errors into crashes; otherwise watch for the server dying or refusing
connections.

usage: fuzz_control_network.py [--host H] [--port P] [--rounds N] [--seed S]
"""
import argparse
import random
import socket
import sys

SEEDS = [
    b'{"jsonrpc":"2.0","id":1,"method":"Server.GetRPCVersion"}\n',
    b'{"jsonrpc":"2.0","id":2,"method":"Server.GetStatus","params":{}}\n',
    b'{"jsonrpc":"2.0","id":3,"method":"Client.SetVolume","params":{"id":42,"volume":{"percent":50}}}\n',
    b'{"jsonrpc":"2.0","id":4,"method":"Client.SetStream","params":{"id":42,"stream_id":"default"}}\n',
    b'{"jsonrpc":"2.0","id":5,"method":"Client.SetVolume","params":{"id":42,"volume":{"muted":true}}}\n',
]


def mutate(data: bytes, rng: random.Random) -> bytes:
    kind = rng.randrange(6)
    data = bytearray(data)
    if kind == 0 and data:  # flip a random byte
        i = rng.randrange(len(data))
        data[i] = rng.randrange(256)
    elif kind == 1 and data:  # truncate
        data = data[: rng.randrange(len(data) + 1)]
    elif kind == 2:  # append garbage
        data += bytes(rng.randrange(256) for _ in range(rng.randrange(1, 64)))
    elif kind == 3 and data:  # drop a random span
        i = rng.randrange(len(data))
        j = min(len(data), i + rng.randrange(1, 32))
        del data[i:j]
    elif kind == 4:  # duplicate a span
        if data:
            i = rng.randrange(len(data))
            j = min(len(data), i + rng.randrange(1, 32))
            data[i:j] = data[i:j] * 2
    # kind == 5: send unmodified
    return bytes(data)


def send(host: str, port: int, payload: bytes, timeout: float) -> bytes:
    with socket.create_connection((host, port), timeout=timeout) as s:
        s.settimeout(timeout)
        s.sendall(payload)
        try:
            return s.recv(4096)
        except (socket.timeout, ConnectionResetError):
            return b""


def alive(host: str, port: int, timeout: float) -> bool:
    probe = b'{"jsonrpc":"2.0","id":0,"method":"Server.GetRPCVersion"}\n'
    try:
        return bool(send(host, port, probe, timeout))
    except OSError:
        return False


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--host", default="127.0.0.1")
    ap.add_argument("--port", type=int, default=1705, help="control port (server default: 1705)")
    ap.add_argument("--rounds", type=int, default=1000)
    ap.add_argument("--timeout", type=float, default=2.0)
    ap.add_argument("--seed", type=int, default=None, help="rng seed for reproducibility")
    args = ap.parse_args()

    rng = random.Random(args.seed)
    for i in range(1, args.rounds + 1):
        payload = mutate(rng.choice(SEEDS), rng)
        try:
            send(args.host, args.port, payload, args.timeout)
        except OSError as e:
            print(f"round {i}: connection failed after mutated payload ({e})")
            print(f"last payload: {payload!r}")
            return 1
        if i % 50 == 0 and not alive(args.host, args.port, args.timeout):
            print(f"round {i}: server stopped answering the validity probe")
            print(f"last payload: {payload!r}")
            return 1
        if i % 100 == 0:
            print(f"round {i}/{args.rounds}: server still alive", file=sys.stderr)
    print(f"done: {args.rounds} rounds, server alive")
    return 0


if __name__ == "__main__":
    sys.exit(main())