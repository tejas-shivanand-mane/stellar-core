"""Summarize the four-replica trace and bundle its diagnostic files."""


def summarize_shabdiz_trace(node_dirs):
    import csv
    from collections import defaultdict

    nodes, sends, arrivals = {}, defaultdict(list), defaultdict(list)
    quorum, prepared_at, proposals, executions = {}, {}, {}, []
    for index, directory in enumerate(node_dirs, 1):
        name = f'node-{index}'
        path = directory / 'shabdiz-trace.tsv'
        with path.open() as f:
            meta = dict(field.split('=', 1) for field in next(f).split()[1:])
            node = meta['self']
            nodes[node] = name
            previous = None
            count = 0
            for row in csv.DictReader(f, delimiter='\t'):
                count += 1
                stamp, kind, view, committed = (int(row[k]) for k in ('unix_us', 'kind', 'view', 'committed'))
                block, peer = row['hash'], row['peer']
                if name == 'node-1':
                    prepared_at.setdefault(int(row['prepared']), stamp)
                if row['stage'] == 'enqueue':
                    if kind in (0, 1):
                        key = view, block
                        if key not in proposals or stamp < proposals[key][0]:
                            proposals[key] = (stamp, node)
                    sends[node, peer, kind, view, block].append(stamp)
                elif row['stage'] == 'receive':
                    arrivals[peer, node, kind, view, block].append(stamp)
                    # Identify a packet that actually advanced this replica's committed tip.
                    if (name == 'node-1' and previous is not None and
                            previous < committed and view == committed):
                        quorum[view] = (stamp, peer, node, kind, block, int(row['dispatch_us']),
                                        int(row['handler_us']))
                elif row['stage'] == 'execute' and name == 'node-1':
                    executions.append((stamp, view, block))
                previous = committed
        if count != int(meta['events']) or int(meta['dropped']):
            raise ValueError(f'Incomplete trace in {path}: read {count} events, header {meta}')
    if len(nodes) != 4:
        raise ValueError('Expected four distinct replica traces')
    gaps = sorted(((end - start, view, start, block)
                   for (start, prev, _), (end, view, block) in zip(executions, executions[1:])
                   if view == prev + 1), reverse=True)
    print(f'Ingress captured {len(gaps)} consecutive commit intervals, '
          f'{sum(g[0] >= 50000 for g in gaps)} at least 50 ms.')
    if gaps:
        from statistics import median
        durations = sorted(g[0] for g in gaps)
        p99 = durations[(99 * len(durations) - 1) // 100]
        print(f'Median {median(durations) / 1000:.2f} ms, p99 {p99 / 1000:.2f} ms, '
              f'maximum {durations[-1] / 1000:.2f} ms.')
    print('Longest ingress commit intervals (ms). Milestones are offsets from the previous execution.')
    print('view   gap_ms   leader    proposal_enqueued*   ingress_prepared')
    for gap, view, start, block in gaps[:5]:
        proposal = proposals.get((view, block))
        lead = nodes[proposal[1]] if proposal else '-'
        sent = f'{(proposal[0] - start) / 1000:.2f}' if proposal else '-'
        prep = f'{(prepared_at[view] - start) / 1000:.2f}' if view in prepared_at else '-'
        print(f'{view:5} {gap / 1000:8.2f}  {lead:8} {sent:>17} {prep:>18}')
    print('Packet that advanced the ingress commit (ms)')
    print('view   trigger_from   kind     enqueue_to_ready*   ready_to_handler   handler_to_return')
    kinds = {0: 'proposal', 1: 'slow-prop', 2: 'prepare', 3: 'commit', 11: 'block'}
    for _, view, _, _ in gaps[:5]:
        prefix = f'{view:5}'
        if view not in quorum:
            print(prefix, '  quorum transition outside a matching receive event')
            continue
        stamp, peer, node, kind, block, dispatch, handler = quorum[view]
        key = peer, node, kind, view, block
        delivery = '-'
        if len(sends[key]) == len(arrivals[key]) == 1 and dispatch >= 0:
            delivery = f'{(stamp - handler - dispatch - sends[key][0]) / 1000:.2f}'
        queue = '-' if dispatch < 0 else f'{dispatch / 1000:.2f}'
        print(f'{prefix}  {nodes.get(peer, peer):12} {kinds.get(kind, str(kind)):8} '
              f'{delivery:>17} {queue:>18} {handler / 1000:19.2f}')
    print('*Cross-replica timestamps use host clocks. A dash means the send/receive match is missing or ambiguous.')
    print('A fast final vote can follow an earlier stall. The TSVs include proposal, work, and vote events.')

    return [(view, start, start + gap, nodes[proposals[view, block][1]] if (view, block) in proposals else None)
            for gap, view, start, block in gaps[:5]]


def summarize_local_host(node_dirs, longest):
    import json

    if not any(end - start >= 50000 for _, start, end, _ in longest):
        return
    hosts = {f'node-{i}': json.loads((directory / 'shabdiz-host.json').read_text())
             for i, directory in enumerate(node_dirs, 1)}
    print('Host samples inside the longest intervals of at least 50 ms.')
    print('view   replica   samples   main_wait_ms   overlay_wait_ms   peak_peer_rx_bytes   host_retrans')
    for view, start, end, leader in longest:
        if end - start < 50000:
            continue
        for name in dict.fromkeys(['node-1', leader]):
            if name is None:
                continue
            host = hosts[name]
            rows = [s for s in host['samples'] if start <= s['start_us'] and s['end_us'] <= end]
            if len(rows) < 2:
                print(f'{view:5}  {name:8} {len(rows):7}   insufficient samples')
                continue

            def wait_ms(tid):
                if (tid not in rows[0]['threads'] or tid not in rows[-1]['threads']
                        or host.get('sched_schedstats') == '0'
                        or not any(sample['threads'].get(tid, (0, 0))[1] for sample in host['samples'])):
                    return '-'
                return f"{(rows[-1]['threads'][tid][1] - rows[0]['threads'][tid][1]) / 1e6:.2f}"

            overlay = next((tid for tid, label in host['thread_names'].items()
                            if label == 'shabdiz-overlay'), None)
            rx = max((value[1] for row in rows for value in row['sockets'].values()), default=None)
            retrans = rows[-1]['host_tcp_retrans_segs'] - rows[0]['host_tcp_retrans_segs']
            print(f'{view:5}  {name:8} {len(rows):7} {wait_ms(str(host["pid"])):>14} '
                  f'{wait_ms(overlay):>17} {str(rx) if rx is not None else "-":>20} {retrans:>14}')
    print('Wait is the change in runnable CPU wait between samples. A dash means unavailable.')
    print('TCP retransmissions are host-wide. Each replica shares the same host counter.')


def save_diagnostic_archive(archive_path, node_dirs, client_log=None):
    import json
    import tarfile

    temporary_archive = archive_path.with_suffix('.tmp')
    with tarfile.open(temporary_archive, 'w:gz') as archive:
        for index, directory in enumerate(node_dirs, 1):
            host_file = directory / 'shabdiz-host.json'
            trace_file = host_file.with_name('shabdiz-trace.tsv')
            with trace_file.open() as f:
                window = dict(item.split('=', 1) for item in next(f).split()[1:])
            samples = json.loads(host_file.read_text())['samples']
            if (not samples or samples[0]['end_us'] > int(window['start_us'])
                    or samples[-1]['start_us'] < int(window['end_us'])):
                print(f'{host_file.parent.name}: host samples only partially cover this trace.')
            for path in (host_file, trace_file):
                archive.add(path, arcname=f'node-{index}/{path.name}')
        if client_log is not None:
            archive.add(client_log, arcname='client-1/client.log')
    temporary_archive.replace(archive_path)
    print('Diagnostic archive:', archive_path)
