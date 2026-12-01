#!/usr/bin/env python3
"""Sample Linux scheduler and TCP counters during the four-replica trace."""

import argparse
import json
import os
from pathlib import Path
import re
import time


def peer_queues(peer_ports):
    queues = {}
    for table in (Path('/proc/net/tcp'), Path('/proc/net/tcp6')):
        if not table.exists():
            continue
        for line in table.read_text().splitlines()[1:]:
            fields = line.split()
            local, remote, state = fields[1:4]
            ports = {int(endpoint.rsplit(':', 1)[1], 16) for endpoint in (local, remote)}
            if state == '01' and ports & peer_ports:
                tx, rx = fields[4].split(':')
                queues[local + '/' + remote] = [int(tx, 16), int(rx, 16)]
    return queues


def retransmissions():
    lines = [line.split()[1:] for line in Path('/proc/net/snmp').read_text().splitlines()
             if line.startswith('Tcp:')]
    return int(lines[1][lines[0].index('RetransSegs')])


def capture(root, start, duration):
    root = root.resolve()
    pid = int((root / 'pid').read_text())
    proc = Path('/proc') / str(pid)
    cfg = (root / 'stellar-core.cfg').read_text()
    ports = {int(p) for p in re.findall(r'"[0-9.]+:(\d+)"', cfg)}
    if not ports or (proc / 'cwd').resolve() != root:
        raise ValueError('Expected a running replica and its configured peer ports')
    time.sleep(max(0, start - time.time()))
    # Record both the duration of each sample and its actual spacing. A VM
    # pause can delay this process too. Accumulated counters span that gap.
    names = {}
    samples = []
    interval = 0.020
    limit = time.monotonic() + max(0, start + duration - time.time())
    while time.monotonic() < limit and (proc / 'cwd').resolve() == root:
        tick = time.monotonic()
        first_us = time.time_ns() // 1000
        threads = {}
        for task in (proc / 'task').iterdir():
            try:
                if task.name not in names:
                    names[task.name] = (task / 'comm').read_text().strip()
                cpu, wait, _ = (task / 'schedstat').read_text().split()
            except FileNotFoundError:
                continue
            threads[task.name] = [int(cpu), int(wait)]
        with open('/proc/stat') as stream:
            cpu = [int(x) for x in stream.readline().split()[1:]]
        retrans = retransmissions()
        sockets = peer_queues(ports)
        samples.append({'start_us': first_us, 'end_us': time.time_ns() // 1000,
                        'threads': threads, 'host_steal_ticks': cpu[7],
                        'host_tcp_retrans_segs': retrans, 'sockets': sockets})
        time.sleep(max(0, interval - (time.monotonic() - tick)))
    # Buffer the five-second diagnostic and its margins before writing to disk.
    stats_flag = Path('/proc/sys/kernel/sched_schedstats')
    data = {'pid': pid, 'thread_names': names,
            'sched_schedstats': stats_flag.read_text().strip() if stats_flag.exists() else None, 'clock_ticks_per_second': os.sysconf('SC_CLK_TCK'),
            'sample_interval_ms': int(interval * 1000),
            'thread_columns': ['cpu_ns', 'runnable_wait_ns'],
            'socket_columns': ['tx_queue_bytes', 'rx_queue_bytes'], 'samples': samples}
    temporary = root / 'shabdiz-host.json.tmp'
    temporary.write_text(json.dumps(data, separators=(',', ':')))
    temporary.replace(root / 'shabdiz-host.json')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('replica_directory', type=Path)
    parser.add_argument('start_unix_sec', type=float)
    parser.add_argument('duration_sec', type=float)
    args = parser.parse_args()
    capture(args.replica_directory, args.start_unix_sec, args.duration_sec)
