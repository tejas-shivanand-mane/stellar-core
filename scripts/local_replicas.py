"""Manage the loopback replicas used by the local notebook experiments."""
import json
import os
import re
import shlex
import signal
import socket
import subprocess
import time
from urllib.error import URLError
from urllib.request import ProxyHandler, build_opener

HTTP = build_opener(ProxyHandler({}))


def replace_once(text, pattern, replacement):
    result, count = re.subn(pattern, lambda _: replacement, text, flags=re.MULTILINE)
    if count != 1:
        raise RuntimeError(f"Expected one match for {pattern!r}, found {count}; check repository changes")
    return result


def stop_processes(processes):
    # Only stop process groups launched by this runner.
    processes = tuple(processes)
    for proc in processes:
        if proc.poll() is None:
            try:
                os.killpg(proc.pid, signal.SIGTERM)
            except ProcessLookupError:
                pass
    deadline = time.monotonic() + 5
    for proc in processes:
        try:
            proc.wait(timeout=max(0.01, deadline - time.monotonic()))
        except subprocess.TimeoutExpired:
            try:
                os.killpg(proc.pid, signal.SIGKILL)
            except ProcessLookupError:
                pass
            proc.wait()


def command(args, cwd, log):
    with log.open("a") as out:
        out.write("\n$ " + shlex.join(map(str, args)) + "\n")
        out.flush()
        proc = subprocess.Popen(list(map(str, args)), cwd=cwd, stdout=out,
                                stderr=subprocess.STDOUT, start_new_session=True)
        try:
            code = proc.wait()
            if code:
                raise RuntimeError(f"Command failed ({code}); see {log}")
        finally:
            stop_processes([proc])


def launch(args, cwd, log, config=None):
    with log.open("w") as out:
        if config is not None:
            out.write("# RUN_CONFIG_JSON=" + json.dumps(config) + "\n")
            out.flush()
        return subprocess.Popen(list(map(str, args)), cwd=cwd, stdout=out,
                                stderr=subprocess.STDOUT, start_new_session=True)


def check_ports(ports):
    if len(set(ports)) != len(ports):
        raise RuntimeError("Peer, HTTP, and client ports overlap")
    for port in ports:
        with socket.socket() as sock:
            sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            try:
                sock.bind(("0.0.0.0", port))
            except OSError as exc:
                raise RuntimeError(f"Port {port} is occupied; stop the previous local run") from exc


def local_setup_text(source, root, repo):
    # Reuse your generator, including its seeds, validator lists and port arithmetic.
    text = replace_once(source, r"^STELLAR_CORE=.*$", "STELLAR_CORE=" + shlex.quote(str(repo / "src/stellar-core")))
    text = replace_once(text, r"^BASE_DIR=.*$", "BASE_DIR=" + shlex.quote(str(root / "nodes")))
    text = replace_once(text, r"^mapfile -t NODE_IPS <.*$",
                        "mapfile -t NODE_IPS < " + shlex.quote(str(root / "localhost_ips.txt")))
    return text.replace('$STELLAR_CORE gen-seed', '"$STELLAR_CORE" gen-seed')


def prepare_nodes(root, setup_source, repo, num_nodes, client_port, extra_client_ports=(), seed_dir=None):
    root.mkdir(parents=True)
    (root / "localhost_ips.txt").write_text("127.0.0.1\n" * num_nodes)
    setup = root / "setup-local.sh"
    setup.write_text(local_setup_text(setup_source, root, repo))
    command(["bash", setup, "start", *([seed_dir] if seed_dir is not None else [])], root, root / "setup.log")
    configs, ports = [], []
    for i in range(1, num_nodes + 1):
        cfg = root / "nodes" / f"node{i}" / "stellar-core.cfg"
        text = cfg.read_text()
        # All added settings must precede the generator's TOML table headers.
        additions = {
            "SEND_CUSTOM_MESSAGE": "true" if i == 1 else "false",
            "ALLOW_LOCALHOST_FOR_TESTING": "true", "PUBLIC_HTTP_PORT": "false",
            "TARGET_PEER_CONNECTIONS": str(num_nodes - 1),
            "MAX_ADDITIONAL_PEER_CONNECTIONS": str(8 * num_nodes),
        }
        for key, value in additions.items():
            if re.search(rf"^{key}\s*=", text, re.MULTILINE):
                text = replace_once(text, rf"^{key}\s*=.*$", f"{key}={value}")
            else:
                text = f"{key}={value}\n" + text
        cfg.write_text(text)
        peer = int(re.search(r"^PEER_PORT=(\d+)", text, re.MULTILINE)[1])
        http = int(re.search(r"^HTTP_PORT=(\d+)", text, re.MULTILINE)[1])
        ports.extend([peer, http])
        configs.append((cfg, http))
    check_ports(ports + [client_port, *extra_client_ports])
    # The generator's init branch continues on new-db failure. Check each command here.
    for cfg, _ in configs:
        command([repo / "src/stellar-core", "new-db", "--conf", cfg], cfg.parent,
                cfg.parent / "init.log")
    return configs


def wait_for_network(replicas, configs, native, client_port, timeout, extra_client_ports=()):
    expected = [set(re.findall(r'^PUBLIC_KEY\s*=\s*"([^"]+)"', cfg.read_text(), re.M))
                for cfg, _ in configs]
    if any(len(keys) != len(configs) - 1 for keys in expected):
        raise ValueError("Replica configs have incomplete membership")
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        for i, proc in replicas.items():
            if proc.poll() is not None:
                raise RuntimeError(f"Replica {i} exited during startup; see its console.log")
        ready = True
        for (_, port), keys in zip(configs, expected):
            try:
                with HTTP.open(f"http://127.0.0.1:{port}/peers?fullkeys=true", timeout=1) as response:
                    peers = json.load(response)["authenticated_peers"]
                connected = {p["id"] for direction in ("inbound", "outbound")
                             for p in (peers.get(direction) or [])}
                if not keys <= connected:
                    ready = False
                    break
            except (OSError, URLError):
                ready = False
                break
        if ready:
            listeners = zip(configs, [client_port, *extra_client_ports])
            if native or all((cfg.parent / "stellar-core.log").exists() and
                             f"Client listener started on port {port}" in
                             (cfg.parent / "stellar-core.log").read_text(errors="replace")
                             for (cfg, _), port in listeners):
                return
        time.sleep(0.3)
    raise TimeoutError("Timed out waiting for authenticated peers or the ingress listener")
