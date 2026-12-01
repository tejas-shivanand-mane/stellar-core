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
                queues[fields[9]] = (local + '/' + remote, [int(tx, 16), int(rx, 16)])
    return queues


def retransmissions():
    lines = [line.split()[1:] for line in Path('/proc/net/snmp').read_text().splitlines()
             if line.startswith('Tcp:')]
    return int(lines[1][lines[0].index('RetransSegs')])


class Replica:
    def __init__(self, root):
        self.root = root.resolve()
        self.pid = int((self.root / 'pid').read_text())
        self.proc = Path('/proc') / str(self.pid)
        cfg = (self.root / 'stellar-core.cfg').read_text()
        self.ports = {int(p) for p in re.findall(r'"[0-9.]+:(\d+)"', cfg)}
        if not self.ports or (self.proc / 'cwd').resolve() != self.root:
            raise ValueError(f'Expected a running replica and peer ports in {self.root}')
        self.names = {}
        self.samples = []
        self.sockets = set()

    def refresh_sockets(self):
        # All local replicas share /proc/net. Match socket inodes to the owner.
        self.sockets.clear()
        for fd in (self.proc / 'fd').iterdir():
            try:
                target = os.readlink(fd)
            except FileNotFoundError:
                continue
            if target.startswith('socket:['):
                self.sockets.add(target[8:-1])

    def sample(self, common, queues):
        threads = {}
        for task in (self.proc / 'task').iterdir():
            try:
                if task.name not in self.names:
                    self.names[task.name] = (task / 'comm').read_text().strip()
                cpu, wait, _ = (task / 'schedstat').read_text().split()
            except FileNotFoundError:
                continue
            threads[task.name] = [int(cpu), int(wait)]
        sockets = dict(queues[i] for i in self.sockets if i in queues)
        self.samples.append({**common, 'end_us': time.time_ns() // 1000,
                             'threads': threads, 'sockets': sockets})

    def save(self, interval):
        stats_flag = Path('/proc/sys/kernel/sched_schedstats')
        data = {'pid': self.pid, 'thread_names': self.names,
                'sched_schedstats': stats_flag.read_text().strip() if stats_flag.exists() else None,
                'clock_ticks_per_second': os.sysconf('SC_CLK_TCK'),
                'sample_interval_ms': int(interval * 1000),
                'thread_columns': ['cpu_ns', 'runnable_wait_ns'],
                'socket_columns': ['tx_queue_bytes', 'rx_queue_bytes'], 'samples': self.samples}
        temporary = self.root / 'shabdiz-host.json.tmp'
        temporary.write_text(json.dumps(data, separators=(',', ':')))
        temporary.replace(self.root / 'shabdiz-host.json')


def capture(root, start, duration, also=()):
    replicas = [Replica(path) for path in (root, *also)]
    ports = set().union(*(r.ports for r in replicas))
    time.sleep(max(0, start - time.time()))
    interval = 0.020
    limit = time.monotonic() + max(0, start + duration - time.time())
    last_inodes = None
    while time.monotonic() < limit:
        tick = time.monotonic()
        if any((r.proc / 'cwd').resolve() != r.root for r in replicas):
            break
        first_us = time.time_ns() // 1000
        queues = peer_queues(ports)
        if queues.keys() != last_inodes:
            for replica in replicas:
                replica.refresh_sockets()
            last_inodes = set(queues)
        with open('/proc/stat') as stream:
            cpu = [int(x) for x in stream.readline().split()[1:]]
        common = {'start_us': first_us, 'host_steal_ticks': cpu[7],
                  'host_tcp_retrans_segs': retransmissions()}
        for replica in replicas:
            replica.sample(common, queues)
        time.sleep(max(0, interval - (time.monotonic() - tick)))
    for replica in replicas:
        replica.save(interval)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('replica_directory', type=Path)
    parser.add_argument('start_unix_sec', type=float)
    parser.add_argument('duration_sec', type=float)
    parser.add_argument('--also', type=Path, action='append', default=[],
                        help='additional replica on the same Linux host')
    args = parser.parse_args()
    capture(args.replica_directory, args.start_unix_sec, args.duration_sec, args.also)
