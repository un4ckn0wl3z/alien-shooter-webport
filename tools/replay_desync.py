# Replays a desync the lobby server saved (server/data/desync/<name>.boot.json + .log.bin) in the native build,
# as the player who went out of sync, and prints the checksum verdicts. The game state is rebuilt exactly: the
# host's save files, language, blood colour, start level and inventory from the boot package, then every input
# bundle. If the native replay stays in sync, the difference lies in the browser client; if it desyncs at the
# same frame, debug it natively (test commands, unit dumps; see README "Debugging aids").
#
#   python tools/replay_desync.py server/data/desync/<name>.boot.json [--view N] [--game ..] [--exe build/as_port.exe]
import argparse, base64, json, os, re, subprocess, sys, tempfile

ap = argparse.ArgumentParser()
ap.add_argument('boot')
ap.add_argument('--view', type=int, help="whose view to draw (default: the player who desynced)")
ap.add_argument('--game', default=os.path.join(os.path.dirname(__file__), '..', '..'))
ap.add_argument('--exe', default=os.path.join(os.path.dirname(__file__), '..', 'build', 'as_port.exe'))
ap.add_argument('--keep', action='store_true', help="keep the save folder and log")
a = ap.parse_args()

boot = json.load(open(a.boot, encoding='utf-8'))
log = a.boot.replace('.boot.json', '.log.bin')
m = re.search(r'-s(\d+)-f(\d+)\.boot\.json$', a.boot)
view = a.view if a.view is not None else (int(m.group(1)) if m else 1)
save = tempfile.mkdtemp(prefix='desync-save-')
for rel, b64 in (boot.get('files') or {}).items():
    path = os.path.join(save, rel)
    os.makedirs(os.path.dirname(path), exist_ok=True)
    open(path, 'wb').write(base64.b64decode(b64))
env = dict(os.environ, PORT_NET_REPLAY=os.path.abspath(log), PORT_NET_VIEW=str(view),
           PORT_LANG=boot.get('lang') or 'en', PORT_BLOOD=boot.get('blood') or 'green')
if boot.get('profile'):
    env['PORT_PROFILE'] = boot['profile']
    env['PORT_PROFILE_RO'] = '1'               # a guest holds the host's inventory read-only
if boot.get('start'):
    env['PORT_START'] = boot['start']
print(f"replaying {os.path.basename(log)} as player {view + 1} (lang {env['PORT_LANG']}, start {boot.get('start') or 'menu'})")
out = subprocess.run([os.path.abspath(a.exe), os.path.abspath(a.game), save], env=env, capture_output=True, text=True,
                     cwd=os.path.dirname(os.path.abspath(a.exe)))
lines = (out.stdout + out.stderr).splitlines()
verdict = [l for l in lines if 'DESYNC' in l or 'replay finished' in l or 'replaying' in l]
print('\n'.join(verdict[:20]) or '\n'.join(lines[-20:]))
print(f"{sum('DESYNC' in l for l in lines)} desync reports")
if a.keep:
    print('save folder:', save)
