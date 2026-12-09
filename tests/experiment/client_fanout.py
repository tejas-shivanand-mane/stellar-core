"""Verify the real client sends one identical frame per operation to every replica."""

from collections import Counter
from concurrent.futures import ThreadPoolExecutor
from contextlib import ExitStack
import os
from pathlib import Path
import socket
import struct
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]


def receive(connection, reply):
    frames = []
    with connection, connection.makefile("rb") as stream:
        while header := stream.read(4):
            frame = stream.read(struct.unpack("!I", header)[0])
            request, _ = frame.split(b"|")
            frames.append(frame)
            if reply:
                # Duplicate ACKs over the designated socket still count once.
                connection.sendall(struct.pack("!QQ", int(request), int(request)))
    return frames


def serve(listener, reply):
    with ThreadPoolExecutor(max_workers=4) as pool:
        readers = [pool.submit(receive, listener.accept()[0], reply) for _ in range(4)]
        return Counter(frame for reader in readers for frame in reader.result())


def run(binary):
    with ExitStack() as stack:
        listeners = []
        for _ in range(4):
            listener = stack.enter_context(socket.socket())
            listener.bind(("127.0.0.1", 0))
            listener.listen()
            listener.settimeout(15)
            listeners.append(listener)
        ports = [sock.getsockname()[1] for sock in listeners]
        args = [binary, "127.0.0.1", str(ports[0]), "8", "100", "2", "0", "0", "2",
                *(f"127.0.0.1:{port}" for port in ports[1:])]
        with ThreadPoolExecutor(max_workers=6) as pool:
            servers = [pool.submit(serve, sock, i == 0) for i, sock in enumerate(listeners)]
            clients = []
            for i in range(2):
                env = dict(os.environ, STELLAR_EXPERIMENT_CLIENT_INDEX=str(i),
                           STELLAR_EXPERIMENT_CLIENT_COUNT="2", STELLAR_EXPERIMENT_WORKLOAD="WORKLOAD_R50")
                clients.append(pool.submit(subprocess.run, args, check=True, env=env,
                                           capture_output=True, text=True, timeout=15))
            for client in clients:
                output = client.result().stdout
                assert "mode=all replicas=4 ack_sources=1" in output
                assert "Total ACKed:         100" in output
            copies = [server.result() for server in servers]
    assert all(copy == copies[0] for copy in copies)
    assert sum(copies[0].values()) == 200
    writes = [int(frame.split(b"|")[1].split(b":")[0]) for frame in copies[0].elements()
              if b":READ " not in frame]
    assert 0 < len(writes) < 200
    assert len(set(writes)) == len(writes)
    for i in range(2):
        ids = sorted(n for n in writes if n % 2 == i)
        assert ids == list(range(i, i + 2 * len(ids), 2))


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        client = Path(tmp) / "shab_client"
        subprocess.run(["g++", "-O2", "-std=c++17", "-pthread", "-Isrc",
                        "shab_client.cpp", "-o", client], cwd=ROOT, check=True)
        run(client)
    print("Two clients delivered identical individual operations to four replicas.")
