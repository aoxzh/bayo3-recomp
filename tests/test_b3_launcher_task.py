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
print('PASS launcher setup/update progress')
