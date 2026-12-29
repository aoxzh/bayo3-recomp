#!/usr/bin/env python3
"""The launcher's setup/update progress (tools/b3_launcher.py Launcher._task_line) from b3_win.py's own lines,
without opening a window."""
from pathlib import Path
import sys
from types import SimpleNamespace

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools'))
import b3_launcher  # noqa: E402

task_line = b3_launcher.Launcher._task_line


def run(kind, total, lines):
    s = SimpleNamespace(task_kind=kind, task_log=[], task_step='', task_done=0, task_total=total)
    seen = []
    for line in lines:
        task_line(s, line)
        seen.append((s.task_step, s.task_done, s.task_total))
    return s, seen


setup_lines = [
    'b3: log: C:\\x\\setup.log',
    'b3: deps: Python packages (venv)',
    'b3: deps: done in 40 s',
    'b3: verify: b3',
    'b3: verify: done in 3 s',
    'b3: data: b3 by link into C:\\x\\data\\b3',
    'b3: data: b3: 2 files, 15.0 GB in C:\\x (no extra space)',
    'b3: data: done in 0 s',
    'b3: cpu: generating b3 (10-40 minutes)',
    'b3: cpu: b3: emitted 4000/55094 functions (20s)',
    'b3: cpu: b3: module finished (401 files, handled 10, unhandled 0 (30s))',
    'b3: build: b3: [20/712] compiling code_019.cpp.obj',
    'b3: build: b3: [711/712] Linking CXX executable bayonetta3.exe',
]
s, seen = run('setup', 7, setup_lines)
assert (s.task_step, s.task_done, s.task_total) == ('build', 3, 7), (s.task_step, s.task_done, s.task_total)

update_lines = [
    'b3: update: hooks: new runtime hooks applied to the generated code in place',
    'b3: update: build: only the changed files compile again',
    'b3: update: link: the data roots',
    'b3: update: hooks: done in 4 s',
    'b3: build: bayonetta3.exe (the generated code: 10-30 minutes the first time)',
    'b3: build: b3: [1/11] compiling main.cpp.obj',
    'b3: update: build: done in 40 s',
]
s, seen = run('update', 1, update_lines)
assert s.task_total == 3, s.task_total
assert s.task_done == 2 and s.task_step == 'build', (s.task_done, s.task_step)

# _poll_log must NOT overwrite the setup/update task log with game.log while a task is running or showing.
polled = []
scheduled = []
fake_win = SimpleNamespace(
    log_shown=True,
    task=object(),
    showing_task_log=True,
    _poll_log_once=lambda: polled.append(1),
    _poll_log=lambda: None,
    after=lambda ms, fn: scheduled.append(ms),
)
b3_launcher.Launcher._poll_log(fake_win)
assert polled == [] and scheduled == [1500], (polled, scheduled)
fake_win.task = None
b3_launcher.Launcher._poll_log(fake_win)
assert polled == [], 'completed task log stays visible until dismissed or game starts'
fake_win.showing_task_log = False
b3_launcher.Launcher._poll_log(fake_win)
assert polled == [1], 'game log resumes polling once task log is no longer shown'

# _stop_task must safely handle missing/exited tasks and terminate active tasks.
b3_launcher.Launcher._stop_task(SimpleNamespace())  # no `task` attribute (Launcher.__new__)
exited_calls = []
b3_launcher.Launcher._stop_task(SimpleNamespace(task=SimpleNamespace(poll=lambda: 0, pid=99999,
                                                                     terminate=lambda: exited_calls.append(1))))
assert exited_calls == []

# XiPad.pressed() must not call XInputGetState when no controller is connected.
calls = []
xi = b3_launcher.XiPad.__new__(b3_launcher.XiPad)
xi.lib = object()
xi.slot = 0
xi.names = []
xi.last = {}
xi._state = lambda slot: (calls.append(slot), None)[1]
assert xi.pressed() == set() and calls == [], f'disconnected XiPad polled slots: {calls}'
xi.names = ['XInput controller 0']
xi.last = {'a': True}
assert xi.pressed() == set() and calls == [0] and xi.names == [] and xi.last == {}

# Home menu hit-testing must assign every seam pixel to at most one row and never oscillate layout() (#26).
layout_calls = []
cursors = []
fake_home = SimpleNamespace(
    view='home',
    menu_index=0,
    _menu_boxes=[(72, 400, 380, 440, 0), (72, 440, 380, 480, 1), (72, 480, 380, 520, 2)],
    _menu_hovered=False,
    canvas=SimpleNamespace(configure=lambda **kw: cursors.append(kw.get('cursor'))),
)
fake_home._menu_hit = lambda x, y: b3_launcher.Launcher._menu_hit(fake_home, x, y)
fake_home.layout = lambda: layout_calls.append(fake_home.menu_index)
fake_home._menu_select = lambda i: b3_launcher.Launcher._menu_select(fake_home, i)
# Exact seam y=480 belongs strictly to row 2; repeated motion on 479/480/481 never oscillates.
assert fake_home._menu_hit(100, 479) == 1
assert fake_home._menu_hit(100, 480) == 2
assert fake_home._menu_hit(100, 481) == 2
assert fake_home._menu_hit(100, 520) is None
for y in (479, 479, 480, 480, 480, 481):
    b3_launcher.Launcher._on_canvas_motion(fake_home, SimpleNamespace(x=100, y=y))
assert layout_calls == [1, 2], f'unexpected menu layout churn: {layout_calls}'
assert cursors == ['hand2'], cursors
b3_launcher.Launcher._on_canvas_motion(fake_home, SimpleNamespace(x=10, y=480))
assert not fake_home._menu_hovered and cursors == ['hand2', ''], cursors

# pc_ok() must not block synchronously running _read_spec() when the background probe is still running.
read_calls = []
fake_spec_win = SimpleNamespace(
    _spec=None,
    _spec_thread=SimpleNamespace(is_alive=lambda: True, join=lambda timeout=None: None),
    _read_spec=lambda: read_calls.append(1),
)
assert b3_launcher.Launcher.pc_ok(fake_spec_win, 'Start the game') is True
assert read_calls == [], f'pc_ok blocked main thread calling _read_spec: {read_calls}'
print('PASS launcher setup/update progress')
