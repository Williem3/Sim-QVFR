"""Frame generation's 15-second series from a Sim-QVFR session log, as a CSV for charting.

One row per window: the bridge's free-running windows (adaptive fill, fixed 2x: slots, pushes, timers, VRAM, frame
latency), the bridge's sync windows (latency) and the layer's own paths with the bridge off (latency).

Latency (layer/latency_stats.h): a slot's display time less the start of the frame it shows, in the runtime's clock;
for a pushed or generated slot less its push (its content's effective age). The columns per kind (sync, fresh,
pushed, repeated, push, real, generated): p50, p95, max (ms) and n.

    python tools/framegen_series.py <session log> [<csv>]   (default: beside the log, <log>-framegen.csv)
"""
import csv
import re
import sys

KINDS = ('sync', 'fresh', 'pushed', 'repeated', 'push', 'real', 'generated')

SLOTS = re.compile(r'framegen bridge: ([\d.]+) s: (adaptive fill|fixed 2x); (\d+) slots: (\d+) fresh \((\d+) shown early\), '
                   r'(\d+) pushed, (\d+) repeated, (\d+) empty, (\d+) skipped; (\d+) game frames; pushes \(game frames\) '
                   r'0:(\d+) <=\.25:(\d+) <=\.5:(\d+) <=\.75:(\d+) <=1:(\d+) <=1\.5:(\d+) >1\.5:(\d+); (\d+) warped')
WORK = re.compile(r'framegen bridge: ([\d.]+) s: copies behind the game.s GPU (\d+) \(lag avg ([\d.]+), worst ([\d.]+) ms\); '
                  r'copy and warp \(CPU\) avg ([\d.]+), worst ([\d.]+) ms; hand-over avg ([\d.]+), worst ([\d.]+) ms; '
                  r'the runtime.s xrBeginFrame avg ([\d.]+), worst ([\d.]+) ms, xrEndFrame avg ([\d.]+), worst ([\d.]+) ms; '
                  r'a slot.s whole work avg ([\d.]+), worst ([\d.]+) ms; on our GPU copies and warps avg ([\d.]+), worst '
                  r'([\d.]+) ms \((\d+) slots\), the warp alone avg ([\d.]+), worst ([\d.]+) ms \((\d+)\); (\d+) frames without '
                  r'a ring slot; VRAM (-?\d+) MB in use \(QueryVideoMemoryInfo\), the bridge.s own made this session about '
                  r'(-?\d+) MB')
LAT_BRIDGE = re.compile(r'framegen bridge: ([\d.]+) s: latency (adaptive fill|fixed 2x|sync): (.*)$')
LAT_OFF = re.compile(r'latency \(bridge off\) (full rate|2x): ([\d.]+) s: (.*)$')
KIND = re.compile(r'(\w+) p50 ([\d.-]+), p95 ([\d.-]+), max ([\d.-]+) ms \((\d+)\)')


def latency_fields(text):
    out = {}
    for m in KIND.finditer(text):
        k = m.group(1)
        if k in KINDS:
            out[f'{k}_p50_ms'], out[f'{k}_p95_ms'], out[f'{k}_max_ms'], out[f'{k}_n'] = (
                float(m.group(2)), float(m.group(3)), float(m.group(4)), int(m.group(5)))
    return out


def main():
    log = sys.argv[1]
    out = sys.argv[2] if len(sys.argv) > 2 else log.rsplit('.', 1)[0] + '-framegen.csv'
    rows, free = [], None  # free: the free-running window being assembled (its slots, work and latency lines)
    for line in open(log, encoding='utf-8', errors='replace'):
        t = line[:12]
        if m := SLOTS.search(line):
            g = m.groups()
            slots, fresh, early, pushed, rep, empty, skipped, frames = map(int, g[2:10])
            hist = list(map(int, g[10:17]))
            mids = [0.0, 0.125, 0.375, 0.625, 0.875, 1.25, 1.5]
            n = sum(hist)
            secs = float(g[0])
            free = {'time': t, 'source': 'bridge', 'mode': g[1], 'window_s': secs, 'slots': slots, 'fresh': fresh,
                    'shown_early': early, 'pushed': pushed, 'repeated': rep, 'empty': empty, 'skipped': skipped,
                    'game_frames': frames, 'game_fps': round(frames / secs, 1) if secs else 0,
                    'push_avg_game_frames_est': round(sum(c * x for c, x in zip(hist, mids)) / n, 3) if n else 0,
                    'warped': int(g[17])}
            rows.append(free)
        elif (m := WORK.search(line)) and free is not None:
            w = m.groups()
            free.update({'copies_behind_game_gpu': int(w[1]), 'gpu_lag_avg_ms': float(w[2]), 'gpu_lag_worst_ms': float(w[3]),
                         'copy_warp_cpu_avg_ms': float(w[4]), 'handover_avg_ms': float(w[6]), 'handover_worst_ms': float(w[7]),
                         'slot_work_avg_ms': float(w[12]), 'slot_work_worst_ms': float(w[13]),
                         'gpu_copies_warps_avg_ms': float(w[14]), 'gpu_copies_warps_worst_ms': float(w[15]),
                         'warp_avg_ms': float(w[17]), 'warp_worst_ms': float(w[18]), 'ring_full': int(w[20]),
                         'vram_in_use_mb': int(w[21]), 'bridge_own_mb': int(w[22])})
        elif m := LAT_BRIDGE.search(line):
            if m.group(2) == 'sync':
                rows.append({'time': t, 'source': 'bridge', 'mode': 'sync', 'window_s': float(m.group(1)),
                             **latency_fields(m.group(3))})
            elif free is not None and free['mode'] == m.group(2):
                free.update(latency_fields(m.group(3)))
                free = None
        elif m := LAT_OFF.search(line):
            rows.append({'time': t, 'source': 'bridge off', 'mode': m.group(1), 'window_s': float(m.group(2)),
                         **latency_fields(m.group(3))})
    fields = []
    for r in rows:
        for k in r:
            if k not in fields:
                fields.append(k)
    with open(out, 'w', newline='', encoding='utf-8') as f:
        w = csv.DictWriter(f, fieldnames=fields)
        w.writeheader()
        w.writerows(rows)
    print(f'{len(rows)} windows -> {out}')
    for mode in sorted({(r['source'], r['mode']) for r in rows}):
        rs = [r for r in rows if (r['source'], r['mode']) == mode]
        parts = []
        for k in KINDS:
            v = [r[f'{k}_p50_ms'] for r in rs if f'{k}_p50_ms' in r]
            if v:
                parts.append(f'{k} p50 {sum(v) / len(v):.1f} (p95 up to {max(r[f"{k}_p95_ms"] for r in rs if f"{k}_p95_ms" in r):.1f})')
        print(f'  {mode[0]} {mode[1]}: {len(rs)} windows; ' + ('; '.join(parts) if parts else 'no latency'))


if __name__ == '__main__':
    main()
