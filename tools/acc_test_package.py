"""ACC test package: the files a numbered-launch test run needs, beside a packaged build (package.ps1 -Nightly).

    python tools/acc_test_package.py <new package folder> <previous test package folder> <sim_qvfr_tests.exe>

- sim-qvfr.ini and runtime.ini (the package root) and each games/<id>/*.ini from the previous test package (the
  player's tested settings), CRLF kept;
- acc-profiles/ (tools/acc-profiles without launch/), the numbered launch files (tools/acc-profiles/launch/*.cmd) in
  the root, the steps files (src/games/acc/acc-settings-steps*.txt) in games/acc;
- every key the steps files' "require:" lines name written into [experiment] of the ROOT sim-qvfr.ini (the ini a launch
  hands the game: launcher/settings.h launch_game_settings) and of games/acc/sim-qvfr-acc.ini (the per-game copy, kept
  in step); accset5 wrote acc_cut_uv_rewrite into the per-game copy only and the run had it off;
- then sim_qvfr_tests.exe acc_package_keys_test <folder>: the launch's own reading of the keys, asserted.
"""
import os
import re
import shutil
import subprocess
import sys

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def set_keys(path, keys):
    raw = open(path, 'rb').read().decode('utf-8')
    nl = '\r\n' if '\r\n' in raw else '\n'
    lines = raw.split(nl)
    start = next((i for i, l in enumerate(lines) if l.strip().lower() == '[experiment]'), None)
    if start is None:
        lines += ['[experiment]']
        start = len(lines) - 1
    end = next((i for i in range(start + 1, len(lines)) if lines[i].startswith('[')), len(lines))
    for k, v in keys:
        hit = next((i for i in range(start + 1, end) if re.match(re.escape(k) + r'\s*=', lines[i])), None)
        if hit is not None:
            lines[hit] = k + '=' + v
        else:
            lines.insert(end, k + '=' + v)
            end += 1
    open(path, 'wb').write(nl.join(lines).encode('utf-8'))


def requires(folder):
    out = []
    for name in ('acc-settings-steps.txt', 'acc-settings-steps-launch2.txt', 'acc-settings-steps-launch3.txt'):
        for line in open(os.path.join(folder, 'games', 'acc', name), encoding='utf-8'):
            line = line.strip()
            if line.lower().startswith('require:'):
                for item in line[8:].split(','):
                    if '=' in item:
                        k, v = item.split('=', 1)
                        if (k.strip(), v.strip()) not in out:
                            out.append((k.strip(), v.strip()))
    return out


def main():
    new, old, tests = os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2]), os.path.abspath(sys.argv[3])
    for name in ('sim-qvfr.ini', 'runtime.ini'):
        shutil.copyfile(os.path.join(old, name), os.path.join(new, name))
    for game in os.listdir(os.path.join(old, 'games')):
        src = os.path.join(old, 'games', game)
        for f in os.listdir(src) if os.path.isdir(src) else []:
            if f.endswith('.ini'):
                os.makedirs(os.path.join(new, 'games', game), exist_ok=True)
                shutil.copyfile(os.path.join(src, f), os.path.join(new, 'games', game, f))
    profiles = os.path.join(new, 'acc-profiles')
    shutil.rmtree(profiles, ignore_errors=True)
    os.makedirs(profiles)
    tools = os.path.join(REPO, 'tools', 'acc-profiles')
    for f in os.listdir(tools):
        if f != 'launch':
            shutil.copyfile(os.path.join(tools, f), os.path.join(profiles, f))
    for f in os.listdir(os.path.join(tools, 'launch')):
        shutil.copyfile(os.path.join(tools, 'launch', f), os.path.join(new, f))
    acc = os.path.join(REPO, 'src', 'games', 'acc')
    for f in os.listdir(acc):
        if f.startswith('acc-settings-steps') and f.endswith('.txt'):
            shutil.copyfile(os.path.join(acc, f), os.path.join(new, 'games', 'acc', f))
    keys = requires(new)
    set_keys(os.path.join(new, 'sim-qvfr.ini'), keys)
    set_keys(os.path.join(new, 'games', 'acc', 'sim-qvfr-acc.ini'), keys)
    print('keys written into the root and the per-game ini: ' + ', '.join(k + '=' + v for k, v in keys))
    r = subprocess.run([tests, 'acc_package_keys_test', new], capture_output=True, text=True)
    print(r.stdout.strip())
    return r.returncode


if __name__ == '__main__':
    sys.exit(main())
